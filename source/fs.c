/*
 * The virtual file system (fs.h): mounts and the paths that reach them,
 * each process's open files, and the WASI file calls programs make on them.
 */
#include "../include/wasm-rtos/fs.h"

#include "os_kernel.h"
#include "wasi.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef OS_FS_MAX_MOUNTS
#define OS_FS_MAX_MOUNTS 8U
#endif

#ifndef OS_FS_MAX_FILES
#define OS_FS_MAX_FILES 16U
#endif

/* WASI fd 0-2 are stdio and fd 3 is the preopened root; opened files follow. */
#define OS_FS_ROOT_FD 3U
#define OS_FS_FIRST_FILE_FD 4U

typedef struct OsFsMount
{
    char path[OS_FS_PATH_MAX];
    uint32_t path_length;
    const OsFsDriver* driver;
    void* context;
    /* Program images still mapped from this mount (os_fs_image_open). */
    uint32_t image_count;
} OsFsMount;

typedef struct OsFsOpenFile
{
    uint8_t used;
    uint8_t is_directory;
    const OsFsDriver* driver;
    void* context;
    void* handle;
    uint64_t position;
    uint64_t size;
    char* path;
} OsFsOpenFile;

typedef struct OsFsProcess
{
    uint32_t task_id;
    OsFsOpenFile files[OS_FS_MAX_FILES];
    struct OsFsProcess* next;
} OsFsProcess;

static OsFsMount g_mounts[OS_FS_MAX_MOUNTS];
static uint32_t g_mount_count;
static OsFsProcess* g_processes;

/* ---------------------------------------------------------------------------
 * Paths and mounts
 * ------------------------------------------------------------------------ */

/*
 * Join base and path (path may be absolute) and normalize the result:
 * collapse repeated '/', drop "." and resolve ".." without leaving "/".
 */
static OsStatus os_fs_normalize(
    const char* base,
    const char* path,
    uint32_t path_length,
    char* out,
    uint32_t out_size
)
{
    char joined[OS_FS_PATH_MAX * 2U];
    uint32_t joined_length = 0U;
    uint32_t out_length = 0U;
    uint32_t index = 0U;

    if (path_length > 0U && path[0] == '/')
    {
        base = "/";
    }

    for (const char* cursor = base; *cursor != '\0'; ++cursor)
    {
        if (joined_length + 1U >= sizeof(joined))
        {
            return OS_STATUS_BUFFER_TOO_SMALL;
        }
        joined[joined_length++] = *cursor;
    }
    if (joined_length + 1U >= sizeof(joined))
    {
        return OS_STATUS_BUFFER_TOO_SMALL;
    }
    joined[joined_length++] = '/';
    for (index = 0U; index < path_length; ++index)
    {
        if (path[index] == '\0')
        {
            return OS_STATUS_INVALID_ARGUMENT;
        }
        if (joined_length + 1U >= sizeof(joined))
        {
            return OS_STATUS_BUFFER_TOO_SMALL;
        }
        joined[joined_length++] = path[index];
    }

    out[out_length++] = '/';
    index = 0U;
    while (index < joined_length)
    {
        uint32_t start = 0U;
        uint32_t length = 0U;

        while (index < joined_length && joined[index] == '/')
        {
            ++index;
        }
        start = index;
        while (index < joined_length && joined[index] != '/')
        {
            ++index;
        }
        length = index - start;

        if (length == 0U || (length == 1U && joined[start] == '.'))
        {
            continue;
        }
        if (length == 2U && joined[start] == '.' && joined[start + 1U] == '.')
        {
            while (out_length > 1U && out[out_length - 1U] != '/')
            {
                --out_length;
            }
            if (out_length > 1U)
            {
                --out_length;
            }
            continue;
        }

        if (out_length > 1U)
        {
            if (out_length + 1U >= out_size)
            {
                return OS_STATUS_BUFFER_TOO_SMALL;
            }
            out[out_length++] = '/';
        }
        if (out_length + length >= out_size)
        {
            return OS_STATUS_BUFFER_TOO_SMALL;
        }
        memcpy(out + out_length, joined + start, length);
        out_length += length;
    }

    out[out_length] = '\0';
    return OS_STATUS_OK;
}

/* Longest mount covering an absolute normalized path; *relative is inside it. */
static OsFsMount* os_fs_find_mount(const char* path, const char** relative)
{
    OsFsMount* best = NULL;
    uint32_t index = 0U;

    for (index = 0U; index < g_mount_count; ++index)
    {
        OsFsMount* mount = &g_mounts[index];
        uint32_t length = mount->path_length;
        uint8_t covers = 0U;

        if (length == 1U)
        {
            covers = 1U;
        }
        else if (strncmp(path, mount->path, length) == 0 &&
                 (path[length] == '\0' || path[length] == '/'))
        {
            covers = 1U;
        }

        if (covers && (best == NULL || length > best->path_length))
        {
            best = mount;
        }
    }

    if (best != NULL && relative != NULL)
    {
        const char* rest = path + (best->path_length == 1U ? 0U : best->path_length);
        while (*rest == '/')
        {
            ++rest;
        }
        *relative = rest;
    }
    return best;
}

/* True when a mount point lies strictly below directory path. */
static uint8_t os_fs_has_mount_below(const char* path)
{
    uint32_t path_length = (uint32_t)strlen(path);
    uint32_t index = 0U;

    for (index = 0U; index < g_mount_count; ++index)
    {
        const char* mount_path = g_mounts[index].path;
        if (path_length == 1U)
        {
            if (g_mounts[index].path_length > 1U)
            {
                return 1U;
            }
        }
        else if (strncmp(mount_path, path, path_length) == 0 && mount_path[path_length] == '/')
        {
            return 1U;
        }
    }
    return 0U;
}

/* Name of the mount point that is a direct child of directory path, by order. */
static const char* os_fs_mount_child(const char* path, uint32_t child_index)
{
    uint32_t path_length = (uint32_t)strlen(path);
    uint32_t index = 0U;
    uint32_t found = 0U;

    for (index = 0U; index < g_mount_count; ++index)
    {
        const char* mount_path = g_mounts[index].path;
        const char* rest = NULL;

        if (g_mounts[index].path_length <= 1U)
        {
            continue;
        }
        if (path_length == 1U)
        {
            rest = mount_path + 1;
        }
        else if (strncmp(mount_path, path, path_length) == 0 && mount_path[path_length] == '/')
        {
            rest = mount_path + path_length + 1U;
        }

        if (rest != NULL && strchr(rest, '/') == NULL)
        {
            if (found == child_index)
            {
                return rest;
            }
            ++found;
        }
    }
    return NULL;
}

/* The file system's part in the rest of the kernel, joined by the first mount (decision 20). */
static const OsFsHooks g_fs_hooks = {
    os_fs_release_task, os_fs_shutdown,     os_fs_write_error, os_fs_resolve_wasi, os_fs_save_task,
    os_fs_restore_task,
    os_program_from_path, os_fs_image_close,
};

OsStatus os_fs_mount(const char* path, const OsFsDriver* driver, void* context)
{
    char normalized[OS_FS_PATH_MAX];
    OsStatus status = OS_STATUS_OK;
    uint32_t index = 0U;

    if (path == NULL || path[0] != '/' || driver == NULL || driver->stat == NULL ||
        driver->open == NULL || driver->read == NULL || driver->read_dir == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    status = os_fs_normalize("/", path, (uint32_t)strlen(path), normalized, sizeof(normalized));
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    for (index = 0U; index < g_mount_count; ++index)
    {
        if (strcmp(g_mounts[index].path, normalized) == 0)
        {
            return OS_STATUS_BUSY;
        }
    }
    if (g_mount_count >= OS_FS_MAX_MOUNTS)
    {
        return OS_STATUS_LIMIT_REACHED;
    }

    memcpy(g_mounts[g_mount_count].path, normalized, strlen(normalized) + 1U);
    g_mounts[g_mount_count].path_length = (uint32_t)strlen(normalized);
    g_mounts[g_mount_count].driver = driver;
    g_mounts[g_mount_count].context = context;
    g_mounts[g_mount_count].image_count = 0U;
    ++g_mount_count;
    g_os.fs = &g_fs_hooks;
    return OS_STATUS_OK;
}

OsStatus os_fs_unmount(const char* path)
{
    char normalized[OS_FS_PATH_MAX];
    uint32_t index = 0U;

    if (path == NULL ||
        os_fs_normalize("/", path, (uint32_t)strlen(path), normalized, sizeof(normalized)) != OS_STATUS_OK)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    for (index = 0U; index < g_mount_count; ++index)
    {
        if (strcmp(g_mounts[index].path, normalized) == 0)
        {
            OsFsProcess* process = NULL;
            if (g_mounts[index].image_count > 0U)
            {
                return OS_STATUS_BUSY;
            }
            for (process = g_processes; process != NULL; process = process->next)
            {
                uint32_t file_index = 0U;
                for (file_index = 0U; file_index < OS_FS_MAX_FILES; ++file_index)
                {
                    if (process->files[file_index].used &&
                        process->files[file_index].context == g_mounts[index].context &&
                        process->files[file_index].driver == g_mounts[index].driver)
                    {
                        return OS_STATUS_BUSY;
                    }
                }
            }

            memmove(&g_mounts[index], &g_mounts[index + 1U],
                    (g_mount_count - index - 1U) * sizeof(g_mounts[0]));
            --g_mount_count;
            return OS_STATUS_OK;
        }
    }
    return OS_STATUS_FILE_NOT_FOUND;
}

static OsStatus os_fs_stat_normalized(const char* path, OsFsStat* out_stat)
{
    const char* relative = NULL;
    OsFsMount* mount = os_fs_find_mount(path, &relative);
    OsStatus status = OS_STATUS_FILE_NOT_FOUND;

    if (mount != NULL)
    {
        status = mount->driver->stat(mount->context, relative, out_stat);
        if (status == OS_STATUS_OK)
        {
            return OS_STATUS_OK;
        }
    }

    if ((path[0] == '/' && path[1] == '\0') || os_fs_has_mount_below(path))
    {
        out_stat->type = OS_FS_TYPE_DIRECTORY;
        out_stat->size = 0U;
        return OS_STATUS_OK;
    }
    return status;
}

OsStatus os_fs_stat(const char* path, OsFsStat* out_stat)
{
    char normalized[OS_FS_PATH_MAX];
    OsStatus status = OS_STATUS_OK;

    if (path == NULL || out_stat == NULL || path[0] != '/')
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    status = os_fs_normalize("/", path, (uint32_t)strlen(path), normalized, sizeof(normalized));
    if (status != OS_STATUS_OK)
    {
        return status;
    }
    return os_fs_stat_normalized(normalized, out_stat);
}

/*
 * Driver entries come first, then mount points directly below the
 * directory that the driver does not already list.
 */
static OsStatus os_fs_read_dir_normalized(const char* path, uint32_t index, OsFsDirEntry* out_entry)
{
    const char* relative = NULL;
    OsFsMount* mount = os_fs_find_mount(path, &relative);
    uint32_t driver_count = 0U;
    uint32_t mount_index = 0U;
    OsFsStat stat;

    if (os_fs_stat_normalized(path, &stat) != OS_STATUS_OK)
    {
        return OS_STATUS_FILE_NOT_FOUND;
    }
    if (stat.type != OS_FS_TYPE_DIRECTORY)
    {
        return OS_STATUS_NOT_A_DIRECTORY;
    }

    if (mount != NULL)
    {
        OsFsStat driver_stat;
        if (mount->driver->stat(mount->context, relative, &driver_stat) == OS_STATUS_OK &&
            driver_stat.type == OS_FS_TYPE_DIRECTORY)
        {
            OsStatus status = mount->driver->read_dir(mount->context, relative, index, out_entry);
            if (status != OS_STATUS_END_OF_DIRECTORY)
            {
                return status;
            }
            while (mount->driver->read_dir(mount->context, relative, driver_count, out_entry) == OS_STATUS_OK)
            {
                ++driver_count;
            }
        }
    }

    for (mount_index = 0U;; ++mount_index)
    {
        const char* name = os_fs_mount_child(path, mount_index);
        uint8_t listed = 0U;

        if (name == NULL)
        {
            return OS_STATUS_END_OF_DIRECTORY;
        }

        if (mount != NULL)
        {
            uint32_t driver_index = 0U;
            OsFsDirEntry entry;
            for (driver_index = 0U; driver_index < driver_count; ++driver_index)
            {
                if (mount->driver->read_dir(mount->context, relative, driver_index, &entry) == OS_STATUS_OK &&
                    strcmp(entry.name, name) == 0)
                {
                    listed = 1U;
                    break;
                }
            }
        }
        if (listed)
        {
            continue;
        }

        if (driver_count == index)
        {
            size_t length = strlen(name);
            if (length > OS_FS_NAME_MAX)
            {
                length = OS_FS_NAME_MAX;
            }
            memcpy(out_entry->name, name, length);
            out_entry->name[length] = '\0';
            out_entry->type = OS_FS_TYPE_DIRECTORY;
            return OS_STATUS_OK;
        }
        ++driver_count;
    }
}

OsStatus os_fs_read_dir(const char* path, uint32_t index, OsFsDirEntry* out_entry)
{
    char normalized[OS_FS_PATH_MAX];
    OsStatus status = OS_STATUS_OK;

    if (path == NULL || out_entry == NULL || path[0] != '/')
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    status = os_fs_normalize("/", path, (uint32_t)strlen(path), normalized, sizeof(normalized));
    if (status != OS_STATUS_OK)
    {
        return status;
    }
    return os_fs_read_dir_normalized(normalized, index, out_entry);
}

OsStatus os_fs_image_open(const char* path, OsFsImage* out_image)
{
    char normalized[OS_FS_PATH_MAX];
    const char* relative = NULL;
    OsFsMount* mount = NULL;
    OsFsStat stat;
    void* handle = NULL;
    const uint8_t* mapped = NULL;
    uint64_t mapped_size = 0U;
    uint8_t* copy = NULL;
    uint32_t done = 0U;
    OsStatus status = OS_STATUS_OK;

    if (path == NULL || out_image == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    memset(out_image, 0, sizeof(*out_image));

    status = os_fs_normalize("/", path, (uint32_t)strlen(path), normalized, sizeof(normalized));
    if (status != OS_STATUS_OK)
    {
        return status;
    }
    status = os_fs_stat_normalized(normalized, &stat);
    if (status != OS_STATUS_OK)
    {
        return status;
    }
    if (stat.type == OS_FS_TYPE_DIRECTORY)
    {
        return OS_STATUS_IS_A_DIRECTORY;
    }
    if (stat.size == 0U || stat.size > UINT32_MAX)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    mount = os_fs_find_mount(normalized, &relative);
    if (mount == NULL)
    {
        return OS_STATUS_FILE_NOT_FOUND;
    }
    status = mount->driver->open(mount->context, relative, &handle);
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    /* Run in place when the driver can map the file; keep it open meanwhile. */
    if (mount->driver->map != NULL)
    {
        mapped = mount->driver->map(mount->context, handle, &mapped_size);
    }
    if (mapped != NULL && mapped_size == stat.size)
    {
        out_image->bytes = mapped;
        out_image->size = (uint32_t)stat.size;
        out_image->driver = mount->driver;
        out_image->context = mount->context;
        out_image->handle = handle;
        ++mount->image_count;
        return OS_STATUS_OK;
    }

    copy = (uint8_t*)malloc((size_t)stat.size);
    if (copy == NULL)
    {
        status = OS_STATUS_OUT_OF_MEMORY;
    }
    while (status == OS_STATUS_OK && done < (uint32_t)stat.size)
    {
        uint32_t read = 0U;
        status = mount->driver->read(mount->context, handle, done, copy + done,
                                     (uint32_t)stat.size - done, &read);
        if (status == OS_STATUS_OK && read == 0U)
        {
            status = OS_STATUS_FILE_NOT_FOUND;
        }
        done += read;
    }
    if (mount->driver->close != NULL)
    {
        mount->driver->close(mount->context, handle);
    }
    if (status != OS_STATUS_OK)
    {
        free(copy);
        return status;
    }

    out_image->bytes = copy;
    out_image->size = (uint32_t)stat.size;
    out_image->copy = copy;
    return OS_STATUS_OK;
}

void os_fs_image_close(OsFsImage* image)
{
    uint32_t index = 0U;

    if (image == NULL)
    {
        return;
    }

    if (image->driver != NULL)
    {
        for (index = 0U; index < g_mount_count; ++index)
        {
            if (g_mounts[index].driver == image->driver &&
                g_mounts[index].context == image->context &&
                g_mounts[index].image_count > 0U)
            {
                --g_mounts[index].image_count;
                break;
            }
        }
        if (image->driver->close != NULL)
        {
            image->driver->close(image->context, image->handle);
        }
    }
    free(image->copy);
    memset(image, 0, sizeof(*image));
}

/*
 * Whether the file at path holds exactly size bytes equal to bytes, read
 * in pieces (or through a mapping), never copied whole.
 */
uint8_t os_fs_file_matches(const char* path, const uint8_t* bytes, uint32_t size)
{
    char normalized[OS_FS_PATH_MAX];
    const char* relative = NULL;
    OsFsMount* mount = NULL;
    OsFsStat stat;
    void* handle = NULL;
    const uint8_t* mapped = NULL;
    uint64_t mapped_size = 0U;
    uint8_t piece[256];
    uint32_t done = 0U;
    uint8_t same = 1U;

    if (path == NULL || bytes == NULL ||
        os_fs_normalize("/", path, (uint32_t)strlen(path), normalized, sizeof(normalized)) != OS_STATUS_OK ||
        os_fs_stat_normalized(normalized, &stat) != OS_STATUS_OK || stat.type == OS_FS_TYPE_DIRECTORY ||
        stat.size != size || (mount = os_fs_find_mount(normalized, &relative)) == NULL ||
        mount->driver->open(mount->context, relative, &handle) != OS_STATUS_OK)
    {
        return 0U;
    }
    if (mount->driver->map != NULL)
    {
        mapped = mount->driver->map(mount->context, handle, &mapped_size);
    }
    if (mapped != NULL && mapped_size == size)
    {
        same = memcmp(mapped, bytes, size) == 0;
    }
    while (mapped == NULL && same && done < size)
    {
        uint32_t want = size - done < (uint32_t)sizeof(piece) ? size - done : (uint32_t)sizeof(piece);
        uint32_t read = 0U;
        same = mount->driver->read(mount->context, handle, done, piece, want, &read) == OS_STATUS_OK &&
               read != 0U && memcmp(piece, bytes + done, read) == 0;
        done += read;
    }
    if (mount->driver->close != NULL)
    {
        mount->driver->close(mount->context, handle);
    }
    return same;
}

/* ---------------------------------------------------------------------------
 * Per-process open files
 * ------------------------------------------------------------------------ */

static OsFsProcess* os_fs_find_process(uint32_t task_id, uint8_t create)
{
    OsFsProcess* process = NULL;

    for (process = g_processes; process != NULL; process = process->next)
    {
        if (process->task_id == task_id)
        {
            return process;
        }
    }
    if (!create)
    {
        return NULL;
    }

    /* Created on the first open, so programs that never open files cost nothing. */
    process = (OsFsProcess*)calloc(1U, sizeof(OsFsProcess));
    if (process == NULL)
    {
        return NULL;
    }
    process->task_id = task_id;
    process->next = g_processes;
    g_processes = process;
    return process;
}

static void os_fs_close_file(OsFsOpenFile* file)
{
    if (!file->used)
    {
        return;
    }
    if (!file->is_directory && file->driver->close != NULL)
    {
        file->driver->close(file->context, file->handle);
    }
    free(file->path);
    memset(file, 0, sizeof(*file));
}

void os_fs_release_task(uint32_t task_id)
{
    OsFsProcess** link = &g_processes;

    while (*link != NULL)
    {
        OsFsProcess* process = *link;
        if (process->task_id == task_id)
        {
            uint32_t index = 0U;
            for (index = 0U; index < OS_FS_MAX_FILES; ++index)
            {
                os_fs_close_file(&process->files[index]);
            }
            *link = process->next;
            free(process);
            return;
        }
        link = &process->next;
    }
}

void os_fs_shutdown(void)
{
    while (g_processes != NULL)
    {
        os_fs_release_task(g_processes->task_id);
    }
    g_mount_count = 0U;
}

void os_fs_save_task(uint32_t task_id, OsSystemStream* stream)
{
    OsFsProcess* process = os_fs_find_process(task_id, 0U);
    uint32_t count = 0U;
    uint32_t index = 0U;

    for (index = 0U; process != NULL && index < OS_FS_MAX_FILES; ++index)
    {
        count += process->files[index].used ? 1U : 0U;
    }
    os_system_put32(stream, count);
    for (index = 0U; count > 0U && index < OS_FS_MAX_FILES; ++index)
    {
        const OsFsOpenFile* file = &process->files[index];
        if (file->used)
        {
            os_system_put32(stream, index);
            os_system_put32(stream, file->is_directory);
            os_system_put_text(stream, file->path);
            os_system_put64(stream, file->position);
            os_system_put64(stream, file->size);
        }
    }
}

/* Open a saved file again in place; why it cannot be, or NULL. */
static const char* os_fs_reopen(OsFsOpenFile* file, char* path, uint8_t is_directory, uint64_t position,
                                uint64_t size)
{
    OsFsStat stat;
    OsFsMount* mount = NULL;
    const char* relative = NULL;

    if (os_fs_stat_normalized(path, &stat) != OS_STATUS_OK ||
        stat.type != (is_directory ? OS_FS_TYPE_DIRECTORY : OS_FS_TYPE_FILE))
    {
        free(path);
        return "a file it had open is gone";
    }
    if (!is_directory)
    {
        if (stat.size != size)
        {
            free(path);
            return "a file it had open changed";
        }
        mount = os_fs_find_mount(path, &relative);
        if (mount == NULL || mount->driver->open(mount->context, relative, &file->handle) != OS_STATUS_OK)
        {
            free(path);
            return "a file it had open cannot be opened";
        }
        file->driver = mount->driver;
        file->context = mount->context;
        file->size = size;
    }
    file->path = path;
    file->is_directory = is_directory;
    file->position = position;
    file->used = 1U;
    return NULL;
}

const char* os_fs_restore_task(uint32_t task_id, OsSystemStream* stream, uint8_t apply)
{
    uint32_t count = os_system_get32(stream);
    OsFsProcess* process = NULL;
    const char* reason = NULL;
    uint32_t read = 0U;

    if (count > OS_FS_MAX_FILES)
    {
        os_system_fail(stream, OS_STATUS_INVALID_ARGUMENT);
        return NULL;
    }
    for (read = 0U; read < count && os_system_ok(stream); ++read)
    {
        uint32_t index = os_system_get32(stream);
        uint32_t is_directory = os_system_get32(stream);
        char* path = os_system_get_text(stream);
        uint64_t position = os_system_get64(stream);
        uint64_t size = os_system_get64(stream);

        if (!os_system_ok(stream) || index >= OS_FS_MAX_FILES || is_directory > 1U || path == NULL ||
            path[0] != '/')
        {
            free(path);
            os_system_fail(stream, OS_STATUS_INVALID_ARGUMENT);
            return NULL;
        }
        if (!apply || reason != NULL)
        {
            free(path);
            continue;
        }
        process = process != NULL ? process : os_fs_find_process(task_id, 1U);
        if (process == NULL)
        {
            free(path);
            os_system_fail(stream, OS_STATUS_OUT_OF_MEMORY);
            return NULL;
        }
        if (process->files[index].used)
        {
            free(path);
            os_system_fail(stream, OS_STATUS_INVALID_ARGUMENT);
            return NULL;
        }
        reason = os_fs_reopen(&process->files[index], path, (uint8_t)is_directory, position, size);
    }
    return reason;
}

static uint32_t os_fs_current_task_id(void)
{
    OsTaskHandle task = os_task_get_current();
    return task != NULL ? os_task_get_id(task) : 0U;
}

static OsFsOpenFile* os_fs_file_for_fd(uint32_t fd)
{
    OsFsProcess* process = NULL;

    if (fd < OS_FS_FIRST_FILE_FD || fd >= OS_FS_FIRST_FILE_FD + OS_FS_MAX_FILES)
    {
        return NULL;
    }
    process = os_fs_find_process(os_fs_current_task_id(), 0U);
    if (process == NULL || !process->files[fd - OS_FS_FIRST_FILE_FD].used)
    {
        return NULL;
    }
    return &process->files[fd - OS_FS_FIRST_FILE_FD];
}

/* Directory path of a directory fd (the preopened root or an opened directory). */
static const char* os_fs_directory_for_fd(uint32_t fd)
{
    OsFsOpenFile* file = NULL;

    if (fd == OS_FS_ROOT_FD)
    {
        return "/";
    }
    file = os_fs_file_for_fd(fd);
    return file != NULL && file->is_directory ? file->path : NULL;
}

static os_wasi_errno_t os_fs_errno(OsStatus status)
{
    switch (status)
    {
        case OS_STATUS_OK: return OS_WASI_ERRNO_SUCCESS;
        case OS_STATUS_FILE_NOT_FOUND: return OS_WASI_ERRNO_NOENT;
        case OS_STATUS_NOT_A_DIRECTORY: return OS_WASI_ERRNO_NOTDIR;
        case OS_STATUS_IS_A_DIRECTORY: return OS_WASI_ERRNO_ISDIR;
        case OS_STATUS_READ_ONLY: return OS_WASI_ERRNO_ROFS;
        case OS_STATUS_BUFFER_TOO_SMALL: return OS_WASI_ERRNO_NAMETOOLONG;
        case OS_STATUS_OUT_OF_MEMORY: return OS_WASI_ERRNO_NOMEM;
        case OS_STATUS_LIMIT_REACHED: return OS_WASI_ERRNO_MFILE;
        case OS_STATUS_INVALID_ARGUMENT: return OS_WASI_ERRNO_INVAL;
        default: return OS_WASI_ERRNO_IO;
    }
}

static uint64_t os_fs_inode(const char* text)
{
    /* FNV-1a; never 0 so programs do not skip the entry. */
    uint64_t hash = 1469598103934665603ULL;
    for (; *text != '\0'; ++text)
    {
        hash ^= (uint8_t)*text;
        hash *= 1099511628211ULL;
    }
    return hash != 0U ? hash : 1U;
}

/* ---------------------------------------------------------------------------
 * WASI file calls
 * ------------------------------------------------------------------------ */

#define OS_FS_FILE_RIGHTS \
    (OS_WASI_RIGHTS_FD_READ | OS_WASI_RIGHTS_FD_SEEK | OS_WASI_RIGHTS_FD_TELL | \
     OS_WASI_RIGHTS_FD_FILESTAT_GET | OS_WASI_RIGHTS_FD_ADVISE)
#define OS_FS_DIRECTORY_RIGHTS \
    (OS_WASI_RIGHTS_PATH_OPEN | OS_WASI_RIGHTS_FD_READDIR | \
     OS_WASI_RIGHTS_PATH_FILESTAT_GET | OS_WASI_RIGHTS_FD_FILESTAT_GET)
#define OS_FS_WRITE_RIGHTS \
    (OS_WASI_RIGHTS_FD_WRITE | OS_WASI_RIGHTS_FD_ALLOCATE | OS_WASI_RIGHTS_FD_FILESTAT_SET_SIZE)

typedef struct OsFsIovec
{
    uint32_t buf;
    uint32_t buf_len;
} OsFsIovec;

static OsStatus os_fs_read_into(OsFsOpenFile* file, uint64_t offset, void* buffer, uint32_t length, uint32_t* out_read)
{
    *out_read = 0U;
    if (offset >= file->size || length == 0U)
    {
        return OS_STATUS_OK;
    }
    if ((uint64_t)length > file->size - offset)
    {
        length = (uint32_t)(file->size - offset);
    }
    return file->driver->read(file->context, file->handle, offset, buffer, length, out_read);
}

static OS_HOST_FUNCTION(os_fs_wasi_fd_prestat_get)
{
    OS_HOST_RETURNS(uint32_t);
    OS_HOST_ARG(os_wasi_fd_t, fd);
    OS_HOST_ARG(uint32_t, buf);
    (void)runtime;
    (void)os_host_user;

    OS_HOST_CHECK_ADDR(buf, 8);
    if (fd != OS_FS_ROOT_FD)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_BADF);
    }
    OS_HOST_STORE32(buf, OS_WASI_PREOPENTYPE_DIR);
    OS_HOST_STORE32(buf + 4, 1);
    OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
}

static OS_HOST_FUNCTION(os_fs_wasi_fd_prestat_dir_name)
{
    OS_HOST_RETURNS(uint32_t);
    OS_HOST_ARG(os_wasi_fd_t, fd);
    OS_HOST_ARG(uint32_t, path);
    OS_HOST_ARG(os_wasi_size_t, path_len);
    (void)runtime;
    (void)os_host_user;

    if (fd != OS_FS_ROOT_FD)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_BADF);
    }
    if (path_len < 1U)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_INVAL);
    }
    OS_HOST_CHECK_ADDR(path, 1);
    OS_HOST_STORE8(path, '/');
    OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
}

/* A path a program passes, copied out; longer than the kernel keeps is OS_WASI_ERRNO_NAMETOOLONG. */
static os_wasi_errno_t os_fs_read_path(WmRuntime* runtime, WmMemory* os_host_memory, uint32_t address, uint32_t length, char* out)
{
    if (!os_host_memory_in_bounds(os_host_memory, address, length))
    {
        return OS_WASI_ERRNO_FAULT;
    }
    if (length >= OS_FS_PATH_MAX)
    {
        return OS_WASI_ERRNO_NAMETOOLONG;
    }
    OS_HOST_COPY_FROM(address, out, length);
    out[length] = '\0';
    return OS_WASI_ERRNO_SUCCESS;
}

static OS_HOST_FUNCTION(os_fs_wasi_path_open)
{
    OS_HOST_RETURNS(uint32_t);
    OS_HOST_ARG(os_wasi_fd_t, dirfd);
    OS_HOST_ARG(os_wasi_lookupflags_t, dirflags);
    OS_HOST_ARG(uint32_t, path_address);
    OS_HOST_ARG(os_wasi_size_t, path_len);
    OS_HOST_ARG(os_wasi_oflags_t, oflags);
    OS_HOST_ARG(os_wasi_rights_t, rights_base);
    OS_HOST_ARG(os_wasi_rights_t, rights_inheriting);
    OS_HOST_ARG(os_wasi_fdflags_t, fdflags);
    OS_HOST_ARG(uint32_t, out_fd);
    const char* directory = os_fs_directory_for_fd(dirfd);
    char path[OS_FS_PATH_MAX];
    char normalized[OS_FS_PATH_MAX];
    OsFsProcess* process = NULL;
    OsFsOpenFile* file = NULL;
    const char* relative = NULL;
    OsFsMount* mount = NULL;
    OsFsStat stat;
    OsStatus status = OS_STATUS_OK;
    os_wasi_errno_t error = 0;
    uint32_t index = 0U;
    (void)runtime;
    (void)os_host_user;
    (void)dirflags;
    (void)rights_inheriting;

    OS_HOST_CHECK_ADDR(out_fd, sizeof(os_wasi_fd_t));
    error = os_fs_read_path(runtime, os_host_memory, path_address, path_len, path);
    if (error != OS_WASI_ERRNO_SUCCESS)
    {
        OS_HOST_RETURN(error);
    }

    if (directory == NULL)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_BADF);
    }
    if ((oflags & (OS_WASI_OFLAGS_CREAT | OS_WASI_OFLAGS_EXCL | OS_WASI_OFLAGS_TRUNC)) != 0U ||
        (fdflags & (OS_WASI_FDFLAGS_APPEND | OS_WASI_FDFLAGS_DSYNC | OS_WASI_FDFLAGS_RSYNC | OS_WASI_FDFLAGS_SYNC)) != 0U ||
        (rights_base & OS_FS_WRITE_RIGHTS) != 0U)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_ROFS);
    }

    status = os_fs_normalize(directory, path, path_len, normalized, sizeof(normalized));
    if (status == OS_STATUS_OK)
    {
        status = os_fs_stat_normalized(normalized, &stat);
    }
    if (status != OS_STATUS_OK)
    {
        OS_HOST_RETURN(os_fs_errno(status));
    }
    if ((oflags & OS_WASI_OFLAGS_DIRECTORY) != 0U && stat.type != OS_FS_TYPE_DIRECTORY)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_NOTDIR);
    }

    process = os_fs_find_process(os_fs_current_task_id(), 1U);
    if (process == NULL)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_NOMEM);
    }
    for (index = 0U; index < OS_FS_MAX_FILES; ++index)
    {
        if (!process->files[index].used)
        {
            file = &process->files[index];
            break;
        }
    }
    if (file == NULL)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_MFILE);
    }

    /* Kept for files too: a saved system opens them again by path. */
    {
        size_t length = strlen(normalized) + 1U;
        file->path = (char*)malloc(length);
        if (file->path == NULL)
        {
            OS_HOST_RETURN(OS_WASI_ERRNO_NOMEM);
        }
        memcpy(file->path, normalized, length);
    }
    if (stat.type == OS_FS_TYPE_DIRECTORY)
    {
        file->is_directory = 1U;
    }
    else
    {
        mount = os_fs_find_mount(normalized, &relative);
        status = mount != NULL
            ? mount->driver->open(mount->context, relative, &file->handle)
            : OS_STATUS_FILE_NOT_FOUND;
        if (status != OS_STATUS_OK)
        {
            free(file->path);
            file->path = NULL;
            OS_HOST_RETURN(os_fs_errno(status));
        }
        file->driver = mount->driver;
        file->context = mount->context;
        file->size = stat.size;
    }

    file->used = 1U;
    file->position = 0U;
    OS_HOST_STORE32(out_fd, OS_FS_FIRST_FILE_FD + index);
    OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
}

/*
 * Read into the program's buffer of one iovec: the driver fills it in
 * place, or a copy when the buffer is split across pages.
 */
static OsStatus os_fs_read_iov(OsFsOpenFile* file, uint64_t offset, uint32_t address, uint32_t length, uint32_t* out_read)
{
    OsGuestBuffer buffer;
    OsStatus status = os_guest_buffer_open(&buffer, address, length, OS_GUEST_OUT);

    *out_read = 0U;
    if (status != OS_STATUS_OK)
    {
        return status;
    }
    status = os_fs_read_into(file, offset, buffer.data, length, out_read);
    if (status == OS_STATUS_OK)
    {
        status = os_guest_buffer_close(&buffer);
    }
    else
    {
        os_guest_buffer_drop(&buffer);
    }
    return status;
}

/* The errno for a read into the program's memory. */
static os_wasi_errno_t os_fs_read_errno(OsStatus status)
{
    return status == OS_STATUS_OUT_OF_BOUNDS ? OS_WASI_ERRNO_FAULT : os_fs_errno(status);
}

static OS_HOST_FUNCTION(os_fs_wasi_fd_read)
{
    OS_HOST_RETURNS(uint32_t);
    OS_HOST_ARG(os_wasi_fd_t, fd);
    OS_HOST_ARG(uint32_t, iovs);
    OS_HOST_ARG(os_wasi_size_t, iovs_len);
    OS_HOST_ARG(uint32_t, nread);
    OsFsOpenFile* file = os_fs_file_for_fd(fd);
    uint32_t total = 0U;
    uint32_t index = 0U;
    (void)runtime;
    (void)os_host_user;

    OS_HOST_CHECK_ADDR(iovs, (uint64_t)iovs_len * sizeof(OsFsIovec));
    OS_HOST_CHECK_ADDR(nread, sizeof(os_wasi_size_t));

    if (fd == 0U)
    {
        /* No console input yet: stdin reads as end of file. */
        OS_HOST_STORE32(nread, 0);
        OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
    }
    if (file == NULL)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_BADF);
    }
    if (file->is_directory)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_ISDIR);
    }

    for (index = 0U; index < iovs_len; ++index)
    {
        uint32_t address = OS_HOST_LOAD32(iovs + index * sizeof(OsFsIovec));
        uint32_t length = OS_HOST_LOAD32(iovs + index * sizeof(OsFsIovec) + 4U);
        uint32_t got = 0U;
        OsStatus status = OS_STATUS_OK;

        if (length == 0U)
        {
            continue;
        }
        status = os_fs_read_iov(file, file->position, address, length, &got);
        if (status != OS_STATUS_OK)
        {
            OS_HOST_RETURN(os_fs_read_errno(status));
        }
        file->position += got;
        total += got;
        if (got < length)
        {
            break;
        }
    }

    OS_HOST_STORE32(nread, total);
    OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
}

static OS_HOST_FUNCTION(os_fs_wasi_fd_pread)
{
    OS_HOST_RETURNS(uint32_t);
    OS_HOST_ARG(os_wasi_fd_t, fd);
    OS_HOST_ARG(uint32_t, iovs);
    OS_HOST_ARG(os_wasi_size_t, iovs_len);
    OS_HOST_ARG(os_wasi_filesize_t, offset);
    OS_HOST_ARG(uint32_t, nread);
    OsFsOpenFile* file = os_fs_file_for_fd(fd);
    uint32_t total = 0U;
    uint32_t index = 0U;
    (void)runtime;
    (void)os_host_user;

    OS_HOST_CHECK_ADDR(iovs, (uint64_t)iovs_len * sizeof(OsFsIovec));
    OS_HOST_CHECK_ADDR(nread, sizeof(os_wasi_size_t));

    if (file == NULL)
    {
        OS_HOST_RETURN(fd < OS_FS_FIRST_FILE_FD ? OS_WASI_ERRNO_SPIPE : OS_WASI_ERRNO_BADF);
    }
    if (file->is_directory)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_ISDIR);
    }

    for (index = 0U; index < iovs_len; ++index)
    {
        uint32_t address = OS_HOST_LOAD32(iovs + index * sizeof(OsFsIovec));
        uint32_t length = OS_HOST_LOAD32(iovs + index * sizeof(OsFsIovec) + 4U);
        uint32_t got = 0U;
        OsStatus status = OS_STATUS_OK;

        if (length == 0U)
        {
            continue;
        }
        status = os_fs_read_iov(file, offset + total, address, length, &got);
        if (status != OS_STATUS_OK)
        {
            OS_HOST_RETURN(os_fs_read_errno(status));
        }
        total += got;
        if (got < length)
        {
            break;
        }
    }

    OS_HOST_STORE32(nread, total);
    OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
}

uint16_t os_fs_write_error(uint32_t fd)
{
    return os_fs_file_for_fd(fd) != NULL || fd == OS_FS_ROOT_FD ? OS_WASI_ERRNO_ROFS : OS_WASI_ERRNO_BADF;
}

static os_wasi_errno_t os_fs_seek(uint32_t fd, int64_t offset, uint32_t whence, uint64_t* out_position)
{
    OsFsOpenFile* file = os_fs_file_for_fd(fd);
    int64_t base = 0;

    if (file == NULL)
    {
        return fd < OS_FS_FIRST_FILE_FD ? OS_WASI_ERRNO_SPIPE : OS_WASI_ERRNO_BADF;
    }
    if (file->is_directory)
    {
        return OS_WASI_ERRNO_ISDIR;
    }

    if (whence == OS_WASI_WHENCE_SET)
    {
        base = 0;
    }
    else if (whence == OS_WASI_WHENCE_CUR)
    {
        base = (int64_t)file->position;
    }
    else if (whence == OS_WASI_WHENCE_END)
    {
        base = (int64_t)file->size;
    }
    else
    {
        return OS_WASI_ERRNO_INVAL;
    }

    if ((offset < 0 && base + offset < 0))
    {
        return OS_WASI_ERRNO_INVAL;
    }
    file->position = (uint64_t)(base + offset);
    *out_position = file->position;
    return OS_WASI_ERRNO_SUCCESS;
}

static OS_HOST_FUNCTION(os_fs_wasi_fd_seek)
{
    OS_HOST_RETURNS(uint32_t);
    OS_HOST_ARG(os_wasi_fd_t, fd);
    OS_HOST_ARG(os_wasi_filedelta_t, offset);
    OS_HOST_ARG(uint32_t, whence);
    OS_HOST_ARG(uint32_t, result);
    uint64_t position = 0U;
    os_wasi_errno_t error = 0;
    (void)runtime;
    (void)os_host_user;

    OS_HOST_CHECK_ADDR(result, sizeof(os_wasi_filesize_t));
    error = os_fs_seek(fd, offset, whence, &position);
    if (error == OS_WASI_ERRNO_SUCCESS)
    {
        OS_HOST_STORE64(result, position);
    }
    OS_HOST_RETURN(error);
}

/* wasi_unstable numbers whence as CUR, END, SET. */
static OS_HOST_FUNCTION(os_fs_wasi_unstable_fd_seek)
{
    OS_HOST_RETURNS(uint32_t);
    OS_HOST_ARG(os_wasi_fd_t, fd);
    OS_HOST_ARG(os_wasi_filedelta_t, offset);
    OS_HOST_ARG(uint32_t, whence);
    OS_HOST_ARG(uint32_t, result);
    static const uint32_t whence_map[3] = { OS_WASI_WHENCE_CUR, OS_WASI_WHENCE_END, OS_WASI_WHENCE_SET };
    uint64_t position = 0U;
    os_wasi_errno_t error = 0;
    (void)runtime;
    (void)os_host_user;

    OS_HOST_CHECK_ADDR(result, sizeof(os_wasi_filesize_t));
    if (whence > 2U)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_INVAL);
    }
    error = os_fs_seek(fd, offset, whence_map[whence], &position);
    if (error == OS_WASI_ERRNO_SUCCESS)
    {
        OS_HOST_STORE64(result, position);
    }
    OS_HOST_RETURN(error);
}

static OS_HOST_FUNCTION(os_fs_wasi_fd_tell)
{
    OS_HOST_RETURNS(uint32_t);
    OS_HOST_ARG(os_wasi_fd_t, fd);
    OS_HOST_ARG(uint32_t, result);
    OsFsOpenFile* file = os_fs_file_for_fd(fd);
    (void)runtime;
    (void)os_host_user;

    OS_HOST_CHECK_ADDR(result, sizeof(os_wasi_filesize_t));
    if (file == NULL)
    {
        OS_HOST_RETURN(fd < OS_FS_FIRST_FILE_FD ? OS_WASI_ERRNO_SPIPE : OS_WASI_ERRNO_BADF);
    }
    OS_HOST_STORE64(result, file->position);
    OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
}

static OS_HOST_FUNCTION(os_fs_wasi_fd_close)
{
    OS_HOST_RETURNS(uint32_t);
    OS_HOST_ARG(os_wasi_fd_t, fd);
    OsFsOpenFile* file = os_fs_file_for_fd(fd);
    (void)runtime;
    (void)os_host_user;
    (void)os_host_memory;

    if (fd <= OS_FS_ROOT_FD)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
    }
    if (file == NULL)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_BADF);
    }
    os_fs_close_file(file);
    OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
}

static OS_HOST_FUNCTION(os_fs_wasi_fd_fdstat_get)
{
    OS_HOST_RETURNS(uint32_t);
    OS_HOST_ARG(os_wasi_fd_t, fd);
    OS_HOST_ARG(uint32_t, buf);
    OsFsOpenFile* file = os_fs_file_for_fd(fd);
    uint8_t stat[24];
    uint8_t filetype = 0U;
    uint64_t rights = 0U;
    uint64_t inheriting = 0U;
    (void)runtime;
    (void)os_host_user;

    OS_HOST_CHECK_ADDR(buf, sizeof(stat));
    if (fd <= 2U)
    {
        filetype = OS_WASI_FILETYPE_CHARACTER_DEVICE;
        rights = fd == 0U ? OS_WASI_RIGHTS_FD_READ : OS_WASI_RIGHTS_FD_WRITE;
    }
    else if (fd == OS_FS_ROOT_FD || (file != NULL && file->is_directory))
    {
        filetype = OS_WASI_FILETYPE_DIRECTORY;
        rights = OS_FS_DIRECTORY_RIGHTS;
        inheriting = OS_FS_DIRECTORY_RIGHTS | OS_FS_FILE_RIGHTS;
    }
    else if (file != NULL)
    {
        filetype = OS_WASI_FILETYPE_REGULAR_FILE;
        rights = OS_FS_FILE_RIGHTS;
    }
    else
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_BADF);
    }

    memset(stat, 0, sizeof(stat));
    OS_HOST_WRITE8(stat, filetype);
    OS_HOST_WRITE64(stat + 8, rights);
    OS_HOST_WRITE64(stat + 16, inheriting);
    OS_HOST_COPY_TO(buf, stat, sizeof(stat));
    OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
}

/* A WASI filestat, 64 bytes, into the program's memory at buf. */
static void os_fs_write_filestat(WmRuntime* runtime, WmMemory* os_host_memory, uint32_t buf, const char* path, const OsFsStat* stat)
{
    uint8_t filestat[64];

    memset(filestat, 0, sizeof(filestat));
    OS_HOST_WRITE64(filestat + 8, os_fs_inode(path));
    OS_HOST_WRITE8(filestat + 16, stat->type == OS_FS_TYPE_DIRECTORY
        ? OS_WASI_FILETYPE_DIRECTORY
        : OS_WASI_FILETYPE_REGULAR_FILE);
    OS_HOST_WRITE64(filestat + 24, 1U);
    OS_HOST_WRITE64(filestat + 32, stat->size);
    OS_HOST_COPY_TO(buf, filestat, sizeof(filestat));
}

static OS_HOST_FUNCTION(os_fs_wasi_fd_filestat_get)
{
    OS_HOST_RETURNS(uint32_t);
    OS_HOST_ARG(os_wasi_fd_t, fd);
    OS_HOST_ARG(uint32_t, buf);
    OsFsOpenFile* file = os_fs_file_for_fd(fd);
    OsFsStat stat;
    (void)runtime;
    (void)os_host_user;

    OS_HOST_CHECK_ADDR(buf, 64);
    if (fd <= 2U)
    {
        uint8_t filestat[64];
        memset(filestat, 0, sizeof(filestat));
        OS_HOST_WRITE8(filestat + 16, OS_WASI_FILETYPE_CHARACTER_DEVICE);
        OS_HOST_COPY_TO(buf, filestat, sizeof(filestat));
        OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
    }
    if (fd == OS_FS_ROOT_FD)
    {
        stat.type = OS_FS_TYPE_DIRECTORY;
        stat.size = 0U;
        os_fs_write_filestat(runtime, os_host_memory, buf, "/", &stat);
        OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
    }
    if (file == NULL)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_BADF);
    }
    stat.type = file->is_directory ? OS_FS_TYPE_DIRECTORY : OS_FS_TYPE_FILE;
    stat.size = file->size;
    os_fs_write_filestat(runtime, os_host_memory, buf, file->path != NULL ? file->path : "", &stat);
    OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
}

static OS_HOST_FUNCTION(os_fs_wasi_path_filestat_get)
{
    OS_HOST_RETURNS(uint32_t);
    OS_HOST_ARG(os_wasi_fd_t, dirfd);
    OS_HOST_ARG(os_wasi_lookupflags_t, flags);
    OS_HOST_ARG(uint32_t, path_address);
    OS_HOST_ARG(os_wasi_size_t, path_len);
    OS_HOST_ARG(uint32_t, buf);
    const char* directory = os_fs_directory_for_fd(dirfd);
    char path[OS_FS_PATH_MAX];
    char normalized[OS_FS_PATH_MAX];
    OsFsStat stat;
    OsStatus status = OS_STATUS_OK;
    os_wasi_errno_t error = 0;
    (void)runtime;
    (void)os_host_user;
    (void)flags;

    OS_HOST_CHECK_ADDR(buf, 64);
    error = os_fs_read_path(runtime, os_host_memory, path_address, path_len, path);
    if (error != OS_WASI_ERRNO_SUCCESS)
    {
        OS_HOST_RETURN(error);
    }
    if (directory == NULL)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_BADF);
    }

    status = os_fs_normalize(directory, path, path_len, normalized, sizeof(normalized));
    if (status == OS_STATUS_OK)
    {
        status = os_fs_stat_normalized(normalized, &stat);
    }
    if (status != OS_STATUS_OK)
    {
        OS_HOST_RETURN(os_fs_errno(status));
    }
    os_fs_write_filestat(runtime, os_host_memory, buf, normalized, &stat);
    OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
}

/* cookie is the index of the next entry; a partial last entry fills the buffer. */
static OS_HOST_FUNCTION(os_fs_wasi_fd_readdir)
{
    OS_HOST_RETURNS(uint32_t);
    OS_HOST_ARG(os_wasi_fd_t, fd);
    OS_HOST_ARG(uint32_t, buf);
    OS_HOST_ARG(os_wasi_size_t, buf_len);
    OS_HOST_ARG(os_wasi_dircookie_t, cookie);
    OS_HOST_ARG(uint32_t, bufused);
    const char* directory = os_fs_directory_for_fd(fd);
    uint32_t used = 0U;
    uint64_t index = cookie;
    (void)runtime;
    (void)os_host_user;

    OS_HOST_CHECK_ADDR(buf, buf_len);
    OS_HOST_CHECK_ADDR(bufused, sizeof(os_wasi_size_t));
    if (directory == NULL)
    {
        OS_HOST_RETURN(OS_WASI_ERRNO_BADF);
    }

    while (used < buf_len && index <= UINT32_MAX)
    {
        OsFsDirEntry entry;
        uint8_t header[24];
        uint32_t name_length = 0U;
        uint32_t chunk = 0U;
        char child[OS_FS_PATH_MAX];
        OsStatus status = os_fs_read_dir_normalized(directory, (uint32_t)index, &entry);

        if (status == OS_STATUS_END_OF_DIRECTORY)
        {
            break;
        }
        if (status != OS_STATUS_OK)
        {
            OS_HOST_RETURN(os_fs_errno(status));
        }

        name_length = (uint32_t)strlen(entry.name);
        if (os_fs_normalize(directory, entry.name, name_length, child, sizeof(child)) != OS_STATUS_OK)
        {
            child[0] = '\0';
        }
        memset(header, 0, sizeof(header));
        OS_HOST_WRITE64(header, index + 1U);
        OS_HOST_WRITE64(header + 8, os_fs_inode(child));
        OS_HOST_WRITE32(header + 16, name_length);
        OS_HOST_WRITE8(header + 20, entry.type == OS_FS_TYPE_DIRECTORY
            ? OS_WASI_FILETYPE_DIRECTORY
            : OS_WASI_FILETYPE_REGULAR_FILE);

        chunk = buf_len - used < sizeof(header) ? buf_len - used : (uint32_t)sizeof(header);
        OS_HOST_COPY_TO(buf + used, header, chunk);
        used += chunk;
        chunk = buf_len - used < name_length ? buf_len - used : name_length;
        OS_HOST_COPY_TO(buf + used, entry.name, chunk);
        used += chunk;
        ++index;
    }

    OS_HOST_STORE32(bufused, used);
    OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
}

static OS_HOST_FUNCTION(os_fs_wasi_read_only)
{
    OS_HOST_RETURNS(uint32_t);
    (void)runtime;
    (void)os_host_user;
    (void)os_host_slot;
    (void)os_host_memory;
    OS_HOST_RETURN(OS_WASI_ERRNO_ROFS);
}

static OS_HOST_FUNCTION(os_fs_wasi_not_supported)
{
    OS_HOST_RETURNS(uint32_t);
    (void)runtime;
    (void)os_host_user;
    (void)os_host_slot;
    (void)os_host_memory;
    OS_HOST_RETURN(OS_WASI_ERRNO_NOSYS);
}

static OS_HOST_FUNCTION(os_fs_wasi_no_effect)
{
    OS_HOST_RETURNS(uint32_t);
    (void)runtime;
    (void)os_host_user;
    (void)os_host_slot;
    (void)os_host_memory;
    OS_HOST_RETURN(OS_WASI_ERRNO_SUCCESS);
}

typedef struct OsFsWasiImport
{
    const char* name;
    const char* signature;
    OsHostImportFunction function;
} OsFsWasiImport;

/* Same layout in wasi_unstable and wasi_snapshot_preview1. */
static const OsFsWasiImport g_wasi_common[] =
{
    { "fd_prestat_get", "i(i*)", os_fs_wasi_fd_prestat_get },
    { "fd_prestat_dir_name", "i(i*i)", os_fs_wasi_fd_prestat_dir_name },
    { "path_open", "i(ii*iiIIi*)", os_fs_wasi_path_open },
    { "fd_read", "i(i*i*)", os_fs_wasi_fd_read },
    { "fd_pread", "i(i*iI*)", os_fs_wasi_fd_pread },
    { "fd_tell", "i(i*)", os_fs_wasi_fd_tell },
    { "fd_close", "i(i)", os_fs_wasi_fd_close },
    { "fd_fdstat_get", "i(i*)", os_fs_wasi_fd_fdstat_get },
    { "fd_readdir", "i(i*iI*)", os_fs_wasi_fd_readdir },
    { "fd_advise", "i(iIIi)", os_fs_wasi_no_effect },
    { "fd_datasync", "i(i)", os_fs_wasi_no_effect },
    { "fd_sync", "i(i)", os_fs_wasi_no_effect },
    { "fd_fdstat_set_flags", "i(ii)", os_fs_wasi_read_only },
    { "fd_fdstat_set_rights", "i(iII)", os_fs_wasi_not_supported },
    { "fd_allocate", "i(iII)", os_fs_wasi_read_only },
    { "fd_filestat_set_size", "i(iI)", os_fs_wasi_read_only },
    { "fd_filestat_set_times", "i(iIIi)", os_fs_wasi_read_only },
    { "fd_pwrite", "i(i*iI*)", os_fs_wasi_read_only },
    { "fd_renumber", "i(ii)", os_fs_wasi_not_supported },
    { "path_create_directory", "i(i*i)", os_fs_wasi_read_only },
    { "path_filestat_set_times", "i(ii*iIIi)", os_fs_wasi_read_only },
    { "path_link", "i(ii*ii*i)", os_fs_wasi_read_only },
    { "path_readlink", "i(i*i*i*)", os_fs_wasi_not_supported },
    { "path_remove_directory", "i(i*i)", os_fs_wasi_read_only },
    { "path_rename", "i(i*ii*i)", os_fs_wasi_read_only },
    { "path_symlink", "i(*ii*i)", os_fs_wasi_read_only },
    { "path_unlink_file", "i(i*i)", os_fs_wasi_read_only }
};

static const OsFsWasiImport g_wasi_preview1[] =
{
    { "fd_seek", "i(iIi*)", os_fs_wasi_fd_seek },
    { "fd_filestat_get", "i(i*)", os_fs_wasi_fd_filestat_get },
    { "path_filestat_get", "i(ii*i*)", os_fs_wasi_path_filestat_get }
};

/* wasi_unstable lays out filestat differently; its stat calls are not offered. */
static const OsFsWasiImport g_wasi_unstable[] =
{
    { "fd_seek", "i(iIi*)", os_fs_wasi_unstable_fd_seek },
    { "fd_filestat_get", "i(i*)", os_fs_wasi_not_supported },
    { "path_filestat_get", "i(ii*i*)", os_fs_wasi_not_supported }
};

static WmResult os_fs_find(const OsFsWasiImport* table, uint32_t count, const char* name, uint32_t name_length,
                           WmFunc** out)
{
    uint32_t index = 0U;

    for (index = 0U; index < count; ++index)
    {
        if (os_name_is(name, name_length, table[index].name))
        {
            return os_host_function(table[index].signature, table[index].function, out);
        }
    }
    return NULL;
}

/* The WASI file call an import names, answered by the virtual file system, or *out NULL. */
WmResult os_fs_resolve_wasi(const char* module, uint32_t module_length, const char* name, uint32_t name_length,
                            WmFunc** out)
{
    int preview1 = os_name_is(module, module_length, "wasi_snapshot_preview1");
    WmResult result = NULL;

    *out = NULL;
    if (!preview1 && !os_name_is(module, module_length, "wasi_unstable"))
    {
        return NULL;
    }
    result = os_fs_find(g_wasi_common, (uint32_t)(sizeof(g_wasi_common) / sizeof(g_wasi_common[0])), name,
                        name_length, out);
    if (result != NULL || *out != NULL)
    {
        return result;
    }
    if (preview1)
    {
        return os_fs_find(g_wasi_preview1, (uint32_t)(sizeof(g_wasi_preview1) / sizeof(g_wasi_preview1[0])), name,
                          name_length, out);
    }
    return os_fs_find(g_wasi_unstable, (uint32_t)(sizeof(g_wasi_unstable) / sizeof(g_wasi_unstable[0])), name,
                      name_length, out);
}

/* ---------------------------------------------------------------------------
 * tar driver
 * ------------------------------------------------------------------------ */


#define OS_TAR_BLOCK 512U

static uint64_t os_tar_octal(const uint8_t* field, uint32_t length)
{
    uint64_t value = 0U;
    uint32_t index = 0U;

    while (index < length && (field[index] == ' ' || field[index] == '\0'))
    {
        ++index;
    }
    for (; index < length && field[index] >= '0' && field[index] <= '7'; ++index)
    {
        value = (value << 3U) | (uint64_t)(field[index] - '0');
    }
    return value;
}

static uint8_t os_tar_is_zero_block(const uint8_t* block)
{
    uint32_t index = 0U;
    for (index = 0U; index < OS_TAR_BLOCK; ++index)
    {
        if (block[index] != 0U)
        {
            return 0U;
        }
    }
    return 1U;
}

static uint8_t os_tar_checksum_ok(const uint8_t* header)
{
    uint64_t expected = os_tar_octal(header + 148, 8U);
    uint64_t sum = 0U;
    uint32_t index = 0U;

    for (index = 0U; index < OS_TAR_BLOCK; ++index)
    {
        sum += (index >= 148U && index < 156U) ? (uint64_t)' ' : header[index];
    }
    return sum == expected;
}

typedef struct OsTarEntry
{
    const uint8_t* header;
    const uint8_t* data;
    uint64_t size;
    OsFsType type;
    /* ustar prefix (155) + '/' + name (100) + NUL */
    char name[155U + 1U + 100U + 1U];
} OsTarEntry;

/* The length of a header's text field: up to its first NUL, or all of it (with standard C only). */
static uint32_t os_tar_field_length(const uint8_t* field, uint32_t size)
{
    const uint8_t* end = (const uint8_t*)memchr(field, '\0', size);
    return end != NULL ? (uint32_t)(end - field) : size;
}

/* Entry at *offset, advancing *offset; returns 0 at the end of the archive. */
static uint8_t os_tar_next(const OsFsTar* tar, uint32_t* offset, OsTarEntry* entry)
{
    while (*offset + OS_TAR_BLOCK <= tar->size)
    {
        const uint8_t* header = tar->image + *offset;
        uint64_t size = 0U;
        uint64_t data_blocks = 0U;
        uint8_t typeflag = 0U;
        uint32_t length = 0U;
        const char* name = NULL;
        const char* last = NULL;

        if (os_tar_is_zero_block(header))
        {
            return 0U;
        }

        size = os_tar_octal(header + 124, 12U);
        typeflag = header[156];
        data_blocks = (size + OS_TAR_BLOCK - 1U) / OS_TAR_BLOCK;
        *offset += OS_TAR_BLOCK + (uint32_t)(data_blocks * OS_TAR_BLOCK);

        if (typeflag != '0' && typeflag != '\0' && typeflag != '5')
        {
            continue;
        }

        /* ustar keeps long paths as prefix "/" name. */
        if (memcmp(header + 257, "ustar", 5) == 0 && header[345] != '\0')
        {
            uint32_t prefix_length = os_tar_field_length(header + 345, 155U);
            memcpy(entry->name, header + 345, prefix_length);
            entry->name[prefix_length] = '/';
            length = prefix_length + 1U;
        }
        {
            uint32_t name_length = os_tar_field_length(header, 100U);
            memcpy(entry->name + length, header, name_length);
            length += name_length;
        }
        entry->name[length] = '\0';

        name = entry->name;
        while (name[0] == '.' && name[1] == '/')
        {
            name += 2;
        }
        while (name[0] == '/')
        {
            ++name;
        }
        memmove(entry->name, name, strlen(name) + 1U);
        length = (uint32_t)strlen(entry->name);
        while (length > 0U && entry->name[length - 1U] == '/')
        {
            entry->name[--length] = '\0';
        }
        if (length == 0U || (length == 1U && entry->name[0] == '.'))
        {
            continue;
        }

        last = strrchr(entry->name, '/');
        last = last != NULL ? last + 1 : entry->name;
        if (last[0] == '.' && last[1] == '_')
        {
            continue;
        }

        entry->header = header;
        entry->data = header + OS_TAR_BLOCK;
        entry->size = size;
        entry->type = typeflag == '5' ? OS_FS_TYPE_DIRECTORY : OS_FS_TYPE_FILE;
        return 1U;
    }
    return 0U;
}

OsStatus os_fs_tar_init(OsFsTar* tar, const uint8_t* image, uint32_t size)
{
    uint32_t offset = 0U;

    if (tar == NULL || image == NULL || size < OS_TAR_BLOCK || size % OS_TAR_BLOCK != 0U)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    while (offset + OS_TAR_BLOCK <= size)
    {
        const uint8_t* header = image + offset;
        uint64_t entry_size = 0U;
        uint64_t end = 0U;

        if (os_tar_is_zero_block(header))
        {
            break;
        }
        if (!os_tar_checksum_ok(header))
        {
            return OS_STATUS_INVALID_ARGUMENT;
        }
        entry_size = os_tar_octal(header + 124, 12U);
        end = (uint64_t)offset + OS_TAR_BLOCK + (entry_size + OS_TAR_BLOCK - 1U) / OS_TAR_BLOCK * OS_TAR_BLOCK;
        if (end > size)
        {
            return OS_STATUS_INVALID_ARGUMENT;
        }
        offset = (uint32_t)end;
    }

    tar->image = image;
    tar->size = size;
    return OS_STATUS_OK;
}

static OsStatus os_tar_stat(void* context, const char* path, OsFsStat* out_stat)
{
    const OsFsTar* tar = (const OsFsTar*)context;
    uint32_t path_length = (uint32_t)strlen(path);
    uint32_t offset = 0U;
    uint8_t implied_directory = 0U;
    OsTarEntry entry;

    if (path_length == 0U)
    {
        out_stat->type = OS_FS_TYPE_DIRECTORY;
        out_stat->size = 0U;
        return OS_STATUS_OK;
    }

    while (os_tar_next(tar, &offset, &entry))
    {
        if (strcmp(entry.name, path) == 0)
        {
            out_stat->type = entry.type;
            out_stat->size = entry.type == OS_FS_TYPE_FILE ? entry.size : 0U;
            return OS_STATUS_OK;
        }
        if (strncmp(entry.name, path, path_length) == 0 && entry.name[path_length] == '/')
        {
            implied_directory = 1U;
        }
    }

    if (implied_directory)
    {
        out_stat->type = OS_FS_TYPE_DIRECTORY;
        out_stat->size = 0U;
        return OS_STATUS_OK;
    }
    return OS_STATUS_FILE_NOT_FOUND;
}

static OsStatus os_tar_open(void* context, const char* path, void** out_handle)
{
    const OsFsTar* tar = (const OsFsTar*)context;
    uint32_t offset = 0U;
    OsTarEntry entry;

    while (os_tar_next(tar, &offset, &entry))
    {
        if (strcmp(entry.name, path) == 0)
        {
            if (entry.type != OS_FS_TYPE_FILE)
            {
                return OS_STATUS_IS_A_DIRECTORY;
            }
            *out_handle = (void*)entry.header;
            return OS_STATUS_OK;
        }
    }
    return OS_STATUS_FILE_NOT_FOUND;
}

static OsStatus os_tar_read(
    void* context,
    void* handle,
    uint64_t offset,
    void* buffer,
    uint32_t length,
    uint32_t* out_read
)
{
    const uint8_t* header = (const uint8_t*)handle;
    uint64_t size = os_tar_octal(header + 124, 12U);
    (void)context;

    *out_read = 0U;
    if (offset >= size)
    {
        return OS_STATUS_OK;
    }
    if ((uint64_t)length > size - offset)
    {
        length = (uint32_t)(size - offset);
    }
    memcpy(buffer, header + OS_TAR_BLOCK + offset, length);
    *out_read = length;
    return OS_STATUS_OK;
}

static const uint8_t* os_tar_map(void* context, void* handle, uint64_t* out_size)
{
    const uint8_t* header = (const uint8_t*)handle;
    (void)context;
    *out_size = os_tar_octal(header + 124, 12U);
    return header + OS_TAR_BLOCK;
}

/*
 * Children of path in archive order. A child appears once even when it is
 * only implied by deeper entries or listed more than once.
 */
static OsStatus os_tar_read_dir(void* context, const char* path, uint32_t index, OsFsDirEntry* out_entry)
{
    const OsFsTar* tar = (const OsFsTar*)context;
    uint32_t path_length = (uint32_t)strlen(path);
    uint32_t offset = 0U;
    uint32_t found = 0U;
    OsTarEntry entry;

    while (os_tar_next(tar, &offset, &entry))
    {
        const char* rest = NULL;
        const char* slash = NULL;
        uint32_t child_length = 0U;
        uint8_t duplicate = 0U;
        uint32_t earlier = 0U;
        OsTarEntry previous;

        if (path_length == 0U)
        {
            rest = entry.name;
        }
        else if (strncmp(entry.name, path, path_length) == 0 && entry.name[path_length] == '/')
        {
            rest = entry.name + path_length + 1U;
        }
        if (rest == NULL || rest[0] == '\0')
        {
            continue;
        }

        slash = strchr(rest, '/');
        child_length = slash != NULL ? (uint32_t)(slash - rest) : (uint32_t)strlen(rest);
        if (child_length > OS_FS_NAME_MAX)
        {
            continue;
        }

        /* Skip a child already produced by an earlier entry. */
        while (os_tar_next(tar, &earlier, &previous) && previous.header != entry.header)
        {
            const char* previous_rest = NULL;
            if (path_length == 0U)
            {
                previous_rest = previous.name;
            }
            else if (strncmp(previous.name, path, path_length) == 0 && previous.name[path_length] == '/')
            {
                previous_rest = previous.name + path_length + 1U;
            }
            if (previous_rest != NULL && strncmp(previous_rest, rest, child_length) == 0 &&
                (previous_rest[child_length] == '\0' || previous_rest[child_length] == '/'))
            {
                duplicate = 1U;
                break;
            }
        }
        if (duplicate)
        {
            continue;
        }

        if (found == index)
        {
            memcpy(out_entry->name, rest, child_length);
            out_entry->name[child_length] = '\0';
            out_entry->type = (slash != NULL || entry.type == OS_FS_TYPE_DIRECTORY)
                ? OS_FS_TYPE_DIRECTORY
                : OS_FS_TYPE_FILE;
            return OS_STATUS_OK;
        }
        ++found;
    }
    return OS_STATUS_END_OF_DIRECTORY;
}

const OsFsDriver os_fs_tar_driver =
{
    os_tar_stat,
    os_tar_open,
    os_tar_read,
    NULL,
    os_tar_read_dir,
    os_tar_map
};



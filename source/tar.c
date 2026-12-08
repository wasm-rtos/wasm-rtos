/* A file system in a tar archive (os_fs_tar_driver, os_fs_tar_init): read only, files mapped where the archive lies. */
#include "os_kernel.h"

#include <string.h>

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

/* ---- As parts (wm.h, WmPart) ------------------------------------------------------------------------------- */

/* An archive mounted at the part's path: its state made here, freed when it is unmounted. */
static WmResult os_tar_attach(const WmPart* part)
{
    const OsTar* own = (const OsTar*)part;
    OsFsTar* tar = (OsFsTar*)calloc(1U, sizeof(OsFsTar));
    OsStatus status = OS_STATUS_OUT_OF_MEMORY;

    if (tar != NULL && (status = os_fs_tar_init(tar, own->image, own->size)) == OS_STATUS_OK)
    {
        status = os_fs_mount(own->path, &os_fs_tar_driver, tar);
    }
    if (status != OS_STATUS_OK)
    {
        free(tar);
    }
    return os_part_result(status);
}

const WmPartKind os_tar = {"tar archive", os_tar_attach, NULL};


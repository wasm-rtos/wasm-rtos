/*
 * Programs processes run, loaded once and shared (docs/decisions.md, 9).
 *
 * A program is its bytes, which the kernel copied or a file system image
 * holds, and its module. Processes of the same bytes hold the same program:
 * it is found by size and contents, compared byte by byte, so a file that
 * changed is a new program and the processes of the old one keep running
 * it. The module is parsed when the first process of the program needs an
 * instance and freed when none has one (all swapped out or ended); its
 * decoded code is the code cache's, shared like the module. The program
 * goes with its last process.
 */

#include "os_kernel.h"

static OsProgram* g_programs;

static OsProgram* os_program_retain(OsProgram* program)
{
    ++program->references;
    return program;
}

OsProgram* os_program_find(const uint8_t* bytes, uint32_t size)
{
    OsProgram* program = NULL;

    for (program = g_programs; program != NULL; program = program->next)
    {
        if (program->size == size && memcmp(program->bytes, bytes, size) == 0)
        {
            return os_program_retain(program);
        }
    }
    return NULL;
}

static int os_program_add(OsProgram* fields, OsProgram** out_program)
{
    OsProgram* program = (OsProgram*)malloc(sizeof(OsProgram));

    if (program == NULL)
    {
        return -WM_ENOMEM;
    }
    *program = *fields;
    program->references = 1U;
    program->module = NULL;
    program->next = g_programs;
    g_programs = program;
    *out_program = program;
    return 0;
}

int os_program_adopt(uint8_t* owned_bytes, uint32_t size, OsProgram** out_program)
{
    OsProgram fields;
    int status = 0;

    *out_program = os_program_find(owned_bytes, size);
    if (*out_program != NULL)
    {
        free(owned_bytes);
        return 0;
    }
    memset(&fields, 0, sizeof(fields));
    fields.bytes = owned_bytes;
    fields.size = size;
    fields.owned_bytes = owned_bytes;
    status = os_program_add(&fields, out_program);
    if (status != 0)
    {
        free(owned_bytes);
    }
    return status;
}

int os_program_from_bytes(const uint8_t* bytes, uint32_t size, OsProgram** out_program)
{
    uint8_t* copy = NULL;

    *out_program = os_program_find(bytes, size);
    if (*out_program != NULL)
    {
        return 0;
    }
    copy = (uint8_t*)malloc(size);
    if (copy == NULL)
    {
        return -WM_ENOMEM;
    }
    memcpy(copy, bytes, size);
    return os_program_adopt(copy, size, out_program);
}

int os_program_from_path(const char* path, OsProgram** out_program)
{
    OsProgram fields;
    OsProgram* program = NULL;
    OsFsStat stat;
    int status = os_fs_stat(path, &stat);

    *out_program = NULL;
    if (status != 0)
    {
        return status;
    }
    /* Before anything is read whole: a loaded program of the same contents. */
    for (program = g_programs; program != NULL; program = program->next)
    {
        if (program->size == stat.size && os_fs_file_matches(path, program->bytes, program->size))
        {
            *out_program = os_program_retain(program);
            return 0;
        }
    }
    memset(&fields, 0, sizeof(fields));
    status = os_fs_image_open(path, &fields.file);
    if (status != 0)
    {
        return status;
    }
    fields.bytes = fields.file.bytes;
    fields.size = fields.file.size;
    status = os_program_add(&fields, out_program);
    if (status != 0)
    {
        os_fs_image_close(&fields.file);
    }
    return status;
}

void os_program_release(OsProgram* program)
{
    OsProgram** link = &g_programs;

    if (program == NULL || --program->references > 0U)
    {
        return;
    }
    while (*link != NULL && *link != program)
    {
        link = &(*link)->next;
    }
    if (*link != NULL)
    {
        *link = program->next;
    }
    wm_module_free(program->module);
    free(program->owned_bytes);
    /* A program from a file was opened by the file system, which is there then. */
    if (g_os.fs != NULL)
    {
        g_os.fs->image_close(&program->file);
    }
    free(program);
}

/* The last instance of the program's module went (all its processes swapped out or ended): it goes. */
static void os_program_module_unused(void* context, WmModule* module)
{
    OsProgram* program = (OsProgram*)context;
    wm_module_free(module);
    program->module = NULL;
}

int os_program_module_take(OsProgram* program, WmModule** out_module)
{
    int result = 0;

    if (program->module == NULL)
    {
        /* The engine's, shared by the stores of its processes and charged to none of them. */
        result = wm_module_load(&program->module, NULL, program->bytes, program->size);
        if (result != 0)
        {
            program->module = NULL;
            return result;
        }
        wm_module_on_unused(program->module, os_program_module_unused, program);
    }
    *out_module = program->module;
    return 0;
}

OsProgram* os_programs(void)
{
    return g_programs;
}

uint32_t os_get_program_count(void)
{
    const OsProgram* program = NULL;
    uint32_t count = 0U;

    for (program = g_programs; program != NULL; program = program->next)
    {
        ++count;
    }
    return count;
}

/*
 * The kernel's start and shutdown, and the imports programs link to: host
 * functions made once and shared (the engine's), the kernel's interfaces as
 * the first table, loaders, WASI without files (the interpreter's,
 * wm_wasi.h, on kernel time) with programs' output (os_output_port_set),
 * and resolving a program's imports by them.
 */
#include "os_kernel.h"
#include "wm_heap.h"
#include "wm_wasi.h"
#include "wasi.h"


/* WASI proc_exit ends a program with this trap. */
const char os_exit_trap[] = "trap: exit";

int os_name_is(const char* text, uint32_t length, const char* name)
{
    return strlen(name) == length && memcmp(text, name, length) == 0;
}

OsState g_os;
/* No port: every function NULL, as a port cleared to zeros was. */
static const OsOutputPort os_no_output_port;
/* The output port listed (it stays while attached), or the empty one: never NULL. */
static const OsOutputPort* g_output_port = &os_no_output_port;

uint32_t os_guest_args(const char* const** out_argv)
{
    static const char* default_argv[1];
    OsTaskHandle task = g_os.current_task;

    if (task != NULL && task->process != NULL && task->process->argv != NULL && task->process->argc > 0U)
    {
        *out_argv = (const char* const*)task->process->argv;
        return task->process->argc;
    }
    default_argv[0] = task != NULL ? task->name : "";
    *out_argv = default_argv;
    return 1U;
}

WmResult os_guest_exit(uint32_t code)
{
    if (g_os.current_task != NULL)
    {
        g_os.current_task->wasi_exit_code = code;
    }
    return os_exit_trap;
}

/* The kernel's own interfaces, and the devices' through them: asked before any of the host's tables. */
static const WmStoreLimit g_os_store_limit = {&wm_store_limit, os_store_growing};

OsStatus os_init(const WmPart* const* parts, uint32_t count)
{
    WmResult result = NULL;

    os_shutdown();

    g_os.next_task_id = 1U;
    for (uint32_t kind = OS_OBJECT_QUEUE; kind <= OS_OBJECT_TIMER; ++kind)
    {
        OS_NEXT_ID(kind) = 1U;
    }
    g_os.next_wait_sequence = 1U;
    g_os.initialized = 1U;
    os_clear_last_error();
    /* The host's list first (an allocator in it must come before anything is made), then the kernel's own. */
    if ((result = wm_parts_attach(parts, count)) != NULL || (result = wm_part_attach(&os_abi_imports.part)) != NULL ||
        (result = wm_part_attach(&g_os_store_limit.part)) != NULL)
    {
        os_shutdown();
        os_set_last_error(NULL, "part", result, OS_STATUS_INVALID_ARGUMENT);
        return OS_STATUS_INVALID_ARGUMENT;
    }
    return OS_STATUS_OK;
}

void os_shutdown(void)
{
    OsTaskHandle task = g_os.task_list;

    if (g_os.clock_wakeup_armed && g_clock_port->cancel_wakeup != NULL)
    {
        g_clock_port->cancel_wakeup(g_clock_port->context);
    }

    /* Out of the list before it goes: releasing its handles may delete an object, which looks at the others. */
    while (task != NULL)
    {
        OsTaskHandle next = task->next;
        g_os.task_list = next;
        if (next != NULL)
        {
            next->previous = NULL;
        }
        g_os.current_task = NULL;
        g_os.last_scheduled_task = NULL;
        os_task_free(task);
        task = next;
    }

    os_kinds_free_all();
    wm_wasi_free();
    if (g_os.fs != NULL)
    {
        g_os.fs->shutdown();
    }
    hw_drivers_shutdown();
    if (g_os.page != NULL)
    {
        g_os.page->shutdown();
    }
    if (g_os.code != NULL)
    {
        g_os.code->shutdown();
    }
    /* Every part, the last first; the last table takes the shared host functions with it. */
    wm_parts_detach_all();

    memset(&g_os, 0, sizeof(g_os));
    os_clock_port_clear();
    g_output_port = &os_no_output_port;
}

const char os_not_mine[] = "not this loader's program";

OsStatus os_loader_add(const OsLoader* loader)
{
    if (loader == NULL || loader->build == NULL || loader->free == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    if (!g_os.initialized)
    {
        OsStatus status = os_init(NULL, 0U);
        if (status != OS_STATUS_OK)
        {
            return status;
        }
    }
    if (g_os.loader_count >= OS_MAX_LOADERS)
    {
        return OS_STATUS_LIMIT_REACHED;
    }
    g_os.loaders[g_os.loader_count++] = loader;
    return OS_STATUS_OK;
}

/*
 * The kernel's functions, for a loader's modules: other kinds of imports are the loader's. A call the kernel
 * does not have takes the type of the importing module's import, a library's as a program's.
 */
WmResult os_loader_host_import(
    void* context,
    const WmModule* importing,
    const char* module,
    uint32_t module_length,
    const char* name,
    uint32_t name_length,
    WmFunc** out
)
{
    (void)context;
    return wm_host_import_find(importing, module, module_length, name, name_length, out);
}

/*
 * WASI without files is the interpreter's (wm_wasi.h, decision 15): the
 * kernel gives it kernel time, sleeping and yielding that block only the
 * calling task, the output port, a program's arguments and its exit.
 */
static uint64_t os_wasi_now_ns(void* context, uint32_t clock)
{
    (void)context;
    (void)clock; /* every clock reads kernel time until a platform supplies wall time */
    return os_time_ms64() * 1000000U;
}

static void os_wasi_sleep_ms(void* context, WmRuntime* runtime, uint32_t ms)
{
    (void)context;
    (void)runtime;
    (void)os_task_delay_ms(ms);
}

static void os_wasi_yield(void* context, WmRuntime* runtime)
{
    (void)context;
    (void)runtime;
    (void)os_task_yield();
}

OsStatus os_output_port_set(const OsOutputPort* port)
{
    if (port == NULL)
    {
        g_output_port = &os_no_output_port;
        return OS_STATUS_OK;
    }
    if (port->write == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    g_output_port = port;
    return OS_STATUS_OK;
}

void os_output_write(uint32_t fd, const void* data, uint32_t size)
{
    if (size == 0U)
    {
        return;
    }
    if (g_output_port->write != NULL)
    {
        uint32_t task_id = g_os.current_task != NULL ? g_os.current_task->id : 0U;
        g_output_port->write(g_output_port->context, task_id, fd, data, size);
        return;
    }
    {
        FILE* stream = fd == 2U ? stderr : stdout;
        fwrite(data, 1U, size, stream);
        fflush(stream);
    }
}

/* fd 1 and 2 go to the output port with the writer's task id; files are read only. */
static uint32_t os_wasi_write(void* context, WmRuntime* runtime, uint32_t fd, const void* data, uint32_t length)
{
    (void)context;
    (void)runtime;
    if (data == NULL)
    {
        return g_os.fs != NULL ? g_os.fs->write_error(fd) : OS_WASI_ERRNO_BADF;
    }
    os_output_write(fd, data, length);
    return OS_WASI_ERRNO_SUCCESS;
}

static uint32_t os_wasi_args(void* context, WmRuntime* runtime, const char* const** out_argv)
{
    (void)context;
    (void)runtime;
    return os_guest_args(out_argv);
}

static WmResult os_wasi_exit(void* context, WmRuntime* runtime, uint32_t code)
{
    (void)context;
    (void)runtime;
    return os_guest_exit(code);
}

static const WmWasiHost g_os_wasi_host =
{
    NULL, os_wasi_now_ns, 0U, os_wasi_sleep_ms, os_wasi_yield, os_wasi_write, os_wasi_args, NULL, os_wasi_exit
};

/*
 * WASI (decision 20): the file system's calls when one is mounted, then the
 * interpreter's, shared by every task and charged to none; asked last
 * (absent), ENOSYS for any other WASI call.
 */
static WmResult os_wasi_find(const WmModule* program, const char* module, uint32_t module_length,
                             const char* name, uint32_t name_length, int absent, WmFunc** out)
{
    if (absent)
    {
        return wm_wasi_resolve_absent(program, module, module_length, name, out);
    }
    if (g_os.fs != NULL)
    {
        WmResult result = g_os.fs->resolve_wasi(module, module_length, name, name_length, out);
        if (result != NULL || *out != NULL)
        {
            return result;
        }
    }
    return wm_wasi_resolve(&g_os_wasi_host, module, module_length, name, name_length, out);
}

const WmHostImports os_wasi = {&wm_host_imports, NULL, NULL, 0U, os_wasi_find};

WmResult os_resolve_import(
    void* context,
    const char* module,
    uint32_t module_length,
    const char* name,
    uint32_t name_length,
    uint8_t kind,
    WmExtern* out
)
{
    OsImportLink* link = (OsImportLink*)context;
    WmResult result = NULL;

    out->kind = kind;
    out->as.func = NULL;
    if (kind != WM_EXTERN_FUNC)
    {
        return "unlinkable: programs import only functions";
    }
    result = wm_host_import_find(link->program, module, module_length, name, name_length, &out->as.func);
    if (g_os.profile != NULL && out->as.func != NULL)
    {
        g_os.profile->imported(module, module_length, name, name_length, out->as.func);
    }
    if (result == NULL && out->as.func == NULL && link->missing++ == 0U)
    {
        link->module = module;
        link->module_length = module_length;
        link->name = name;
        link->name_length = name_length;
    }
    return result;
}

/* ---- As parts (wm.h, WmPart) ------------------------------------------------------------------------------- */

static WmResult os_output_attach(const WmPart* part)
{
    return os_part_result(os_output_port_set((const OsOutputPort*)part));
}

static WmResult os_output_detach(const WmPart* part)
{
    (void)part;
    return os_part_result(os_output_port_set(NULL));
}

static WmResult os_loader_attach(const WmPart* part)
{
    return os_part_result(os_loader_add((const OsLoader*)part));
}

const WmPartKind os_output_port = {"output port", os_output_attach, os_output_detach};
const WmPartKind os_loader = {"loader", os_loader_attach, NULL};

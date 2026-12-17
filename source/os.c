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

int os_name_is(const char* text, uint32_t length, const char* name)
{
    return strlen(name) == length && memcmp(text, name, length) == 0;
}

OsState g_os;
/* Empty ports supply no callbacks. The pointers themselves are never NULL. */
const OsClockPort os_no_clock_port;
static const OsOutputPort os_no_output_port;
OsPorts os_ports = {.clock = &os_no_clock_port, .output = &os_no_output_port};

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

int os_guest_exit(uint32_t code)
{
    if (g_os.current_task != NULL)
    {
        g_os.current_task->wasi_exit_code = code;
    }
    return wm_fail(WM_ETRAPPED, WM_REASON_EXIT);
}

/* The kernel's own interfaces, and the devices' through them: asked before any of the host's tables. */
static const WmStoreLimit g_os_store_limit = {&wm_store_limit, os_store_growing};

int os_init(const WmPart* const* parts, uint32_t count)
{
    int result = 0;

    os_shutdown();

    g_os.next_task_id = 1U;
    for (uint32_t kind = OS_OBJECT_QUEUE; kind <= OS_OBJECT_TIMER; ++kind)
    {
        OS_NEXT_ID(kind) = 1U;
    }
    g_os.next_wait_sequence = 1U;
    g_os.initialized = 1U;
    os_clear_last_error();
    /* The host's list first: an allocator in it, wherever listed, attaches before anything is allocated. */
    if ((result = wm_parts_attach(parts, count)) != 0 || (result = wm_part_attach(&os_abi_imports.part)) != 0 ||
        (result = wm_part_attach(&g_os_store_limit.part)) != 0)
    {
        os_shutdown();
        os_set_last_error(NULL, "part", result, -WM_EINVAL);
        return -WM_EINVAL;
    }
    return 0;
}

void os_shutdown(void)
{
    OsTaskHandle task = g_os.task_list;

    if (g_os.clock_wakeup_armed && os_ports.clock->cancel_wakeup != NULL)
    {
        os_ports.clock->cancel_wakeup(os_ports.clock->context);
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
    os_ports.output = &os_no_output_port;
}


int os_loader_add(const OsLoader* loader)
{
    if (loader == NULL || loader->build == NULL || loader->free == NULL)
    {
        return -WM_EINVAL;
    }
    if (g_os.loader_count >= OS_MAX_LOADERS)
    {
        return -WM_ELIMIT;
    }
    g_os.loaders[g_os.loader_count++] = loader;
    return 0;
}

/*
 * The kernel's functions, for a loader's modules: other kinds of imports are the loader's. A call the kernel
 * does not have takes the type of the importing module's import, a library's as a program's.
 */
int os_loader_host_import(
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

int os_output_port_set(const OsOutputPort* port)
{
    if (port == NULL)
    {
        os_ports.output = &os_no_output_port;
        return 0;
    }
    if (port->write == NULL)
    {
        return -WM_EINVAL;
    }
    os_ports.output = port;
    return 0;
}

void os_output_write(uint32_t fd, const void* data, uint32_t size)
{
    if (size == 0U)
    {
        return;
    }
    if (os_ports.output->write != NULL)
    {
        uint32_t task_id = g_os.current_task != NULL ? g_os.current_task->id : 0U;
        os_ports.output->write(os_ports.output->context, task_id, fd, data, size);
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

static int os_wasi_exit(void* context, WmRuntime* runtime, uint32_t code)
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
static int os_wasi_find(WmEngine* engine, const WmModule* program, const char* module, uint32_t module_length,
                             const char* name, uint32_t name_length, int absent, WmFunc** out)
{
    if (absent)
    {
        return wm_wasi_resolve_absent(program, module, module_length, name, out);
    }
    if (g_os.fs != NULL)
    {
        int result = g_os.fs->resolve_wasi(module, module_length, name, name_length, out);
        if (result != 0 || *out != 0)
        {
            return result;
        }
    }
    return wm_wasi_resolve_in(engine, &g_os_wasi_host, module, module_length, name, name_length, out);
}

const WmHostImports os_wasi = {&wm_host_imports, NULL, NULL, 0U, os_wasi_find};

int os_resolve_import(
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
    int result = 0;

    out->kind = kind;
    out->as.func = NULL;
    if (kind != WM_EXTERN_FUNC)
    {
        return OS_FAIL(ONLY_FUNCTIONS);
    }
    result = wm_host_import_find(link->program, module, module_length, name, name_length, &out->as.func);
    if (g_os.profile != NULL && out->as.func != NULL)
    {
        g_os.profile->imported(module, module_length, name, name_length, out->as.func);
    }
    if (result == 0 && out->as.func == 0 && link->missing++ == 0U)
    {
        link->module = module;
        link->module_length = module_length;
        link->name = name;
        link->name_length = name_length;
    }
    return result;
}

/* ---- As parts (wm.h, WmPart) ------------------------------------------------------------------------------- */

static int os_output_attach(WmEngine* engine, const WmPart* part)
{
    (void)engine;
    return os_part_result(os_output_port_set((const OsOutputPort*)part));
}

/* Only the port this part set: one attached since stays. */
static int os_output_detach(WmEngine* engine, const WmPart* part)
{
    (void)engine;
    return os_ports.output == (const OsOutputPort*)part ? os_part_result(os_output_port_set(NULL)) : 0;
}

/* Listed to os_init, or attached after it: os_init would drop it, from inside the attach that adds it. */
static int os_loader_attach(WmEngine* engine, const WmPart* part)
{
    (void)engine;
    if (!g_os.initialized)
    {
        return OS_FAIL(NOT_STARTED);
    }
    return os_part_result(os_loader_add((const OsLoader*)part));
}

const WmPartKind os_output_port = {.name = "output port", .attach = os_output_attach, .detach = os_output_detach,
                                   .default_engine = 1};
const WmPartKind os_loader = {.name = "loader", .attach = os_loader_attach, .default_engine = 1};

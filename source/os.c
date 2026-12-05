/*
 * The kernel's start and shutdown, and the imports programs link to: host
 * functions made once and shared, the host's import tables (os_import_add)
 * and loaders (os_loader_add), WASI without files (the interpreter's,
 * wm_wasi.h, on kernel time) with programs' output (os_output_port_set),
 * and resolving a program's imports by them.
 */
#include "os_kernel.h"
#include "wm_heap.h"
#include "wm_wasi.h"
#include "wasi.h"

static WmResult os_resolve_host_import(
    const WmModule* program,
    const char* module,
    uint32_t module_length,
    const char* name,
    uint32_t name_length,
    WmFunc** out
);

static OsHostFunctionNode* g_os_host_functions;

/* WASI proc_exit ends a program with this trap. */
const char os_exit_trap[] = "trap: exit";

int os_name_is(const char* text, uint32_t length, const char* name)
{
    return strlen(name) == length && memcmp(text, name, length) == 0;
}

WmResult os_host_function(const char* signature, OsHostImportFunction function, WmFunc** out)
{
    OsHostFunctionNode* node = NULL;
    uint8_t params[16];
    uint8_t results[1];
    uint32_t param_count = 0U;
    uint32_t result_count = 0U;
    *out = NULL;
    for (node = g_os_host_functions; node != NULL; node = node->next)
    {
        if (node->function == function && strcmp(node->signature, signature) == 0)
        {
            *out = node->func;
            return NULL;
        }
    }

    /* "r(ppp)": one result letter or v, then the parameters (read by the devices' library). */
    if (hw_signature(signature, params, &param_count, results, &result_count) != 0)
    {
        return "invalid host function signature";
    }

    node = (OsHostFunctionNode*)calloc(1U, sizeof(OsHostFunctionNode));
    if (node == NULL)
    {
        return "out of memory";
    }
    /* Shared by every task: the engine's, charged to no task's store. */
    node->func = wm_host_function_new(params, param_count, results, result_count, function, NULL);
    if (node->func == NULL)
    {
        free(node);
        return "out of memory";
    }
    node->signature = (char*)malloc(strlen(signature) + 1U);
    if (node->signature == NULL)
    {
        wm_host_function_free(node->func);
        free(node);
        return "out of memory";
    }
    strcpy(node->signature, signature);
    node->function = function;
    node->next = g_os_host_functions;
    g_os_host_functions = node;
    *out = node->func;
    return NULL;
}

static void os_host_functions_free(void)
{
    while (g_os_host_functions != NULL)
    {
        OsHostFunctionNode* next = g_os_host_functions->next;
        wm_host_function_free(g_os_host_functions->func);
        free(g_os_host_functions->signature);
        free(g_os_host_functions);
        g_os_host_functions = next;
    }
}

OsState g_os;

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

OsStatus os_init(void)
{
    os_shutdown();

    g_os.next_task_id = 1U;
    g_os.next_queue_id = 1U;
    g_os.next_mutex_id = 1U;
    g_os.next_semaphore_id = 1U;
    g_os.next_event_group_id = 1U;
    g_os.next_timer_id = 1U;
    g_os.next_wait_sequence = 1U;
    wm_set_store_growing(os_store_growing);
    g_os.initialized = 1U;
    os_clear_last_error();
    /* The kernel's own interfaces, and the devices' through them: the first table. */
    (void)os_import_add(&os_abi_imports);

    return OS_STATUS_OK;
}

void os_shutdown(void)
{
    OsTaskHandle task = g_os.task_list;

    if (g_os.clock_wakeup_armed && g_os.clock_port.cancel_wakeup != NULL)
    {
        g_os.clock_port.cancel_wakeup(g_os.clock_port.context);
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

    os_queue_free_all();
    os_mutex_free_all();
    os_semaphore_free_all();
    os_event_group_free_all();
    os_timer_free_all();
    /* The tables are the host's: they are let go, to be added again after the next os_init. */
    while (g_os.imports != NULL)
    {
        OsImports* next = g_os.imports->next;
        g_os.imports->next = NULL;
        g_os.imports = next;
    }
    os_host_functions_free();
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

    memset(&g_os, 0, sizeof(g_os));
}

OsStatus os_import_add(OsImports* imports)
{
    OsImports** at = &g_os.imports;
    if (imports == NULL || (imports->functions == NULL && imports->find == NULL))
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    if (!g_os.initialized)
    {
        return OS_STATUS_ERROR;
    }
    /* At the end: tables are asked in the order they were added. Added twice, it stays where it was. */
    for (; *at != NULL; at = &(*at)->next)
    {
        if (*at == imports)
        {
            return OS_STATUS_OK;
        }
    }
    imports->next = NULL;
    *at = imports;
    return OS_STATUS_OK;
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
        OsStatus status = os_init();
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
    return os_resolve_host_import(importing, module, module_length, name, name_length, out);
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
        memset(&g_os.output_port, 0, sizeof(g_os.output_port));
        return OS_STATUS_OK;
    }
    if (port->write == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    g_os.output_port = *port;
    return OS_STATUS_OK;
}

void os_output_write(uint32_t fd, const void* data, uint32_t size)
{
    if (size == 0U)
    {
        return;
    }
    if (g_os.output_port.write != NULL)
    {
        uint32_t task_id = g_os.current_task != NULL ? g_os.current_task->id : 0U;
        g_os.output_port.write(g_os.output_port.context, task_id, fd, data, size);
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

OsImports os_wasi = {NULL, NULL, 0U, os_wasi_find, NULL};

/*
 * The host function an import names (decision 20): the tables in the order
 * they were added, the kernel's own first; then, for what none has, what
 * the tables that find their own answer (WASI: ENOSYS). *out stays NULL
 * when nothing answers.
 */
static WmResult os_resolve_host_import(
    const WmModule* program,
    const char* module,
    uint32_t module_length,
    const char* name,
    uint32_t name_length,
    WmFunc** out
)
{
    *out = NULL;
    for (int absent = 0; absent < 2; ++absent)
    {
        for (const OsImports* t = g_os.imports; t != NULL; t = t->next)
        {
            if (!absent && t->functions != NULL && (t->module == NULL || os_name_is(module, module_length, t->module)))
            {
                for (uint32_t i = 0U; i < t->count; ++i)
                {
                    if (os_name_is(name, name_length, t->functions[i].name))
                    {
                        return os_host_function(t->functions[i].signature, t->functions[i].function, out);
                    }
                }
            }
            if (t->find != NULL)
            {
                WmResult result = t->find(program, module, module_length, name, name_length, absent, out);
                if (result != NULL || *out != NULL)
                {
                    return result;
                }
            }
        }
    }
    return NULL;
}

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
    result = os_resolve_host_import(link->program, module, module_length, name, name_length, &out->as.func);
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

/* Processes: WebAssembly programs spawned at run time (added by os_processes_add), waited for and reclaimed. */
#include "os_kernel.h"

static void os_process_release(OsProcess* process)
{
    os_program_release(process->program);
    free(process->image_path);
    free(process->argv);
    free(process);
}

/* Processes in the task list, dead ones not yet freed too. */
static uint32_t os_process_count(void)
{
    uint32_t count = 0U;
    OsTaskHandle task = NULL;

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        count += task->process != NULL;
    }
    return count;
}

/* Pack argv into one allocation: the pointer table followed by the strings. */
static char** os_pack_argv(const char* const* argv, uint32_t argc)
{
    size_t total = (size_t)(argc + 1U) * sizeof(char*);
    char** packed = NULL;
    char* cursor = NULL;
    uint32_t index = 0U;

    for (index = 0U; index < argc; ++index)
    {
        total += strlen(argv[index]) + 1U;
    }

    packed = (char**)malloc(total);
    if (packed == NULL)
    {
        return NULL;
    }

    cursor = (char*)(packed + argc + 1U);
    for (index = 0U; index < argc; ++index)
    {
        size_t length = strlen(argv[index]) + 1U;
        memcpy(cursor, argv[index], length);
        packed[index] = cursor;
        cursor += length;
    }
    packed[argc] = NULL;
    return packed;
}

static const char* os_process_name_from_argv(char** argv, uint32_t argc)
{
    const char* name = NULL;
    const char* cursor = NULL;

    if (argv == NULL || argc == 0U || argv[0] == NULL || argv[0][0] == '\0')
    {
        return "process";
    }

    name = argv[0];
    for (cursor = argv[0]; *cursor != '\0'; ++cursor)
    {
        if (*cursor == '/')
        {
            name = cursor + 1;
        }
    }
    return name[0] != '\0' ? name : "process";
}

/* Takes the reference to program and ownership of argv on every path. */
/* Takes program, argv and path (the one it was started by, or NULL), whatever it returns. */
static OsStatus os_task_spawn_owned(
    OsTaskHandle* out_task,
    OsProgram* program,
    char** argv,
    uint32_t argc,
    char* path,
    uint32_t priority,
    uint32_t stack_size
)
{
    OsTaskHandle parent = g_os.current_task;
    OsTaskHandle task = NULL;
    OsProcess* process = NULL;
    OsStatus status = OS_STATUS_OK;

    if (os_process_count() >= OS_MAX_SPAWNED_TASKS)
    {
        os_program_release(program);
        free(argv);
        free(path);
        os_set_last_error(parent, "spawn", "process limit reached", OS_STATUS_LIMIT_REACHED);
        return OS_STATUS_LIMIT_REACHED;
    }
    process = (OsProcess*)calloc(1U, sizeof(*process));
    if (process == NULL)
    {
        os_program_release(program);
        free(argv);
        free(path);
        return OS_STATUS_OUT_OF_MEMORY;
    }
    process->program = program;
    process->argv = argv;
    process->argc = argc;
    /* Before the task is built: a loader finds the program's own files by it (decision 16). */
    process->image_path = path;
    process->parent_id = parent != NULL ? parent->id : 0U;
    /* Host-spawned processes stay until the host deletes them, like os_task_create. */
    process->auto_reap = parent != NULL ? 1U : 0U;

    if (priority == 0U)
    {
        priority = parent != NULL ? parent->base_priority : (uint32_t)OS_TASK_PRIORITY_NORMAL;
    }

    /* The module is parsed in place and never written; the task holds the program. */
    status = os_task_initialize(
        &task,
        (uint8_t*)program->bytes,
        program->size,
        NULL,
        NULL,
        0U,
        os_process_name_from_argv(argv, argc),
        stack_size,
        priority,
        process
    );
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    *out_task = task;
    os_preempt_for_higher_priority_ready_task();
    return OS_STATUS_OK;
}

OsStatus os_task_spawn(
    OsTaskHandle* out_task,
    const uint8_t* wasm_bytes,
    uint32_t wasm_size,
    const char* const* argv,
    uint32_t argc,
    uint32_t priority,
    uint32_t stack_size
)
{
    OsProgram* program = NULL;
    char** argv_copy = NULL;
    uint32_t index = 0U;
    OsStatus status = OS_STATUS_OK;

    if (g_os.proc == NULL)
    {
        return OS_STATUS_UNSUPPORTED;
    }
    if (out_task == NULL || wasm_bytes == NULL || wasm_size == 0U ||
        (argc > 0U && argv == NULL) || argc > OS_PROC_MAX_ARGS)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    for (index = 0U; index < argc; ++index)
    {
        if (argv[index] == NULL)
        {
            return OS_STATUS_INVALID_ARGUMENT;
        }
    }

    *out_task = NULL;
    if (argc > 0U)
    {
        argv_copy = os_pack_argv(argv, argc);
        if (argv_copy == NULL)
        {
            return OS_STATUS_OUT_OF_MEMORY;
        }
    }

    /* The bytes are copied only when no loaded program has them. */
    status = os_program_from_bytes(wasm_bytes, wasm_size, &program);
    if (status != OS_STATUS_OK)
    {
        free(argv_copy);
        return status;
    }
    return os_task_spawn_owned(out_task, program, argv_copy, argc, NULL, priority, stack_size);
}
OsStatus os_task_spawn_path(
    OsTaskHandle* out_task,
    const char* path,
    const char* const* argv,
    uint32_t argc,
    uint32_t priority,
    uint32_t stack_size
)
{
    OsProgram* program = NULL;
    char** argv_copy = NULL;
    char* path_copy = NULL;
    uint32_t index = 0U;
    OsStatus status = OS_STATUS_OK;

    if (g_os.proc == NULL)
    {
        return OS_STATUS_UNSUPPORTED;
    }
    if (out_task == NULL || path == NULL || path[0] == '\0' ||
        (argc > 0U && argv == NULL) || argc > OS_PROC_MAX_ARGS)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    /* Files are there once a file system is mounted (decision 20). */
    if (g_os.fs == NULL)
    {
        return OS_STATUS_UNSUPPORTED;
    }

    for (index = 0U; index < argc; ++index)
    {
        if (argv[index] == NULL)
        {
            return OS_STATUS_INVALID_ARGUMENT;
        }
    }

    *out_task = NULL;
    /* Without arguments the program still sees its path as argv[0]. */
    argv_copy = argc > 0U ? os_pack_argv(argv, argc) : os_pack_argv(&path, 1U);
    if (argv_copy == NULL)
    {
        return OS_STATUS_OUT_OF_MEMORY;
    }

    path_copy = (char*)malloc(strlen(path) + 1U);
    if (path_copy == NULL)
    {
        free(argv_copy);
        return OS_STATUS_OUT_OF_MEMORY;
    }
    memcpy(path_copy, path, strlen(path) + 1U);

    /* A file of the same contents as a loaded program is that program; it is read whole only if new. */
    status = g_os.fs->program_from_path(path, &program);
    if (status == OS_STATUS_OK)
    {
        return os_task_spawn_owned(out_task, program, argv_copy, argc > 0U ? argc : 1U, path_copy, priority,
                                   stack_size);
    }
    free(argv_copy);
    free(path_copy);
    return status;
}

uint32_t os_task_get_parent_id(OsTaskHandle task)
{
    if (!os_task_is_in_list(task) || task->process == NULL)
    {
        return 0U;
    }

    return task->process->parent_id;
}

static OsStatus os_process_exit_status(OsTaskHandle task)
{
    if (task->exit_reason == OS_TASK_EXIT_WASM_ERROR)
    {
        return OS_STATUS_WASM_ERROR;
    }
    if (task->exit_reason == OS_TASK_EXIT_DELETED)
    {
        return OS_STATUS_ABORTED;
    }
    return OS_STATUS_OK;
}

/*
 * Called whenever a task becomes dead or is destroyed. Wakes a parent that
 * waits for it, marks unreachable spawned children for reclamation and
 * orphans the task's own children. Never frees a task: the scheduler may
 * still be using the dead one, so reclamation happens in os_reap_processes.
 */
static void os_process_on_task_dead(OsTaskHandle task)
{
    OsProcess* process = task != NULL ? task->process : NULL;
    OsTaskHandle parent = NULL;
    OsTaskHandle child = NULL;

    if (task == NULL)
    {
        return;
    }

    for (child = g_os.task_list; child != NULL; child = child->next)
    {
        OsProcess* own = child->process;
        if (child != task && own != NULL && own->parent_id == task->id && task->id != 0U)
        {
            own->parent_id = 0U;
            if (own->auto_reap && child->state == OS_TASK_DEAD)
            {
                own->reap_pending = 1U;
            }
        }
    }

    /* A task the host made has no parent to tell. */
    if (process == NULL || process->exit_collected)
    {
        return;
    }

    parent = process->parent_id != 0U ? os_task_find_by_id(process->parent_id) : NULL;
    if (parent == NULL || parent->state == OS_TASK_DEAD)
    {
        if (process->auto_reap)
        {
            process->reap_pending = 1U;
        }
        return;
    }

    if (parent->state == OS_TASK_WAITING &&
        parent->wait_type == OS_TASK_WAIT_CHILD &&
        parent->wait_child_id == task->id)
    {
        process->exit_collected = 1U;
        process->reap_pending = process->auto_reap;
        if (parent->wait_return_kind == OS_WAIT_RETURN_ABI)
        {
            os_complete_task_wait(parent, OS_STATUS_OK,
                                  (uint32_t)os_abi_child_result(task->exit_reason, task->exit_code));
        }
        else
        {
            os_complete_task_wait(parent, os_process_exit_status(task), task->exit_code);
        }
        os_recalculate_task_counters();
        os_preempt_for_higher_priority_ready_task();
    }
}

static void os_reap_processes(void)
{
    OsTaskHandle task = g_os.task_list;

    while (task != NULL)
    {
        OsTaskHandle next = task->next;

        if (task->process != NULL && task->process->reap_pending && task->state == OS_TASK_DEAD &&
            task != g_os.current_task)
        {
            os_destroy_task(task);
            /* Destroying may orphan and mark later tasks; restart the scan. */
            next = g_os.task_list;
        }

        task = next;
    }
}

static const OsProcessHooks g_process_hooks = {
    os_abi_proc_spawn, os_abi_proc_spawn_path, os_abi_proc_wait, os_abi_proc_kill, os_reap_processes,
    os_process_on_task_dead, os_process_release, os_program_module_take,
};

void os_processes_add(void)
{
    g_os.proc = &g_process_hooks;
}


uint8_t os_child_is_mine(uint32_t child_id)
{
    OsTaskHandle task = g_os.current_task;
    OsTaskHandle child = os_task_find_by_id(child_id);

    return task != NULL && child != NULL && child->process != NULL && child->process->parent_id == task->id &&
           !child->process->exit_collected;
}

OsStatus os_child_wait(uint32_t child_id, uint32_t timeout_ms, int32_t* out_result)
{
    OsTaskHandle task = g_os.current_task;
    OsTaskHandle child = os_task_find_by_id(child_id);

    if (!os_child_is_mine(child_id) || out_result == NULL)
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }
    if (child->state == OS_TASK_DEAD)
    {
        *out_result = os_abi_child_result(child->exit_reason, child->exit_code);
        child->process->exit_collected = 1U;
        child->process->reap_pending = child->process->auto_reap;
        return OS_STATUS_OK;
    }
    if (timeout_ms == 0U)
    {
        return OS_STATUS_TIMEOUT;
    }
    task->wait_child_id = child->id;
    task->wait_return_kind = OS_WAIT_RETURN_VALUE;
    return os_begin_task_wait(task, OS_TASK_WAIT_CHILD, timeout_ms);
}

OsStatus os_child_kill(uint32_t child_id)
{
    OsTaskHandle child = os_task_find_by_id(child_id);

    if (!os_child_is_mine(child_id))
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }
    if (child->state == OS_TASK_DEAD)
    {
        return OS_STATUS_TASK_DEAD;
    }
    /* Keep the dead child until the parent collects it with wait. */
    os_record_task_exit(child, OS_TASK_EXIT_DELETED, 0U);
    os_set_task_dead(child);
    os_recalculate_task_counters();
    return OS_STATUS_OK;
}

uint32_t os_current_parent_id(void)
{
    return g_os.current_task != NULL && g_os.current_task->process != NULL ? g_os.current_task->process->parent_id
                                                                          : 0U;
}

/* ---- As parts (wm.h, WmPart) ------------------------------------------------------------------------------- */

static WmResult os_processes_attach(const WmPart* part)
{
    (void)part;
    os_processes_add();
    return NULL;
}

static const WmPartKind os_processes_kind = {"processes", os_processes_attach, NULL};
const WmPart os_processes = &os_processes_kind;

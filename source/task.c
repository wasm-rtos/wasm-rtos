/* Tasks: create, delay, suspend, priorities and what is known about them; how they end. */
#include "os_kernel.h"

static OsTaskHandle os_task_allocate(void);
static void os_task_list_insert(OsTaskHandle task);
static void os_task_list_remove(OsTaskHandle task);
static void os_copy_task_name(OsTaskHandle task, const char* task_name);
static OsStatus os_task_copy_entry_args(OsTaskHandle task, OsValue* entry_args, uint32_t entry_arg_count);
static void os_task_free_entry_args(OsTaskHandle task);
static void os_request_task_delete(OsTaskHandle task);

OsStatus os_task_create(
    OsTaskHandle* out_task,
    uint8_t* wasm_bytes,
    uint32_t wasm_size,
    const char* entry_function_name,
    const char* task_name,
    uint32_t stack_size,
    uint32_t priority
)
{
    return os_task_initialize(
        out_task,
        wasm_bytes,
        wasm_size,
        entry_function_name,
        NULL,
        0U,
        task_name,
        stack_size,
        priority,
        NULL
    );
}

OsStatus os_task_create_with_args(
    OsTaskHandle* out_task,
    uint8_t* wasm_bytes,
    uint32_t wasm_size,
    const char* entry_function_name,
    OsValue* entry_args,
    uint32_t entry_arg_count,
    const char* task_name,
    uint32_t stack_size,
    uint32_t priority
)
{
    return os_task_initialize(
        out_task,
        wasm_bytes,
        wasm_size,
        entry_function_name,
        entry_args,
        entry_arg_count,
        task_name,
        stack_size,
        priority,
        NULL
    );
}

/* Bytes in the task's interpreter stack. */
uint32_t os_task_stack_bytes(OsTaskHandle task)
{
    uint32_t bytes = 0U;
    (void)wm_runtime_stack(task->wasm_runtime, &bytes);
    return bytes;
}

/* Highest byte of the interpreter stack the task has written, its runtimes before this one too. */
uint32_t os_task_stack_peak(OsTaskHandle task)
{
    uint32_t top = task->wasm_runtime != NULL ? wm_runtime_stack_peak(task->wasm_runtime) : 0U;
    if (top > task->stack_peak_bytes)
    {
        task->stack_peak_bytes = top;
    }
    return task->stack_peak_bytes;
}

/* A process's state, when the task does not take it. */
static void os_task_drop_process(OsProcess* process)
{
    if (process != NULL)
    {
        g_os.proc->release(process);
    }
}

/* Takes process (a spawned task's, else NULL) on every path. */
OsStatus os_task_initialize(
    OsTaskHandle* out_task,
    uint8_t* wasm_bytes,
    uint32_t wasm_size,
    const char* entry_function_name,
    OsValue* entry_args,
    uint32_t entry_arg_count,
    const char* task_name,
    uint32_t stack_size,
    uint32_t priority,
    OsProcess* process
)
{
    OsTaskHandle task = NULL;
    OsStatus status = OS_STATUS_OK;

    if (out_task == NULL || wasm_bytes == NULL || wasm_size == 0U ||
        (entry_arg_count > 0U && entry_args == NULL))
    {
        os_task_drop_process(process);
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!g_os.initialized)
    {
        status = os_init(NULL, 0U);
        if (status != OS_STATUS_OK)
        {
            os_task_drop_process(process);
            return status;
        }
    }

    *out_task = NULL;

    os_clear_last_error();

    task = os_task_allocate();
    if (task == NULL)
    {
        os_task_drop_process(process);
        return OS_STATUS_OUT_OF_MEMORY;
    }
    task->process = process;

    task->id = g_os.next_task_id++;
    task->base_priority = priority;
    task->priority = priority;
    task->state = OS_TASK_READY;
    task->exit_reason = OS_TASK_EXIT_NONE;
    task->exit_code = 0U;
    task->last_wait_status = OS_STATUS_OK;
    task->wasm_bytes = wasm_bytes;
    task->wasm_size = wasm_size;
    task->entry_function_name = entry_function_name;
    os_copy_task_name(task, task_name);

    /* The creator's size wins, then the program's own request, then the default. */
    {
        OsAppMetadata metadata;
        status = os_read_app_metadata(wasm_bytes, wasm_size, &metadata);
        if (status != OS_STATUS_OK)
        {
            os_set_last_error(task, "app_metadata", "malformed wasm-rtos.app section", OS_STATUS_WASM_ERROR);
            os_task_free(task);
            return OS_STATUS_WASM_ERROR;
        }
        /* The ABI's major version is in the high 16 bits; 0 means not stated. */
        if (metadata.abi_version != 0U && (metadata.abi_version >> 16U) != OS_ABI_VERSION_MAJOR)
        {
            os_set_last_error(task, "app_metadata", "program needs another ABI version", OS_STATUS_UNSUPPORTED);
            os_task_free(task);
            return OS_STATUS_UNSUPPORTED;
        }
        if (metadata.name_length > 0U)
        {
            task->app_name = (char*)malloc((size_t)metadata.name_length + 1U);
            if (task->app_name != NULL)
            {
                memcpy(task->app_name, metadata.name, metadata.name_length);
                task->app_name[metadata.name_length] = '\0';
            }
        }
        task->stack_size = stack_size != 0U ? stack_size
            : metadata.stack_size != 0U ? metadata.stack_size : OS_DEFAULT_STACK_SIZE;
    }

    status = os_task_copy_entry_args(task, entry_args, entry_arg_count);
    if (status != OS_STATUS_OK)
    {
        os_task_free(task);
        return status;
    }

    status = os_task_create_wasm(
        task,
        wasm_bytes,
        wasm_size,
        entry_function_name,
        task->stack_size
    );

    if (status != OS_STATUS_OK)
    {
        os_task_free(task);
        return status;
    }

    os_task_list_insert(task);
    os_recalculate_task_counters();

    os_clear_last_error();

    *out_task = task;
    return OS_STATUS_OK;
}

OsStatus os_task_delete(OsTaskHandle task)
{
    if (task == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_task_is_in_list(task))
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    if (g_os.current_task == task && task->state == OS_TASK_RUNNING)
    {
        os_request_task_delete(task);
        os_recalculate_task_counters();
        return OS_STATUS_OK;
    }

    os_destroy_task(task);

    return OS_STATUS_OK;
}

OsStatus os_task_delay_ms(uint32_t delay_ms)
{
    OsStatus status = OS_STATUS_OK;

    if (g_os.current_task == NULL)
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    if (delay_ms == 0U)
    {
        return os_task_yield();
    }

    if (delay_ms > (uint32_t)INT32_MAX)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    status = os_sync_clock_before_deadline();
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    os_set_task_waiting(g_os.current_task, g_os.tick_ms + delay_ms);
    os_request_task_stop(g_os.current_task);
    os_recalculate_task_counters();

    return OS_STATUS_OK;
}

OsStatus os_task_delay_until(
    uint32_t* previous_wake_time_ms,
    uint32_t period_ms
)
{
    OsTaskHandle task = g_os.current_task;
    OsStatus status = OS_STATUS_OK;
    uint32_t elapsed_since_phase_ms = 0U;
    uint32_t wake_tick_ms = 0U;
    uint64_t previous_wake_time_extended_ms = 0U;
    uint64_t wake_time_extended_ms = 0U;

    if (task == NULL || task->state != OS_TASK_RUNNING)
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    if (previous_wake_time_ms == NULL || period_ms == 0U ||
        period_ms > (uint32_t)INT32_MAX)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    status = os_sync_clock_before_deadline();
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    elapsed_since_phase_ms = g_os.tick_ms - *previous_wake_time_ms;
    if (g_os.tick_ms_extended < (uint64_t)elapsed_since_phase_ms)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    previous_wake_time_extended_ms =
        g_os.tick_ms_extended - (uint64_t)elapsed_since_phase_ms;
    wake_time_extended_ms =
        previous_wake_time_extended_ms + (uint64_t)period_ms;
    wake_tick_ms = (uint32_t)wake_time_extended_ms;
    *previous_wake_time_ms = wake_tick_ms;
    task->last_wait_status = OS_STATUS_OK;
    task->last_wait_value = 0U;

    if (wake_time_extended_ms <= g_os.tick_ms_extended)
    {
        return OS_STATUS_OK;
    }

    os_set_task_waiting(task, wake_tick_ms);
    os_request_task_stop(task);
    os_recalculate_task_counters();

    return OS_STATUS_OK;
}

OsStatus os_task_abort_wait(OsTaskHandle task)
{
    if (task == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_task_is_in_list(task))
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    if (os_task_is_dead(task))
    {
        return OS_STATUS_TASK_DEAD;
    }

    if (task->state != OS_TASK_WAITING ||
        task->wait_type == OS_TASK_WAIT_NONE)
    {
        return OS_STATUS_NOT_WAITING;
    }

    /* Bytes on the wire cannot be called back: the transfer ends and the program gets its result. */
    if (task->wait_type == OS_TASK_WAIT_TRANSFER)
    {
        os_transfer_finish_task(task->id);
        os_recalculate_task_counters();
        return OS_STATUS_OK;
    }
    os_cancel_task_wait(task, OS_STATUS_ABORTED);
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();
    os_clock_rearm();
    return OS_STATUS_OK;
}

OsStatus os_task_yield(void)
{
    if (g_os.current_task == NULL)
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    if (g_os.current_task->state == OS_TASK_RUNNING)
    {
        os_set_task_ready(g_os.current_task);
        os_recalculate_task_counters();
    }

    os_request_task_stop(g_os.current_task);

    return OS_STATUS_OK;
}

OsStatus os_task_suspend(OsTaskHandle task)
{
    if (task == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_task_is_in_list(task))
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    if (os_task_is_dead(task))
    {
        return OS_STATUS_TASK_DEAD;
    }

    if (g_os.current_task == task && task->state == OS_TASK_RUNNING)
    {
        os_request_task_stop(task);
    }

    /* A transfer in progress ends first; its result reaches the program when it resumes. */
    if (task->wait_type == OS_TASK_WAIT_TRANSFER)
    {
        os_transfer_finish_task(task->id);
    }
    if (task->state == OS_TASK_WAITING)
    {
        os_cancel_task_wait(task, OS_STATUS_BUSY);
    }

    os_set_task_suspended(task);
    os_task_priorities();
    os_recalculate_task_counters();

    return OS_STATUS_OK;
}

OsStatus os_task_resume(OsTaskHandle task)
{
    if (task == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_task_is_in_list(task))
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    if (os_task_is_dead(task))
    {
        return OS_STATUS_TASK_DEAD;
    }

    if (task->state == OS_TASK_SUSPENDED)
    {
        os_set_task_ready(task);
        os_recalculate_task_counters();
        os_preempt_for_higher_priority_ready_task();
    }

    return OS_STATUS_OK;
}

OsStatus os_task_set_priority(OsTaskHandle task, uint32_t priority)
{
    if (task == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_task_is_in_list(task))
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    if (os_task_is_dead(task))
    {
        return OS_STATUS_TASK_DEAD;
    }

    task->base_priority = priority;
    os_task_priorities();
    os_preempt_for_higher_priority_ready_task();
    return OS_STATUS_OK;
}

uint32_t os_task_get_priority(OsTaskHandle task)
{
    if (!os_task_is_in_list(task))
    {
        return 0U;
    }

    return task->priority;
}

uint32_t os_task_get_base_priority(OsTaskHandle task)
{
    if (!os_task_is_in_list(task))
    {
        return 0U;
    }

    return task->base_priority;
}

uint32_t os_task_get_id(OsTaskHandle task)
{
    if (task == NULL || !os_task_is_in_list(task))
    {
        return 0U;
    }

    return task->id;
}

OsTaskHandle os_task_find_by_id(uint32_t task_id)
{
    OsTaskHandle task = NULL;

    if (task_id == 0U)
    {
        return NULL;
    }

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task->id == task_id)
        {
            return task;
        }
    }

    return NULL;
}

uint32_t os_task_get_id_list(uint32_t* out_task_ids, uint32_t max_task_ids)
{
    OsTaskHandle task = NULL;
    uint32_t written = 0U;

    if (out_task_ids == NULL || max_task_ids == 0U)
    {
        return 0U;
    }

    for (task = g_os.task_list; task != NULL && written < max_task_ids; task = task->next)
    {
        if (task->state != OS_TASK_DEAD)
        {
            out_task_ids[written] = task->id;
            ++written;
        }
    }

    return written;
}

const char* os_task_get_app_name(OsTaskHandle task)
{
    return os_task_is_in_list(task) ? task->app_name : NULL;
}

OsTaskState os_task_get_state(OsTaskHandle task)
{
    if (!os_task_is_in_list(task))
    {
        return OS_TASK_DEAD;
    }

    return task->state;
}

const char* os_task_get_name(OsTaskHandle task)
{
    if (!os_task_is_in_list(task))
    {
        return NULL;
    }

    return task->name;
}

OsTaskHandle os_task_get_current(void)
{
    return g_os.current_task;
}

uint32_t os_task_get_run_count(OsTaskHandle task)
{
    if (!os_task_is_in_list(task))
    {
        return 0U;
    }

    return task->run_count;
}

uint64_t os_task_get_fuel_used(OsTaskHandle task)
{
    if (task == NULL || !os_task_is_in_list(task))
    {
        return 0U;
    }

    return task->fuel_used;
}

OsStatus os_task_get_last_wait_status(OsTaskHandle task)
{
    if (!os_task_is_in_list(task))
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    return task->last_wait_status;
}

uint32_t os_task_get_last_wait_value(OsTaskHandle task)
{
    if (!os_task_is_in_list(task))
    {
        return 0U;
    }

    return task->last_wait_value;
}

OsTaskExitReason os_task_get_exit_reason(OsTaskHandle task)
{
    if (task == NULL || !os_task_is_in_list(task))
    {
        return OS_TASK_EXIT_NONE;
    }

    return task->exit_reason;
}

uint32_t os_task_get_exit_code(OsTaskHandle task)
{
    if (task == NULL || !os_task_is_in_list(task))
    {
        return 0U;
    }

    return task->exit_code;
}

OsStatus os_task_get_return_value(OsTaskHandle task, OsValue* out_value)
{
    uint32_t value_count = 0U;
    OsStatus status = OS_STATUS_OK;

    if (task == NULL || out_value == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    status = os_task_get_return_values(task, out_value, 1U, &value_count);
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    return value_count == 1U ? OS_STATUS_OK : OS_STATUS_ERROR;
}

uint32_t os_task_get_return_value_count(OsTaskHandle task)
{
    if (task == NULL || !os_task_is_in_list(task) ||
        task->exit_reason != OS_TASK_EXIT_RETURNED)
    {
        return 0U;
    }

    return task->entry_return_count;
}

OsStatus os_task_get_return_values(
    OsTaskHandle task,
    OsValue* out_values,
    uint32_t max_values,
    uint32_t* out_value_count
)
{
    if (task == NULL || out_value_count == NULL ||
        (max_values > 0U && out_values == NULL))
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_task_is_in_list(task))
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    *out_value_count = task->entry_return_count;

    if (task->exit_reason != OS_TASK_EXIT_RETURNED || task->entry_return_count == 0U)
    {
        return OS_STATUS_ERROR;
    }

    if (max_values < task->entry_return_count)
    {
        return OS_STATUS_BUFFER_TOO_SMALL;
    }

    memcpy(out_values, task->entry_return_values, (size_t)task->entry_return_count * sizeof(OsValue));
    return OS_STATUS_OK;
}

static OsTaskHandle os_task_allocate(void)
{
    return (OsTaskHandle)calloc(1U, sizeof(struct OsTask));
}

void os_task_free(OsTaskHandle task)
{
    if (task == NULL)
    {
        return;
    }

    os_task_drop_wasm(task, 0U);
    if (g_os.page != NULL)
    {
        g_os.page->discard(task);
    }
    /* Nothing of the task is left in it now. */
    wm_store_free(task->store);
    task->store = NULL;
    os_abi_release_task(task);
    os_clear_task_wait(task);
    os_task_free_entry_args(task);
    os_task_free_return_values(task);
    free(task->app_name);
    free(task->error_text);
    free(task->restored_entry_name);
    /* The module was parsed in place, so its bytes outlive the runtime. */
    os_task_drop_process(task->process);
    if (g_os.fs != NULL)
    {
        g_os.fs->release_task(task->id);
    }
    free(task);
}

static void os_task_list_insert(OsTaskHandle task)
{
    OsTaskHandle cursor = NULL;

    if (task == NULL)
    {
        return;
    }

    task->previous = NULL;
    task->next = NULL;

    if (g_os.task_list == NULL)
    {
        g_os.task_list = task;
        return;
    }

    for (cursor = g_os.task_list; cursor->next != NULL; cursor = cursor->next)
    {
    }

    cursor->next = task;
    task->previous = cursor;
}

static void os_task_list_remove(OsTaskHandle task)
{
    if (task == NULL)
    {
        return;
    }

    if (task->previous != NULL)
    {
        task->previous->next = task->next;
    }
    else if (g_os.task_list == task)
    {
        g_os.task_list = task->next;
    }

    if (task->next != NULL)
    {
        task->next->previous = task->previous;
    }

    task->previous = NULL;
    task->next = NULL;
}

int os_task_is_in_list(OsTaskHandle task)
{
    OsTaskHandle cursor = NULL;

    if (task == NULL)
    {
        return 0;
    }

    for (cursor = g_os.task_list; cursor != NULL; cursor = cursor->next)
    {
        if (cursor == task)
        {
            return 1;
        }
    }

    return 0;
}

uint8_t os_task_is_dead(OsTaskHandle task)
{
    return (task != NULL && task->state == OS_TASK_DEAD) ? 1U : 0U;
}

void os_recalculate_task_counters(void)
{
    OsTaskHandle task = NULL;

    g_os.task_count = 0U;
    g_os.ready_task_count = 0U;
    g_os.waiting_task_count = 0U;

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task->state == OS_TASK_DEAD)
        {
            continue;
        }

        ++g_os.task_count;

        if (task->state == OS_TASK_READY)
        {
            ++g_os.ready_task_count;
        }
        else if (task->state == OS_TASK_WAITING)
        {
            ++g_os.waiting_task_count;
        }
    }
}

uint32_t os_get_task_count(void)
{
    return g_os.task_count;
}

uint32_t os_get_ready_task_count(void)
{
    return g_os.ready_task_count;
}

uint32_t os_get_waiting_task_count(void)
{
    return g_os.waiting_task_count;
}

static void os_copy_task_name(OsTaskHandle task, const char* task_name)
{
    const char* source_name = task_name;

    if (source_name == NULL || source_name[0] == '\0')
    {
        source_name = "wasm-task";
    }

    strncpy(task->name, source_name, OS_TASK_NAME_MAX - 1U);
    task->name[OS_TASK_NAME_MAX - 1U] = '\0';
}

static OsStatus os_task_copy_entry_args(OsTaskHandle task, OsValue* entry_args, uint32_t entry_arg_count)
{
    if (task == NULL || (entry_arg_count > 0U && entry_args == NULL))
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    task->entry_args = NULL;
    task->entry_arg_count = 0U;

    if (entry_arg_count == 0U)
    {
        return OS_STATUS_OK;
    }

    task->entry_args = (OsValue*)calloc(entry_arg_count, sizeof(OsValue));
    if (task->entry_args == NULL)
    {
        return OS_STATUS_OUT_OF_MEMORY;
    }

    memcpy(task->entry_args, entry_args, (size_t)entry_arg_count * sizeof(OsValue));
    task->entry_arg_count = entry_arg_count;
    return OS_STATUS_OK;
}

static void os_task_free_entry_args(OsTaskHandle task)
{
    if (task == NULL)
    {
        return;
    }

    free(task->entry_args);
    task->entry_args = NULL;
    task->entry_arg_count = 0U;
}

void os_task_free_return_values(OsTaskHandle task)
{
    if (task == NULL)
    {
        return;
    }

    free(task->entry_return_values);
    task->entry_return_values = NULL;
    task->entry_return_count = 0U;
    task->entry_return_code = 0U;
}

void os_set_task_dead(OsTaskHandle task)
{
    if (task == NULL)
    {
        return;
    }

    if (g_os.current_task == task)
    {
        g_os.current_task = NULL;
    }

    if (task->wait_type == OS_TASK_WAIT_TRANSFER)
    {
        os_transfer_finish_task(task->id);
    }
    os_cancel_task_wait(task, OS_STATUS_TASK_DEAD);
    os_kinds_release(task);
    os_kinds_forget(task);
    task->state = OS_TASK_DEAD;
    task->wake_tick_ms = 0U;
    os_task_drop_wasm(task, 0U);
    /* A dead program's handles go now, so the objects it held do too. */
    os_abi_release_task(task);
    if (g_os.proc != NULL)
    {
        g_os.proc->on_dead(task);
    }
    os_wake_any_waiters();
    os_clock_rearm();
}

void os_record_task_exit(OsTaskHandle task, OsTaskExitReason reason, uint32_t code)
{
    if (task == NULL || task->exit_reason != OS_TASK_EXIT_NONE)
    {
        return;
    }

    task->exit_reason = reason;
    task->exit_code = code;
}

void os_request_task_stop(OsTaskHandle task)
{
    if (task == NULL || task->wasm_runtime == NULL)
    {
        return;
    }

    if (task == g_os.current_task)
    {
        task->fuel_taken_back += wm_get_fuel(task->wasm_runtime);
    }
    wm_set_fuel(task->wasm_runtime, 0U);
}

static void os_request_task_delete(OsTaskHandle task)
{
    if (task == NULL)
    {
        return;
    }

    task->delete_requested = 1U;
    os_record_task_exit(task, OS_TASK_EXIT_DELETED, 0U);
    os_kinds_forget(task);
    task->state = OS_TASK_DEAD;
    task->wake_tick_ms = 0U;
    os_request_task_stop(task);
    os_clock_rearm();
}

void os_destroy_task(OsTaskHandle task)
{
    if (task == NULL)
    {
        return;
    }

    if (!os_task_is_in_list(task))
    {
        return;
    }

    if (g_os.current_task == task)
    {
        g_os.current_task = NULL;
    }

    if (g_os.last_scheduled_task == task)
    {
        g_os.last_scheduled_task = task->previous;
    }

    /* The port must be done with the task's memory before it is freed. */
    if (task->wait_type == OS_TASK_WAIT_TRANSFER)
    {
        os_transfer_finish_task(task->id);
    }
    os_cancel_task_wait(task, OS_STATUS_TASK_DEAD);
    os_kinds_release(task);
    os_kinds_forget(task);
    os_record_task_exit(task, OS_TASK_EXIT_DELETED, 0U);
    task->state = OS_TASK_DEAD;
    if (g_os.proc != NULL)
    {
        g_os.proc->on_dead(task);
    }
    os_task_list_remove(task);
    os_task_free(task);
    os_recalculate_task_counters();
    os_clock_rearm();
}

void** os_task_abi_state(OsTaskHandle task)
{
    return task != NULL ? &task->abi_state : NULL;
}

uint32_t os_guest_last_wait_value(void)
{
    return g_os.current_task != NULL ? g_os.current_task->last_wait_value : 0U;
}

/* Every task's priority: its base one, then what a kind adds (mutexes: owners inherit their waiters'). */
void os_task_priorities(void)
{
    OsTaskHandle task = NULL;

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task->state != OS_TASK_DEAD)
        {
            task->priority = task->base_priority;
        }
    }
    if (OS_KIND(OS_OBJECT_MUTEX) != NULL)
    {
        OS_KIND(OS_OBJECT_MUTEX)->inherit();
    }
}


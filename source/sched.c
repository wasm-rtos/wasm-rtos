/* The clock, waits and the scheduler that runs task slices. */
#include "os_kernel.h"

static OsTaskHandle os_select_next_ready_task(void);
static void os_update_time_events(void);
static void os_update_waiting_tasks(void);
static void os_advance_tick_ms(uint32_t milliseconds);
static OsTaskRunResult os_run_task_slice(OsTaskHandle task);
static void os_task_count_fuel(OsTaskHandle task);
static void os_write_wait_return(OsTaskHandle task, uint32_t value);

int os_clock_port_set(const OsClockPort* port)
{
    int status = 0;

    if (port == NULL || port->now_ms == NULL ||
        ((port->arm_wakeup == NULL) != (port->cancel_wakeup == NULL)))
    {
        return -WM_EINVAL;
    }

    if (!g_os.initialized)
    {
        status = os_init(NULL, 0U);
        if (status != 0)
        {
            return status;
        }
    }

    os_clock_port_clear();
    os_ports.clock = port;
    g_os.time_update_initialized = 0U;
    return os_clock_poll();
}

void os_clock_port_clear(void)
{
    if (g_os.clock_wakeup_armed && os_ports.clock->cancel_wakeup != NULL)
    {
        os_ports.clock->cancel_wakeup(os_ports.clock->context);
    }

    os_ports.clock = &os_no_clock_port;
    g_os.clock_wakeup_armed = 0U;
    g_os.clock_armed_tick_ms = 0U;
    g_os.time_update_initialized = 0U;
}

int os_clock_poll(void)
{
    uint32_t now_ms = 0U;

    if (!g_os.initialized)
    {
        return -WM_EIO;
    }

    if (os_ports.clock->now_ms == NULL)
    {
        return -WM_EUNSUPPORTED;
    }

    now_ms = os_ports.clock->now_ms(os_ports.clock->context);
    return os_update_time_ms(now_ms);
}

int os_clock_wakeup(void)
{
    int status = 0;

    if (!os_clock_is_tickless())
    {
        return -WM_EUNSUPPORTED;
    }

    g_os.clock_wakeup_armed = 0U;
    g_os.clock_armed_tick_ms = 0U;
    status = os_clock_poll();
    /* A wakeup that came before the millisecond turned is armed again. */
    os_clock_rearm();
    return status;
}

uint8_t os_clock_is_tickless(void)
{
    return os_ports.clock->now_ms != NULL &&
           os_ports.clock->arm_wakeup != NULL &&
           os_ports.clock->cancel_wakeup != NULL;
}

void os_tick(uint32_t milliseconds)
{
    g_os.time_update_initialized = 0U;
    os_advance_tick_ms(milliseconds);
}

int os_update_time_ms(uint32_t now_ms)
{
    int status = 0;

    if (!g_os.initialized)
    {
        status = os_init(NULL, 0U);
        if (status != 0)
        {
            return status;
        }
    }

    if (!g_os.time_update_initialized)
    {
        g_os.last_time_update_ms = now_ms;
        g_os.time_update_initialized = 1U;
        os_update_time_events();
        return 0;
    }

    {
        uint32_t elapsed_ms = now_ms - g_os.last_time_update_ms;
        g_os.last_time_update_ms = now_ms;

        /* Nothing comes due within a millisecond: every deadline is set at least one ahead (decision 24). */
        if (elapsed_ms > 0U)
        {
            os_advance_tick_ms(elapsed_ms);
        }
    }

    return 0;
}

uint32_t os_get_tick_ms(void)
{
    return g_os.tick_ms;
}

uint32_t os_get_next_wakeup_ms(void)
{
    OsTaskHandle task = NULL;
    OsTimerHandle timer = NULL;
    uint32_t next_wakeup_ms = OS_WAIT_FOREVER;

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        uint32_t remaining_ms = 0U;

        if (task->state != OS_TASK_WAITING || !task->wait_has_timeout)
        {
            continue;
        }

        remaining_ms = os_time_reached(g_os.tick_ms, task->wake_tick_ms)
            ? 0U
            : task->wake_tick_ms - g_os.tick_ms;
        if (remaining_ms < next_wakeup_ms)
        {
            next_wakeup_ms = remaining_ms;
        }
    }

    for (OS_EACH(timer, OS_OBJECT_TIMER))
    {
        uint32_t remaining_ms = 0U;

        if (!timer->active)
        {
            continue;
        }

        remaining_ms = os_time_reached(g_os.tick_ms, timer->expiry_tick_ms)
            ? 0U
            : timer->expiry_tick_ms - g_os.tick_ms;
        if (remaining_ms < next_wakeup_ms)
        {
            next_wakeup_ms = remaining_ms;
        }
    }

    {
        /* What drivers poll for, such as counters whose hardware cannot watch. */
        uint32_t driver_ms = hw_drivers_next_deadline_ms();
        if (driver_ms < next_wakeup_ms)
        {
            next_wakeup_ms = driver_ms;
        }
    }

    return next_wakeup_ms;
}

int os_schedule(void)
{
    OsTaskHandle task = NULL;
    OsTaskRunResult run_result = OS_TASK_RUN_ERROR;
    int schedule_status = 0;

    if (!g_os.initialized)
    {
        return -WM_EEMPTY;
    }

    /* What drivers saw in the background, such as edges from interrupt handlers. */
    hw_drivers_poll();
    if (g_os.page != NULL)
    {
        g_os.page->poll();
    }

    (void)os_clock_poll();

    if (g_os.proc != NULL)
    {
        g_os.proc->reap();
    }

    task = os_select_next_ready_task();
    if (task == NULL)
    {
        g_os.current_task = NULL;
        /* Nothing to run, and nothing due for a while: time to write a program's code image. */
        if (g_os.code != NULL && os_get_next_wakeup_ms() >= OS_CODE_QUIET_MS)
        {
            (void)g_os.code->write_pending();
        }
        /* Or a frame of a sleeping task's memory to the page store, ahead of need (decision 13). */
        if (g_os.page != NULL && os_get_next_wakeup_ms() >= OS_PAGE_CLEAN_QUIET_MS)
        {
            (void)g_os.page->clean_one();
        }
        return -WM_EEMPTY;
    }

    g_os.current_task = task;
    g_os.last_scheduled_task = task;
    task->state = OS_TASK_RUNNING;
    os_recalculate_task_counters();

    /* memory.grow while it runs is charged to the task's store by the interpreter itself. */
    {
        uint32_t profiled = g_os.profile != NULL ? g_os.profile->now() : 0U;
        run_result = os_run_task_slice(task);
        if (g_os.profile != NULL)
        {
            g_os.profile->slice(task, profiled);
        }
    }
    ++task->run_count;
    os_task_count_fuel(task);

    if (g_os.current_task == task)
    {
        g_os.current_task = NULL;
    }

    if (!os_task_is_in_list(task))
    {
        os_recalculate_task_counters();
        return schedule_status;
    }

    if (task->delete_requested)
    {
        os_destroy_task(task);
        return 0;
    }

    if (task->state != OS_TASK_RUNNING)
    {
        if (task->state == OS_TASK_DEAD)
        {
            os_task_drop_wasm(task, 0U);
        }

        os_recalculate_task_counters();
        return schedule_status;
    }

    switch (run_result)
    {
        case OS_TASK_RUN_FINISHED:
            os_record_task_exit(task, OS_TASK_EXIT_RETURNED, task->entry_return_code);
            os_set_task_dead(task);
            break;

        case OS_TASK_RUN_EXITED:
            os_record_task_exit(task, OS_TASK_EXIT_EXPLICIT, task->entry_return_code);
            os_set_task_dead(task);
            break;

        case OS_TASK_RUN_FUEL_EXHAUSTED:
            os_set_task_ready(task);
            break;

        case OS_TASK_RUN_SUSPENDED:
            os_set_task_suspended(task);
            break;

        case OS_TASK_RUN_ERROR:
        default:
            os_task_record_error(task);
            os_record_task_exit(task, OS_TASK_EXIT_WASM_ERROR, 1U);
            os_set_task_dead(task);
            schedule_status = -WM_EBADPROGRAM;
            break;
    }

    os_recalculate_task_counters();
    return schedule_status;
}

static OsTaskHandle os_select_next_ready_task(void)
{
    OsTaskHandle start = NULL;
    OsTaskHandle cursor = NULL;
    OsTaskHandle selected = NULL;

    if (g_os.task_list == NULL)
    {
        return NULL;
    }

    if (os_task_is_in_list(g_os.last_scheduled_task) &&
        g_os.last_scheduled_task->next != NULL)
    {
        start = g_os.last_scheduled_task->next;
    }
    else
    {
        start = g_os.task_list;
    }

    cursor = start;
    do
    {
        if (cursor->state == OS_TASK_READY &&
            (selected == NULL || cursor->priority > selected->priority))
        {
            selected = cursor;
        }

        cursor = cursor->next;
        if (cursor == NULL)
        {
            cursor = g_os.task_list;
        }
    } while (cursor != start);

    return selected;
}

void os_preempt_for_higher_priority_ready_task(void)
{
    OsTaskHandle current = g_os.current_task;
    OsTaskHandle task = NULL;

    if (current == NULL || current->state != OS_TASK_RUNNING)
    {
        return;
    }

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task->state == OS_TASK_READY &&
            task->priority > current->priority)
        {
            os_request_task_stop(current);
            return;
        }
    }
}

void os_request_preempt(void)
{
    OsTaskHandle task = NULL;

    if (!g_os.initialized)
    {
        return;
    }

    g_os.preempt_requested = 1U;

    task = g_os.current_task;
    if (task != NULL && task->state == OS_TASK_RUNNING)
    {
        os_request_task_stop(task);
    }
}

int os_begin_task_wait(
    OsTaskHandle task,
    OsTaskWaitType wait_type,
    uint32_t timeout_ms
)
{
    if (task == NULL || task->state != OS_TASK_RUNNING ||
        wait_type == OS_TASK_WAIT_NONE || wait_type == OS_TASK_WAIT_DELAY ||
        (timeout_ms != OS_WAIT_FOREVER && timeout_ms > (uint32_t)INT32_MAX))
    {
        return -WM_EINVAL;
    }

    task->wait_type = wait_type;
    task->wait_sequence = g_os.next_wait_sequence++;
    task->wait_has_timeout = timeout_ms == OS_WAIT_FOREVER ? 0U : 1U;
    task->wake_tick_ms = task->wait_has_timeout
        ? g_os.tick_ms + timeout_ms
        : 0U;
    task->last_wait_status = 0;
    task->last_wait_value = 0U;
    task->state = OS_TASK_WAITING;
    os_request_task_stop(task);
    os_recalculate_task_counters();
    os_clock_rearm();
    return 0;
}

void os_complete_task_wait(
    OsTaskHandle task,
    int status,
    uint32_t value
)
{
    uint32_t return_value = 0U;

    if (task == NULL || task->wait_type == OS_TASK_WAIT_NONE)
    {
        return;
    }

    task->last_wait_status = status;
    task->last_wait_value = value;
    if (task->wait_return_kind == OS_WAIT_RETURN_ABI)
    {
        return_value = status == 0 ? value : (uint32_t)hw_abi_error(status);
    }
    else
    {
        return_value = task->wait_return_kind == OS_WAIT_RETURN_VALUE
            ? value
            : (uint32_t)status;
    }

    os_write_wait_return(task, return_value);
    os_clear_task_wait(task);
    os_set_task_ready(task);
}

void os_cancel_task_wait(OsTaskHandle task, int status)
{
    if (task == NULL || task->wait_type == OS_TASK_WAIT_NONE)
    {
        return;
    }

    os_complete_task_wait(task, status, 0U);
    os_task_priorities();
}

void os_clear_task_wait(OsTaskHandle task)
{
    if (task == NULL)
    {
        return;
    }

    os_clear_queue_wait(task);
    free(task->wait_targets);
    task->wait_targets = NULL;
    task->wait_target_count = 0U;
    task->wait_type = OS_TASK_WAIT_NONE;
    task->wait_object.mutex = NULL;
    task->wait_sequence = 0U;
    task->wait_bits = 0U;
    task->wait_clear_on_exit = 0U;
    task->wait_for_all = 0U;
    task->wait_has_timeout = 0U;
    task->wake_tick_ms = 0U;
    task->notification_clear_on_exit = 0U;
    task->notification_take_clear_count = 0U;
    os_clear_wait_return(task);
}

void os_clear_queue_wait(OsTaskHandle task)
{
    if (task == NULL)
    {
        return;
    }

    free(task->wait_queue_item);
    task->wait_queue_item = NULL;

    task->wait_queue_has_wasm_output = 0U;
    task->wait_queue_wasm_output_address = 0U;
}

int os_prepare_wait_return(OsTaskHandle task, uint32_t* raw_return)
{
    uint8_t* stack_start = NULL;
    uint32_t stack_bytes = 0U;
    uint8_t* return_address = (uint8_t*)raw_return;

    if (task == NULL || raw_return == NULL || task->wasm_runtime == NULL)
    {
        return -WM_EINVAL;
    }

    /* The stack as it is now: it moves when it grows (wm_runtime_stack), so the place is kept as an offset. */
    stack_start = wm_runtime_stack(task->wasm_runtime, &stack_bytes);
    if (return_address < stack_start || return_address + sizeof(uint32_t) > stack_start + stack_bytes)
    {
        return -WM_EFAULT;
    }

    task->wait_has_return_slot = 1U;
    task->wait_return_offset = (uint32_t)(return_address - stack_start);
    return 0;
}

void os_clear_wait_return(OsTaskHandle task)
{
    if (task == NULL)
    {
        return;
    }

    task->wait_has_return_slot = 0U;
    task->wait_return_offset = 0U;
}

static void os_write_wait_return(OsTaskHandle task, uint32_t value)
{
    uint8_t* stack_start = NULL;
    uint32_t stack_bytes = 0U;

    if (task != NULL && task->swapped && task->wait_has_return_slot)
    {
        /* Written into the stack when the task comes back. */
        task->swap_return_pending = 1U;
        task->swap_return_offset = task->wait_return_offset;
        task->swap_return_value = value;
        return;
    }

    if (task == NULL || !task->wait_has_return_slot || task->wasm_runtime == NULL)
    {
        return;
    }

    stack_start = wm_runtime_stack(task->wasm_runtime, &stack_bytes);
    if (stack_bytes < sizeof(uint32_t) || task->wait_return_offset > stack_bytes - sizeof(uint32_t))
    {
        return;
    }
    memcpy(stack_start + task->wait_return_offset, &value, sizeof(uint32_t));
}

static void os_update_time_events(void)
{
    g_os.processing_time_events = 1U;
    os_kinds_tick();
    hw_drivers_time();
    os_update_waiting_tasks();
    g_os.processing_time_events = 0U;
    os_clock_rearm();
}

static void os_update_waiting_tasks(void)
{
    OsTaskHandle task = NULL;

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task->state == OS_TASK_WAITING &&
            task->wait_has_timeout &&
            os_time_reached(g_os.tick_ms, task->wake_tick_ms))
        {
            if (task->wait_type == OS_TASK_WAIT_DELAY)
            {
                os_complete_task_wait(task, 0, 0U);
            }
            else if (task->wait_type == OS_TASK_WAIT_EVENT_GROUP)
            {
                uint32_t bits = 0U;
                if (task->wait_object.event_group != NULL &&
                    os_object_exists(OS_OBJECT_EVENT_GROUP, task->wait_object.event_group))
                {
                    bits = task->wait_object.event_group->bits;
                }
                os_complete_task_wait(task, -WM_ETIMEOUT, bits);
            }
            else
            {
                os_complete_task_wait(task, -WM_ETIMEOUT, 0U);
            }
        }
    }

    os_task_priorities();
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();
}

static void os_advance_tick_ms(uint32_t milliseconds)
{
    uint32_t step_ms = 0U;

    do
    {
        step_ms = milliseconds > (uint32_t)INT32_MAX
            ? (uint32_t)INT32_MAX
            : milliseconds;
        g_os.tick_ms += step_ms;
        g_os.tick_ms_extended += (uint64_t)step_ms;
        milliseconds -= step_ms;
        os_update_time_events();
    } while (milliseconds > 0U);
}

int os_sync_clock_before_deadline(void)
{
    if (os_ports.clock->now_ms == NULL || g_os.processing_time_events)
    {
        return 0;
    }

    return os_clock_poll();
}

void os_clock_rearm(void)
{
    uint32_t delay_ms = OS_WAIT_FOREVER;
    uint32_t target_tick_ms = 0U;

    if (os_ports.clock->arm_wakeup == NULL ||
        os_ports.clock->cancel_wakeup == NULL)
    {
        return;
    }

    if (g_os.processing_time_events)
    {
        return;
    }

    delay_ms = os_get_next_wakeup_ms();
    if (delay_ms == OS_WAIT_FOREVER)
    {
        if (g_os.clock_wakeup_armed)
        {
            os_ports.clock->cancel_wakeup(os_ports.clock->context);
            g_os.clock_wakeup_armed = 0U;
            g_os.clock_armed_tick_ms = 0U;
        }
        return;
    }

    target_tick_ms = g_os.tick_ms + delay_ms;
    if (g_os.clock_wakeup_armed &&
        g_os.clock_armed_tick_ms == target_tick_ms)
    {
        return;
    }

    if (g_os.clock_wakeup_armed)
    {
        os_ports.clock->cancel_wakeup(os_ports.clock->context);
    }

    g_os.clock_wakeup_armed = 1U;
    g_os.clock_armed_tick_ms = target_tick_ms;
    os_ports.clock->arm_wakeup(os_ports.clock->context, delay_ms);
}

/* Fuel the slice that just ended spent: what it got, less what is left or was taken back. */
static void os_task_count_fuel(OsTaskHandle task)
{
    uint64_t unspent = 0U;

    if (task->wasm_runtime == NULL || !wm_is_fuel_enabled(task->wasm_runtime))
    {
        return;
    }
    unspent = wm_get_fuel(task->wasm_runtime) + task->fuel_taken_back;
    if (unspent < OS_TASK_SLICE_FUEL)
    {
        task->fuel_used += OS_TASK_SLICE_FUEL - unspent;
    }
    task->fuel_taken_back = 0U;
}

static OsTaskRunResult os_run_task_slice(OsTaskHandle task)
{
    int result = 0;
    const char* phase = "call";

    if (task != NULL && task->swapped)
    {
        int status = g_os.page->swap_in(task);
        /* No room even after some was made: it waits, swapped out, for RAM a task gives up (decision 19). */
        if (status == -WM_ENOMEM && os_page_wait_begin(task) == 0)
        {
            task->wait_bits = 1U;
            os_clear_last_error();
            return OS_TASK_RUN_SUSPENDED;
        }
        if (status != 0)
        {
            return OS_TASK_RUN_ERROR;
        }
    }

    if (task == NULL || task->wasm_runtime == NULL || task->wasm_entry_function == NULL)
    {
        return OS_TASK_RUN_ERROR;
    }

    /* Paged while RAM was short: one block again, at full speed, when it has room. */
    if (g_os.page != NULL && task->wasm_started && task->wasm_instance != NULL)
    {
        g_os.page->block_in(wm_instance_memory(task->wasm_instance));
    }
    wm_set_fuel(task->wasm_runtime,
                OS_TASK_SLICE_FUEL > 0xFFFFFFFFULL ? 0xFFFFFFFFU : (uint32_t)OS_TASK_SLICE_FUEL);
    /*
     * Idle tasks make no records of their own (vm decision 21): they use what
     * others made and run the rest in place, taking no memory or time from
     * them for code. Set at every slice, it follows every change of priority:
     * set, inherited through a mutex, restored from a snapshot.
     */
    wm_set_makes_code(task->wasm_runtime, task->priority > OS_TASK_PRIORITY_IDLE);
    task->fuel_taken_back = 0U;
    if (g_os.preempt_requested)
    {
        os_request_task_stop(task);
    }

    if (!task->wasm_started)
    {
        task->wasm_started = 1U;
        if (os_call_entry_function(task, &result) != 0)
        {
            os_set_last_error(task, phase, result, -WM_ENOMEM);
            return OS_TASK_RUN_ERROR;
        }
    }
    else
    {
        phase = "resume";
        result = wm_resume(task->wasm_runtime, task->wasm_results);
    }

    if (result == 0)
    {
        os_clear_last_error();
        g_os.preempt_requested = 0U;
        task->wasm_needs_resume = 0U;
        if (os_capture_entry_return_value(task) != 0)
        {
            return OS_TASK_RUN_ERROR;
        }
        return OS_TASK_RUN_FINISHED;
    }

    /* A WASI exit: a trap with the engine's reason for it, the reason still the last. */
    if (result == -WM_ETRAPPED && wm_last_reason() == WM_REASON_EXIT)
    {
        os_clear_last_error();
        g_os.preempt_requested = 0U;
        task->wasm_needs_resume = 0U;
        task->entry_return_code = task->wasi_exit_code;
        return OS_TASK_RUN_EXITED;
    }

    if (result == WM_STOP_FUEL)
    {
        os_clear_last_error();
        g_os.preempt_requested = 0U;
        task->wasm_needs_resume = 1U;
        return OS_TASK_RUN_FUEL_EXHAUSTED;
    }

    /*
     * No heap for its code: a task left alone leaves RAM for it first, as for a task coming back from swap, and it
     * tries again in its next slice (decision 19).
     */
    if (result == WM_STOP_MEMORY && g_os.page != NULL && g_os.page->swap_out_one(task))
    {
        os_clear_last_error();
        g_os.preempt_requested = 0U;
        task->wasm_needs_resume = 1U;
        return OS_TASK_RUN_FUEL_EXHAUSTED;
    }

    /*
     * The program touched a frame the page store reads in the background, or found no heap for its code: it
     * waits, for the read or for RAM a task gives up (decision 19, wait_bits), and goes on where it stood.
     */
    if ((result == WM_STOP_PAGE || result == WM_STOP_MEMORY) && os_page_wait_begin(task) == 0)
    {
        task->wait_bits = result == WM_STOP_MEMORY;
        os_clear_last_error();
        g_os.preempt_requested = 0U;
        task->wasm_needs_resume = 1U;
        return OS_TASK_RUN_SUSPENDED;
    }

    if (result == WM_STOP_YIELD || (task->wasm_runtime != NULL && wm_is_suspended(task->wasm_runtime)))
    {
        os_clear_last_error();
        g_os.preempt_requested = 0U;
        task->wasm_needs_resume = 1U;
        return OS_TASK_RUN_SUSPENDED;
    }

    g_os.preempt_requested = 0U;
    os_set_last_error(task, phase, result, -WM_EBADPROGRAM);
    task->wasm_needs_resume = 0U;
    return OS_TASK_RUN_ERROR;
}

void os_set_task_ready(OsTaskHandle task)
{
    if (task == NULL || task->state == OS_TASK_DEAD)
    {
        return;
    }

    task->state = OS_TASK_READY;
    task->wake_tick_ms = 0U;
    os_clock_rearm();
}

void os_set_task_waiting(OsTaskHandle task, uint32_t wake_tick_ms)
{
    if (task == NULL || task->state == OS_TASK_DEAD)
    {
        return;
    }

    os_clear_task_wait(task);
    task->state = OS_TASK_WAITING;
    task->wait_type = OS_TASK_WAIT_DELAY;
    task->wait_has_timeout = 1U;
    task->wait_return_kind = OS_WAIT_RETURN_STATUS;
    task->wake_tick_ms = wake_tick_ms;
    os_clock_rearm();
}

void os_set_task_suspended(OsTaskHandle task)
{
    if (task == NULL || task->state == OS_TASK_DEAD)
    {
        return;
    }

    task->state = OS_TASK_SUSPENDED;
    task->wake_tick_ms = 0U;
    os_clock_rearm();
}

uint8_t os_wait_target_ready(const OsWaitTarget* target)
{
    switch (target->type)
    {
        case OS_OBJECT_TASK:
        {
            OsTaskHandle task = os_task_find_by_id(target->id);
            return task != NULL && task->state == OS_TASK_DEAD;
        }
        case OS_OBJECT_DRIVER:
            return target->driver->ready != NULL && target->driver->ready(target->id);
        default:
        {
            /* An object of a kind that came in, if it can be waited for. */
            const OsObject* object = os_object_get(target->type, target->id);
            return object != NULL && OS_KIND(target->type)->ready != NULL && OS_KIND(target->type)->ready(object);
        }
    }
}

int os_wait_any(const OsWaitTarget* targets, uint32_t count, uint32_t timeout_ms, uint32_t* out_index)
{
    OsTaskHandle task = g_os.current_task;
    OsWaitTarget* copy = NULL;
    int status = 0;
    uint32_t index = 0U;

    if (targets == NULL || count == 0U || out_index == NULL)
    {
        return -WM_EINVAL;
    }
    for (index = 0U; index < count; ++index)
    {
        if (os_wait_target_ready(&targets[index]))
        {
            *out_index = index;
            return 0;
        }
    }
    if (timeout_ms == 0U)
    {
        return -WM_ETIMEOUT;
    }
    if (task == NULL || task->state != OS_TASK_RUNNING)
    {
        return -WM_EBADH;
    }
    status = os_sync_clock_before_deadline();
    if (status != 0)
    {
        return status;
    }

    copy = (OsWaitTarget*)malloc((size_t)count * sizeof(OsWaitTarget));
    if (copy == NULL)
    {
        return -WM_ENOMEM;
    }
    memcpy(copy, targets, (size_t)count * sizeof(OsWaitTarget));
    status = os_begin_task_wait(task, OS_TASK_WAIT_ANY, timeout_ms);
    if (status != 0)
    {
        free(copy);
        return status;
    }
    task->wait_targets = copy;
    task->wait_target_count = count;
    task->wait_return_kind = OS_WAIT_RETURN_VALUE;
    return 0;
}

/* Wake tasks waiting for any of several objects once one of them is ready. */
void os_wait_any_recheck(void)
{
    os_wake_any_waiters();
}

void os_wake_any_waiters(void)
{
    OsTaskHandle task = NULL;
    uint8_t woke = 0U;

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        uint32_t index = 0U;

        if (task->state != OS_TASK_WAITING || task->wait_type != OS_TASK_WAIT_ANY)
        {
            continue;
        }
        for (index = 0U; index < task->wait_target_count; ++index)
        {
            if (os_wait_target_ready(&task->wait_targets[index]))
            {
                os_complete_task_wait(task, 0, index);
                woke = 1U;
                break;
            }
        }
    }
    if (woke)
    {
        os_recalculate_task_counters();
    }
}

int os_transfer_wait_begin(void)
{
    return os_begin_task_wait(g_os.current_task, OS_TASK_WAIT_TRANSFER, OS_WAIT_FOREVER);
}

void os_transfer_wait_end(uint32_t task_id, int status, uint32_t value)
{
    OsTaskHandle task = os_task_find_by_id(task_id);

    if (task == NULL || task->wait_type != OS_TASK_WAIT_TRANSFER)
    {
        return;
    }
    os_complete_task_wait(task, status, value);
    os_recalculate_task_counters();
}

int os_page_wait_begin(OsTaskHandle task)
{
    if (task == NULL)
    {
        return -WM_EINVAL;
    }
    /* Outside any host call: nothing to return into. */
    task->wait_has_return_slot = 0U;
    task->wait_return_kind = OS_WAIT_RETURN_STATUS;
    return os_begin_task_wait(task, OS_TASK_WAIT_PAGE, OS_WAIT_FOREVER);
}

void os_page_wait_end(uint32_t task_id)
{
    OsTaskHandle task = os_task_find_by_id(task_id);

    if (task == NULL || task->wait_type != OS_TASK_WAIT_PAGE)
    {
        return;
    }
    os_complete_task_wait(task, 0, 0U);
    os_recalculate_task_counters();
}

/* Tasks waiting for memory (wait_bits set in their page wait) try again (decision 19). */
void os_memory_freed(void)
{
    OsTaskHandle task = NULL;
    uint8_t woke = 0U;

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task->state == OS_TASK_WAITING && task->wait_type == OS_TASK_WAIT_PAGE && task->wait_bits)
        {
            os_complete_task_wait(task, 0, 0U);
            woke = 1U;
        }
    }
    if (woke)
    {
        os_recalculate_task_counters();
    }
}

void os_transfer_finish_task(uint32_t task_id)
{
    hw_drivers_finish_task(task_id);
}

int os_signal_wait(uint32_t key, uint32_t timeout_ms)
{
    OsTaskHandle task = g_os.current_task;
    int status = os_begin_task_wait(task, OS_TASK_WAIT_SIGNAL, timeout_ms);

    if (status == 0)
    {
        task->wait_bits = key;
    }
    return status;
}

void os_signal_wake(uint32_t key)
{
    OsTaskHandle task = NULL;
    uint8_t woke = 0U;

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task->state == OS_TASK_WAITING && task->wait_type == OS_TASK_WAIT_SIGNAL && task->wait_bits == key)
        {
            os_complete_task_wait(task, 0, 0U);
            woke = 1U;
        }
    }
    if (woke)
    {
        os_recalculate_task_counters();
    }
}

int os_host_wait_begin(uint32_t* result_slot)
{
    return os_import_wait_begin(result_slot);
}

int os_host_wait_end(void)
{
    return os_import_wait_end(0U);
}

uint8_t os_time_reached(uint32_t now, uint32_t target)
{
    return ((int32_t)(now - target) >= 0) ? 1U : 0U;
}

/* ---------------------------------------------------------------------------
 * Support for the guest ABI layer (abi.c): guest calls, object names and
 * references, counting timers and waiting for any of several objects.
 * ------------------------------------------------------------------------ */

/*
 * An import that may block names its result slot first. Some waits clear the
 * previous wait state when they start, so the slot is attached again once
 * the import knows whether the task blocks.
 */
int os_import_wait_begin(uint32_t* raw_return)
{
    int status = os_prepare_wait_return(g_os.current_task, raw_return);

    g_os.import_return_slot = status == 0 ? raw_return : NULL;
    return status;
}

int os_import_wait_end(uint8_t abi)
{
    OsTaskHandle task = g_os.current_task;
    uint32_t* slot = g_os.import_return_slot;

    g_os.import_return_slot = NULL;
    if (task != NULL && task->state == OS_TASK_WAITING && task->wait_type != OS_TASK_WAIT_NONE && slot != NULL &&
        os_prepare_wait_return(task, slot) == 0)
    {
        if (abi)
        {
            /* The wakeup writes the value or a negative ABI error. */
            task->wait_return_kind = OS_WAIT_RETURN_ABI;
        }
        /* Fuel is 0: the program stops when the import returns. */
        return 0;
    }
    os_clear_wait_return(task);
    return 0;
}

uint64_t os_time_ms64(void)
{
    return g_os.tick_ms_extended;
}

/* The task to wake of those waiting so on object: the highest priority, then the one waiting longest. */
OsTaskHandle os_select_waiter(OsTaskWaitType wait_type, const void* object)
{
    OsTaskHandle task = NULL;
    OsTaskHandle selected = NULL;

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task->state == OS_TASK_WAITING &&
            task->wait_type == wait_type &&
            task->wait_object.any == object &&
            (selected == NULL ||
             task->priority > selected->priority ||
             (task->priority == selected->priority &&
              task->wait_sequence < selected->wait_sequence)))
        {
            selected = task;
        }
    }

    return selected;
}

/* ---- As parts (wm.h, WmPart) ------------------------------------------------------------------------------- */

/* Listed to os_init, or attached after it: os_init would drop it, from inside the attach that sets it. */
static int os_clock_attach(WmEngine* engine, const WmPart* part)
{
    (void)engine;
    if (!g_os.initialized)
    {
        return OS_FAIL(NOT_STARTED);
    }
    return os_part_result(os_clock_port_set((const OsClockPort*)part));
}

/* Only the port this part set: one attached since stays. */
static int os_clock_detach(WmEngine* engine, const WmPart* part)
{
    (void)engine;
    if (os_ports.clock == (const OsClockPort*)part)
    {
        os_clock_port_clear();
    }
    return 0;
}

const WmPartKind os_clock_port = {.name = "clock port", .attach = os_clock_attach, .detach = os_clock_detach,
                                  .default_engine = 1};

/* Software timers: one-shot or periodic; at expiry they notify a task or count (os_process_timers). */
#include "os_kernel.h"

#define WR_TIMER_PERIODIC 1U

static OsTimerHandle os_timer_allocate(void);

OsStatus os_timer_create(
    OsTimerHandle* out_timer,
    uint32_t period_ms,
    uint8_t auto_reload,
    OsTaskHandle target_task,
    uint32_t notify_value,
    OsNotifyAction notify_action
)
{
    OsTimerHandle timer = NULL;

    if (out_timer == NULL || period_ms == 0U || period_ms > (uint32_t)INT32_MAX ||
        target_task == NULL ||
        notify_action < OS_NOTIFY_NO_ACTION ||
        notify_action > OS_NOTIFY_SET_VALUE_WITHOUT_OVERWRITE)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    *out_timer = NULL;

    if (!os_task_is_in_list(target_task))
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    if (os_task_is_dead(target_task))
    {
        return OS_STATUS_TASK_DEAD;
    }

    timer = os_timer_allocate();
    if (timer == NULL)
    {
        return OS_STATUS_OUT_OF_MEMORY;
    }
    timer->period_ms = period_ms;
    timer->target_task = target_task;
    timer->notify_value = notify_value;
    timer->notify_action = notify_action;
    timer->auto_reload = auto_reload ? 1U : 0U;
    os_kind_add(&os_timer_kind);
    os_object_add(OS_OBJECT_TIMER, &timer->object);
    ++g_os.timer_count;
    *out_timer = timer;
    return OS_STATUS_OK;
}

void os_timer_delete(OsTimerHandle timer)
{
    if (!os_object_exists(OS_OBJECT_TIMER, timer))
    {
        return;
    }

    os_object_remove(OS_OBJECT_TIMER, &timer->object);
    os_object_free(&timer->object);
    if (g_os.timer_count > 0U)
    {
        --g_os.timer_count;
    }
    os_clock_rearm();
}

uint32_t os_timer_get_id(OsTimerHandle timer)
{
    return os_object_exists(OS_OBJECT_TIMER, timer) ? timer->object.id : 0U;
}

OsTimerHandle os_timer_find_by_id(uint32_t timer_id)
{
    return (OsTimerHandle)os_object_get(OS_OBJECT_TIMER, timer_id);
}

OsStatus os_timer_start(OsTimerHandle timer)
{
    OsStatus status = OS_STATUS_OK;

    if (timer == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_object_exists(OS_OBJECT_TIMER, timer))
    {
        return OS_STATUS_TIMER_NOT_FOUND;
    }

    status = os_sync_clock_before_deadline();
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    if (!os_object_exists(OS_OBJECT_TIMER, timer))
    {
        return OS_STATUS_TIMER_NOT_FOUND;
    }

    timer->expiry_tick_ms = g_os.tick_ms + timer->period_ms;
    timer->active = 1U;
    os_clock_rearm();
    return OS_STATUS_OK;
}

OsStatus os_timer_stop(OsTimerHandle timer)
{
    if (timer == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_object_exists(OS_OBJECT_TIMER, timer))
    {
        return OS_STATUS_TIMER_NOT_FOUND;
    }

    timer->active = 0U;
    timer->expiry_tick_ms = 0U;
    os_clock_rearm();
    return OS_STATUS_OK;
}

OsStatus os_timer_reset(OsTimerHandle timer)
{
    return os_timer_start(timer);
}

OsStatus os_timer_change_period(OsTimerHandle timer, uint32_t period_ms)
{
    OsStatus status = OS_STATUS_OK;

    if (timer == NULL || period_ms == 0U || period_ms > (uint32_t)INT32_MAX)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_object_exists(OS_OBJECT_TIMER, timer))
    {
        return OS_STATUS_TIMER_NOT_FOUND;
    }

    status = os_sync_clock_before_deadline();
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    if (!os_object_exists(OS_OBJECT_TIMER, timer))
    {
        return OS_STATUS_TIMER_NOT_FOUND;
    }

    timer->period_ms = period_ms;
    timer->expiry_tick_ms = g_os.tick_ms + period_ms;
    timer->active = 1U;
    os_clock_rearm();
    return OS_STATUS_OK;
}

uint8_t os_timer_is_active(OsTimerHandle timer)
{
    return os_object_exists(OS_OBJECT_TIMER, timer) ? timer->active : 0U;
}

uint32_t os_timer_get_period_ms(OsTimerHandle timer)
{
    return os_object_exists(OS_OBJECT_TIMER, timer) ? timer->period_ms : 0U;
}

uint32_t os_get_timer_count(void)
{
    return g_os.timer_count;
}

static OsTimerHandle os_timer_allocate(void)
{
    return (OsTimerHandle)calloc(1U, sizeof(struct OsTimer));
}

void os_timer_free_all(void)
{
    os_objects_free(OS_OBJECT_TIMER, os_object_free);
}

static void os_timer_delete_for_task(OsTaskHandle task)
{
    OsTimerHandle timer = (OsTimerHandle)OS_OBJECTS(OS_OBJECT_TIMER);

    while (timer != NULL)
    {
        OsTimerHandle next = (OsTimerHandle)timer->object.next;

        if (timer->target_task == task)
        {
            os_object_remove(OS_OBJECT_TIMER, &timer->object);
            os_object_free(&timer->object);
            if (g_os.timer_count > 0U)
            {
                --g_os.timer_count;
            }
        }

        timer = next;
    }

    os_clock_rearm();
}

static void os_process_timers(void)
{
    OsTimerHandle timer = (OsTimerHandle)OS_OBJECTS(OS_OBJECT_TIMER);

    while (timer != NULL)
    {
        OsTimerHandle next = (OsTimerHandle)timer->object.next;

        if (!timer->counting &&
            (!os_task_is_in_list(timer->target_task) || os_task_is_dead(timer->target_task)))
        {
            os_object_remove(OS_OBJECT_TIMER, &timer->object);
            os_object_free(&timer->object);
            if (g_os.timer_count > 0U)
            {
                --g_os.timer_count;
            }
            timer = next;
            continue;
        }

        if (timer->active &&
            os_time_reached(g_os.tick_ms, timer->expiry_tick_ms))
        {
            if (timer->auto_reload)
            {
                uint32_t elapsed_ms = g_os.tick_ms - timer->expiry_tick_ms;
                uint32_t elapsed_periods = elapsed_ms / timer->period_ms + 1U;
                timer->expiry_tick_ms += elapsed_periods * timer->period_ms;
            }
            else
            {
                timer->active = 0U;
                timer->expiry_tick_ms = 0U;
            }

            if (timer->counting)
            {
                if (timer->expirations < UINT32_MAX)
                {
                    ++timer->expirations;
                }
                os_wake_any_waiters();
            }
            else
            {
                (void)os_task_notify(
                    timer->target_task,
                    timer->notify_value,
                    timer->notify_action
                );
            }
        }

        timer = next;
    }
}

OsStatus os_timer_create_counting(OsTimerHandle* out_timer, uint32_t period_ms, uint8_t auto_reload)
{
    OsTimerHandle timer = NULL;

    if (out_timer == NULL || period_ms == 0U || period_ms > (uint32_t)INT32_MAX)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    *out_timer = NULL;

    timer = os_timer_allocate();
    if (timer == NULL)
    {
        return OS_STATUS_OUT_OF_MEMORY;
    }
    timer->period_ms = period_ms;
    timer->auto_reload = auto_reload ? 1U : 0U;
    timer->counting = 1U;
    os_kind_add(&os_timer_kind);
    os_object_add(OS_OBJECT_TIMER, &timer->object);
    ++g_os.timer_count;
    *out_timer = timer;
    return OS_STATUS_OK;
}

uint32_t os_timer_take_expirations(OsTimerHandle timer)
{
    uint32_t expirations = 0U;

    if (!os_object_exists(OS_OBJECT_TIMER, timer))
    {
        return 0U;
    }
    expirations = timer->expirations;
    timer->expirations = 0U;
    return expirations;
}

/* ---- The timer interface for programs ---------------------------------------------------------------------- */

static OsTimerHandle os_abi_timer(int32_t handle)
{
    OsAbiHandle* entry = os_abi_handle_get(handle, OS_OBJECT_TIMER);
    return entry != NULL ? os_timer_find_by_id(entry->id) : NULL;
}

static OS_HOST_FUNCTION(os_abi_timer_create)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(uint32_t, period_ms);
    OS_HOST_ARG(uint32_t, flags);
    OsTimerHandle timer = NULL;
    OsStatus status = OS_STATUS_OK;
    OS_ABI_UNUSED();

    if ((flags & ~WR_TIMER_PERIODIC) != 0U)
    {
        OS_HOST_RETURN(-WR_EINVAL);
    }
    status = os_timer_create_counting(&timer, period_ms, (flags & WR_TIMER_PERIODIC) != 0U);
    if (status != OS_STATUS_OK)
    {
        OS_HOST_RETURN(hw_abi_error(status));
    }
    OS_HOST_RETURN(os_abi_adopt(OS_OBJECT_TIMER, os_timer_get_id(timer), NULL, 0U));
}

static OS_HOST_FUNCTION(os_abi_timer_start)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(int32_t, handle);
    OsTimerHandle timer = os_abi_timer(handle);
    OS_ABI_UNUSED();

    OS_HOST_RETURN(timer != NULL ? hw_abi_error(os_timer_start(timer)) : -WR_EBADH);
}

static OS_HOST_FUNCTION(os_abi_timer_stop)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(int32_t, handle);
    OsTimerHandle timer = os_abi_timer(handle);
    OS_ABI_UNUSED();

    OS_HOST_RETURN(timer != NULL ? hw_abi_error(os_timer_stop(timer)) : -WR_EBADH);
}

static OS_HOST_FUNCTION(os_abi_timer_set_period)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(int32_t, handle);
    OS_HOST_ARG(uint32_t, period_ms);
    OsTimerHandle timer = os_abi_timer(handle);
    OS_ABI_UNUSED();

    OS_HOST_RETURN(timer != NULL ? hw_abi_error(os_timer_change_period(timer, period_ms)) : -WR_EBADH);
}

static OS_HOST_FUNCTION(os_abi_timer_read)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(int32_t, handle);
    OsTimerHandle timer = os_abi_timer(handle);
    uint32_t expirations = 0U;
    OS_ABI_UNUSED();

    if (timer == NULL)
    {
        OS_HOST_RETURN(-WR_EBADH);
    }
    expirations = os_timer_take_expirations(timer);
    OS_HOST_RETURN((int32_t)(expirations > 0x7FFFFFFFU ? 0x7FFFFFFFU : expirations));
}

static const OsAbiCall g_timer_calls[] =
{
    { "create", "i(ii)", os_abi_timer_create, 0U },
    { "start", "i(i)", os_abi_timer_start, 0U },
    { "stop", "i(i)", os_abi_timer_stop, 0U },
    { "set-period", "i(ii)", os_abi_timer_set_period, 0U },
    { "read", "i(i)", os_abi_timer_read, 0U },
};

static void os_timer_remove(OsObject* object)
{
    os_timer_delete((OsTimerHandle)object);
}

static uint8_t os_timer_ready(const OsObject* object)
{
    return ((const struct OsTimer*)object)->expirations > 0U;
}

/* Whether a timer is aimed at the task: a snapshot of it waits. */
static uint8_t os_timer_holds(OsTaskHandle task)
{
    OsTimerHandle timer = NULL;

    for (OS_EACH(timer, OS_OBJECT_TIMER))
    {
        if (timer->target_task == task)
        {
            return 1U;
        }
    }
    return 0U;
}

const OsObjectKind os_timer_kind = {
    {"timers", os_objects_attach, NULL}, OS_OBJECT_TIMER, {"timer", g_timer_calls, (uint32_t)(sizeof(g_timer_calls) / sizeof(g_timer_calls[0]))},
    os_object_free, os_timer_remove, os_timer_ready, NULL, os_timer_delete_for_task, os_timer_holds, os_process_timers, NULL,
};
const WmPart os_timers = &os_timer_kind.part_kind;

/* Software timers: one-shot or periodic; at expiry they notify a task or count (os_process_timers). */
#include "os_kernel.h"

static OsTimerHandle os_timer_allocate(void);
static void os_timer_free(OsTimerHandle timer);
static void os_timer_list_insert(OsTimerHandle timer);
static void os_timer_list_remove(OsTimerHandle timer);
static int os_timer_is_in_list(OsTimerHandle timer);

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

    timer->id = g_os.next_timer_id++;
    timer->period_ms = period_ms;
    timer->target_task = target_task;
    timer->notify_value = notify_value;
    timer->notify_action = notify_action;
    timer->auto_reload = auto_reload ? 1U : 0U;
    os_timer_list_insert(timer);
    ++g_os.timer_count;
    *out_timer = timer;
    return OS_STATUS_OK;
}

void os_timer_delete(OsTimerHandle timer)
{
    if (!os_timer_is_in_list(timer))
    {
        return;
    }

    os_timer_list_remove(timer);
    os_timer_free(timer);
    if (g_os.timer_count > 0U)
    {
        --g_os.timer_count;
    }
    os_clock_rearm();
}

uint32_t os_timer_get_id(OsTimerHandle timer)
{
    return os_timer_is_in_list(timer) ? timer->id : 0U;
}

OsTimerHandle os_timer_find_by_id(uint32_t timer_id)
{
    OsTimerHandle timer = NULL;

    for (timer = g_os.timer_list; timer != NULL; timer = timer->next)
    {
        if (timer->id == timer_id)
        {
            return timer;
        }
    }

    return NULL;
}

OsStatus os_timer_start(OsTimerHandle timer)
{
    OsStatus status = OS_STATUS_OK;

    if (timer == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_timer_is_in_list(timer))
    {
        return OS_STATUS_TIMER_NOT_FOUND;
    }

    status = os_sync_clock_before_deadline();
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    if (!os_timer_is_in_list(timer))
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

    if (!os_timer_is_in_list(timer))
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

    if (!os_timer_is_in_list(timer))
    {
        return OS_STATUS_TIMER_NOT_FOUND;
    }

    status = os_sync_clock_before_deadline();
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    if (!os_timer_is_in_list(timer))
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
    return os_timer_is_in_list(timer) ? timer->active : 0U;
}

uint32_t os_timer_get_period_ms(OsTimerHandle timer)
{
    return os_timer_is_in_list(timer) ? timer->period_ms : 0U;
}

uint32_t os_get_timer_count(void)
{
    return g_os.timer_count;
}

static OsTimerHandle os_timer_allocate(void)
{
    return (OsTimerHandle)calloc(1U, sizeof(struct OsTimer));
}

static void os_timer_free(OsTimerHandle timer)
{
    if (timer != NULL)
    {
        free(timer->name);
    }
    free(timer);
}

static void os_timer_list_insert(OsTimerHandle timer)
{
    OsTimerHandle cursor = NULL;

    if (timer == NULL)
    {
        return;
    }

    timer->previous = NULL;
    timer->next = NULL;

    if (g_os.timer_list == NULL)
    {
        g_os.timer_list = timer;
        return;
    }

    for (cursor = g_os.timer_list; cursor->next != NULL; cursor = cursor->next)
    {
    }

    cursor->next = timer;
    timer->previous = cursor;
}

static void os_timer_list_remove(OsTimerHandle timer)
{
    if (timer == NULL)
    {
        return;
    }

    if (timer->previous != NULL)
    {
        timer->previous->next = timer->next;
    }
    else if (g_os.timer_list == timer)
    {
        g_os.timer_list = timer->next;
    }

    if (timer->next != NULL)
    {
        timer->next->previous = timer->previous;
    }

    timer->previous = NULL;
    timer->next = NULL;
}

static int os_timer_is_in_list(OsTimerHandle timer)
{
    OsTimerHandle cursor = NULL;

    for (cursor = g_os.timer_list; cursor != NULL; cursor = cursor->next)
    {
        if (cursor == timer)
        {
            return 1;
        }
    }

    return 0;
}

void os_timer_free_all(void)
{
    OsTimerHandle timer = g_os.timer_list;

    while (timer != NULL)
    {
        OsTimerHandle next = timer->next;
        os_timer_free(timer);
        timer = next;
    }

    g_os.timer_list = NULL;
    g_os.timer_count = 0U;
}

void os_timer_delete_for_task(OsTaskHandle task)
{
    OsTimerHandle timer = g_os.timer_list;

    while (timer != NULL)
    {
        OsTimerHandle next = timer->next;

        if (timer->target_task == task)
        {
            os_timer_list_remove(timer);
            os_timer_free(timer);
            if (g_os.timer_count > 0U)
            {
                --g_os.timer_count;
            }
        }

        timer = next;
    }

    os_clock_rearm();
}

void os_process_timers(void)
{
    OsTimerHandle timer = g_os.timer_list;

    while (timer != NULL)
    {
        OsTimerHandle next = timer->next;

        if (!timer->counting &&
            (!os_task_is_in_list(timer->target_task) || os_task_is_dead(timer->target_task)))
        {
            os_timer_list_remove(timer);
            os_timer_free(timer);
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
    timer->id = g_os.next_timer_id++;
    timer->period_ms = period_ms;
    timer->auto_reload = auto_reload ? 1U : 0U;
    timer->counting = 1U;
    os_timer_list_insert(timer);
    ++g_os.timer_count;
    *out_timer = timer;
    return OS_STATUS_OK;
}

uint32_t os_timer_take_expirations(OsTimerHandle timer)
{
    uint32_t expirations = 0U;

    if (!os_timer_is_in_list(timer))
    {
        return 0U;
    }
    expirations = timer->expirations;
    timer->expirations = 0U;
    return expirations;
}

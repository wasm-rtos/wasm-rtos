/* Task notifications: a value sent straight to one task, which may wait for it. */
#include "os_kernel.h"

static void os_complete_notification_wait(OsTaskHandle task);

OsStatus os_task_notify(
    OsTaskHandle task,
    uint32_t value,
    OsNotifyAction action
)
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

    if (action == OS_NOTIFY_SET_VALUE_WITHOUT_OVERWRITE &&
        task->notification_pending)
    {
        return OS_STATUS_BUSY;
    }

    switch (action)
    {
        case OS_NOTIFY_NO_ACTION:
            break;

        case OS_NOTIFY_SET_BITS:
            task->notification_value |= value;
            break;

        case OS_NOTIFY_INCREMENT:
            ++task->notification_value;
            break;

        case OS_NOTIFY_SET_VALUE_WITH_OVERWRITE:
        case OS_NOTIFY_SET_VALUE_WITHOUT_OVERWRITE:
            task->notification_value = value;
            break;

        default:
            return OS_STATUS_INVALID_ARGUMENT;
    }

    task->notification_pending = 1U;
    os_complete_notification_wait(task);
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();
    os_clock_rearm();
    return OS_STATUS_OK;
}

OsStatus os_task_notify_wait(
    uint32_t clear_on_entry,
    uint32_t clear_on_exit,
    uint32_t timeout_ms
)
{
    OsTaskHandle task = g_os.current_task;
    OsStatus status = OS_STATUS_OK;

    if (task == NULL || task->state != OS_TASK_RUNNING)
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    status = os_sync_clock_before_deadline();
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    if (task->notification_pending)
    {
        task->last_wait_value = task->notification_value;
        task->last_wait_status = OS_STATUS_OK;
        task->notification_value &= ~clear_on_exit;
        task->notification_pending = 0U;
        return OS_STATUS_OK;
    }

    task->notification_value &= ~clear_on_entry;

    if (timeout_ms == 0U)
    {
        task->last_wait_value = 0U;
        task->last_wait_status = OS_STATUS_TIMEOUT;
        return OS_STATUS_TIMEOUT;
    }

    task->notification_clear_on_exit = clear_on_exit;
    task->wait_return_kind = OS_WAIT_RETURN_STATUS;
    status = os_begin_task_wait(task, OS_TASK_WAIT_NOTIFICATION, timeout_ms);
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    return OS_STATUS_OK;
}

OsStatus os_task_notify_take(
    uint8_t clear_count_on_exit,
    uint32_t timeout_ms
)
{
    OsTaskHandle task = g_os.current_task;
    OsStatus status = OS_STATUS_OK;

    if (task == NULL || task->state != OS_TASK_RUNNING)
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    status = os_sync_clock_before_deadline();
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    if (task->notification_value > 0U)
    {
        task->last_wait_value = task->notification_value;
        task->last_wait_status = OS_STATUS_OK;
        if (clear_count_on_exit)
        {
            task->notification_value = 0U;
        }
        else
        {
            --task->notification_value;
        }
        task->notification_pending = 0U;
        return OS_STATUS_OK;
    }

    if (timeout_ms == 0U)
    {
        task->last_wait_value = 0U;
        task->last_wait_status = OS_STATUS_TIMEOUT;
        return OS_STATUS_TIMEOUT;
    }

    task->notification_take_clear_count = clear_count_on_exit ? 1U : 0U;
    task->wait_return_kind = OS_WAIT_RETURN_VALUE;
    status = os_begin_task_wait(task, OS_TASK_WAIT_NOTIFICATION_TAKE, timeout_ms);
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    return OS_STATUS_OK;
}

uint32_t os_task_get_notification_value(OsTaskHandle task)
{
    if (!os_task_is_in_list(task))
    {
        return 0U;
    }

    return task->notification_value;
}

uint8_t os_task_is_notification_pending(OsTaskHandle task)
{
    if (!os_task_is_in_list(task))
    {
        return 0U;
    }

    return task->notification_pending;
}

static void os_complete_notification_wait(OsTaskHandle task)
{
    uint32_t value = 0U;

    if (task == NULL || task->state != OS_TASK_WAITING)
    {
        return;
    }

    if (task->wait_type == OS_TASK_WAIT_NOTIFICATION &&
        task->notification_pending)
    {
        value = task->notification_value;
        task->notification_value &= ~task->notification_clear_on_exit;
        task->notification_pending = 0U;
        os_complete_task_wait(task, OS_STATUS_OK, value);
    }
    else if (task->wait_type == OS_TASK_WAIT_NOTIFICATION_TAKE &&
             task->notification_value > 0U)
    {
        value = task->notification_value;
        if (task->notification_take_clear_count)
        {
            task->notification_value = 0U;
        }
        else
        {
            --task->notification_value;
        }
        task->notification_pending = 0U;
        os_complete_task_wait(task, OS_STATUS_OK, value);
    }
}

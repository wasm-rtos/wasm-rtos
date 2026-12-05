/* Mutexes: one owner at a time, its priority raised to its waiters', released when the owner dies. */
#include "os_kernel.h"

static OsMutexHandle os_mutex_allocate(void);
static void os_mutex_free(OsMutexHandle mutex);
static void os_mutex_list_insert(OsMutexHandle mutex);
static void os_mutex_list_remove(OsMutexHandle mutex);
static int os_mutex_is_in_list(OsMutexHandle mutex);

OsStatus os_mutex_create(OsMutexHandle* out_mutex)
{
    OsMutexHandle mutex = NULL;

    if (out_mutex == NULL)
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

    *out_mutex = NULL;
    mutex = os_mutex_allocate();
    if (mutex == NULL)
    {
        return OS_STATUS_OUT_OF_MEMORY;
    }

    mutex->id = g_os.next_mutex_id++;
    os_mutex_list_insert(mutex);
    *out_mutex = mutex;
    return OS_STATUS_OK;
}

void os_mutex_delete(OsMutexHandle mutex)
{
    OsTaskHandle task = NULL;

    if (mutex == NULL || !os_mutex_is_in_list(mutex))
    {
        return;
    }

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task->wait_type == OS_TASK_WAIT_MUTEX &&
            task->wait_object.mutex == mutex)
        {
            os_complete_task_wait(task, OS_STATUS_MUTEX_NOT_FOUND, 0U);
        }
    }

    mutex->owner = NULL;
    os_mutex_list_remove(mutex);
    os_mutex_free(mutex);
    os_recompute_task_priorities();
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();
}

uint32_t os_mutex_get_id(OsMutexHandle mutex)
{
    if (mutex == NULL || !os_mutex_is_in_list(mutex))
    {
        return 0U;
    }

    return mutex->id;
}

OsMutexHandle os_mutex_find_by_id(uint32_t mutex_id)
{
    OsMutexHandle mutex = NULL;

    if (mutex_id == 0U)
    {
        return NULL;
    }

    for (mutex = g_os.mutex_list; mutex != NULL; mutex = mutex->next)
    {
        if (mutex->id == mutex_id)
        {
            return mutex;
        }
    }

    return NULL;
}

OsStatus os_mutex_lock(OsMutexHandle mutex, uint32_t timeout_ms)
{
    OsTaskHandle task = g_os.current_task;
    OsStatus status = OS_STATUS_OK;

    if (mutex == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_mutex_is_in_list(mutex))
    {
        return OS_STATUS_MUTEX_NOT_FOUND;
    }

    if (task == NULL || task->state != OS_TASK_RUNNING)
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    if (mutex->owner == NULL)
    {
        mutex->owner = task;
        task->last_wait_status = OS_STATUS_OK;
        task->last_wait_value = 0U;
        return OS_STATUS_OK;
    }

    if (mutex->owner == task)
    {
        return OS_STATUS_BUSY;
    }

    if (timeout_ms == 0U)
    {
        task->last_wait_status = OS_STATUS_TIMEOUT;
        task->last_wait_value = 0U;
        return OS_STATUS_TIMEOUT;
    }

    status = os_sync_clock_before_deadline();
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    task->wait_object.mutex = mutex;
    task->wait_return_kind = OS_WAIT_RETURN_STATUS;
    status = os_begin_task_wait(task, OS_TASK_WAIT_MUTEX, timeout_ms);
    if (status != OS_STATUS_OK)
    {
        task->wait_object.mutex = NULL;
        return status;
    }

    os_recompute_task_priorities();
    return OS_STATUS_OK;
}

OsStatus os_mutex_unlock(OsMutexHandle mutex)
{
    OsTaskHandle task = g_os.current_task;
    OsTaskHandle waiter = NULL;

    if (mutex == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_mutex_is_in_list(mutex))
    {
        return OS_STATUS_MUTEX_NOT_FOUND;
    }

    if (task == NULL || mutex->owner != task)
    {
        return OS_STATUS_NOT_OWNER;
    }

    waiter = os_select_waiter(OS_TASK_WAIT_MUTEX, mutex);
    mutex->owner = waiter;
    if (waiter != NULL)
    {
        os_complete_task_wait(waiter, OS_STATUS_OK, 0U);
    }

    os_recompute_task_priorities();
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();
    return OS_STATUS_OK;
}

OsTaskHandle os_mutex_get_owner(OsMutexHandle mutex)
{
    if (mutex == NULL || !os_mutex_is_in_list(mutex))
    {
        return NULL;
    }

    return mutex->owner;
}

static OsMutexHandle os_mutex_allocate(void)
{
    return (OsMutexHandle)calloc(1U, sizeof(struct OsMutex));
}

static void os_mutex_free(OsMutexHandle mutex)
{
    if (mutex != NULL)
    {
        free(mutex->name);
    }
    free(mutex);
}

static void os_mutex_list_insert(OsMutexHandle mutex)
{
    OsMutexHandle cursor = NULL;

    if (mutex == NULL)
    {
        return;
    }

    mutex->previous = NULL;
    mutex->next = NULL;

    if (g_os.mutex_list == NULL)
    {
        g_os.mutex_list = mutex;
        return;
    }

    for (cursor = g_os.mutex_list; cursor->next != NULL; cursor = cursor->next)
    {
    }

    cursor->next = mutex;
    mutex->previous = cursor;
}

static void os_mutex_list_remove(OsMutexHandle mutex)
{
    if (mutex == NULL)
    {
        return;
    }

    if (mutex->previous != NULL)
    {
        mutex->previous->next = mutex->next;
    }
    else if (g_os.mutex_list == mutex)
    {
        g_os.mutex_list = mutex->next;
    }

    if (mutex->next != NULL)
    {
        mutex->next->previous = mutex->previous;
    }

    mutex->previous = NULL;
    mutex->next = NULL;
}

static int os_mutex_is_in_list(OsMutexHandle mutex)
{
    OsMutexHandle cursor = NULL;

    for (cursor = g_os.mutex_list; cursor != NULL; cursor = cursor->next)
    {
        if (cursor == mutex)
        {
            return 1;
        }
    }

    return 0;
}

void os_mutex_free_all(void)
{
    OsMutexHandle mutex = g_os.mutex_list;

    while (mutex != NULL)
    {
        OsMutexHandle next = mutex->next;
        os_mutex_free(mutex);
        mutex = next;
    }

    g_os.mutex_list = NULL;
}

void os_recompute_task_priorities(void)
{
    OsTaskHandle task = NULL;
    uint32_t pass = 0U;
    uint8_t changed = 0U;

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task->state != OS_TASK_DEAD)
        {
            task->priority = task->base_priority;
        }
    }

    do
    {
        changed = 0U;
        for (task = g_os.task_list; task != NULL; task = task->next)
        {
            OsMutexHandle mutex = NULL;
            OsTaskHandle owner = NULL;

            if (task->state == OS_TASK_DEAD ||
                task->wait_type != OS_TASK_WAIT_MUTEX)
            {
                continue;
            }

            mutex = task->wait_object.mutex;
            owner = mutex != NULL && os_mutex_is_in_list(mutex)
                ? mutex->owner
                : NULL;
            if (owner != NULL && owner->state != OS_TASK_DEAD &&
                task->priority > owner->priority)
            {
                owner->priority = task->priority;
                changed = 1U;
            }
        }
        ++pass;
    } while (changed && pass < g_os.task_count);
}

void os_release_task_mutexes(OsTaskHandle task)
{
    OsMutexHandle mutex = NULL;

    if (task == NULL)
    {
        return;
    }

    for (mutex = g_os.mutex_list; mutex != NULL; mutex = mutex->next)
    {
        if (mutex->owner == task)
        {
            OsTaskHandle waiter = os_select_waiter(OS_TASK_WAIT_MUTEX, mutex);
            mutex->owner = waiter;
            if (waiter != NULL)
            {
                os_complete_task_wait(waiter, OS_STATUS_OK, 0U);
            }
        }
    }

    os_recompute_task_priorities();
    os_preempt_for_higher_priority_ready_task();
}

OsStatus os_mutex_set_name(OsMutexHandle mutex, const char* name)
{
    return os_object_set_name(OS_OBJECT_MUTEX, os_mutex_get_id(mutex), name);
}

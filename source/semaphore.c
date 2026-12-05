/* Semaphores: a count taken and given, up to its maximum. */
#include "os_kernel.h"

static OsSemaphoreHandle os_semaphore_allocate(void);
static void os_semaphore_free(OsSemaphoreHandle semaphore);
static void os_semaphore_list_insert(OsSemaphoreHandle semaphore);
static void os_semaphore_list_remove(OsSemaphoreHandle semaphore);
static int os_semaphore_is_in_list(OsSemaphoreHandle semaphore);

OsStatus os_semaphore_create(
    OsSemaphoreHandle* out_semaphore,
    uint32_t max_count,
    uint32_t initial_count
)
{
    OsSemaphoreHandle semaphore = NULL;

    if (out_semaphore == NULL || max_count == 0U || initial_count > max_count)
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

    *out_semaphore = NULL;
    semaphore = os_semaphore_allocate();
    if (semaphore == NULL)
    {
        return OS_STATUS_OUT_OF_MEMORY;
    }

    semaphore->id = g_os.next_semaphore_id++;
    semaphore->max_count = max_count;
    semaphore->count = initial_count;
    os_semaphore_list_insert(semaphore);
    *out_semaphore = semaphore;
    return OS_STATUS_OK;
}

void os_semaphore_delete(OsSemaphoreHandle semaphore)
{
    OsTaskHandle task = NULL;

    if (semaphore == NULL || !os_semaphore_is_in_list(semaphore))
    {
        return;
    }

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task->wait_type == OS_TASK_WAIT_SEMAPHORE &&
            task->wait_object.semaphore == semaphore)
        {
            os_complete_task_wait(task, OS_STATUS_SEMAPHORE_NOT_FOUND, 0U);
        }
    }

    os_semaphore_list_remove(semaphore);
    os_semaphore_free(semaphore);
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();
}

uint32_t os_semaphore_get_id(OsSemaphoreHandle semaphore)
{
    if (semaphore == NULL || !os_semaphore_is_in_list(semaphore))
    {
        return 0U;
    }

    return semaphore->id;
}

OsSemaphoreHandle os_semaphore_find_by_id(uint32_t semaphore_id)
{
    OsSemaphoreHandle semaphore = NULL;

    if (semaphore_id == 0U)
    {
        return NULL;
    }

    for (semaphore = g_os.semaphore_list;
         semaphore != NULL;
         semaphore = semaphore->next)
    {
        if (semaphore->id == semaphore_id)
        {
            return semaphore;
        }
    }

    return NULL;
}

OsStatus os_semaphore_take(OsSemaphoreHandle semaphore, uint32_t timeout_ms)
{
    OsTaskHandle task = g_os.current_task;
    OsStatus status = OS_STATUS_OK;

    if (semaphore == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_semaphore_is_in_list(semaphore))
    {
        return OS_STATUS_SEMAPHORE_NOT_FOUND;
    }

    if (task == NULL || task->state != OS_TASK_RUNNING)
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    if (semaphore->count > 0U)
    {
        --semaphore->count;
        task->last_wait_status = OS_STATUS_OK;
        task->last_wait_value = 0U;
        return OS_STATUS_OK;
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

    task->wait_object.semaphore = semaphore;
    task->wait_return_kind = OS_WAIT_RETURN_STATUS;
    status = os_begin_task_wait(task, OS_TASK_WAIT_SEMAPHORE, timeout_ms);
    if (status != OS_STATUS_OK)
    {
        task->wait_object.semaphore = NULL;
        return status;
    }

    return OS_STATUS_OK;
}

OsStatus os_semaphore_give(OsSemaphoreHandle semaphore)
{
    OsTaskHandle waiter = NULL;

    if (semaphore == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_semaphore_is_in_list(semaphore))
    {
        return OS_STATUS_SEMAPHORE_NOT_FOUND;
    }

    waiter = os_select_waiter(OS_TASK_WAIT_SEMAPHORE, semaphore);
    if (waiter != NULL)
    {
        os_complete_task_wait(waiter, OS_STATUS_OK, 0U);
        os_recalculate_task_counters();
        os_preempt_for_higher_priority_ready_task();
        return OS_STATUS_OK;
    }

    if (semaphore->count >= semaphore->max_count)
    {
        return OS_STATUS_SEMAPHORE_FULL;
    }

    ++semaphore->count;
    os_wake_any_waiters();
    return OS_STATUS_OK;
}

uint32_t os_semaphore_get_count(OsSemaphoreHandle semaphore)
{
    if (semaphore == NULL || !os_semaphore_is_in_list(semaphore))
    {
        return 0U;
    }

    return semaphore->count;
}

uint32_t os_semaphore_get_max_count(OsSemaphoreHandle semaphore)
{
    if (semaphore == NULL || !os_semaphore_is_in_list(semaphore))
    {
        return 0U;
    }

    return semaphore->max_count;
}

static OsSemaphoreHandle os_semaphore_allocate(void)
{
    return (OsSemaphoreHandle)calloc(1U, sizeof(struct OsSemaphore));
}

static void os_semaphore_free(OsSemaphoreHandle semaphore)
{
    if (semaphore != NULL)
    {
        free(semaphore->name);
    }
    free(semaphore);
}

static void os_semaphore_list_insert(OsSemaphoreHandle semaphore)
{
    OsSemaphoreHandle cursor = NULL;

    if (semaphore == NULL)
    {
        return;
    }

    semaphore->previous = NULL;
    semaphore->next = NULL;

    if (g_os.semaphore_list == NULL)
    {
        g_os.semaphore_list = semaphore;
        return;
    }

    for (cursor = g_os.semaphore_list;
         cursor->next != NULL;
         cursor = cursor->next)
    {
    }

    cursor->next = semaphore;
    semaphore->previous = cursor;
}

static void os_semaphore_list_remove(OsSemaphoreHandle semaphore)
{
    if (semaphore == NULL)
    {
        return;
    }

    if (semaphore->previous != NULL)
    {
        semaphore->previous->next = semaphore->next;
    }
    else if (g_os.semaphore_list == semaphore)
    {
        g_os.semaphore_list = semaphore->next;
    }

    if (semaphore->next != NULL)
    {
        semaphore->next->previous = semaphore->previous;
    }

    semaphore->previous = NULL;
    semaphore->next = NULL;
}

static int os_semaphore_is_in_list(OsSemaphoreHandle semaphore)
{
    OsSemaphoreHandle cursor = NULL;

    for (cursor = g_os.semaphore_list; cursor != NULL; cursor = cursor->next)
    {
        if (cursor == semaphore)
        {
            return 1;
        }
    }

    return 0;
}

void os_semaphore_free_all(void)
{
    OsSemaphoreHandle semaphore = g_os.semaphore_list;

    while (semaphore != NULL)
    {
        OsSemaphoreHandle next = semaphore->next;
        os_semaphore_free(semaphore);
        semaphore = next;
    }

    g_os.semaphore_list = NULL;
}

OsStatus os_semaphore_set_name(OsSemaphoreHandle semaphore, const char* name)
{
    return os_object_set_name(OS_OBJECT_SEMAPHORE, os_semaphore_get_id(semaphore), name);
}

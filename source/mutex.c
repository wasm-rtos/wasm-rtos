/* Mutexes: one owner at a time, its priority raised to its waiters', released when the owner dies. */
#include "os_kernel.h"

static OsMutexHandle os_mutex_allocate(void);

OsStatus os_mutex_create(OsMutexHandle* out_mutex)
{
    OsMutexHandle mutex = NULL;

    if (out_mutex == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!g_os.initialized)
    {
        OsStatus status = os_init(NULL, 0U);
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
    os_kind_add(&os_mutex_kind);
    os_object_add(OS_OBJECT_MUTEX, &mutex->object);
    *out_mutex = mutex;
    return OS_STATUS_OK;
}

void os_mutex_delete(OsMutexHandle mutex)
{
    OsTaskHandle task = NULL;

    if (!os_object_exists(OS_OBJECT_MUTEX, mutex))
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
    os_object_remove(OS_OBJECT_MUTEX, &mutex->object);
    os_object_free(&mutex->object);
    os_task_priorities();
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();
}

uint32_t os_mutex_get_id(OsMutexHandle mutex)
{
    if (!os_object_exists(OS_OBJECT_MUTEX, mutex))
    {
        return 0U;
    }

    return mutex->object.id;
}

OsMutexHandle os_mutex_find_by_id(uint32_t mutex_id)
{
    return (OsMutexHandle)os_object_get(OS_OBJECT_MUTEX, mutex_id);
}

OsStatus os_mutex_lock(OsMutexHandle mutex, uint32_t timeout_ms)
{
    OsTaskHandle task = g_os.current_task;
    OsStatus status = OS_STATUS_OK;

    if (mutex == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_object_exists(OS_OBJECT_MUTEX, mutex))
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

    os_task_priorities();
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

    if (!os_object_exists(OS_OBJECT_MUTEX, mutex))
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

    os_task_priorities();
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();
    return OS_STATUS_OK;
}

OsTaskHandle os_mutex_get_owner(OsMutexHandle mutex)
{
    if (!os_object_exists(OS_OBJECT_MUTEX, mutex))
    {
        return NULL;
    }

    return mutex->owner;
}

static OsMutexHandle os_mutex_allocate(void)
{
    return (OsMutexHandle)calloc(1U, sizeof(struct OsMutex));
}

void os_mutex_free_all(void)
{
    os_objects_free(OS_OBJECT_MUTEX, os_object_free);
}

/* Owners of mutexes inherit the priority of tasks waiting for them, along chains (os_task_priorities). */
static void os_mutex_inherit(void)
{
    OsTaskHandle task = NULL;
    uint32_t pass = 0U;
    uint8_t changed = 0U;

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
            owner = mutex != NULL && os_object_exists(OS_OBJECT_MUTEX, mutex)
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

static void os_release_task_mutexes(OsTaskHandle task)
{
    OsMutexHandle mutex = NULL;

    if (task == NULL)
    {
        return;
    }

    for (OS_EACH(mutex, OS_OBJECT_MUTEX))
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

    os_task_priorities();
    os_preempt_for_higher_priority_ready_task();
}

OsStatus os_mutex_set_name(OsMutexHandle mutex, const char* name)
{
    return os_object_set_name(OS_OBJECT_MUTEX, os_mutex_get_id(mutex), name);
}

/* ---- The sync interface for programs ---------------------------------------------------------------------- */

static OS_HOST_FUNCTION(os_abi_mutex_create)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(uint32_t, name_address);
    OS_HOST_ARG(uint32_t, name_length);
    const char* name = NULL;
    char name_storage[HW_ABI_NAME_MAX];
    OsMutexHandle mutex = NULL;
    uint32_t id = 0U;
    int32_t result = hw_abi_read_name(name_address, name_length, name_storage, &name);
    OsStatus status = OS_STATUS_OK;
    OS_ABI_UNUSED();

    if (result < 0)
    {
        OS_HOST_RETURN(result);
    }
    if (os_abi_open_named(OS_OBJECT_MUTEX, name, name_length, &id))
    {
        OS_HOST_RETURN(os_abi_handle_or_release(OS_OBJECT_MUTEX, id));
    }
    status = os_mutex_create(&mutex);
    if (status != OS_STATUS_OK)
    {
        OS_HOST_RETURN(hw_abi_error(status));
    }
    OS_HOST_RETURN(os_abi_adopt(OS_OBJECT_MUTEX, os_mutex_get_id(mutex), name, name_length));
}

static OS_HOST_FUNCTION(os_abi_mutex_lock)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(int32_t, handle);
    OS_HOST_ARG(uint32_t, timeout_ms);
    OsAbiHandle* entry = os_abi_handle_get(handle, OS_OBJECT_MUTEX);
    OsStatus status = OS_STATUS_OK;
    OS_ABI_UNUSED();

    if (entry == NULL)
    {
        OS_HOST_RETURN(-WR_EBADH);
    }
    if (os_guest_begin((uint32_t*)raw_return) != OS_STATUS_OK)
    {
        OS_HOST_RETURN(-WR_EFAULT);
    }
    status = os_mutex_lock(os_mutex_find_by_id(entry->id), timeout_ms);
    *raw_return = hw_abi_error(status);
    return os_guest_end();
}

static OS_HOST_FUNCTION(os_abi_mutex_unlock)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(int32_t, handle);
    OsAbiHandle* entry = os_abi_handle_get(handle, OS_OBJECT_MUTEX);
    OS_ABI_UNUSED();

    if (entry == NULL)
    {
        OS_HOST_RETURN(-WR_EBADH);
    }
    OS_HOST_RETURN(hw_abi_error(os_mutex_unlock(os_mutex_find_by_id(entry->id))));
}

static const OsAbiCall g_mutex_calls[] =
{
    { "mutex-create", "i(ii)", os_abi_mutex_create, 0U },
    { "mutex-lock", "i(ii)", os_abi_mutex_lock, 0U },
    { "mutex-unlock", "i(i)", os_abi_mutex_unlock, 0U },
};

static void os_mutex_remove(OsObject* object)
{
    os_mutex_delete((OsMutexHandle)object);
}

const OsObjectKind os_mutex_kind = {
    {"mutexes", os_objects_attach, NULL}, OS_OBJECT_MUTEX, {"sync", g_mutex_calls, (uint32_t)(sizeof(g_mutex_calls) / sizeof(g_mutex_calls[0]))},
    os_object_free, os_mutex_remove, NULL, os_release_task_mutexes, NULL, NULL, NULL, os_mutex_inherit,
};
const WmPart os_mutexes = &os_mutex_kind.part_kind;

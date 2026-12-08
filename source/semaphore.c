/* Semaphores: a count taken and given, up to its maximum. */
#include "os_kernel.h"

static OsSemaphoreHandle os_semaphore_allocate(void);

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
        OsStatus status = os_init(NULL, 0U);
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
    semaphore->max_count = max_count;
    semaphore->count = initial_count;
    os_kind_add(&os_semaphore_kind);
    os_object_add(OS_OBJECT_SEMAPHORE, &semaphore->object);
    *out_semaphore = semaphore;
    return OS_STATUS_OK;
}

void os_semaphore_delete(OsSemaphoreHandle semaphore)
{
    OsTaskHandle task = NULL;

    if (!os_object_exists(OS_OBJECT_SEMAPHORE, semaphore))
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

    os_object_remove(OS_OBJECT_SEMAPHORE, &semaphore->object);
    os_object_free(&semaphore->object);
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();
}

uint32_t os_semaphore_get_id(OsSemaphoreHandle semaphore)
{
    if (!os_object_exists(OS_OBJECT_SEMAPHORE, semaphore))
    {
        return 0U;
    }

    return semaphore->object.id;
}

OsSemaphoreHandle os_semaphore_find_by_id(uint32_t semaphore_id)
{
    return (OsSemaphoreHandle)os_object_get(OS_OBJECT_SEMAPHORE, semaphore_id);
}

OsStatus os_semaphore_take(OsSemaphoreHandle semaphore, uint32_t timeout_ms)
{
    OsTaskHandle task = g_os.current_task;
    OsStatus status = OS_STATUS_OK;

    if (semaphore == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_object_exists(OS_OBJECT_SEMAPHORE, semaphore))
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

    if (!os_object_exists(OS_OBJECT_SEMAPHORE, semaphore))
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
    if (!os_object_exists(OS_OBJECT_SEMAPHORE, semaphore))
    {
        return 0U;
    }

    return semaphore->count;
}

uint32_t os_semaphore_get_max_count(OsSemaphoreHandle semaphore)
{
    if (!os_object_exists(OS_OBJECT_SEMAPHORE, semaphore))
    {
        return 0U;
    }

    return semaphore->max_count;
}

static OsSemaphoreHandle os_semaphore_allocate(void)
{
    return (OsSemaphoreHandle)calloc(1U, sizeof(struct OsSemaphore));
}

void os_semaphore_free_all(void)
{
    os_objects_free(OS_OBJECT_SEMAPHORE, os_object_free);
}

OsStatus os_semaphore_set_name(OsSemaphoreHandle semaphore, const char* name)
{
    return os_object_set_name(OS_OBJECT_SEMAPHORE, os_semaphore_get_id(semaphore), name);
}

/* ---- The sync interface for programs ---------------------------------------------------------------------- */

static OS_HOST_FUNCTION(os_abi_semaphore_create)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(uint32_t, name_address);
    OS_HOST_ARG(uint32_t, name_length);
    OS_HOST_ARG(uint32_t, max_count);
    OS_HOST_ARG(uint32_t, initial_count);
    const char* name = NULL;
    char name_storage[HW_ABI_NAME_MAX];
    OsSemaphoreHandle semaphore = NULL;
    uint32_t id = 0U;
    int32_t result = hw_abi_read_name(name_address, name_length, name_storage, &name);
    OsStatus status = OS_STATUS_OK;
    OS_ABI_UNUSED();

    if (result < 0)
    {
        OS_HOST_RETURN(result);
    }
    if (max_count == 0U || initial_count > max_count || max_count > 0x7FFFFFFFU)
    {
        OS_HOST_RETURN(-WR_EINVAL);
    }
    if (os_abi_open_named(OS_OBJECT_SEMAPHORE, name, name_length, &id))
    {
        if (os_semaphore_get_max_count(os_semaphore_find_by_id(id)) != max_count)
        {
            os_object_release(OS_OBJECT_SEMAPHORE, id);
            OS_HOST_RETURN(-WR_EMISMATCH);
        }
        OS_HOST_RETURN(os_abi_handle_or_release(OS_OBJECT_SEMAPHORE, id));
    }
    status = os_semaphore_create(&semaphore, max_count, initial_count);
    if (status != OS_STATUS_OK)
    {
        OS_HOST_RETURN(hw_abi_error(status));
    }
    OS_HOST_RETURN(os_abi_adopt(OS_OBJECT_SEMAPHORE, os_semaphore_get_id(semaphore), name, name_length));
}

static OS_HOST_FUNCTION(os_abi_semaphore_take)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(int32_t, handle);
    OS_HOST_ARG(uint32_t, timeout_ms);
    OsAbiHandle* entry = os_abi_handle_get(handle, OS_OBJECT_SEMAPHORE);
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
    status = os_semaphore_take(os_semaphore_find_by_id(entry->id), timeout_ms);
    *raw_return = hw_abi_error(status);
    return os_guest_end();
}

static OS_HOST_FUNCTION(os_abi_semaphore_give)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(int32_t, handle);
    OsAbiHandle* entry = os_abi_handle_get(handle, OS_OBJECT_SEMAPHORE);
    OS_ABI_UNUSED();

    if (entry == NULL)
    {
        OS_HOST_RETURN(-WR_EBADH);
    }
    OS_HOST_RETURN(hw_abi_error(os_semaphore_give(os_semaphore_find_by_id(entry->id))));
}

static const OsAbiCall g_semaphore_calls[] =
{
    { "semaphore-create", "i(iiii)", os_abi_semaphore_create, 0U },
    { "semaphore-take", "i(ii)", os_abi_semaphore_take, 0U },
    { "semaphore-give", "i(i)", os_abi_semaphore_give, 0U },
};

static void os_semaphore_remove(OsObject* object)
{
    os_semaphore_delete((OsSemaphoreHandle)object);
}

static uint8_t os_semaphore_ready(const OsObject* object)
{
    return ((const struct OsSemaphore*)object)->count > 0U;
}

const OsObjectKind os_semaphore_kind = {
    {"semaphores", os_objects_attach, NULL}, OS_OBJECT_SEMAPHORE, {"sync", g_semaphore_calls, (uint32_t)(sizeof(g_semaphore_calls) / sizeof(g_semaphore_calls[0]))},
    os_object_free, os_semaphore_remove, os_semaphore_ready, NULL, NULL, NULL, NULL, NULL,
};
const WmPart os_semaphores = &os_semaphore_kind.part_kind;

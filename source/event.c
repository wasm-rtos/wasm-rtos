/* Event groups: bits set and cleared; tasks wait for any or all of them. */
#include "os_kernel.h"

/* Event groups keep 24 bits so every value fits a non-negative i32. */
#define OS_ABI_EVENT_BITS 0x00FFFFFFU
#define WR_SYNC_EVENT_ALL 1U
#define WR_SYNC_EVENT_CLEAR 2U

static OsEventGroupHandle os_event_group_allocate(void);
static uint8_t os_event_group_condition_met(
    uint32_t current_bits,
    uint32_t bits_to_wait_for,
    uint8_t wait_for_all
);
static void os_event_group_wake_waiters(OsEventGroupHandle event_group);

OsStatus os_event_group_create(OsEventGroupHandle* out_event_group)
{
    OsEventGroupHandle event_group = NULL;

    if (out_event_group == NULL)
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

    *out_event_group = NULL;
    event_group = os_event_group_allocate();
    if (event_group == NULL)
    {
        return OS_STATUS_OUT_OF_MEMORY;
    }
    os_kind_add(&os_event_group_kind);
    os_object_add(OS_OBJECT_EVENT_GROUP, &event_group->object);
    *out_event_group = event_group;
    return OS_STATUS_OK;
}

void os_event_group_delete(OsEventGroupHandle event_group)
{
    OsTaskHandle task = NULL;

    if (!os_object_exists(OS_OBJECT_EVENT_GROUP, event_group))
    {
        return;
    }

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task->wait_type == OS_TASK_WAIT_EVENT_GROUP &&
            task->wait_object.event_group == event_group)
        {
            os_complete_task_wait(task, OS_STATUS_EVENT_GROUP_NOT_FOUND, 0U);
        }
    }

    os_object_remove(OS_OBJECT_EVENT_GROUP, &event_group->object);
    os_object_free(&event_group->object);
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();
}

uint32_t os_event_group_get_id(OsEventGroupHandle event_group)
{
    if (!os_object_exists(OS_OBJECT_EVENT_GROUP, event_group))
    {
        return 0U;
    }

    return event_group->object.id;
}

OsEventGroupHandle os_event_group_find_by_id(uint32_t event_group_id)
{
    return (OsEventGroupHandle)os_object_get(OS_OBJECT_EVENT_GROUP, event_group_id);
}

uint32_t os_event_group_get_bits(OsEventGroupHandle event_group)
{
    if (!os_object_exists(OS_OBJECT_EVENT_GROUP, event_group))
    {
        return 0U;
    }

    return event_group->bits;
}

uint32_t os_event_group_set_bits(OsEventGroupHandle event_group, uint32_t bits)
{
    if (!os_object_exists(OS_OBJECT_EVENT_GROUP, event_group))
    {
        return 0U;
    }

    event_group->bits |= bits;
    os_event_group_wake_waiters(event_group);
    os_wake_any_waiters();
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();
    return event_group->bits;
}

uint32_t os_event_group_clear_bits(OsEventGroupHandle event_group, uint32_t bits)
{
    uint32_t previous_bits = 0U;

    if (!os_object_exists(OS_OBJECT_EVENT_GROUP, event_group))
    {
        return 0U;
    }

    previous_bits = event_group->bits;
    event_group->bits &= ~bits;
    return previous_bits;
}

OsStatus os_event_group_wait_bits(
    OsEventGroupHandle event_group,
    uint32_t bits_to_wait_for,
    uint8_t clear_on_exit,
    uint8_t wait_for_all,
    uint32_t timeout_ms
)
{
    OsTaskHandle task = g_os.current_task;
    OsStatus status = OS_STATUS_OK;

    if (event_group == NULL || bits_to_wait_for == 0U)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_object_exists(OS_OBJECT_EVENT_GROUP, event_group))
    {
        return OS_STATUS_EVENT_GROUP_NOT_FOUND;
    }

    if (task == NULL || task->state != OS_TASK_RUNNING)
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    if (os_event_group_condition_met(
            event_group->bits,
            bits_to_wait_for,
            wait_for_all))
    {
        task->last_wait_status = OS_STATUS_OK;
        task->last_wait_value = event_group->bits;
        if (clear_on_exit)
        {
            event_group->bits &= ~bits_to_wait_for;
        }
        return OS_STATUS_OK;
    }

    if (timeout_ms == 0U)
    {
        task->last_wait_status = OS_STATUS_TIMEOUT;
        task->last_wait_value = event_group->bits;
        return OS_STATUS_TIMEOUT;
    }

    status = os_sync_clock_before_deadline();
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    task->wait_object.event_group = event_group;
    task->wait_bits = bits_to_wait_for;
    task->wait_clear_on_exit = clear_on_exit ? 1U : 0U;
    task->wait_for_all = wait_for_all ? 1U : 0U;
    task->wait_return_kind = OS_WAIT_RETURN_VALUE;
    status = os_begin_task_wait(task, OS_TASK_WAIT_EVENT_GROUP, timeout_ms);
    if (status != OS_STATUS_OK)
    {
        task->wait_object.event_group = NULL;
        return status;
    }

    return OS_STATUS_OK;
}

static OsEventGroupHandle os_event_group_allocate(void)
{
    return (OsEventGroupHandle)calloc(1U, sizeof(struct OsEventGroup));
}

void os_event_group_free_all(void)
{
    os_objects_free(OS_OBJECT_EVENT_GROUP, os_object_free);
}

static uint8_t os_event_group_condition_met(
    uint32_t current_bits,
    uint32_t bits_to_wait_for,
    uint8_t wait_for_all
)
{
    if (wait_for_all)
    {
        return (current_bits & bits_to_wait_for) == bits_to_wait_for
            ? 1U
            : 0U;
    }

    return (current_bits & bits_to_wait_for) != 0U ? 1U : 0U;
}

static void os_event_group_wake_waiters(OsEventGroupHandle event_group)
{
    OsTaskHandle task = NULL;
    uint32_t matching_bits = 0U;
    uint32_t bits_to_clear = 0U;

    if (!os_object_exists(OS_OBJECT_EVENT_GROUP, event_group))
    {
        return;
    }

    matching_bits = event_group->bits;
    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task->state != OS_TASK_WAITING ||
            task->wait_type != OS_TASK_WAIT_EVENT_GROUP ||
            task->wait_object.event_group != event_group ||
            !os_event_group_condition_met(
                matching_bits,
                task->wait_bits,
                task->wait_for_all))
        {
            continue;
        }

        if (task->wait_clear_on_exit)
        {
            bits_to_clear |= task->wait_bits;
        }
        os_complete_task_wait(task, OS_STATUS_OK, matching_bits);
    }

    event_group->bits &= ~bits_to_clear;
}

OsStatus os_event_group_set_name(OsEventGroupHandle event_group, const char* name)
{
    return os_object_set_name(OS_OBJECT_EVENT_GROUP, os_event_group_get_id(event_group), name);
}

/* ---- The sync interface for programs ---------------------------------------------------------------------- */

static OS_HOST_FUNCTION(os_abi_event_create)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(uint32_t, name_address);
    OS_HOST_ARG(uint32_t, name_length);
    const char* name = NULL;
    char name_storage[HW_ABI_NAME_MAX];
    OsEventGroupHandle event_group = NULL;
    uint32_t id = 0U;
    int32_t result = hw_abi_read_name(name_address, name_length, name_storage, &name);
    OsStatus status = OS_STATUS_OK;
    OS_ABI_UNUSED();

    if (result < 0)
    {
        OS_HOST_RETURN(result);
    }
    if (os_abi_open_named(OS_OBJECT_EVENT_GROUP, name, name_length, &id))
    {
        OS_HOST_RETURN(os_abi_handle_or_release(OS_OBJECT_EVENT_GROUP, id));
    }
    status = os_event_group_create(&event_group);
    if (status != OS_STATUS_OK)
    {
        OS_HOST_RETURN(hw_abi_error(status));
    }
    OS_HOST_RETURN(os_abi_adopt(OS_OBJECT_EVENT_GROUP, os_event_group_get_id(event_group), name, name_length));
}

static OsEventGroupHandle os_abi_event(int32_t handle)
{
    OsAbiHandle* entry = os_abi_handle_get(handle, OS_OBJECT_EVENT_GROUP);
    return entry != NULL ? os_event_group_find_by_id(entry->id) : NULL;
}

static OS_HOST_FUNCTION(os_abi_event_set)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(int32_t, handle);
    OS_HOST_ARG(uint32_t, bits);
    OsEventGroupHandle event_group = os_abi_event(handle);
    OS_ABI_UNUSED();

    if (event_group == NULL)
    {
        OS_HOST_RETURN(-WR_EBADH);
    }
    if ((bits & ~OS_ABI_EVENT_BITS) != 0U)
    {
        OS_HOST_RETURN(-WR_EINVAL);
    }
    OS_HOST_RETURN((int32_t)os_event_group_set_bits(event_group, bits));
}

static OS_HOST_FUNCTION(os_abi_event_clear)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(int32_t, handle);
    OS_HOST_ARG(uint32_t, bits);
    OsEventGroupHandle event_group = os_abi_event(handle);
    OS_ABI_UNUSED();

    if (event_group == NULL)
    {
        OS_HOST_RETURN(-WR_EBADH);
    }
    if ((bits & ~OS_ABI_EVENT_BITS) != 0U)
    {
        OS_HOST_RETURN(-WR_EINVAL);
    }
    OS_HOST_RETURN((int32_t)os_event_group_clear_bits(event_group, bits));
}

static OS_HOST_FUNCTION(os_abi_event_get)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(int32_t, handle);
    OsEventGroupHandle event_group = os_abi_event(handle);
    OS_ABI_UNUSED();

    if (event_group == NULL)
    {
        OS_HOST_RETURN(-WR_EBADH);
    }
    OS_HOST_RETURN((int32_t)os_event_group_get_bits(event_group));
}

static OS_HOST_FUNCTION(os_abi_event_wait)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(int32_t, handle);
    OS_HOST_ARG(uint32_t, bits);
    OS_HOST_ARG(uint32_t, flags);
    OS_HOST_ARG(uint32_t, timeout_ms);
    OsEventGroupHandle event_group = os_abi_event(handle);
    OsStatus status = OS_STATUS_OK;
    OS_ABI_UNUSED();

    if (event_group == NULL)
    {
        OS_HOST_RETURN(-WR_EBADH);
    }
    if (bits == 0U || (bits & ~OS_ABI_EVENT_BITS) != 0U ||
        (flags & ~(WR_SYNC_EVENT_ALL | WR_SYNC_EVENT_CLEAR)) != 0U)
    {
        OS_HOST_RETURN(-WR_EINVAL);
    }
    if (os_guest_begin((uint32_t*)raw_return) != OS_STATUS_OK)
    {
        OS_HOST_RETURN(-WR_EFAULT);
    }
    status = os_event_group_wait_bits(event_group, bits, (flags & WR_SYNC_EVENT_CLEAR) != 0U,
                                      (flags & WR_SYNC_EVENT_ALL) != 0U, timeout_ms);
    *raw_return = status == OS_STATUS_OK ? (int32_t)os_guest_last_wait_value() : hw_abi_error(status);
    return os_guest_end();
}

static const OsAbiCall g_event_calls[] =
{
    { "event-create", "i(ii)", os_abi_event_create, 0U },
    { "event-set", "i(ii)", os_abi_event_set, 0U },
    { "event-clear", "i(ii)", os_abi_event_clear, 0U },
    { "event-get", "i(i)", os_abi_event_get, 0U },
    { "event-wait", "i(iiii)", os_abi_event_wait, 0U },
};

static void os_event_group_remove(OsObject* object)
{
    os_event_group_delete((OsEventGroupHandle)object);
}

static uint8_t os_event_group_ready(const OsObject* object)
{
    return ((const struct OsEventGroup*)object)->bits != 0U;
}

const OsObjectKind os_event_group_kind = {
    {"event groups", os_objects_attach, NULL}, OS_OBJECT_EVENT_GROUP, {"sync", g_event_calls, (uint32_t)(sizeof(g_event_calls) / sizeof(g_event_calls[0]))},
    os_object_free, os_event_group_remove, os_event_group_ready, NULL, NULL, NULL, NULL, NULL,
};
const WmPart os_events = &os_event_group_kind.part_kind;

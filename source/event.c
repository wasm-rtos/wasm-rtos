/* Event groups: bits set and cleared; tasks wait for any or all of them. */
#include "os_kernel.h"

static OsEventGroupHandle os_event_group_allocate(void);
static void os_event_group_free(OsEventGroupHandle event_group);
static void os_event_group_list_insert(OsEventGroupHandle event_group);
static void os_event_group_list_remove(OsEventGroupHandle event_group);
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
        OsStatus status = os_init();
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

    event_group->id = g_os.next_event_group_id++;
    os_event_group_list_insert(event_group);
    *out_event_group = event_group;
    return OS_STATUS_OK;
}

void os_event_group_delete(OsEventGroupHandle event_group)
{
    OsTaskHandle task = NULL;

    if (event_group == NULL || !os_event_group_is_in_list(event_group))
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

    os_event_group_list_remove(event_group);
    os_event_group_free(event_group);
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();
}

uint32_t os_event_group_get_id(OsEventGroupHandle event_group)
{
    if (event_group == NULL || !os_event_group_is_in_list(event_group))
    {
        return 0U;
    }

    return event_group->id;
}

OsEventGroupHandle os_event_group_find_by_id(uint32_t event_group_id)
{
    OsEventGroupHandle event_group = NULL;

    if (event_group_id == 0U)
    {
        return NULL;
    }

    for (event_group = g_os.event_group_list;
         event_group != NULL;
         event_group = event_group->next)
    {
        if (event_group->id == event_group_id)
        {
            return event_group;
        }
    }

    return NULL;
}

uint32_t os_event_group_get_bits(OsEventGroupHandle event_group)
{
    if (event_group == NULL || !os_event_group_is_in_list(event_group))
    {
        return 0U;
    }

    return event_group->bits;
}

uint32_t os_event_group_set_bits(OsEventGroupHandle event_group, uint32_t bits)
{
    if (event_group == NULL || !os_event_group_is_in_list(event_group))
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

    if (event_group == NULL || !os_event_group_is_in_list(event_group))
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

    if (!os_event_group_is_in_list(event_group))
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

static void os_event_group_free(OsEventGroupHandle event_group)
{
    if (event_group != NULL)
    {
        free(event_group->name);
    }
    free(event_group);
}

static void os_event_group_list_insert(OsEventGroupHandle event_group)
{
    OsEventGroupHandle cursor = NULL;

    if (event_group == NULL)
    {
        return;
    }

    event_group->previous = NULL;
    event_group->next = NULL;

    if (g_os.event_group_list == NULL)
    {
        g_os.event_group_list = event_group;
        return;
    }

    for (cursor = g_os.event_group_list;
         cursor->next != NULL;
         cursor = cursor->next)
    {
    }

    cursor->next = event_group;
    event_group->previous = cursor;
}

static void os_event_group_list_remove(OsEventGroupHandle event_group)
{
    if (event_group == NULL)
    {
        return;
    }

    if (event_group->previous != NULL)
    {
        event_group->previous->next = event_group->next;
    }
    else if (g_os.event_group_list == event_group)
    {
        g_os.event_group_list = event_group->next;
    }

    if (event_group->next != NULL)
    {
        event_group->next->previous = event_group->previous;
    }

    event_group->previous = NULL;
    event_group->next = NULL;
}

int os_event_group_is_in_list(OsEventGroupHandle event_group)
{
    OsEventGroupHandle cursor = NULL;

    for (cursor = g_os.event_group_list;
         cursor != NULL;
         cursor = cursor->next)
    {
        if (cursor == event_group)
        {
            return 1;
        }
    }

    return 0;
}

void os_event_group_free_all(void)
{
    OsEventGroupHandle event_group = g_os.event_group_list;

    while (event_group != NULL)
    {
        OsEventGroupHandle next = event_group->next;
        os_event_group_free(event_group);
        event_group = next;
    }

    g_os.event_group_list = NULL;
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

    if (event_group == NULL || !os_event_group_is_in_list(event_group))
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

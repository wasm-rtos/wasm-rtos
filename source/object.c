/*
 * Named kernel objects (queues, mutexes, semaphores, event groups, timers):
 * their names and fields, found by name, adopted, held and let go by the
 * tasks that use them.
 */
#include "os_kernel.h"

uint8_t os_object_fields(OsObjectType type, uint32_t id, OsObjectFields* out)
{
    switch (type)
    {
        case OS_OBJECT_QUEUE:
        {
            OsQueueHandle object = os_queue_find_by_id(id);
            if (object == NULL) return 0U;
            OS_OBJECT_FIELDS_OF(object, out);
            return 1U;
        }
        case OS_OBJECT_MUTEX:
        {
            OsMutexHandle object = os_mutex_find_by_id(id);
            if (object == NULL) return 0U;
            OS_OBJECT_FIELDS_OF(object, out);
            return 1U;
        }
        case OS_OBJECT_SEMAPHORE:
        {
            OsSemaphoreHandle object = os_semaphore_find_by_id(id);
            if (object == NULL) return 0U;
            OS_OBJECT_FIELDS_OF(object, out);
            return 1U;
        }
        case OS_OBJECT_EVENT_GROUP:
        {
            OsEventGroupHandle object = os_event_group_find_by_id(id);
            if (object == NULL) return 0U;
            OS_OBJECT_FIELDS_OF(object, out);
            return 1U;
        }
        case OS_OBJECT_TIMER:
        {
            OsTimerHandle object = os_timer_find_by_id(id);
            if (object == NULL) return 0U;
            OS_OBJECT_FIELDS_OF(object, out);
            return 1U;
        }
        default:
            return 0U;
    }
}

uint8_t os_object_name_matches(const char* object_name, const char* name, uint32_t name_length)
{
    return object_name != NULL && strlen(object_name) == name_length &&
           memcmp(object_name, name, name_length) == 0;
}

OsStatus os_object_adopt(OsObjectType type, uint32_t id, const char* name, uint32_t name_length)
{
    OsObjectFields fields;

    if (!os_object_fields(type, id, &fields))
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    if (name_length > 0U)
    {
        char* copy = (char*)malloc((size_t)name_length + 1U);
        if (copy == NULL)
        {
            return OS_STATUS_OUT_OF_MEMORY;
        }
        memcpy(copy, name, name_length);
        copy[name_length] = '\0';
        free(*fields.name);
        *fields.name = copy;
    }
    *fields.guest_owned = 1U;
    *fields.guest_refs = 1U;
    return OS_STATUS_OK;
}

uint32_t os_object_find_by_name(OsObjectType type, const char* name, uint32_t name_length)
{
    if (name == NULL || name_length == 0U)
    {
        return 0U;
    }
    switch (type)
    {
        case OS_OBJECT_QUEUE: OS_FIND_NAMED(g_os.queue_list, OsQueueHandle);
        case OS_OBJECT_MUTEX: OS_FIND_NAMED(g_os.mutex_list, OsMutexHandle);
        case OS_OBJECT_SEMAPHORE: OS_FIND_NAMED(g_os.semaphore_list, OsSemaphoreHandle);
        case OS_OBJECT_EVENT_GROUP: OS_FIND_NAMED(g_os.event_group_list, OsEventGroupHandle);
        case OS_OBJECT_TIMER: OS_FIND_NAMED(g_os.timer_list, OsTimerHandle);
        default: return 0U;
    }
}

void os_object_retain(OsObjectType type, uint32_t id)
{
    OsObjectFields fields;

    if (os_object_fields(type, id, &fields) && *fields.guest_owned)
    {
        ++*fields.guest_refs;
    }
}

void os_object_release(OsObjectType type, uint32_t id)
{
    OsObjectFields fields;

    if (!os_object_fields(type, id, &fields) || !*fields.guest_owned)
    {
        return;
    }
    if (*fields.guest_refs > 1U)
    {
        --*fields.guest_refs;
        return;
    }
    switch (type)
    {
        case OS_OBJECT_QUEUE: os_queue_delete(os_queue_find_by_id(id)); break;
        case OS_OBJECT_MUTEX: os_mutex_delete(os_mutex_find_by_id(id)); break;
        case OS_OBJECT_SEMAPHORE: os_semaphore_delete(os_semaphore_find_by_id(id)); break;
        case OS_OBJECT_EVENT_GROUP: os_event_group_delete(os_event_group_find_by_id(id)); break;
        case OS_OBJECT_TIMER: os_timer_delete(os_timer_find_by_id(id)); break;
        default: break;
    }
}

OsStatus os_object_set_name(OsObjectType type, uint32_t id, const char* name)
{
    OsObjectFields fields;
    size_t length = name != NULL ? strlen(name) : 0U;
    char* copy = NULL;

    if (id == 0U || !os_object_fields(type, id, &fields))
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    if (length > 0U)
    {
        if (os_object_find_by_name(type, name, (uint32_t)length) != 0U)
        {
            return OS_STATUS_BUSY;
        }
        copy = (char*)malloc(length + 1U);
        if (copy == NULL)
        {
            return OS_STATUS_OUT_OF_MEMORY;
        }
        memcpy(copy, name, length + 1U);
    }
    free(*fields.name);
    *fields.name = copy;
    return OS_STATUS_OK;
}

/*
 * Kernel objects (queues, mutexes, semaphores, event groups, timers): what
 * every kind shares (OsObject) — its list, ids, finding one — and their
 * names, found by name, adopted, held and let go by the tasks that use them.
 */
#include "os_kernel.h"

/* A kind in: its hooks asked from now on, its calls for programs linked from now on. Again: the same. */
void os_kind_add(const OsObjectKind* kind)
{
    OS_KIND(kind->type) = kind;
}

/* Shutdown: every object of every kind that came in. */
void os_kinds_free_all(void)
{
    for (uint32_t type = OS_OBJECT_QUEUE; type <= OS_OBJECT_TIMER; ++type)
    {
        if (OS_KIND(type) != NULL)
        {
            os_objects_free((OsObjectType)type, OS_KIND(type)->free);
        }
    }
}

void os_kinds_release(OsTaskHandle task)
{
    for (uint32_t type = OS_OBJECT_QUEUE; type <= OS_OBJECT_TIMER; ++type)
    {
        if (OS_KIND(type) != NULL && OS_KIND(type)->release != NULL)
        {
            OS_KIND(type)->release(task);
        }
    }
}

void os_kinds_forget(OsTaskHandle task)
{
    for (uint32_t type = OS_OBJECT_QUEUE; type <= OS_OBJECT_TIMER; ++type)
    {
        if (OS_KIND(type) != NULL && OS_KIND(type)->forget != NULL)
        {
            OS_KIND(type)->forget(task);
        }
    }
}

uint8_t os_kinds_hold(OsTaskHandle task)
{
    for (uint32_t type = OS_OBJECT_QUEUE; type <= OS_OBJECT_TIMER; ++type)
    {
        if (OS_KIND(type) != NULL && OS_KIND(type)->holds != NULL && OS_KIND(type)->holds(task))
        {
            return 1U;
        }
    }
    return 0U;
}

void os_kinds_tick(void)
{
    for (uint32_t type = OS_OBJECT_QUEUE; type <= OS_OBJECT_TIMER; ++type)
    {
        if (OS_KIND(type) != NULL && OS_KIND(type)->tick != NULL)
        {
            OS_KIND(type)->tick();
        }
    }
}

/* Last of its kind, with the next id. */
void os_object_add(OsObjectType kind, OsObject* object)
{
    OsObject* cursor = OS_OBJECTS(kind);

    object->id = OS_NEXT_ID(kind)++;
    object->previous = NULL;
    object->next = NULL;
    if (cursor == NULL)
    {
        OS_OBJECTS(kind) = object;
        return;
    }
    while (cursor->next != NULL)
    {
        cursor = cursor->next;
    }
    cursor->next = object;
    object->previous = cursor;
}

void os_object_remove(OsObjectType kind, OsObject* object)
{
    if (object->previous != NULL)
    {
        object->previous->next = object->next;
    }
    else if (OS_OBJECTS(kind) == object)
    {
        OS_OBJECTS(kind) = object->next;
    }
    if (object->next != NULL)
    {
        object->next->previous = object->previous;
    }
    object->previous = NULL;
    object->next = NULL;
}

/* The object id of a kind, NULL when there is none. */
OsObject* os_object_get(OsObjectType kind, uint32_t id)
{
    OsObject* object = NULL;

    if (id == 0U || kind < OS_OBJECT_QUEUE || kind > OS_OBJECT_TIMER)
    {
        return NULL;
    }
    for (object = OS_OBJECTS(kind); object != NULL; object = object->next)
    {
        if (object->id == id)
        {
            return object;
        }
    }
    return NULL;
}

/* An object's memory: its name, then itself. */
void os_object_free(OsObject* object)
{
    free(object->name);
    free(object);
}

/* Every object of a kind freed, at shutdown. */
void os_objects_free(OsObjectType kind, void (*free_object)(OsObject* object))
{
    OsObject* object = OS_OBJECTS(kind);

    while (object != NULL)
    {
        OsObject* next = object->next;
        free_object(object);
        object = next;
    }
    OS_OBJECTS(kind) = NULL;
}

uint8_t os_object_name_matches(const char* object_name, const char* name, uint32_t name_length)
{
    return object_name != NULL && strlen(object_name) == name_length &&
           memcmp(object_name, name, name_length) == 0;
}

OsStatus os_object_adopt(OsObjectType type, uint32_t id, const char* name, uint32_t name_length)
{
    OsObject* object = os_object_get(type, id);

    if (object == NULL)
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
        free(object->name);
        object->name = copy;
    }
    object->guest_owned = 1U;
    object->guest_refs = 1U;
    return OS_STATUS_OK;
}

uint32_t os_object_find_by_name(OsObjectType type, const char* name, uint32_t name_length)
{
    const OsObject* object = NULL;

    if (name == NULL || name_length == 0U || type < OS_OBJECT_QUEUE || type > OS_OBJECT_TIMER)
    {
        return 0U;
    }
    for (object = OS_OBJECTS(type); object != NULL; object = object->next)
    {
        if (os_object_name_matches(object->name, name, name_length))
        {
            return object->id;
        }
    }
    return 0U;
}

void os_object_retain(OsObjectType type, uint32_t id)
{
    OsObject* object = os_object_get(type, id);

    if (object != NULL && object->guest_owned)
    {
        ++object->guest_refs;
    }
}

void os_object_release(OsObjectType type, uint32_t id)
{
    OsObject* object = os_object_get(type, id);

    if (object == NULL || !object->guest_owned)
    {
        return;
    }
    if (object->guest_refs > 1U)
    {
        --object->guest_refs;
        return;
    }
    OS_KIND(type)->remove(object);
}

OsStatus os_object_set_name(OsObjectType type, uint32_t id, const char* name)
{
    OsObject* object = os_object_get(type, id);
    size_t length = name != NULL ? strlen(name) : 0U;
    char* copy = NULL;

    if (object == NULL)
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
    free(object->name);
    object->name = copy;
    return OS_STATUS_OK;
}

/* ---- As parts (wm.h, WmPart) ------------------------------------------------------------------------------- */

/* os_queues, os_mutexes, …: the part is the kind of object's own part kind, its first field. */
WmResult os_objects_attach(const WmPart* part)
{
    os_kind_add((const OsObjectKind*)*part);
    return NULL;
}


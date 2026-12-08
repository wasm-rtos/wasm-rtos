/*
 * Ready parts of the kernel (wm.h): one entry for what a board usually
 * wants. Each is linked only when a host names it.
 */
#include "os_kernel.h"

/* Every kind of object for programs: queues, mutexes, semaphores, event groups, timers. */
static WmResult os_all_objects_attach(const WmPart* part)
{
    (void)part;
    os_kind_add(&os_queue_kind);
    os_kind_add(&os_mutex_kind);
    os_kind_add(&os_semaphore_kind);
    os_kind_add(&os_event_group_kind);
    os_kind_add(&os_timer_kind);
    return NULL;
}

static const WmPartKind os_all_objects_kind = {"all kernel objects", os_all_objects_attach, NULL};
const WmPart os_all_objects = &os_all_objects_kind;

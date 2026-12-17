/* Queues: items of one size copied in and out; tasks wait to send and to receive. */
#include "os_kernel.h"

static OsQueueHandle os_queue_allocate(void);
static void os_queue_free(OsObject* object);
static int os_queue_deliver_to_waiting_receiver(
    OsTaskHandle task,
    const void* item
);
static void os_queue_fill_from_waiting_sender(OsQueueHandle queue);

int os_queue_create(
    OsQueueHandle* out_queue,
    uint32_t item_size,
    uint32_t item_count
)
{
    OsQueueHandle queue = NULL;
    size_t storage_size = 0U;

    if (out_queue == NULL || item_size == 0U || item_count == 0U)
    {
        return -WM_EINVAL;
    }

    if (!g_os.initialized)
    {
        int status = os_init(NULL, 0U);
        if (status != 0)
        {
            return status;
        }
    }

    if ((size_t)item_count > ((size_t)-1) / (size_t)item_size)
    {
        return -WM_EINVAL;
    }

    *out_queue = NULL;
    storage_size = (size_t)item_size * (size_t)item_count;

    queue = os_queue_allocate();
    if (queue == NULL)
    {
        return -WM_ENOMEM;
    }

    queue->storage = (uint8_t*)calloc(1U, storage_size);
    if (queue->storage == NULL)
    {
        os_queue_free(&queue->object);
        return -WM_ENOMEM;
    }

    queue->item_size = item_size;
    queue->item_count = item_count;
    os_kind_add(&os_queue_kind);
    os_object_add(OS_OBJECT_QUEUE, &queue->object);

    *out_queue = queue;
    return 0;
}

void os_queue_delete(OsQueueHandle queue)
{
    OsTaskHandle task = NULL;

    if (!os_object_exists(OS_OBJECT_QUEUE, queue))
    {
        return;
    }

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if ((task->wait_type == OS_TASK_WAIT_QUEUE_SEND ||
             task->wait_type == OS_TASK_WAIT_QUEUE_RECEIVE) &&
            task->wait_object.queue == queue)
        {
            os_complete_task_wait(task, -WM_EBADH, 0U);
        }
    }

    os_object_remove(OS_OBJECT_QUEUE, &queue->object);
    os_queue_free(&queue->object);
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();
}

uint32_t os_queue_get_id(OsQueueHandle queue)
{
    if (!os_object_exists(OS_OBJECT_QUEUE, queue))
    {
        return 0U;
    }

    return queue->object.id;
}

OsQueueHandle os_queue_find_by_id(uint32_t queue_id)
{
    return (OsQueueHandle)os_object_get(OS_OBJECT_QUEUE, queue_id);
}

int os_queue_send(OsQueueHandle queue, const void* item)
{
    OsTaskHandle receiver = NULL;
    uint8_t* destination = NULL;
    int status = 0;

    if (queue == NULL || item == NULL)
    {
        return -WM_EINVAL;
    }

    if (!os_object_exists(OS_OBJECT_QUEUE, queue))
    {
        return -WM_EBADH;
    }

    receiver = os_select_waiter(OS_TASK_WAIT_QUEUE_RECEIVE, queue);
    if (receiver != NULL)
    {
        status = os_queue_deliver_to_waiting_receiver(receiver, item);
        os_recalculate_task_counters();
        os_preempt_for_higher_priority_ready_task();
        return status;
    }

    if (queue->count >= queue->item_count)
    {
        return -WM_EFULL;
    }

    destination = queue->storage + ((size_t)queue->tail * (size_t)queue->item_size);
    memcpy(destination, item, queue->item_size);
    queue->tail = (queue->tail + 1U) % queue->item_count;
    ++queue->count;
    os_wake_any_waiters();

    return 0;
}

int os_queue_receive(OsQueueHandle queue, void* out_item)
{
    uint8_t* source = NULL;

    if (queue == NULL || out_item == NULL)
    {
        return -WM_EINVAL;
    }

    if (!os_object_exists(OS_OBJECT_QUEUE, queue))
    {
        return -WM_EBADH;
    }

    if (queue->count == 0U)
    {
        return -WM_EEMPTY;
    }

    source = queue->storage + ((size_t)queue->head * (size_t)queue->item_size);
    memcpy(out_item, source, queue->item_size);
    queue->head = (queue->head + 1U) % queue->item_count;
    --queue->count;

    os_queue_fill_from_waiting_sender(queue);
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();

    return 0;
}

int os_queue_send_wait(
    OsQueueHandle queue,
    const void* item,
    uint32_t timeout_ms
)
{
    OsTaskHandle task = g_os.current_task;
    int status = 0;

    status = os_queue_send(queue, item);
    if (status != -WM_EFULL)
    {
        if (task != NULL)
        {
            task->last_wait_status = status;
            task->last_wait_value = 0U;
        }
        return status;
    }

    if (timeout_ms == 0U)
    {
        if (task != NULL)
        {
            task->last_wait_status = -WM_ETIMEOUT;
            task->last_wait_value = 0U;
        }
        return -WM_ETIMEOUT;
    }

    if (task == NULL || task->state != OS_TASK_RUNNING)
    {
        return -WM_EBADH;
    }

    status = os_sync_clock_before_deadline();
    if (status != 0)
    {
        return status;
    }

    task->wait_queue_item = (uint8_t*)malloc(queue->item_size);
    if (task->wait_queue_item == NULL)
    {
        return -WM_ENOMEM;
    }

    memcpy(task->wait_queue_item, item, queue->item_size);
    task->wait_object.queue = queue;
    task->wait_return_kind = OS_WAIT_RETURN_STATUS;
    status = os_begin_task_wait(task, OS_TASK_WAIT_QUEUE_SEND, timeout_ms);
    if (status != 0)
    {
        os_clear_queue_wait(task);
    }

    return status;
}

/*
 * An empty queue: the current task waits for an item, which the sender's
 * wakeup writes to wasm_output_address in its memory.
 */
static int os_queue_receive_begin_wait(OsQueueHandle queue, uint32_t wasm_output_address, uint32_t timeout_ms)
{
    OsTaskHandle task = g_os.current_task;
    int status = 0;

    if (timeout_ms == 0U)
    {
        if (task != NULL)
        {
            task->last_wait_status = -WM_ETIMEOUT;
            task->last_wait_value = 0U;
        }
        return -WM_ETIMEOUT;
    }

    if (task == NULL || task->state != OS_TASK_RUNNING)
    {
        return -WM_EBADH;
    }

    status = os_sync_clock_before_deadline();
    if (status != 0)
    {
        return status;
    }

    task->wait_object.queue = queue;
    task->wait_queue_has_wasm_output = 1U;
    task->wait_queue_wasm_output_address = wasm_output_address;
    task->wait_return_kind = OS_WAIT_RETURN_STATUS;
    status = os_begin_task_wait(task, OS_TASK_WAIT_QUEUE_RECEIVE, timeout_ms);
    if (status != 0)
    {
        os_clear_queue_wait(task);
    }

    return status;
}

int os_queue_receive_wait(
    OsQueueHandle queue,
    void* out_item,
    uint32_t timeout_ms
)
{
    OsTaskHandle task = g_os.current_task;
    uint32_t wasm_output_address = 0U;
    int status = os_queue_receive(queue, out_item);

    if (status != -WM_EEMPTY)
    {
        if (task != NULL)
        {
            task->last_wait_status = status;
            task->last_wait_value = 0U;
        }
        return status;
    }
    if (timeout_ms == 0U || task == NULL || task->state != OS_TASK_RUNNING)
    {
        return os_queue_receive_begin_wait(queue, 0U, timeout_ms);
    }

    /* Only a pointer into the task's own one-block memory can be written to later. */
    status = os_task_get_memory_address(task, out_item, queue->item_size, &wasm_output_address);
    if (status != 0)
    {
        task->last_wait_status = -WM_EUNSUPPORTED;
        task->last_wait_value = 0U;
        return -WM_EUNSUPPORTED;
    }
    return os_queue_receive_begin_wait(queue, wasm_output_address, timeout_ms);
}

int os_queue_receive_wait_guest(OsQueueHandle queue, uint32_t address, uint32_t timeout_ms)
{
    OsTaskHandle task = g_os.current_task;
    OsGuestBuffer item;
    int status = 0;

    if (!os_object_exists(OS_OBJECT_QUEUE, queue))
    {
        return -WM_EBADH;
    }
    status = os_guest_buffer_open(&item, address, queue->item_size, OS_GUEST_OUT);
    if (status != 0)
    {
        return status;
    }
    status = os_queue_receive(queue, item.data);
    if (status == 0)
    {
        status = os_guest_buffer_close(&item);
    }
    else
    {
        os_guest_buffer_drop(&item);
    }
    if (status != -WM_EEMPTY)
    {
        if (task != NULL)
        {
            task->last_wait_status = status;
            task->last_wait_value = 0U;
        }
        return status;
    }
    return os_queue_receive_begin_wait(queue, address, timeout_ms);
}

uint32_t os_queue_get_count(OsQueueHandle queue)
{
    if (!os_object_exists(OS_OBJECT_QUEUE, queue))
    {
        return 0U;
    }

    return queue->count;
}

uint32_t os_queue_get_item_size(OsQueueHandle queue)
{
    return queue != NULL && os_object_exists(OS_OBJECT_QUEUE, queue) ? queue->item_size : 0U;
}

uint32_t os_queue_get_space(OsQueueHandle queue)
{
    if (!os_object_exists(OS_OBJECT_QUEUE, queue))
    {
        return 0U;
    }

    return queue->item_count - queue->count;
}

static OsQueueHandle os_queue_allocate(void)
{
    return (OsQueueHandle)calloc(1U, sizeof(struct OsQueue));
}

static void os_queue_free(OsObject* object)
{
    free(((OsQueueHandle)object)->storage);
    os_object_free(object);
}

void os_queue_free_all(void)
{
    os_objects_free(OS_OBJECT_QUEUE, os_queue_free);
}

static int os_queue_deliver_to_waiting_receiver(
    OsTaskHandle task,
    const void* item
)
{
    OsQueueHandle queue = NULL;
    int status = 0;

    if (task == NULL || item == NULL ||
        task->wait_type != OS_TASK_WAIT_QUEUE_RECEIVE)
    {
        return -WM_EINVAL;
    }

    queue = task->wait_object.queue;
    if (!os_object_exists(OS_OBJECT_QUEUE, queue))
    {
        os_complete_task_wait(task, -WM_EBADH, 0U);
        return -WM_EBADH;
    }

    if (!task->wait_queue_has_wasm_output)
    {
        os_complete_task_wait(task, -WM_EINVAL, 0U);
        return -WM_EINVAL;
    }

    /* Also into a swapped-out task's memory: it is kept, paged, and its frame comes back. */
    status = os_task_write_memory(
        task,
        task->wait_queue_wasm_output_address,
        (const uint8_t*)item,
        queue->item_size
    );
    os_complete_task_wait(task, status, 0U);
    return status;
}

static void os_queue_fill_from_waiting_sender(OsQueueHandle queue)
{
    OsTaskHandle sender = NULL;
    uint8_t* destination = NULL;

    if (!os_object_exists(OS_OBJECT_QUEUE, queue) ||
        queue->count >= queue->item_count)
    {
        return;
    }

    sender = os_select_waiter(OS_TASK_WAIT_QUEUE_SEND, queue);
    if (sender == NULL)
    {
        return;
    }

    if (sender->wait_queue_item == NULL)
    {
        os_complete_task_wait(sender, -WM_EINVAL, 0U);
        return;
    }

    destination = queue->storage +
        ((size_t)queue->tail * (size_t)queue->item_size);
    memcpy(destination, sender->wait_queue_item, queue->item_size);
    queue->tail = (queue->tail + 1U) % queue->item_count;
    ++queue->count;
    os_complete_task_wait(sender, 0, 0U);
}

int os_queue_set_name(OsQueueHandle queue, const char* name)
{
    return os_object_set_name(OS_OBJECT_QUEUE, os_queue_get_id(queue), name);
}

/* ---- The sync interface for programs ---------------------------------------------------------------------- */

static OS_HOST_FUNCTION(os_abi_queue_create)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(uint32_t, name_address);
    OS_HOST_ARG(uint32_t, name_length);
    OS_HOST_ARG(uint32_t, item_size);
    OS_HOST_ARG(uint32_t, capacity);
    const char* name = NULL;
    char name_storage[HW_ABI_NAME_MAX];
    OsQueueHandle queue = NULL;
    uint32_t id = 0U;
    int32_t result = hw_abi_read_name(name_address, name_length, name_storage, &name);
    int status = 0;
    OS_ABI_UNUSED();

    if (result < 0)
    {
        OS_HOST_RETURN(result);
    }
    if (item_size == 0U || capacity == 0U)
    {
        OS_HOST_RETURN(-WR_EINVAL);
    }
    if (os_abi_open_named(OS_OBJECT_QUEUE, name, name_length, &id))
    {
        queue = os_queue_find_by_id(id);
        if (os_queue_get_space(queue) + os_queue_get_count(queue) != capacity ||
            os_queue_get_item_size(queue) != item_size)
        {
            os_object_release(OS_OBJECT_QUEUE, id);
            OS_HOST_RETURN(-WR_EMISMATCH);
        }
        OS_HOST_RETURN(os_abi_handle_or_release(OS_OBJECT_QUEUE, id));
    }
    status = os_queue_create(&queue, item_size, capacity);
    if (status != 0)
    {
        OS_HOST_RETURN(hw_abi_error(status));
    }
    OS_HOST_RETURN(os_abi_adopt(OS_OBJECT_QUEUE, os_queue_get_id(queue), name, name_length));
}

/* Send or receive one item through guest memory at item_address. */
static int32_t os_abi_queue_transfer(int32_t handle, uint32_t item_address, uint32_t timeout_ms,
                                     uint32_t* raw_return, uint8_t receive)
{
    OsAbiHandle* entry = os_abi_handle_get(handle, OS_OBJECT_QUEUE);
    OsQueueHandle queue = entry != NULL ? os_queue_find_by_id(entry->id) : NULL;
    OsGuestBuffer item;
    int status = 0;

    if (queue == NULL)
    {
        return -WR_EBADH;
    }
    /* A sent item is read now; a received one is written where it arrives. */
    if (receive)
    {
        status = os_guest_check(item_address, os_queue_get_item_size(queue));
        memset(&item, 0, sizeof(item));
    }
    else
    {
        status = os_guest_buffer_open(&item, item_address, os_queue_get_item_size(queue), OS_GUEST_IN);
    }
    if (status != 0)
    {
        return HW_GUEST_BUFFER_ERROR(status);
    }
    if (os_guest_begin(raw_return) != 0)
    {
        os_guest_buffer_drop(&item);
        return -WR_EFAULT;
    }
    if (receive)
    {
        status = os_queue_receive_wait_guest(queue, item_address, timeout_ms);
    }
    else
    {
        status = os_queue_send_wait(queue, item.data, timeout_ms);
        os_guest_buffer_drop(&item);
    }
    /* Without a timeout the caller only tries: say why it could not. */
    if (timeout_ms == 0U && status == -WM_ETIMEOUT)
    {
        return receive ? -WR_EEMPTY : -WR_EFULL;
    }
    return hw_abi_error(status);
}

static OS_HOST_FUNCTION(os_abi_queue_send)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(int32_t, handle);
    OS_HOST_ARG(uint32_t, item_address);
    OS_HOST_ARG(uint32_t, timeout_ms);
    int32_t result = 0;
    OS_ABI_UNUSED();

    result = os_abi_queue_transfer(handle, item_address, timeout_ms, (uint32_t*)raw_return, 0U);
    *raw_return = result;
    return os_guest_end();
}

static OS_HOST_FUNCTION(os_abi_queue_receive)
{
    OS_HOST_RETURNS(int32_t);
    OS_HOST_ARG(int32_t, handle);
    OS_HOST_ARG(uint32_t, item_address);
    OS_HOST_ARG(uint32_t, timeout_ms);
    int32_t result = 0;
    OS_ABI_UNUSED();

    result = os_abi_queue_transfer(handle, item_address, timeout_ms, (uint32_t*)raw_return, 1U);
    *raw_return = result;
    return os_guest_end();
}

static const OsAbiCall g_queue_calls[] =
{
    { "queue-create", "i(iiii)", os_abi_queue_create, 0U },
    { "queue-send", "i(iii)", os_abi_queue_send, 0U },
    { "queue-receive", "i(iii)", os_abi_queue_receive, 0U },
};

static void os_queue_remove(OsObject* object)
{
    os_queue_delete((OsQueueHandle)object);
}

static uint8_t os_queue_ready(const OsObject* object)
{
    return ((const struct OsQueue*)object)->count > 0U;
}

const OsObjectKind os_queue_kind = {
    {.name = "queues", .attach = os_objects_attach, .default_engine = 1}, OS_OBJECT_QUEUE, {"sync", g_queue_calls, (uint32_t)(sizeof(g_queue_calls) / sizeof(g_queue_calls[0]))},
    os_queue_free, os_queue_remove, os_queue_ready, NULL, NULL, NULL, NULL, NULL,
};
const WmPart os_queues = &os_queue_kind.part_kind;

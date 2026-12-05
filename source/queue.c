/* Queues: items of one size copied in and out; tasks wait to send and to receive. */
#include "os_kernel.h"

static OsQueueHandle os_queue_allocate(void);
static void os_queue_free(OsQueueHandle queue);
static void os_queue_list_insert(OsQueueHandle queue);
static void os_queue_list_remove(OsQueueHandle queue);
static int os_queue_is_in_list(OsQueueHandle queue);
static OsStatus os_queue_deliver_to_waiting_receiver(
    OsTaskHandle task,
    const void* item
);
static void os_queue_fill_from_waiting_sender(OsQueueHandle queue);

OsStatus os_queue_create(
    OsQueueHandle* out_queue,
    uint32_t item_size,
    uint32_t item_count
)
{
    OsQueueHandle queue = NULL;
    size_t storage_size = 0U;

    if (out_queue == NULL || item_size == 0U || item_count == 0U)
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

    if ((size_t)item_count > ((size_t)-1) / (size_t)item_size)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    *out_queue = NULL;
    storage_size = (size_t)item_size * (size_t)item_count;

    queue = os_queue_allocate();
    if (queue == NULL)
    {
        return OS_STATUS_OUT_OF_MEMORY;
    }

    queue->storage = (uint8_t*)calloc(1U, storage_size);
    if (queue->storage == NULL)
    {
        os_queue_free(queue);
        return OS_STATUS_OUT_OF_MEMORY;
    }

    queue->id = g_os.next_queue_id++;
    queue->item_size = item_size;
    queue->item_count = item_count;
    os_queue_list_insert(queue);

    *out_queue = queue;
    return OS_STATUS_OK;
}

void os_queue_delete(OsQueueHandle queue)
{
    OsTaskHandle task = NULL;

    if (queue == NULL || !os_queue_is_in_list(queue))
    {
        return;
    }

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if ((task->wait_type == OS_TASK_WAIT_QUEUE_SEND ||
             task->wait_type == OS_TASK_WAIT_QUEUE_RECEIVE) &&
            task->wait_object.queue == queue)
        {
            os_complete_task_wait(task, OS_STATUS_QUEUE_NOT_FOUND, 0U);
        }
    }

    os_queue_list_remove(queue);
    os_queue_free(queue);
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();
}

uint32_t os_queue_get_id(OsQueueHandle queue)
{
    if (queue == NULL || !os_queue_is_in_list(queue))
    {
        return 0U;
    }

    return queue->id;
}

OsQueueHandle os_queue_find_by_id(uint32_t queue_id)
{
    OsQueueHandle queue = NULL;

    if (queue_id == 0U)
    {
        return NULL;
    }

    for (queue = g_os.queue_list; queue != NULL; queue = queue->next)
    {
        if (queue->id == queue_id)
        {
            return queue;
        }
    }

    return NULL;
}

OsStatus os_queue_send(OsQueueHandle queue, const void* item)
{
    OsTaskHandle receiver = NULL;
    uint8_t* destination = NULL;
    OsStatus status = OS_STATUS_OK;

    if (queue == NULL || item == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_queue_is_in_list(queue))
    {
        return OS_STATUS_QUEUE_NOT_FOUND;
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
        return OS_STATUS_QUEUE_FULL;
    }

    destination = queue->storage + ((size_t)queue->tail * (size_t)queue->item_size);
    memcpy(destination, item, queue->item_size);
    queue->tail = (queue->tail + 1U) % queue->item_count;
    ++queue->count;
    os_wake_any_waiters();

    return OS_STATUS_OK;
}

OsStatus os_queue_receive(OsQueueHandle queue, void* out_item)
{
    uint8_t* source = NULL;

    if (queue == NULL || out_item == NULL)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (!os_queue_is_in_list(queue))
    {
        return OS_STATUS_QUEUE_NOT_FOUND;
    }

    if (queue->count == 0U)
    {
        return OS_STATUS_QUEUE_EMPTY;
    }

    source = queue->storage + ((size_t)queue->head * (size_t)queue->item_size);
    memcpy(out_item, source, queue->item_size);
    queue->head = (queue->head + 1U) % queue->item_count;
    --queue->count;

    os_queue_fill_from_waiting_sender(queue);
    os_recalculate_task_counters();
    os_preempt_for_higher_priority_ready_task();

    return OS_STATUS_OK;
}

OsStatus os_queue_send_wait(
    OsQueueHandle queue,
    const void* item,
    uint32_t timeout_ms
)
{
    OsTaskHandle task = g_os.current_task;
    OsStatus status = OS_STATUS_OK;

    status = os_queue_send(queue, item);
    if (status != OS_STATUS_QUEUE_FULL)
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
            task->last_wait_status = OS_STATUS_TIMEOUT;
            task->last_wait_value = 0U;
        }
        return OS_STATUS_TIMEOUT;
    }

    if (task == NULL || task->state != OS_TASK_RUNNING)
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    status = os_sync_clock_before_deadline();
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    task->wait_queue_item = (uint8_t*)malloc(queue->item_size);
    if (task->wait_queue_item == NULL)
    {
        return OS_STATUS_OUT_OF_MEMORY;
    }

    memcpy(task->wait_queue_item, item, queue->item_size);
    task->wait_object.queue = queue;
    task->wait_return_kind = OS_WAIT_RETURN_STATUS;
    status = os_begin_task_wait(task, OS_TASK_WAIT_QUEUE_SEND, timeout_ms);
    if (status != OS_STATUS_OK)
    {
        os_clear_queue_wait(task);
    }

    return status;
}

/*
 * An empty queue: the current task waits for an item, which the sender's
 * wakeup writes to wasm_output_address in its memory.
 */
static OsStatus os_queue_receive_begin_wait(OsQueueHandle queue, uint32_t wasm_output_address, uint32_t timeout_ms)
{
    OsTaskHandle task = g_os.current_task;
    OsStatus status = OS_STATUS_OK;

    if (timeout_ms == 0U)
    {
        if (task != NULL)
        {
            task->last_wait_status = OS_STATUS_TIMEOUT;
            task->last_wait_value = 0U;
        }
        return OS_STATUS_TIMEOUT;
    }

    if (task == NULL || task->state != OS_TASK_RUNNING)
    {
        return OS_STATUS_TASK_NOT_FOUND;
    }

    status = os_sync_clock_before_deadline();
    if (status != OS_STATUS_OK)
    {
        return status;
    }

    task->wait_object.queue = queue;
    task->wait_queue_has_wasm_output = 1U;
    task->wait_queue_wasm_output_address = wasm_output_address;
    task->wait_return_kind = OS_WAIT_RETURN_STATUS;
    status = os_begin_task_wait(task, OS_TASK_WAIT_QUEUE_RECEIVE, timeout_ms);
    if (status != OS_STATUS_OK)
    {
        os_clear_queue_wait(task);
    }

    return status;
}

OsStatus os_queue_receive_wait(
    OsQueueHandle queue,
    void* out_item,
    uint32_t timeout_ms
)
{
    OsTaskHandle task = g_os.current_task;
    uint32_t wasm_output_address = 0U;
    OsStatus status = os_queue_receive(queue, out_item);

    if (status != OS_STATUS_QUEUE_EMPTY)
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
    if (status != OS_STATUS_OK)
    {
        task->last_wait_status = OS_STATUS_UNSUPPORTED;
        task->last_wait_value = 0U;
        return OS_STATUS_UNSUPPORTED;
    }
    return os_queue_receive_begin_wait(queue, wasm_output_address, timeout_ms);
}

OsStatus os_queue_receive_wait_guest(OsQueueHandle queue, uint32_t address, uint32_t timeout_ms)
{
    OsTaskHandle task = g_os.current_task;
    OsGuestBuffer item;
    OsStatus status = OS_STATUS_OK;

    if (queue == NULL || !os_queue_is_in_list(queue))
    {
        return OS_STATUS_QUEUE_NOT_FOUND;
    }
    status = os_guest_buffer_open(&item, address, queue->item_size, OS_GUEST_OUT);
    if (status != OS_STATUS_OK)
    {
        return status;
    }
    status = os_queue_receive(queue, item.data);
    if (status == OS_STATUS_OK)
    {
        status = os_guest_buffer_close(&item);
    }
    else
    {
        os_guest_buffer_drop(&item);
    }
    if (status != OS_STATUS_QUEUE_EMPTY)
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
    if (queue == NULL || !os_queue_is_in_list(queue))
    {
        return 0U;
    }

    return queue->count;
}

uint32_t os_queue_get_item_size(OsQueueHandle queue)
{
    return queue != NULL && os_queue_is_in_list(queue) ? queue->item_size : 0U;
}

uint32_t os_queue_get_space(OsQueueHandle queue)
{
    if (queue == NULL || !os_queue_is_in_list(queue))
    {
        return 0U;
    }

    return queue->item_count - queue->count;
}

static OsQueueHandle os_queue_allocate(void)
{
    return (OsQueueHandle)calloc(1U, sizeof(struct OsQueue));
}

static void os_queue_free(OsQueueHandle queue)
{
    if (queue == NULL)
    {
        return;
    }

    free(queue->storage);
    queue->storage = NULL;
    free(queue->name);
    free(queue);
}

static void os_queue_list_insert(OsQueueHandle queue)
{
    OsQueueHandle cursor = NULL;

    if (queue == NULL)
    {
        return;
    }

    queue->previous = NULL;
    queue->next = NULL;

    if (g_os.queue_list == NULL)
    {
        g_os.queue_list = queue;
        return;
    }

    for (cursor = g_os.queue_list; cursor->next != NULL; cursor = cursor->next)
    {
    }

    cursor->next = queue;
    queue->previous = cursor;
}

static void os_queue_list_remove(OsQueueHandle queue)
{
    if (queue == NULL)
    {
        return;
    }

    if (queue->previous != NULL)
    {
        queue->previous->next = queue->next;
    }
    else if (g_os.queue_list == queue)
    {
        g_os.queue_list = queue->next;
    }

    if (queue->next != NULL)
    {
        queue->next->previous = queue->previous;
    }

    queue->previous = NULL;
    queue->next = NULL;
}

static int os_queue_is_in_list(OsQueueHandle queue)
{
    OsQueueHandle cursor = NULL;

    if (queue == NULL)
    {
        return 0;
    }

    for (cursor = g_os.queue_list; cursor != NULL; cursor = cursor->next)
    {
        if (cursor == queue)
        {
            return 1;
        }
    }

    return 0;
}

void os_queue_free_all(void)
{
    OsQueueHandle queue = g_os.queue_list;

    while (queue != NULL)
    {
        OsQueueHandle next = queue->next;
        os_queue_free(queue);
        queue = next;
    }

    g_os.queue_list = NULL;
}

static OsStatus os_queue_deliver_to_waiting_receiver(
    OsTaskHandle task,
    const void* item
)
{
    OsQueueHandle queue = NULL;
    OsStatus status = OS_STATUS_OK;

    if (task == NULL || item == NULL ||
        task->wait_type != OS_TASK_WAIT_QUEUE_RECEIVE)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    queue = task->wait_object.queue;
    if (queue == NULL || !os_queue_is_in_list(queue))
    {
        os_complete_task_wait(task, OS_STATUS_QUEUE_NOT_FOUND, 0U);
        return OS_STATUS_QUEUE_NOT_FOUND;
    }

    if (!task->wait_queue_has_wasm_output)
    {
        os_complete_task_wait(task, OS_STATUS_INVALID_ARGUMENT, 0U);
        return OS_STATUS_INVALID_ARGUMENT;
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

    if (queue == NULL || !os_queue_is_in_list(queue) ||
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
        os_complete_task_wait(sender, OS_STATUS_INVALID_ARGUMENT, 0U);
        return;
    }

    destination = queue->storage +
        ((size_t)queue->tail * (size_t)queue->item_size);
    memcpy(destination, sender->wait_queue_item, queue->item_size);
    queue->tail = (queue->tail + 1U) % queue->item_count;
    ++queue->count;
    os_complete_task_wait(sender, OS_STATUS_OK, 0U);
}

OsStatus os_queue_set_name(OsQueueHandle queue, const char* name)
{
    return os_object_set_name(OS_OBJECT_QUEUE, os_queue_get_id(queue), name);
}

/* Task snapshots and swapping a task out of RAM. */
#include "os_kernel.h"


static int os_snapshot_stream_write(void* context, const void* data, uint32_t size)
{
    OsSnapshotStream* stream = (OsSnapshotStream*)context;
    stream->status = stream->write(stream->context, data, size);
    return stream->status;
}

static int os_snapshot_stream_read(void* context, void* data, uint32_t size)
{
    OsSnapshotStream* stream = (OsSnapshotStream*)context;
    stream->status = stream->read(stream->context, data, size);
    return stream->status;
}

static int os_snapshot_stream_status(const OsSnapshotStream* stream, int result)
{
    return stream->status != 0 ? stream->status : os_wasm_snapshot_result_to_status(result);
}

uint8_t os_task_snapshot_is_busy(OsTaskHandle task)
{
    if (task == NULL)
    {
        return 0U;
    }
    if (task->state == OS_TASK_WAITING || task->wait_type != OS_TASK_WAIT_NONE)
    {
        return 1U;
    }
    /* An object that holds it (a timer aimed at it). */
    return os_kinds_hold(task);
}

/* Whether a task's runtime may be saved to or loaded from a snapshot now. */
static int os_task_check_snapshot(OsTaskHandle task)
{
    if (!os_task_is_in_list(task))
    {
        return -WM_EBADH;
    }
    if (os_task_is_dead(task))
    {
        return -WM_EDEAD;
    }
    if (task->swapped)
    {
        return -WM_EBUSY;
    }
    if (task->wasm_runtime == NULL)
    {
        return -WM_EDEAD;
    }
    if (g_os.current_task == task)
    {
        return -WM_EIO;
    }
    return os_task_snapshot_is_busy(task) ? -WM_EBUSY : 0;
}

int os_task_write_snapshot(OsTaskHandle task, OsSnapshotWrite write, void* context)
{
    OsSnapshotStream stream = { write, NULL, context, 0 };
    int status = 0;
    int result = 0;

    if (task == NULL || write == NULL)
    {
        return -WM_EINVAL;
    }
    status = os_task_check_snapshot(task);
    if (status != 0)
    {
        return status;
    }

    result = wm_snapshot_write(task->wasm_runtime, task->wasm_instance, os_snapshot_stream_write, &stream);
    status = os_snapshot_stream_status(&stream, result);
    if (status == 0)
    {
        os_clear_last_error();
    }
    else
    {
        os_set_last_error(task, "snapshot_save", result, status);
    }
    return status;
}

/* The task continues from a loaded snapshot at its next slice. */
static void os_task_continue_from_snapshot(OsTaskHandle task)
{
    task->wasm_started = 1U;
    task->wasm_needs_resume = 1U;
    task->entry_return_code = 0U;
}

int os_task_read_snapshot(OsTaskHandle task, OsSnapshotRead read, void* context)
{
    OsSnapshotStream stream = { NULL, read, context, 0 };
    int status = 0;
    int result = 0;

    if (task == NULL || read == NULL)
    {
        return -WM_EINVAL;
    }
    status = os_task_check_snapshot(task);
    if (status != 0)
    {
        return status;
    }
    if (task->wasm_started)
    {
        return -WM_EBUSY;
    }

    result = wm_snapshot_read(task->wasm_runtime, task->wasm_instance, os_snapshot_stream_read, &stream);
    status = os_snapshot_stream_status(&stream, result);
    if (status == 0)
    {
        os_clear_last_error();
        os_task_continue_from_snapshot(task);
        os_set_task_ready(task);
        os_recalculate_task_counters();
        return 0;
    }

    os_set_last_error(task, "snapshot_load", result, status);
    /* A load that failed partway may have written some memory: start over. */
    {
        OsLastError error = g_os.last_error;
        int recreated = 0;
        os_task_drop_wasm(task, 0U);
        recreated = os_task_create_wasm(task, task->wasm_bytes, task->wasm_size, task->entry_function_name,
                                        task->stack_size);
        g_os.last_error = error;
        if (recreated != 0)
        {
            os_task_drop_wasm(task, 0U);
        }
    }
    return status;
}

static int os_snapshot_buffer_write(void* context, const void* data, uint32_t size)
{
    OsSnapshotBuffer* buffer = (OsSnapshotBuffer*)context;
    if (buffer->data != NULL)
    {
        if (size > buffer->size - buffer->used)
        {
            return -WM_ETOOLONG;
        }
        memcpy(buffer->data + buffer->used, data, size);
    }
    buffer->used += size;
    return 0;
}

static int os_snapshot_buffer_read(void* context, void* data, uint32_t size)
{
    OsSnapshotBuffer* buffer = (OsSnapshotBuffer*)context;
    if (size > buffer->size - buffer->used)
    {
        return -WM_EINVAL;
    }
    memcpy(data, buffer->data + buffer->used, size);
    buffer->used += size;
    return 0;
}

int os_task_get_snapshot_size(OsTaskHandle task, uint32_t* out_size)
{
    OsSnapshotBuffer counter = { NULL, 0U, 0U };
    int status = 0;

    if (task == NULL || out_size == NULL)
    {
        return -WM_EINVAL;
    }
    status = os_task_write_snapshot(task, os_snapshot_buffer_write, &counter);
    *out_size = counter.used;
    return status;
}

int os_task_save_snapshot(
    OsTaskHandle task,
    uint8_t* buffer,
    uint32_t buffer_size,
    uint32_t* out_size
)
{
    OsSnapshotBuffer target = { buffer, buffer_size, 0U };
    int status = 0;

    if (task == NULL || buffer == NULL || buffer_size == 0U || out_size == NULL)
    {
        return -WM_EINVAL;
    }
    status = os_task_get_snapshot_size(task, out_size);
    if (status != 0)
    {
        return status;
    }
    if (buffer_size < *out_size)
    {
        return -WM_ETOOLONG;
    }
    return os_task_write_snapshot(task, os_snapshot_buffer_write, &target);
}

int os_task_load_snapshot(OsTaskHandle task, const uint8_t* buffer, uint32_t buffer_size)
{
    OsSnapshotBuffer source = { (uint8_t*)buffer, buffer_size, 0U };

    if (task == NULL || buffer == NULL || buffer_size == 0U)
    {
        return -WM_EINVAL;
    }
    return os_task_read_snapshot(task, os_snapshot_buffer_read, &source);
}

/* ---- Swapping ------------------------------------------------------------ */

/* What a swapped-out task keeps outside RAM goes: its state image and its memory. */
void os_swap_discard(OsTaskHandle task)
{
    os_page_image_drop(&task->swap_image);
    wm_memory_free(os_task_kept_memory(task));
}

/* Every swapped-out task's state, to fn, for a page store that leaves; the first error stops it. */
int os_swap_images_each(int (*fn)(OsPageImage* image, void* context), void* context)
{
    OsTaskHandle task = NULL;

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task->swap_image.count > 0U)
        {
            int status = fn(&task->swap_image, context);
            if (status != 0)
            {
                return status;
            }
        }
    }
    return 0;
}

static int os_memory_on_slots(WmMemory* memory, uint32_t first, uint32_t count)
{
    uint32_t index = 0U;
    uint32_t frames = memory != NULL ? wm_memory_frames(memory) : 0U;

    for (index = 0U; index < frames; ++index)
    {
        if (wm_memory_frame_slot(memory, index) - first < count)
        {
            return 1;
        }
    }
    return 0;
}

/*
 * A page store is gone with slots [first, first + count): every task with a
 * frame or its swapped-out state there ends as one that traps, with error;
 * the others go on. Between slices.
 */
void os_tasks_end_on_slots(uint32_t first, uint32_t count, uint32_t reason)
{
    OsTaskHandle task = NULL;

    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        uint32_t i = 0U;
        int on = task->state != OS_TASK_DEAD &&
                 ((task->wasm_instance != NULL && os_memory_on_slots(wm_instance_memory(task->wasm_instance), first, count)) ||
                  os_memory_on_slots(os_task_kept_memory(task), first, count));
        for (i = 0U; !on && task->state != OS_TASK_DEAD && i < task->swap_image.count; ++i)
        {
            on = task->swap_image.slots[i] - first < count;
        }
        if (!on)
        {
            continue;
        }
        os_swap_discard(task);
        os_set_last_error(task, "page store", wm_fail(WM_EIO, reason), -WM_EIO);
        os_task_record_error(task);
        os_record_task_exit(task, OS_TASK_EXIT_WASM_ERROR, 1U);
        os_set_task_dead(task);
    }
    os_recalculate_task_counters();
}

uint8_t os_task_is_swapped(OsTaskHandle task)
{
    return task != NULL && os_task_is_in_list(task) && task->swapped ? 1U : 0U;
}

/* A waiting task that wakes sooner than this keeps its block when frames will do. */
#ifndef OS_PAGE_COLD_MS
#define OS_PAGE_COLD_MS 10U
#endif

/* Waits, and will not wake within OS_PAGE_COLD_MS. */
static uint8_t os_task_is_cold(OsTaskHandle task)
{
    if (task->state != OS_TASK_WAITING)
    {
        return 0U;
    }
    return !task->wait_has_timeout ||
           (!os_time_reached(g_os.tick_ms, task->wake_tick_ms) && task->wake_tick_ms - g_os.tick_ms >= OS_PAGE_COLD_MS);
}

/* A task left alone long enough for its RAM to go ahead of need: no deadline, or one this far away. */
#ifndef OS_PAGE_CLEAN_COLD_MS
#define OS_PAGE_CLEAN_COLD_MS 1000U
#endif

static uint8_t os_task_is_left_alone(OsTaskHandle task)
{
    return task != g_os.current_task && !task->swapped && task->state == OS_TASK_WAITING &&
           task->wait_type != OS_TASK_WAIT_TRANSFER &&
           (!task->wait_has_timeout || (!os_time_reached(g_os.tick_ms, task->wake_tick_ms) &&
                                        task->wake_tick_ms - g_os.tick_ms >= OS_PAGE_CLEAN_COLD_MS));
}

int os_task_clean_one(void)
{
    OsTaskHandle task = NULL;
    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        WmMemory* memory = task->wasm_instance != NULL ? wm_instance_memory(task->wasm_instance) : NULL;
        uint32_t written = 0U;
        if (!task->wasm_started || memory == NULL || !os_task_is_left_alone(task))
        {
            continue;
        }
        if (wm_memory_clean(memory, &written) == 0 && written != 0U)
        {
            return 1;
        }
    }
    return 0;
}

int os_task_swap_out_one(OsTaskHandle for_task)
{
    OsTaskHandle task = NULL;
    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        if (task != for_task && task->wait_type != OS_TASK_WAIT_PAGE && task->priority <= for_task->priority &&
            os_task_is_left_alone(task) && os_task_swap_out(task) == 0)
        {
            return 1;
        }
    }
    return 0;
}

int os_task_block_out_one(int cold_only)
{
    OsTaskHandle task = NULL;
    for (task = g_os.task_list; task != NULL; task = task->next)
    {
        WmMemory* memory = task->wasm_instance != NULL ? wm_instance_memory(task->wasm_instance) : NULL;
        if (task == g_os.current_task || !task->wasm_started || task->swapped || memory == NULL ||
            task->wait_type == OS_TASK_WAIT_TRANSFER || wm_memory_block_frames(memory) == 0U ||
            (cold_only && !os_task_is_cold(task)))
        {
            continue;
        }
        if (wm_memory_block_out(memory) == 0)
        {
            return 1;
        }
    }
    return 0;
}

int os_task_swap_out(OsTaskHandle task)
{
    int result = 0;
    int status = 0;

    if (task == NULL)
    {
        return -WM_EINVAL;
    }
    if (!os_task_is_in_list(task))
    {
        return -WM_EBADH;
    }
    if (os_task_is_dead(task))
    {
        return -WM_EDEAD;
    }
    if (task->swapped)
    {
        return 0;
    }
    if (!os_page_store_on())
    {
        return -WM_EUNSUPPORTED;
    }
    if (g_os.current_task == task)
    {
        return -WM_EIO;
    }
    if (task->wasm_runtime == NULL)
    {
        return -WM_EDEAD;
    }
    /* A bus transfer is using its memory right now. */
    if (task->wait_type == OS_TASK_WAIT_TRANSFER)
    {
        return -WM_EBUSY;
    }

    /*
     * A started task leaves its state (stack, calls, globals, tables) in
     * the page store and its memory paged out, kept apart from the rest,
     * which is freed: it comes back from that state with the same memory.
     * One that has not started has nothing to keep and starts afresh.
     */
    if (task->wasm_started)
    {
        WmMemory* memory = wm_instance_memory(task->wasm_instance);
        /* A memory in one block leaves RAM whole first; its frames are then stored as any paged ones. */
        result = memory != NULL ? wm_memory_block_out(memory) : 0;
        if (result != 0)
        {
            /* As for a failed write of the state: the task stays in RAM. */
            status = -WM_EIO;
            os_set_last_error(task, "swap_out", result, status);
            return status;
        }
        status = os_page_image_save(&task->swap_image, task->wasm_runtime, task->wasm_instance, &result);
        if (status != 0)
        {
            os_set_last_error(task, "swap_out", result, status);
            return status;
        }
        if (memory != NULL)
        {
            uint32_t index = 0U;
            for (index = 0U; index < wm_memory_frames(memory); ++index)
            {
                if (wm_memory_frame_look(memory, index) >= 0)
                {
                    (void)wm_memory_frame_take(memory, index);
                }
            }
        }
        /* The memory stays in the task's store (decision 18), whichever instance made it; the rest goes. */
        os_task_drop_wasm(task, 1U);
    }
    else
    {
        os_task_drop_wasm(task, 0U);
    }
    task->swapped = 1U;
    os_clear_last_error();
    return 0;
}

int os_task_swap_in(OsTaskHandle task)
{
    int status = 0;
    uint8_t has_state = 0U;

    if (task == NULL)
    {
        return -WM_EINVAL;
    }
    if (!os_task_is_in_list(task))
    {
        return -WM_EBADH;
    }
    if (!task->swapped)
    {
        return 0;
    }
    has_state = task->swap_image.count > 0U;

    /* The new instance is made on the memory its store kept, and its state read over it (os_task_create_wasm). */
    status = os_task_create_wasm(task, task->wasm_bytes, task->wasm_size, task->entry_function_name,
                                 task->stack_size);
    if (status != 0)
    {
        /* The state and the memory stay; the task can be brought back later. */
        int previous = g_os.last_error.result;
        uint32_t why = g_os.last_error.reason;
        os_task_drop_wasm(task, 1U);
        os_set_last_error(task, "swap_in", previous != 0 ? wm_fail(-previous, why) : OS_FAIL(RUNTIME_NOT_RECREATED), status);
        return status;
    }

    if (has_state)
    {
        os_task_continue_from_snapshot(task);
    }
    task->swapped = 0U;
    if (task->swap_return_pending && task->swap_return_offset <= os_task_stack_bytes(task) - sizeof(uint32_t))
    {
        memcpy(wm_runtime_stack(task->wasm_runtime, NULL) + task->swap_return_offset, &task->swap_return_value,
               sizeof(uint32_t));
    }
    task->swap_return_pending = 0U;
    os_swap_discard(task);
    os_clear_last_error();
    return 0;
}

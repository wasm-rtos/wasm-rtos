/*
 * A task's memory: its limit and what it uses, reading and writing it from
 * the host, and the program memory a call reads or writes (os_guest_*),
 * paged or not, pinned while a device works on it.
 */
#include "os_kernel.h"

static int os_task_memory(OsTaskHandle task, WmMemory** out_memory);
static uint32_t os_task_linear_memory_size(OsTaskHandle task);
static uint32_t os_task_resident_memory_size(OsTaskHandle task);

/*
 * The interpreter asks before a task's memory or a table is made or grows (vm decision 25): bytes is what the
 * task's memories and tables would then hold. A store that is no task's (a loader's own, a host's) may grow.
 */
int os_store_growing(void* host, WmStore* store, uint8_t kind, size_t bytes)
{
    OsTaskHandle task = (OsTaskHandle)host;
    (void)store;
    (void)kind;
    /* Back from swap a task gets its own again (its tables made anew): growth only is held to the limit. */
    return task == NULL || task->memory_limit == 0U || task->swapped || bytes <= task->memory_limit;
}

int os_task_set_memory_limit(OsTaskHandle task, uint32_t bytes)
{
    if (task == NULL)
    {
        return -WM_EINVAL;
    }
    if (!os_task_is_in_list(task))
    {
        return -WM_EBADH;
    }
    /* Asked by the interpreter before the task's memory or a table grows (os_store_growing). */
    task->memory_limit = bytes;
    return 0;
}

int os_task_get_memory_usage(OsTaskHandle task, OsTaskMemoryUsage* out_usage)
{
    if (task == NULL || out_usage == NULL)
    {
        return -WM_EINVAL;
    }
    if (!os_task_is_in_list(task))
    {
        return -WM_EBADH;
    }

    memset(out_usage, 0, sizeof(*out_usage));
    out_usage->stack_limit_bytes = task->stack_size;
    if (task->wasm_runtime != NULL)
    {
        /* The interpreter keeps two guard slots around the stack. */
        (void)wm_runtime_stack(task->wasm_runtime, &out_usage->stack_bytes);
        out_usage->stack_bytes += 2U * (uint32_t)sizeof(uint32_t);
        out_usage->linear_memory_bytes = os_task_linear_memory_size(task);
        out_usage->resident_memory_bytes = os_task_resident_memory_size(task);
        out_usage->stored_memory_bytes = task->wasm_instance != NULL && wm_instance_memory(task->wasm_instance) != NULL
            ? wm_memory_stored(wm_instance_memory(task->wasm_instance)) : 0U;
        out_usage->block_memory_bytes = task->wasm_instance != NULL && wm_instance_memory(task->wasm_instance) != NULL
            ? wm_memory_block_frames(wm_instance_memory(task->wasm_instance)) * wm_frame_size() : 0U;
        out_usage->code_bytes = wm_module_code_bytes(task->wasm_module);
    }
    out_usage->stack_peak_bytes = os_task_stack_peak(task);
    /* The task's store (decision 18): what is shared is charged to none; 0 without WM_STORE_BYTES. */
    if (task->store != NULL)
    {
        out_usage->interpreter_bytes = (uint32_t)wm_store_bytes(task->store);
        out_usage->interpreter_peak_bytes = (uint32_t)wm_store_peak_bytes(task->store);
    }
    /* The kernel's copy of the program: shared with its other processes, reported for each. */
    if (task->process != NULL)
    {
        const OsProgram* program = task->process->program;
        out_usage->image_bytes = program->owned_bytes != NULL || program->file.copy != NULL ? program->size : 0U;
    }
    out_usage->swap_bytes = task->swapped ? task->swap_image.bytes : 0U;
    if (os_task_kept_memory(task) != NULL)
    {
        WmMemory* kept = os_task_kept_memory(task);
        (void)wm_memory_data(kept, &out_usage->linear_memory_bytes);
        out_usage->resident_memory_bytes = wm_memory_resident(kept);
        out_usage->stored_memory_bytes = wm_memory_stored(kept);
    }
    out_usage->kernel_bytes = (uint32_t)sizeof(struct OsTask);
    out_usage->total_bytes = out_usage->image_bytes + out_usage->kernel_bytes +
        (out_usage->interpreter_bytes != 0U
            ? out_usage->interpreter_bytes
            : out_usage->stack_bytes + out_usage->resident_memory_bytes + out_usage->code_bytes);
    return 0;
}

/* The status for what the interpreter said about a memory access. */
static int os_memory_status(int result)
{
    if (result == 0)
    {
        return 0;
    }
    return result == -WM_ENOMEM ? -WM_ENOMEM : -WM_EFAULT;
}

int os_task_read_memory(
    OsTaskHandle task,
    uint32_t wasm_address,
    uint8_t* out_buffer,
    uint32_t byte_count
)
{
    WmMemory* memory = NULL;
    int status = 0;

    if (byte_count > 0U && out_buffer == NULL)
    {
        return -WM_EINVAL;
    }

    status = os_task_memory(task, &memory);
    if (status != 0)
    {
        return status;
    }
    if (memory == NULL)
    {
        return byte_count == 0U && wasm_address == 0U ? 0 : -WM_EFAULT;
    }
    return os_memory_status(wm_memory_read(memory, wasm_address, out_buffer, byte_count));
}

int os_task_write_memory(
    OsTaskHandle task,
    uint32_t wasm_address,
    const uint8_t* buffer,
    uint32_t byte_count
)
{
    WmMemory* memory = NULL;
    int status = 0;

    if (byte_count > 0U && buffer == NULL)
    {
        return -WM_EINVAL;
    }

    status = os_task_memory(task, &memory);
    if (status != 0)
    {
        return status;
    }
    if (memory == NULL)
    {
        return byte_count == 0U && wasm_address == 0U ? 0 : -WM_EFAULT;
    }
    return os_memory_status(wm_memory_write(memory, wasm_address, buffer, byte_count));
}

/* The size of the task's linear memory, 0 without one. */
static uint32_t os_task_linear_memory_size(OsTaskHandle task)
{
    WmMemory* memory = task->wasm_instance != NULL ? wm_instance_memory(task->wasm_instance) : NULL;
    uint32_t size = 0U;

    if (memory != NULL)
    {
        (void)wm_memory_data(memory, &size);
    }
    return size;
}

/* The part of the task's linear memory in RAM, 0 without one. */
static uint32_t os_task_resident_memory_size(OsTaskHandle task)
{
    WmMemory* memory = task->wasm_instance != NULL ? wm_instance_memory(task->wasm_instance) : NULL;

    return memory != NULL ? wm_memory_resident(memory) : 0U;
}

/* The task's linear memory to reach now; NULL (and 0) when the program has none. */
static int os_task_memory(OsTaskHandle task, WmMemory** out_memory)
{
    if (task == NULL || out_memory == NULL)
    {
        return -WM_EINVAL;
    }

    *out_memory = NULL;

    if (!os_task_is_in_list(task))
    {
        return -WM_EBADH;
    }

    /* A swapped-out task keeps its memory, paged, in its store: reaching it brings its frames back. */
    if (task->swapped)
    {
        *out_memory = os_task_kept_memory(task);
        return *out_memory != NULL ? 0 : -WM_EBUSY;
    }

    if (task->wasm_runtime == NULL)
    {
        return -WM_EDEAD;
    }

    *out_memory = task->wasm_instance != NULL ? wm_instance_memory(task->wasm_instance) : NULL;
    return 0;
}

/* The wasm address of a host pointer into the task's one-block memory; a paged memory has none. */
int os_task_get_memory_address(
    OsTaskHandle task,
    const void* memory,
    uint32_t byte_count,
    uint32_t* out_wasm_address
)
{
    WmMemory* wasm_memory = NULL;
    uint8_t* data = NULL;
    uint32_t memory_size = 0U;
    uintptr_t memory_address = (uintptr_t)memory;
    uintptr_t offset = 0U;
    int status = 0;

    if (task == NULL || memory == NULL || out_wasm_address == NULL)
    {
        return -WM_EINVAL;
    }

    *out_wasm_address = 0U;

    status = os_task_memory(task, &wasm_memory);
    if (status != 0)
    {
        return status == -WM_EDEAD ? -WM_EFAULT : status;
    }
    data = wasm_memory != NULL ? wm_memory_data(wasm_memory, &memory_size) : NULL;
    if (data == NULL || memory_address < (uintptr_t)data)
    {
        return -WM_EFAULT;
    }

    offset = memory_address - (uintptr_t)data;
    if (offset > (uintptr_t)memory_size ||
        byte_count > memory_size - (uint32_t)offset)
    {
        return -WM_EFAULT;
    }

    *out_wasm_address = (uint32_t)offset;
    return 0;
}

int os_guest_begin(uint32_t* raw_return)
{
    return os_import_wait_begin(raw_return);
}

int os_guest_end(void)
{
    return os_import_wait_end(1U);
}

int os_guest_check(uint32_t address, uint32_t length)
{
    WmMemory* memory = NULL;
    int status = os_task_memory(g_os.current_task, &memory);

    if (status != 0)
    {
        return status;
    }
    return os_host_memory_in_bounds(memory, address, length) ? 0 : -WM_EFAULT;
}

/*
 * What an access to the current task's memory in bounds came to: a failure
 * there (a paged memory whose frame could not come back) also ends the
 * program's call with that trap once the host function returns, as if the
 * program had touched the frame itself.
 */
static int os_guest_fault(int result)
{
    if (result != 0 && g_os.current_task != 0 && g_os.current_task->wasm_runtime != 0)
    {
        (void)wm_trap(g_os.current_task->wasm_runtime, result);
    }
    return os_memory_status(result);
}

int os_guest_read(uint32_t address, void* out, uint32_t length)
{
    WmMemory* memory = NULL;
    int status = os_task_memory(g_os.current_task, &memory);

    if (status != 0 || memory == NULL)
    {
        return status != 0 || length != 0U || address != 0U ? -WM_EFAULT : 0;
    }
    if (!os_host_memory_in_bounds(memory, address, length))
    {
        return -WM_EFAULT;
    }
    return os_guest_fault(wm_memory_read(memory, address, out, length));
}

int os_guest_write(uint32_t address, const void* data, uint32_t length)
{
    WmMemory* memory = NULL;
    int status = os_task_memory(g_os.current_task, &memory);

    if (status != 0 || memory == NULL)
    {
        return status != 0 || length != 0U || address != 0U ? -WM_EFAULT : 0;
    }
    if (!os_host_memory_in_bounds(memory, address, length))
    {
        return -WM_EFAULT;
    }
    return os_guest_fault(wm_memory_write(memory, address, data, length));
}

/* A task's frames of a range go back to the page store's choosing, if the task is still there. */
static void os_guest_unpin(uint32_t task_id, uint32_t address, uint32_t length)
{
    OsTaskHandle task = os_task_find_by_id(task_id);
    WmMemory* memory = NULL;

    if (task != NULL && os_task_memory(task, &memory) == 0 && memory != NULL)
    {
        (void)wm_memory_pin(memory, address, length, -1);
    }
}

static OsGuestKept* os_guest_copy_of(const OsGuestBuffer* buffer)
{
    return (OsGuestKept*)(void*)(buffer->data - offsetof(OsGuestKept, data));
}

/* Write a copy back into its task's memory, if the task is still there. */
static int os_guest_copy_write_back(const OsGuestKept* copy)
{
    OsTaskHandle task = (copy->access & OS_GUEST_OUT) != 0U && !copy->pinned ? os_task_find_by_id(copy->task_id) : NULL;

    if (copy->pinned)
    {
        os_guest_unpin(copy->task_id, copy->address, copy->length);
    }
    if (task == NULL)
    {
        return 0;
    }
    /* During the task's own call a failure traps it; a background transfer's end only reports it. */
    return task == g_os.current_task ? os_guest_write(copy->address, copy->data, copy->length)
                                     : os_task_write_memory(task, copy->address, copy->data, copy->length);
}

int os_guest_buffer_open(OsGuestBuffer* buffer, uint32_t address, uint32_t length, uint8_t access)
{
    WmMemory* memory = NULL;
    OsGuestKept* copy = NULL;
    int status = os_task_memory(g_os.current_task, &memory);

    memset(buffer, 0, sizeof(*buffer));
    if (status != 0)
    {
        return status;
    }
    if (!os_host_memory_in_bounds(memory, address, length))
    {
        return -WM_EFAULT;
    }
    buffer->address = address;
    buffer->length = length;
    buffer->task_id = g_os.current_task->id;
    buffer->access = access;
    if (length == 0U)
    {
        return 0;
    }
    status = os_guest_fault(wm_memory_pointer(memory, address, length, &buffer->data));
    if (status != 0)
    {
        return status;
    }
    if (buffer->data != NULL)
    {
        /*
         * The bytes stay where they are while the port has a pointer into
         * them: a paged memory's frame stays in RAM, and a block of the frame
         * pool does not move. They are in RAM now, so pinning makes no frame
         * and takes none.
         */
        if (wm_memory_pin(memory, address, length, 1) != 0)
        {
            buffer->data = NULL;
            return -WM_ENOMEM;
        }
        buffer->pinned = 1U;
        return 0;
    }
    /* Split across pages: the port works on a copy. */
    copy = (OsGuestKept*)malloc(offsetof(OsGuestKept, data) + length);
    if (copy == NULL)
    {
        return -WM_ENOMEM;
    }
    copy->next = NULL;
    copy->address = address;
    copy->length = length;
    copy->task_id = buffer->task_id;
    copy->access = access;
    copy->pinned = 0U;
    status = os_guest_fault(wm_memory_read(memory, address, copy->data, length));
    if (status != 0)
    {
        free(copy);
        return status;
    }
    buffer->data = copy->data;
    buffer->copied = 1U;
    return 0;
}

int os_guest_buffer_close(OsGuestBuffer* buffer)
{
    int status = buffer->copied ? os_guest_copy_write_back(os_guest_copy_of(buffer)) : 0;

    os_guest_buffer_drop(buffer);
    return status;
}

void os_guest_buffer_drop(OsGuestBuffer* buffer)
{
    if (buffer->copied)
    {
        free(os_guest_copy_of(buffer));
    }
    if (buffer->pinned)
    {
        os_guest_unpin(buffer->task_id, buffer->address, buffer->length);
    }
    buffer->data = NULL;
    buffer->copied = 0U;
    buffer->pinned = 0U;
    buffer->length = 0U;
}

void os_guest_buffer_keep(OsGuestBuffer* buffer, OsGuestKept** list)
{
    OsGuestKept* kept = buffer->copied ? os_guest_copy_of(buffer) : NULL;

    if (buffer->pinned)
    {
        /* Only the range, to unpin when the transfer ends; without memory for it the frames stay pinned. */
        kept = (OsGuestKept*)malloc(offsetof(OsGuestKept, data));
        if (kept != NULL)
        {
            kept->address = buffer->address;
            kept->length = buffer->length;
            kept->task_id = buffer->task_id;
            kept->access = 0U;
            kept->pinned = 1U;
        }
    }
    if (kept != NULL)
    {
        kept->next = *list;
        *list = kept;
    }
    buffer->data = NULL;
    buffer->copied = 0U;
    buffer->pinned = 0U;
    buffer->length = 0U;
}

int os_guest_kept_close(OsGuestKept** list)
{
    int status = 0;

    while (*list != NULL)
    {
        OsGuestKept* copy = *list;
        int one = os_guest_copy_write_back(copy);
        if (one != 0)
        {
            status = one;
        }
        *list = copy->next;
        free(copy);
    }
    return status;
}

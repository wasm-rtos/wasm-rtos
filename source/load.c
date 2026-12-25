/*
 * A task's program: its metadata (the custom section "wasm-rtos.app"),
 * loading and instantiating its module, its entry function (found,
 * checked, called with the task's arguments, its results kept), and
 * letting it all go when the task ends.
 */
#include "os_kernel.h"

static int os_check_module_imports(OsTaskHandle task, const struct OsImportLink* link);
static const char* os_detect_entry_function(WmInstance* instance);
static int os_validate_entry_function(OsTaskHandle task);
static int os_find_entry_function(OsTaskHandle task, const char* entry_function_name);

static uint8_t os_read_leb_u32(const uint8_t** cursor, const uint8_t* end, uint32_t* out_value)
{
    uint32_t value = 0U;
    uint32_t shift = 0U;

    while (*cursor < end && shift < 35U)
    {
        uint8_t byte = *(*cursor)++;
        value |= (uint32_t)(byte & 0x7FU) << shift;
        if ((byte & 0x80U) == 0U)
        {
            *out_value = value;
            return 1U;
        }
        shift += 7U;
    }
    return 0U;
}

static uint32_t os_read_le_u32(const uint8_t* bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8U) |
           ((uint32_t)bytes[2] << 16U) | ((uint32_t)bytes[3] << 24U);
}

/*
 * Find the custom section "wasm-rtos.app": records of a key byte, a LEB128
 * length and that many bytes. Unknown keys are skipped. A module the parser
 * cannot walk is left to the interpreter to reject; a malformed section is an error.
 */
int os_read_app_metadata(const uint8_t* bytes, uint32_t size, OsAppMetadata* out_metadata)
{
    static const char name[] = "wasm-rtos.app";
    const uint8_t* cursor = bytes + 8U;
    const uint8_t* end = bytes + size;

    memset(out_metadata, 0, sizeof(*out_metadata));
    if (size < 8U)
    {
        return 0;
    }

    while (cursor < end)
    {
        uint8_t id = *cursor++;
        uint32_t section_size = 0U;
        const uint8_t* section_end = NULL;
        uint32_t name_length = 0U;

        if (!os_read_leb_u32(&cursor, end, &section_size) || section_size > (uint32_t)(end - cursor))
        {
            return 0;
        }
        section_end = cursor + section_size;
        if (id == 0U && os_read_leb_u32(&cursor, section_end, &name_length) &&
            name_length == sizeof(name) - 1U && name_length <= (uint32_t)(section_end - cursor) &&
            memcmp(cursor, name, name_length) == 0)
        {
            cursor += name_length;
            while (cursor < section_end)
            {
                uint8_t key = *cursor++;
                uint32_t length = 0U;

                if (!os_read_leb_u32(&cursor, section_end, &length) || length > (uint32_t)(section_end - cursor))
                {
                    return -WM_EINVAL;
                }
                if (key == OS_APP_KEY_ABI_VERSION || key == OS_APP_KEY_STACK_SIZE)
                {
                    if (length != 4U)
                    {
                        return -WM_EINVAL;
                    }
                    if (key == OS_APP_KEY_ABI_VERSION)
                    {
                        out_metadata->abi_version = os_read_le_u32(cursor);
                    }
                    else
                    {
                        out_metadata->stack_size = os_read_le_u32(cursor);
                    }
                }
                else if (key == OS_APP_KEY_NAME)
                {
                    out_metadata->name = cursor;
                    out_metadata->name_length = length;
                }
                cursor += length;
            }
        }
        cursor = section_end;
    }
    return 0;
}

/*
 * An instantiation that failed once its imports were linked leaves the
 * instance in the store (wm.h): its functions might be in tables it
 * imported. Programs import only functions (os_resolve_import), so none
 * are, and it goes now; a memory it was made on stays the store's.
 */
static void os_drop_failed_instance(OsTaskHandle task)
{
    wm_instance_free(task->wasm_instance);
    task->wasm_instance = NULL;
}

/* The task's instance in its store: on the memory the store kept (back from swap), or new. */
static int os_task_instantiate(OsTaskHandle task, WmMemory* kept, OsImportLink* link)
{
    return kept != NULL
        ? wm_instance_new_with_memory(&task->wasm_instance, task->store, task->wasm_module, kept, os_resolve_import, link)
        : wm_instance_new(&task->wasm_instance, task->store, task->wasm_module, NULL, os_resolve_import, link);
}

WmMemory* os_task_kept_memory(OsTaskHandle task)
{
    return task->store != NULL && task->wasm_instance == NULL ? wm_store_memory(task->store, 0U) : NULL;
}

/* One more hold on the module tasks of the host share for these bytes, loaded by the first. */
static int os_shared_module_take(OsTaskHandle task, const uint8_t* bytes, uint32_t size)
{
    OsSharedModule* shared = g_os.shared_modules;
    int result = 0;

    /* The same place, not the same contents: the host keeps the bytes there as long as a task of them is left. */
    while (shared != NULL && (shared->bytes != bytes || shared->size != size))
    {
        shared = shared->next;
    }
    if (shared == NULL)
    {
        if ((shared = (OsSharedModule*)calloc(1U, sizeof(*shared))) == NULL)
        {
            return OS_FAIL(MODULE_OUT_OF_MEMORY);
        }
        if ((result = wm_module_load(&shared->module, NULL, bytes, size)) != 0)
        {
            free(shared);
            return result;
        }
        shared->bytes = bytes;
        shared->size = size;
        shared->next = g_os.shared_modules;
        g_os.shared_modules = shared;
    }
    ++shared->references;
    task->shared_module = shared;
    task->wasm_module = shared->module;
    return 0;
}

/* The task's hold let go, its instances gone: the module goes with the last one. */
static void os_shared_module_release(OsTaskHandle task)
{
    OsSharedModule* shared = task->shared_module;
    OsSharedModule** link = &g_os.shared_modules;

    task->shared_module = NULL;
    if (shared == NULL || --shared->references > 0U)
    {
        return;
    }
    while (*link != shared)
    {
        link = &(*link)->next;
    }
    *link = shared->next;
    wm_module_free(shared->module);
    free(shared);
}

/*
 * The task's module: its program's, shared with the program's other
 * processes; or, for a task the host created, one it shares with the
 * others created from the same bytes (decision 30).
 */
static int os_task_load_module(OsTaskHandle task, const uint8_t* wasm_bytes, uint32_t wasm_size)
{
    if (task->process != NULL)
    {
        int result = g_os.proc->module_take(task->process->program, &task->wasm_module);
        if (result != 0)
        {
            return result;
        }
        return 0;
    }
    return os_shared_module_take(task, wasm_bytes, wasm_size);
}

static int os_task_build(
    OsTaskHandle task,
    uint8_t* wasm_bytes,
    uint32_t wasm_size,
    const char* entry_function_name,
    uint32_t stack_size
)
{
    int result = 0;
    OsImportLink link;
    WmMemory* kept = NULL;

    /* Everything the task makes in the interpreter is its store's (decision 18), as long as the task lives. */
    if (task->store == NULL && (task->store = wm_store_new(task)) == NULL)
    {
        return -WM_ENOMEM;
    }
    /* Back from swap: the store kept the memory, and the program goes on from its state. */
    kept = task->swapped ? os_task_kept_memory(task) : NULL;

    /*
     * At most stack_size bytes, values and return addresses together, so no room beside it for the latter: the
     * stack starts small and grows as calls need (vm decision 27).
     */
    task->wasm_runtime = wm_runtime_new(task->store, stack_size, 0U);
    if (task->wasm_runtime == NULL)
    {
        return -WM_ENOMEM;
    }

    result = os_task_load_module(task, wasm_bytes, wasm_size);
    if (result != 0)
    {
        int status = os_wasm_result_to_status(result);
        task->wasm_module = NULL;
        os_set_last_error(task, "parse_module", result, status);
        return status;
    }

    /*
     * A loader's program (decision 16): the first that takes it builds it in the task's store and starts it;
     * the kernel's own path otherwise. Back from swap (decision 17) it builds on the memory the store kept
     * and nothing starts again.
     */
    for (uint32_t i = 0; i < g_os.loader_count; ++i)
    {
        const OsLoader* loader = g_os.loaders[i];
        WmMemory* kept_memory = kept;
        void* process = NULL;
        WmInstance* instance = NULL;
        result = loader->build(loader->context, task->store, task->wasm_module,
                               task->process != NULL ? task->process->image_path : NULL, kept_memory, os_loader_host_import,
                               NULL, &process, &instance);
        if (result == OS_NOT_MINE)
        {
            continue;
        }
        /* Kept on failure too: free releases what the build made. */
        task->loader = loader;
        task->loader_process = process;
        task->wasm_instance = instance;
        if (result == 0 && instance == 0)
        {
            result = OS_FAIL(LOADER_MADE_NO_INSTANCE);
        }
        if (result != 0)
        {
            int status = os_wasm_result_to_status(result);
            os_set_last_error(task, "load", result, status);
            return status;
        }
        if (kept_memory == 0 && loader->start != 0 && (result = loader->start(process, task->wasm_runtime)) != 0)
        {
            os_set_last_error(task, "start", result, -WM_EBADPROGRAM);
            return -WM_EBADPROGRAM;
        }
        /* Look only in the program: a library may export the same name. */
        return os_find_entry_function(task, entry_function_name);
    }

    memset(&link, 0, sizeof(link));
    link.program = task->wasm_module;
    result = os_task_instantiate(task, kept, &link);
    if (result != 0)
    {
        int status = os_wasm_result_to_status(result);
        os_drop_failed_instance(task);
        os_set_last_error(task, "load_module", result, status);
        return status;
    }

    {
        int status = os_check_module_imports(task, &link);
        if (status != 0)
        {
            return status;
        }
    }

    /* What the program's start does is its own: a call stack it exhausts is no reason to make room. */
    result = kept != NULL ? 0 : wm_instance_start(task->wasm_instance, task->wasm_runtime);
    if (result != 0)
    {
        os_set_last_error(task, "start", result, -WM_EBADPROGRAM);
        return -WM_EBADPROGRAM;
    }

    return os_find_entry_function(task, entry_function_name);
}

int os_task_create_wasm(
    OsTaskHandle task,
    uint8_t* wasm_bytes,
    uint32_t wasm_size,
    const char* entry_function_name,
    uint32_t stack_size
)
{
    /*
     * Short of RAM: a task left alone swaps out and the task is built again, on the memory its store kept if it
     * has one; back from swap its state is read in the same try, so short of RAM there it gets room too
     * (decision 19).
     */
    for (;;)
    {
        int result = 0;
        int status = os_task_build(task, wasm_bytes, wasm_size, entry_function_name, stack_size);
        if (status == 0 && task->swapped && task->swap_image.count > 0U &&
            (status = g_os.page->image_load(&task->swap_image, task->wasm_runtime, task->wasm_instance, &result)) !=
                0)
        {
            os_set_last_error(task, "swap_in", result != 0 ? result : OS_FAIL(STATE_NOT_READ), status);
        }
        if (status != -WM_ENOMEM || g_os.page == NULL || !g_os.page->swap_out_one(task))
        {
            return status;
        }
        os_task_drop_wasm(task, task->swapped);
    }
}

static int os_find_entry_function(OsTaskHandle task, const char* entry_function_name)
{
    WmExtern entry;
    int result = 0;

    if (entry_function_name == NULL || entry_function_name[0] == '\0')
    {
        entry_function_name = os_detect_entry_function(task->wasm_instance);
        if (entry_function_name == NULL)
        {
            os_set_last_error(task, "find_function", OS_FAIL(NO_ENTRY_POINT), -WM_EBADPROGRAM);
            return -WM_EBADPROGRAM;
        }
        task->entry_function_name = entry_function_name;
    }

    result = wm_instance_export(task->wasm_instance, entry_function_name, (uint32_t)strlen(entry_function_name), &entry);
    if (result == 0 && entry.kind != WM_EXTERN_FUNC)
    {
        result = OS_FAIL(FUNCTION_LOOKUP);
    }
    if (result != 0)
    {
        int status = os_wasm_result_to_status(result);
        os_set_last_error(task, "find_function", result, status);
        return status;
    }
    task->wasm_entry_function = entry.as.func;

    return os_validate_entry_function(task);
}

static OsValueType os_value_type(uint8_t wasm_type)
{
    switch (wasm_type)
    {
        case WM_I32: return OS_VALUE_TYPE_I32;
        case WM_I64: return OS_VALUE_TYPE_I64;
        case WM_F32: return OS_VALUE_TYPE_F32;
        case WM_F64: return OS_VALUE_TYPE_F64;
        default: return (OsValueType)-1;
    }
}

static int os_validate_entry_function(OsTaskHandle task)
{
    const uint8_t* params = NULL;
    const uint8_t* results = NULL;
    uint32_t argument_count = 0U;
    uint32_t return_count = 0U;
    uint32_t result_slots = 0U;

    if (task == NULL || task->wasm_entry_function == NULL)
    {
        return -WM_EINVAL;
    }

    wm_func_type(task->wasm_entry_function, &params, &argument_count, &results, &return_count);

    if (argument_count != task->entry_arg_count)
    {
        os_set_last_error(task, "validate_entry_signature", OS_FAIL(ENTRY_ARGUMENT_COUNT), -WM_EINVAL);
        return -WM_EINVAL;
    }

    for (uint32_t argument_index = 0U; argument_index < argument_count; ++argument_index)
    {
        OsValueType wasm_type = os_value_type(params[argument_index]);

        if (wasm_type == (OsValueType)-1)
        {
            os_set_last_error(task, "validate_entry_signature", OS_FAIL(ENTRY_ARGUMENT_TYPE), -WM_EUNSUPPORTED);
            return -WM_EUNSUPPORTED;
        }
        if (wasm_type != task->entry_args[argument_index].type)
        {
            os_set_last_error(task, "validate_entry_signature", OS_FAIL(ENTRY_ARGUMENT_MISMATCH), -WM_EINVAL);
            return -WM_EINVAL;
        }
    }

    os_task_free_return_values(task);
    free(task->wasm_results);
    task->wasm_results = NULL;
    if (return_count == 0U)
    {
        return 0;
    }

    for (uint32_t return_index = 0U; return_index < return_count; ++return_index)
    {
        if (os_value_type(results[return_index]) == (OsValueType)-1)
        {
            os_set_last_error(task, "validate_entry_signature", OS_FAIL(ENTRY_RETURN_TYPE), -WM_EBADPROGRAM);
            return -WM_EBADPROGRAM;
        }
        result_slots += wm_type_slots(results[return_index]);
    }

    task->entry_return_values = (OsValue*)calloc(return_count, sizeof(OsValue));
    task->wasm_results = (uint32_t*)calloc(result_slots, sizeof(uint32_t));
    if (task->entry_return_values == NULL || task->wasm_results == NULL)
    {
        os_task_free_return_values(task);
        free(task->wasm_results);
        task->wasm_results = NULL;
        return -WM_ENOMEM;
    }

    task->entry_return_count = return_count;
    task->entry_return_code = 0U;
    for (uint32_t return_index = 0U; return_index < return_count; ++return_index)
    {
        task->entry_return_values[return_index].type = os_value_type(results[return_index]);
    }

    return 0;
}

/* A value's slots: one for 32-bit types, two for 64-bit ones. */
static uint32_t os_value_slots(const OsValue* value)
{
    return value->type == OS_VALUE_TYPE_I64 || value->type == OS_VALUE_TYPE_F64 ? 2U : 1U;
}

int os_capture_entry_return_value(OsTaskHandle task)
{
    uint32_t slot = 0U;

    if (task == NULL || task->wasm_entry_function == NULL)
    {
        return -WM_EINVAL;
    }

    if (task->entry_return_count == 0U)
    {
        task->entry_return_code = 0U;
        return 0;
    }

    for (uint32_t return_index = 0U; return_index < task->entry_return_count; ++return_index)
    {
        OsValue* return_value = &task->entry_return_values[return_index];
        uint32_t slots = os_value_slots(return_value);

        memcpy(&return_value->value, task->wasm_results + slot, slots * sizeof(uint32_t));
        slot += slots;
    }

    if (task->entry_return_values[0].type == OS_VALUE_TYPE_I32)
    {
        task->entry_return_code = task->entry_return_values[0].value.i32;
    }
    else
    {
        task->entry_return_code = 0U;
    }

    return 0;
}

int os_call_entry_function(OsTaskHandle task, int* out_result)
{
    uint32_t* arguments = NULL;
    uint32_t slot = 0U;

    if (task == NULL || task->wasm_entry_function == NULL || out_result == NULL)
    {
        return -WM_EINVAL;
    }

    if (task->entry_arg_count > 0U)
    {
        arguments = (uint32_t*)calloc((size_t)task->entry_arg_count * 2U, sizeof(uint32_t));
        if (arguments == NULL)
        {
            *out_result = OS_FAIL(ENTRY_ARGUMENTS_NO_MEMORY);
            return -WM_ENOMEM;
        }

        for (uint32_t argument_index = 0U; argument_index < task->entry_arg_count; ++argument_index)
        {
            const OsValue* argument = &task->entry_args[argument_index];
            uint32_t slots = os_value_slots(argument);

            memcpy(arguments + slot, &argument->value, slots * sizeof(uint32_t));
            slot += slots;
        }
    }

    *out_result = wm_call(task->wasm_runtime, task->wasm_entry_function, arguments, task->wasm_results);
    free(arguments);
    return 0;
}

/* What the task made in the interpreter goes; its memory too, unless keep_memory (swap). */
void os_task_drop_wasm(OsTaskHandle task, uint8_t keep_memory)
{
    if (task == NULL)
    {
        return;
    }

    task->wasm_started = 0U;
    task->wasm_needs_resume = 0U;
    task->wasm_entry_function = NULL;

    if (task->loader != NULL)
    {
        task->loader->free(task->loader_process);
        task->loader = NULL;
        task->loader_process = NULL;
        task->wasm_instance = NULL;
    }
    if (task->wasm_runtime != NULL)
    {
        (void)os_task_stack_peak(task);
    }
    /*
     * The store frees the rest in its order (decision 18): the instances (a loader's too) and the runtime; then
     * its memories unless they are kept. A program's module is the program's, freed after its last instance;
     * one tasks of the host share goes with the last of them.
     */
    if (task->store != NULL)
    {
        WmMemory* memory = NULL;
        wm_store_release(task->store);
        while (!keep_memory && (memory = wm_store_memory(task->store, 0U)) != NULL)
        {
            wm_memory_free(memory);
        }
    }
    os_shared_module_release(task);
    /* RAM given up for good wakes those that wait for it; a swap-in that failed gave back only what it took. */
    if (!keep_memory || !task->swapped)
    {
        os_memory_freed();
    }
    task->wasm_instance = NULL;
    task->wasm_runtime = NULL;
    task->wasm_module = NULL;
    free(task->wasm_results);
    task->wasm_results = NULL;
}

/* Reject a program whose function imports are not all answered, before any of its code runs. */
static int os_check_module_imports(OsTaskHandle task, const OsImportLink* link)
{
    char* detail = g_os.last_error.detail;
    const uint32_t detail_size = (uint32_t)sizeof(g_os.last_error.detail);
    uint32_t length = 0U;
    const char* parts[3];
    uint32_t part_lengths[3];
    uint32_t part_index = 0U;

    if (link->missing == 0U)
    {
        return 0;
    }
    /* The failure first (it clears the detail), then which imports in the detail. */
    os_set_last_error(task, "check_imports", OS_FAIL(MISSING_IMPORT), -WM_EBADPROGRAM);

    parts[0] = link->module;
    part_lengths[0] = link->module_length;
    parts[1] = ".";
    part_lengths[1] = 1U;
    parts[2] = link->name;
    part_lengths[2] = link->name_length;
    for (const char* prefix = "missing import "; *prefix != '\0' && length + 1U < detail_size; ++prefix)
    {
        detail[length++] = *prefix;
    }
    for (part_index = 0U; part_index < 3U; ++part_index)
    {
        for (uint32_t at = 0U; at < part_lengths[part_index] && length + 1U < detail_size; ++at)
        {
            detail[length++] = parts[part_index][at];
        }
    }
    detail[length] = '\0';

    if (link->missing > 1U)
    {
        /* Append " (+N more)" when it fits. */
        char suffix[24];
        uint32_t suffix_length = 0U;
        uint32_t remaining = link->missing - 1U;
        char digits[11];
        uint32_t digit_count = 0U;

        do
        {
            digits[digit_count++] = (char)('0' + (remaining % 10U));
            remaining /= 10U;
        } while (remaining != 0U && digit_count < (uint32_t)sizeof(digits));

        suffix[suffix_length++] = ' ';
        suffix[suffix_length++] = '(';
        suffix[suffix_length++] = '+';
        while (digit_count > 0U)
        {
            suffix[suffix_length++] = digits[--digit_count];
        }
        for (const char* text = " more)"; *text != '\0'; ++text)
        {
            suffix[suffix_length++] = *text;
        }
        if (length + suffix_length < detail_size)
        {
            memcpy(detail + length, suffix, suffix_length);
            detail[length + suffix_length] = '\0';
        }
    }

    return -WM_EBADPROGRAM;
}

/*
 * Pick the entry point the way a loader picks an executable's: a WASI command
 * (_start) first, then the wasm-rtos task convention, then a bare main.
 */
static const char* os_detect_entry_function(WmInstance* instance)
{
    static const char* const candidates[] = { "_start", "app_main", "main" };
    uint32_t candidate_index = 0U;

    if (instance == NULL)
    {
        return NULL;
    }

    for (candidate_index = 0U;
         candidate_index < (uint32_t)(sizeof(candidates) / sizeof(candidates[0]));
         ++candidate_index)
    {
        WmExtern entry;
        const char* name = candidates[candidate_index];
        if (wm_instance_export(instance, name, (uint32_t)strlen(name), &entry) == 0 &&
            entry.kind == WM_EXTERN_FUNC)
        {
            return name;
        }
    }

    return NULL;
}

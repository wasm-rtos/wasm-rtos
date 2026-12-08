/*
 * Errors: the last error the kernel met (its phase, result and task), the
 * error a task ended with, and the interpreter's results as statuses.
 */
#include "os_kernel.h"

const char* os_get_last_error_phase(void)
{
    return g_os.last_error.phase != NULL ? g_os.last_error.phase : "none";
}

const char* os_get_last_error_result(void)
{
    return g_os.last_error.result;
}

static void os_text_append(char* text, size_t* used, const char* part)
{
    while (part != NULL && *part != '\0' && *used + 1U < OS_TASK_ERROR_MAX)
    {
        text[(*used)++] = *part++;
    }
    text[*used] = '\0';
}

/*
 * Keep why a task failed: the phase and result of the last error and, when
 * the interpreter keeps them, the functions it was in, innermost first.
 */
void os_task_record_error(OsTaskHandle task)
{
    char text[OS_TASK_ERROR_MAX];
    size_t used = 0U;
    char* copy = NULL;

    text[0] = '\0';
    os_text_append(text, &used, g_os.last_error.phase);
    os_text_append(text, &used, ": ");
    os_text_append(text, &used, g_os.last_error.result != NULL ? g_os.last_error.result : "failed");
    if (task->wasm_runtime != NULL)
    {
        /* The functions the trap was in, innermost first, when the interpreter keeps them. */
        WmTraceFrame functions[OS_TRACE_FRAMES];
        uint32_t count = wm_trace(task->wasm_runtime, functions, OS_TRACE_FRAMES);
        const char* separator = " in ";

        for (uint32_t index = 0U; index < count && index < OS_TRACE_FRAMES; ++index)
        {
            uint32_t length = 0U;
            const char* name = wm_func_name(functions[index].module, functions[index].index, &length);
            char copy[48];

            if (name == NULL || length == 0U)
            {
                name = "?";
                length = 1U;
            }
            if (length >= sizeof(copy))
            {
                length = sizeof(copy) - 1U;
            }
            memcpy(copy, name, length);
            copy[length] = '\0';
            os_text_append(text, &used, separator);
            os_text_append(text, &used, copy);
            separator = " < ";
        }
        if (count > OS_TRACE_FRAMES)
        {
            os_text_append(text, &used, " < ...");
        }
    }
    copy = (char*)malloc(used + 1U);
    if (copy != NULL)
    {
        memcpy(copy, text, used + 1U);
    }
    free(task->error_text);
    task->error_text = copy;
}

const char* os_task_get_error(OsTaskHandle task)
{
    return task != NULL && os_task_is_in_list(task) ? task->error_text : NULL;
}

const char* os_get_last_error_task_name(void)
{
    return g_os.last_error.has_task_name ? g_os.last_error.task_name : NULL;
}

OsStatus os_get_last_error_status(void)
{
    return g_os.last_error.status;
}

/* Out of heap (the engine's "exhaustion:") while a task is built: room can be made for it (decision 19). */
OsStatus os_wasm_result_to_status(WmResult result)
{
    if (result == NULL)
    {
        return OS_STATUS_OK;
    }
    return strncmp(result, "exhaustion", 10U) == 0 ? OS_STATUS_OUT_OF_MEMORY : OS_STATUS_WASM_ERROR;
}

OsStatus os_wasm_snapshot_result_to_status(WmResult result)
{
    if (result == NULL)
    {
        return OS_STATUS_OK;
    }

    if (strncmp(result, "unsupported:", 12U) == 0)
    {
        return OS_STATUS_UNSUPPORTED;
    }

    if (result == wm_snapshot_invalid)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }

    if (strncmp(result, "exhaustion:", 11U) == 0)
    {
        return OS_STATUS_OUT_OF_MEMORY;
    }

    return OS_STATUS_WASM_ERROR;
}

void os_clear_last_error(void)
{
    g_os.last_error.status = OS_STATUS_OK;
    g_os.last_error.result = NULL;
    g_os.last_error.phase = NULL;
    g_os.last_error.task_name[0] = '\0';
    g_os.last_error.has_task_name = 0U;
}

void os_set_last_error(OsTaskHandle task, const char* phase, WmResult result, OsStatus status)
{
    g_os.last_error.status = status;
    g_os.last_error.result = result;
    g_os.last_error.phase = phase != NULL ? phase : "none";
    g_os.last_error.task_name[0] = '\0';
    g_os.last_error.has_task_name = 0U;

    if (task != NULL && task->name[0] != '\0')
    {
        strncpy(g_os.last_error.task_name, task->name, OS_TASK_NAME_MAX - 1U);
        g_os.last_error.task_name[OS_TASK_NAME_MAX - 1U] = '\0';
        g_os.last_error.has_task_name = 1U;
    }
}

/* A setup call's status as a part's result (wm.h): NULL, or what a host prints with the part's name. */
WmResult os_part_result(OsStatus status)
{
    switch (status)
    {
        case OS_STATUS_OK: return NULL;
        case OS_STATUS_OUT_OF_MEMORY: return "exhaustion: out of memory";
        case OS_STATUS_LIMIT_REACHED: return "exhaustion: more than this build has room for";
        case OS_STATUS_BUSY: return "invalid: taken already";
        case OS_STATUS_UNSUPPORTED: return "unsupported: not in this build, or needs a part before it";
        default: return "invalid: a part the kernel cannot take";
    }
}


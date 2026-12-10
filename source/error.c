/*
 * Errors: the last error the kernel met (its phase, result and task), the
 * error a task ended with, and the interpreter's results as statuses.
 */
#include "os_kernel.h"

#include <stdio.h>

const char* os_get_last_error_phase(void)
{
    return g_os.last_error.phase != NULL ? g_os.last_error.phase : "none";
}

const char* os_get_last_error_result(void)
{
    if (g_os.last_error.result == 0)
    {
        return NULL;
    }
    /* A detail made for this failure (which imports are missing), or its reason's text. */
    return g_os.last_error.detail[0] != '\0' ? g_os.last_error.detail : wm_reason_text(g_os.last_error.reason);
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
 * A failure in words: its reason's text when a table of texts is listed,
 * or its code and reason as numbers ("failed" for none) in number.
 */
static const char* os_failure_text(int result, uint32_t reason, char number[48])
{
    const char* text = wm_reason_text(reason);
    if (result >= 0)
    {
        return "failed";
    }
    if (*text != '\0')
    {
        return text;
    }
    (void)snprintf(number, 48, "error %d, reason 0x%04x", result, (unsigned)reason);
    return number;
}

/*
 * Keep why a task failed: the phase and result of the last error and, when
 * the interpreter keeps them, the functions it was in, innermost first.
 */
void os_task_record_error(OsTaskHandle task)
{
    char text[OS_TASK_ERROR_MAX];
    char number[48];
    size_t used = 0U;
    char* copy = NULL;

    text[0] = '\0';
    os_text_append(text, &used, g_os.last_error.phase);
    os_text_append(text, &used, ": ");
    os_text_append(text, &used, g_os.last_error.detail[0] != '\0' ? g_os.last_error.detail
                                                           : os_failure_text(g_os.last_error.result, g_os.last_error.reason, number));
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

int os_get_last_error_status(void)
{
    return g_os.last_error.status;
}

/*
 * The engine's failure as the kernel gives it: out of heap stays (room can be
 * made for it, decision 19), anything else about the program is a bad
 * program, as programs have always been told (WR_EBADPROGRAM).
 */
int os_wasm_result_to_status(int result)
{
    if (result == 0)
    {
        return 0;
    }
    return result == -WM_ENOMEM ? -WM_ENOMEM : -WM_EBADPROGRAM;
}

/* A snapshot's failure: not possible here, not this program's, out of heap, or a bad snapshot. */
int os_wasm_snapshot_result_to_status(int result)
{
    switch (result)
    {
        case 0: return 0;
        case -WM_EUNSUPPORTED: return -WM_EUNSUPPORTED;
        case -WM_EMISMATCH: return -WM_EINVAL;
        case -WM_ENOMEM: return -WM_ENOMEM;
        default: return -WM_EBADPROGRAM;
    }
}

void os_clear_last_error(void)
{
    g_os.last_error.status = 0;
    g_os.last_error.result = 0;
    g_os.last_error.reason = 0U;
    g_os.last_error.detail[0] = '\0';
    g_os.last_error.phase = NULL;
    g_os.last_error.task_name[0] = '\0';
    g_os.last_error.has_task_name = 0U;
}

void os_set_last_error(OsTaskHandle task, const char* phase, int result, int status)
{
    g_os.last_error.status = status;
    g_os.last_error.result = result;
    g_os.last_error.reason = result < 0 ? wm_last_reason() : 0U;
    g_os.last_error.detail[0] = '\0';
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

/* A setup call's failure as a part's: its reason one of the kernel's (os_reasons.def). */
int os_part_result(int status)
{
    switch (status)
    {
        case 0: return 0;
        case -WM_ENOMEM: return wm_fail(WM_ENOMEM, WM_REASON_OUT_OF_MEMORY);
        case -WM_ELIMIT: return OS_FAIL(BUILD_LIMIT);
        case -WM_EBUSY: return OS_FAIL(TAKEN);
        case -WM_EUNSUPPORTED: return OS_FAIL(NOT_IN_BUILD);
        default: return OS_FAIL(PART_REFUSED);
    }
}

/* The texts of the kernel's reasons, a part: a build that does not list os_error_texts carries none. */
static const char* const os_reason_texts[OS_REASON_END - OS_REASON_BASE - 1] = {
#define WM_REASON(name, code, text) text,
#include "../include/wasm-rtos/os_reasons.def"
#undef WM_REASON
};

const WmReasonTexts os_error_texts = {&wm_reason_texts, OS_REASON_BASE + 1, OS_REASON_END - OS_REASON_BASE - 1,
                                      os_reason_texts};


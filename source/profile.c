/*
 * Profiling (decision 22): the host functions programs import, counted by
 * the interpreter (wasm-rtos-vm decision 34) and named here when they are
 * linked; each slice timed; where it stopped, a sample of the program's
 * function. Linked only through os_profile_add.
 */
#include <stdio.h>
#include <string.h>

#include "os_internal.h"
#include "os_kernel.h"

static OsProfile* g_profile;

static uint32_t os_profile_now(void) { return g_profile->now(); }

static uint32_t os_profile_vm_now(void* context)
{
    (void)context;
    return g_profile->now();
}

static const WmProfile g_vm_profile = {&wm_profile, NULL, os_profile_vm_now};

/* A host function an import was linked to, named by the first import of it. */
static void os_profile_imported(const char* module, uint32_t module_length, const char* name, uint32_t name_length,
                                const WmFunc* func)
{
    OsProfileCall* call = NULL;
    uint32_t calls = 0U;
    uint64_t time = 0U;
    if (!wm_host_function_counts(func, &calls, &time))
    {
        return;
    }
    for (uint32_t i = 0U; i < g_profile->call_count; ++i)
    {
        if (g_profile->calls[i].func == func)
        {
            return;
        }
    }
    if (g_profile->call_count == g_profile->call_capacity)
    {
        return;
    }
    call = &g_profile->calls[g_profile->call_count++];
    call->func = func;
    call->calls = calls;
    call->time = time;
    (void)snprintf(call->name, sizeof(call->name), "%.*s.%.*s", (int)module_length, module, (int)name_length, name);
}

/* A slice ran from start: its time, and the function the program stopped in. */
static void os_profile_slice(OsTaskHandle task, uint32_t start)
{
    WmTraceFrame frame;
    g_profile->run += (uint32_t)(g_profile->now() - start);
    if (task->wasm_runtime == NULL || wm_frames(task->wasm_runtime, &frame, 1U) == 0U)
    {
        return;
    }
    for (uint32_t i = 0U; i < g_profile->sample_count; ++i)
    {
        OsProfileSample* sample = &g_profile->samples[i];
        if (sample->module == frame.module && sample->index == frame.index)
        {
            ++sample->count;
            return;
        }
    }
    if (g_profile->sample_count == g_profile->sample_capacity)
    {
        ++g_profile->lost;
        return;
    }
    {
        /* A new row: its name copied now, once, while the module is surely there. */
        OsProfileSample* sample = &g_profile->samples[g_profile->sample_count++];
        uint32_t length = 0U;
        const char* name = wm_func_name(frame.module, frame.index, &length);
        sample->module = frame.module;
        sample->index = frame.index;
        sample->count = 1U;
        if (name != NULL)
        {
            (void)snprintf(sample->name, sizeof(sample->name), "%.*s", (int)length, name);
        }
        else
        {
            (void)snprintf(sample->name, sizeof(sample->name), "function %lu", (unsigned long)frame.index);
        }
    }
}

static const OsProfileHooks g_profile_hooks = {os_profile_now, os_profile_imported, os_profile_slice};

OsStatus os_profile_add(OsProfile* profile)
{
    if (profile == NULL || profile->now == NULL || profile->per_us == 0U)
    {
        return OS_STATUS_INVALID_ARGUMENT;
    }
    profile->call_count = profile->sample_count = profile->lost = 0U;
    profile->run = 0U;
    profile->start = profile->now();
    g_profile = profile;
    (void)wm_part_attach(&g_vm_profile.part);
    g_os.profile = &g_profile_hooks;
    return OS_STATUS_OK;
}

/* Microseconds of the profile's clock units. */
static unsigned long os_profile_us(uint64_t time) { return (unsigned long)(time / g_profile->per_us); }

void os_profile_report(void (*line)(void* context, const char* text), void* context)
{
    char text[112];
    uint32_t now = 0U;
    uint64_t period = 0U, host = 0U;
    uint32_t samples = 0U;
    if (g_profile == NULL || line == NULL)
    {
        return;
    }
    now = g_profile->now();
    period = (uint32_t)(now - g_profile->start);
    for (uint32_t i = 0U; i < g_profile->call_count; ++i)
    {
        uint32_t calls = 0U;
        uint64_t time = 0U;
        (void)wm_host_function_counts(g_profile->calls[i].func, &calls, &time);
        host += time - g_profile->calls[i].time;
    }
    for (uint32_t i = 0U; i < g_profile->sample_count; ++i)
    {
        samples += g_profile->samples[i].count;
    }
    (void)snprintf(text, sizeof(text), "profile: %lu us, programs %lu us (%lu%%): host calls %lu us, wasm %lu us",
                   os_profile_us(period), os_profile_us(g_profile->run),
                   (unsigned long)(period ? g_profile->run * 100U / period : 0U), os_profile_us(host),
                   os_profile_us(g_profile->run > host ? g_profile->run - host : 0U));
    line(context, text);
    /* Host functions by time, the most first (selection: the tables are small). */
    for (uint32_t shown = 0U; shown < g_profile->call_count; ++shown)
    {
        uint32_t best = g_profile->call_count, best_calls = 0U;
        uint64_t best_time = 0U;
        for (uint32_t i = 0U; i < g_profile->call_count; ++i)
        {
            uint32_t calls = 0U;
            uint64_t time = 0U;
            (void)wm_host_function_counts(g_profile->calls[i].func, &calls, &time);
            calls -= g_profile->calls[i].calls;
            time -= g_profile->calls[i].time;
            if (calls != 0U && (best == g_profile->call_count || time > best_time))
            {
                best = i, best_calls = calls, best_time = time;
            }
        }
        if (best == g_profile->call_count)
        {
            break;
        }
        (void)snprintf(text, sizeof(text), "  %-40s %8lu calls %9lu us %7lu.%02lu us each", g_profile->calls[best].name,
                       (unsigned long)best_calls, os_profile_us(best_time),
                       os_profile_us(best_time / best_calls),
                       (unsigned long)(best_time * 100U / best_calls / g_profile->per_us % 100U));
        line(context, text);
        /* Shown: counted from here on. */
        (void)wm_host_function_counts(g_profile->calls[best].func, &g_profile->calls[best].calls,
                                      &g_profile->calls[best].time);
    }
    /* Programs' functions by samples, the most first, to a tenth of them. */
    for (uint32_t shown = 0U; shown < g_profile->sample_count && shown < 12U; ++shown)
    {
        OsProfileSample* best = NULL;
        for (uint32_t i = 0U; i < g_profile->sample_count; ++i)
        {
            OsProfileSample* sample = &g_profile->samples[i];
            if (sample->count != 0U && (best == NULL || sample->count > best->count))
            {
                best = sample;
            }
        }
        if (best == NULL || best->count * 10U < samples / 10U)
        {
            break;
        }
        (void)snprintf(text, sizeof(text), "  %3lu%% of %lu samples  %s", (unsigned long)(best->count * 100U / samples),
                       (unsigned long)samples, best->name);
        line(context, text);
        best->count = 0U;
    }
    if (g_profile->lost != 0U)
    {
        (void)snprintf(text, sizeof(text), "  %lu samples had no row", (unsigned long)g_profile->lost);
        line(context, text);
    }
    g_profile->sample_count = g_profile->lost = 0U;
    g_profile->run = 0U;
    g_profile->start = now;
}

/* ---- As parts (wm.h, WmPart) ------------------------------------------------------------------------------- */

static WmResult os_profile_attach(const WmPart* part)
{
    return os_part_result(os_profile_add((OsProfile*)(uintptr_t)part));
}

const WmPartKind os_profile = {"profile", os_profile_attach, NULL};

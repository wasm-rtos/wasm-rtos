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

/* This state is linked with the optional profiling hooks. */
static OsProfile* profile_data;

static uint32_t os_profile_now(void) { return profile_data->now(); }

static uint32_t os_profile_vm_now(void* context)
{
    OsProfile* const* profile = context;
    return (*profile)->now();
}

static const WmProfile g_vm_profile = {&wm_profile, &profile_data, os_profile_vm_now};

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
    for (uint32_t i = 0U; i < profile_data->call_count; ++i)
    {
        if (profile_data->calls[i].func == func)
        {
            return;
        }
    }
    if (profile_data->call_count == profile_data->call_capacity)
    {
        return;
    }
    call = &profile_data->calls[profile_data->call_count++];
    call->func = func;
    call->calls = calls;
    call->time = time;
    (void)snprintf(call->name, sizeof(call->name), "%.*s.%.*s", (int)module_length, module, (int)name_length, name);
}

/* A slice ran from start: its time, and the function the program stopped in. */
static void os_profile_slice(OsTaskHandle task, uint32_t start)
{
    WmTraceFrame frame;
    profile_data->run += (uint32_t)(profile_data->now() - start);
    if (task->wasm_runtime == NULL || wm_frames(task->wasm_runtime, &frame, 1U) == 0U)
    {
        return;
    }
    for (uint32_t i = 0U; i < profile_data->sample_count; ++i)
    {
        OsProfileSample* sample = &profile_data->samples[i];
        if (sample->module == frame.module && sample->index == frame.index)
        {
            ++sample->count;
            return;
        }
    }
    if (profile_data->sample_count == profile_data->sample_capacity)
    {
        ++profile_data->lost;
        return;
    }
    {
        /* A new row: its name copied now, once, while the module is surely there. */
        OsProfileSample* sample = &profile_data->samples[profile_data->sample_count++];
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

int os_profile_add(OsProfile* profile)
{
    if (profile == NULL || profile->now == NULL || profile->per_us == 0U)
    {
        return -WM_EINVAL;
    }
    int status = wm_part_attach(&g_vm_profile.part);
    if (status != 0)
    {
        return status;
    }
    profile->call_count = profile->sample_count = profile->lost = 0U;
    profile->run = 0U;
    profile->start = profile->now();
    profile_data = profile;
    g_os.profile = &g_profile_hooks;
    return 0;
}

/* Microseconds of the profile's clock units. */
static unsigned long os_profile_us(uint64_t time) { return (unsigned long)(time / profile_data->per_us); }

void os_profile_report(void (*line)(void* context, const char* text), void* context)
{
    char text[112];
    uint32_t now = 0U;
    uint64_t period = 0U, host = 0U;
    uint32_t samples = 0U;
    if (profile_data == NULL || line == NULL)
    {
        return;
    }
    now = profile_data->now();
    period = (uint32_t)(now - profile_data->start);
    for (uint32_t i = 0U; i < profile_data->call_count; ++i)
    {
        uint32_t calls = 0U;
        uint64_t time = 0U;
        (void)wm_host_function_counts(profile_data->calls[i].func, &calls, &time);
        host += time - profile_data->calls[i].time;
    }
    for (uint32_t i = 0U; i < profile_data->sample_count; ++i)
    {
        samples += profile_data->samples[i].count;
    }
    (void)snprintf(text, sizeof(text), "profile: %lu us, programs %lu us (%lu%%): host calls %lu us, wasm %lu us",
                   os_profile_us(period), os_profile_us(profile_data->run),
                   (unsigned long)(period ? profile_data->run * 100U / period : 0U), os_profile_us(host),
                   os_profile_us(profile_data->run > host ? profile_data->run - host : 0U));
    line(context, text);
    /* Host functions by time, the most first (selection: the tables are small). */
    for (uint32_t shown = 0U; shown < profile_data->call_count; ++shown)
    {
        uint32_t best = profile_data->call_count, best_calls = 0U;
        uint64_t best_time = 0U;
        for (uint32_t i = 0U; i < profile_data->call_count; ++i)
        {
            uint32_t calls = 0U;
            uint64_t time = 0U;
            (void)wm_host_function_counts(profile_data->calls[i].func, &calls, &time);
            calls -= profile_data->calls[i].calls;
            time -= profile_data->calls[i].time;
            if (calls != 0U && (best == profile_data->call_count || time > best_time))
            {
                best = i, best_calls = calls, best_time = time;
            }
        }
        if (best == profile_data->call_count)
        {
            break;
        }
        (void)snprintf(text, sizeof(text), "  %-40s %8lu calls %9lu us %7lu.%02lu us each", profile_data->calls[best].name,
                       (unsigned long)best_calls, os_profile_us(best_time),
                       os_profile_us(best_time / best_calls),
                       (unsigned long)(best_time * 100U / best_calls / profile_data->per_us % 100U));
        line(context, text);
        /* Shown: counted from here on. */
        (void)wm_host_function_counts(profile_data->calls[best].func, &profile_data->calls[best].calls,
                                      &profile_data->calls[best].time);
    }
    /* Programs' functions by samples, the most first, to a tenth of them. */
    for (uint32_t shown = 0U; shown < profile_data->sample_count && shown < 12U; ++shown)
    {
        OsProfileSample* best = NULL;
        for (uint32_t i = 0U; i < profile_data->sample_count; ++i)
        {
            OsProfileSample* sample = &profile_data->samples[i];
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
    if (profile_data->lost != 0U)
    {
        (void)snprintf(text, sizeof(text), "  %lu samples had no row", (unsigned long)profile_data->lost);
        line(context, text);
    }
    profile_data->sample_count = profile_data->lost = 0U;
    profile_data->run = 0U;
    profile_data->start = now;
}

/* ---- As parts (wm.h, WmPart) ------------------------------------------------------------------------------- */

static int os_profile_attach(WmEngine* engine, const WmPart* part)
{
    (void)engine;
    return os_part_result(os_profile_add((OsProfile*)(uintptr_t)part));
}

const WmPartKind os_profile = {.name = "profile", .attach = os_profile_attach, .default_engine = 1};

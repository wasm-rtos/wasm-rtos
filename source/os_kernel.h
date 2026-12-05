#ifndef WASM_RTOS_OS_KERNEL_H
#define WASM_RTOS_OS_KERNEL_H

/*
 * What the kernel's own files share; each file is one topic (the
 * declarations at the end are grouped by them, docs/architecture.md maps
 * them all): os.c (start and imports), load.c (a task's program),
 * memory.c (a task's memory), error.c (errors), object.c (named objects),
 * task.c (tasks), process.c (processes), sched.c (clock, waits,
 * scheduler), queue.c, mutex.c, semaphore.c, event.c (event groups),
 * notify.c (task notifications), timer.c (software timers), snapshot.c
 * (snapshots and swap) and system.c (the whole system saved and restored).
 * Not for drivers or the ABI layer: they use os_internal.h.
 */

#include "../include/wasm-rtos/os.h"
#include "../include/wasm-rtos/fs.h"
#include "os_internal.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A program processes share (program.c). */
typedef struct OsProgram OsProgram;
/*
 * Code stores' part in the rest of the kernel (decision 11): there once a
 * host adds one (os_code_store_add), NULL before; a build whose host adds
 * none carries none of them.
 */
typedef struct OsCodeHooks
{
    OsStatus (*write_pending)(void);
    void (*shutdown)(void);
} OsCodeHooks;

/* A process's state (os_task_spawn): only tasks started so have one, freed with the task. */
typedef struct OsProcess
{
    /* The program it runs, shared with its other processes. */
    OsProgram* program;
    /* The path it was started by, which a saved system opens again. */
    char* image_path;
    char** argv;
    uint32_t argc;
    uint32_t parent_id;
    uint8_t auto_reap;
    uint8_t exit_collected;
    uint8_t reap_pending;
} OsProcess;

/*
 * Processes' part in the rest of the kernel: there once a host adds them
 * (os_processes_add), NULL before; a build whose host adds none carries
 * none of them. A task with a process means they are there.
 */
typedef struct OsProcessHooks
{
    /* The guest's proc calls that start, wait for and end children (abi.c). */
    WmHostFunction abi_spawn;
    WmHostFunction abi_spawn_path;
    WmHostFunction abi_wait;
    WmHostFunction abi_kill;
    /* Dead tasks no one will collect, freed between slices. */
    void (*reap)(void);
    /* A task died or goes: its parent, if it waits, and its children learn of it. */
    void (*on_dead)(OsTaskHandle task);
    /* A process's state goes, with its reference to the program. */
    void (*release)(OsProcess* process);
    WmResult (*module_take)(OsProgram* program, WmModule** out_module);
} OsProcessHooks;

/* Profiling's part in the rest of the kernel (os_profile_add), NULL before. */
typedef struct OsProfileHooks
{
    uint32_t (*now)(void);
    void (*imported)(const char* module, uint32_t module_length, const char* name, uint32_t name_length,
                     const WmFunc* func);
    void (*slice)(OsTaskHandle task, uint32_t start);
} OsProfileHooks;

#define OS_TASK_NAME_MAX 32U
#define OS_ERROR_DETAIL_MAX 96U
#ifndef OS_MAX_SPAWNED_TASKS
#define OS_MAX_SPAWNED_TASKS 16U
#endif
#define OS_PROC_MAX_ARGS 32U
#define OS_PROC_MAX_ARG_LENGTH 256U
/*
 * Interpreter stack for a program that neither asks for a size nor gets one
 * from its creator. Measured needs: 16 B for a trivial program, 0.5 KiB for a
 * printf hello world, 2 KiB for CoreMark; overflow traps cleanly.
 */
#ifndef OS_DEFAULT_STACK_SIZE
#define OS_DEFAULT_STACK_SIZE (8U * 1024U)
#endif
/* Functions a trap's error text names at most. */
#define OS_TRACE_FRAMES 8U
/* Interpreter work units per scheduler slice; override at build time. */
#ifndef OS_TASK_SLICE_FUEL
#define OS_TASK_SLICE_FUEL 10000ULL
#endif
/* Loaders os_loader_add takes (decision 16). */
#ifndef OS_MAX_LOADERS
#define OS_MAX_LOADERS 4U
#endif

typedef enum OsTaskRunResult
{
    OS_TASK_RUN_FINISHED = 0,
    OS_TASK_RUN_EXITED,
    OS_TASK_RUN_FUEL_EXHAUSTED,
    OS_TASK_RUN_SUSPENDED,
    OS_TASK_RUN_ERROR
} OsTaskRunResult;

typedef enum OsTaskWaitType
{
    OS_TASK_WAIT_NONE = 0,
    OS_TASK_WAIT_DELAY,
    OS_TASK_WAIT_QUEUE_SEND,
    OS_TASK_WAIT_QUEUE_RECEIVE,
    OS_TASK_WAIT_MUTEX,
    OS_TASK_WAIT_SEMAPHORE,
    OS_TASK_WAIT_EVENT_GROUP,
    OS_TASK_WAIT_NOTIFICATION,
    OS_TASK_WAIT_NOTIFICATION_TAKE,
    OS_TASK_WAIT_CHILD,
    OS_TASK_WAIT_ANY,
    /* A bus or pulse transfer in the background: the port uses the task's memory until it ends. */
    OS_TASK_WAIT_TRANSFER,
    OS_TASK_WAIT_PAGE,
    /* Something outside the kernel's objects, by key (os_signal_wait). */
    OS_TASK_WAIT_SIGNAL
} OsTaskWaitType;

typedef enum OsWaitReturnKind
{
    OS_WAIT_RETURN_STATUS = 0,
    OS_WAIT_RETURN_VALUE,
    /* Guest ABI call: the value on success, a negative ABI error otherwise. */
    OS_WAIT_RETURN_ABI
} OsWaitReturnKind;

typedef struct OsLastError
{
    OsStatus status;
    const char* result;
    const char* phase;
    char task_name[OS_TASK_NAME_MAX];
    uint8_t has_task_name;
    char detail[OS_ERROR_DETAIL_MAX];
} OsLastError;

/*
 * Host functions made for import tables, shared by every task and kept
 * until os_shutdown: one per table entry that a program used.
 */
typedef struct OsHostFunctionNode
{
    char* signature;
    OsHostImportFunction function;
    WmFunc* func;
    struct OsHostFunctionNode* next;
} OsHostFunctionNode;


struct OsQueue
{
    uint32_t id;
    uint32_t item_size;
    uint32_t item_count;
    uint32_t count;
    uint32_t head;
    uint32_t tail;
    uint8_t* storage;
    /* Set for objects created through the guest ABI (os_internal.h). */
    char* name;
    uint32_t guest_refs;
    uint8_t guest_owned;
    struct OsQueue* previous;
    struct OsQueue* next;
};

struct OsMutex
{
    uint32_t id;
    OsTaskHandle owner;
    /* Set for objects created through the guest ABI (os_internal.h). */
    char* name;
    uint32_t guest_refs;
    uint8_t guest_owned;
    struct OsMutex* previous;
    struct OsMutex* next;
};

struct OsSemaphore
{
    uint32_t id;
    uint32_t max_count;
    uint32_t count;
    /* Set for objects created through the guest ABI (os_internal.h). */
    char* name;
    uint32_t guest_refs;
    uint8_t guest_owned;
    struct OsSemaphore* previous;
    struct OsSemaphore* next;
};

struct OsEventGroup
{
    uint32_t id;
    uint32_t bits;
    /* Set for objects created through the guest ABI (os_internal.h). */
    char* name;
    uint32_t guest_refs;
    uint8_t guest_owned;
    struct OsEventGroup* previous;
    struct OsEventGroup* next;
};

struct OsTimer
{
    uint32_t id;
    uint32_t period_ms;
    uint32_t expiry_tick_ms;
    OsTaskHandle target_task;
    uint32_t notify_value;
    OsNotifyAction notify_action;
    uint8_t auto_reload;
    uint8_t active;
    /* Counting timers have no target task: they count expirations. */
    uint8_t counting;
    uint32_t expirations;
    /* Set for objects created through the guest ABI (os_internal.h). */
    char* name;
    uint32_t guest_refs;
    uint8_t guest_owned;
    struct OsTimer* previous;
    struct OsTimer* next;
};

/*
 * The file system's part in the rest of the kernel (decision 20): there
 * once a host mounts one (os_fs_mount), NULL before; a build whose host
 * mounts none carries none of the file system.
 */
typedef struct OsFsHooks
{
    void (*release_task)(uint32_t task_id);
    void (*shutdown)(void);
    /* WASI errno for a write to fd other than stdout and stderr. */
    uint16_t (*write_error)(uint32_t fd);
    WmResult (*resolve_wasi)(const char* module, uint32_t module_length, const char* name, uint32_t name_length,
                             WmFunc** out);
    void (*save_task)(uint32_t task_id, OsSystemStream* stream);
    const char* (*restore_task)(uint32_t task_id, OsSystemStream* stream, uint8_t apply);
    OsStatus (*program_from_path)(const char* path, OsProgram** out_program);
    void (*image_close)(OsFsImage* image);
} OsFsHooks;

/*
 * Paging and swapping's part in the rest of the kernel: there once a host
 * sets a page store (os_page_store_set), NULL before and after; a build
 * whose host sets none carries none of the page store, the swap or the
 * interpreter's snapshots. A swapped-out task means it is there.
 */
typedef struct OsPageHooks
{
    void (*poll)(void);
    int (*clean_one)(void);
    void (*block_in)(WmMemory* memory);
    OsStatus (*swap_in)(OsTaskHandle task);
    int (*swap_out_one)(OsTaskHandle for_task);
    OsStatus (*image_load)(const OsPageImage* image, WmRuntime* runtime, WmInstance* instance, WmResult* out_result);
    void (*discard)(OsTaskHandle task);
    void (*shutdown)(void);
} OsPageHooks;

typedef struct OsState
{
    OsTaskHandle task_list;
    OsTaskHandle current_task;
    OsTaskHandle last_scheduled_task;
    OsQueueHandle queue_list;
    OsMutexHandle mutex_list;
    OsSemaphoreHandle semaphore_list;
    OsEventGroupHandle event_group_list;
    OsTimerHandle timer_list;
    /* The tables of imports added, in order (os_import_add); the first is the kernel's own. */
    OsImports* imports;
    /* The file system, once one is mounted (OsFsHooks). */
    const OsFsHooks* fs;
    /* Paging and swapping, once a page store is set (OsPageHooks). */
    const OsPageHooks* page;
    /* Code stores, once one is added (OsCodeHooks). */
    const OsCodeHooks* code;
    /* Processes, once added (OsProcessHooks). */
    const OsProcessHooks* proc;
    /* Profiling, once added (decision 22): an import linked, a slice run. */
    const struct OsProfileHooks* profile;
    const OsLoader* loaders[OS_MAX_LOADERS];
    uint32_t loader_count;
    OsClockPort clock_port;
    uint32_t tick_ms;
    uint64_t tick_ms_extended;
    uint32_t last_time_update_ms;
    uint32_t next_task_id;
    uint32_t next_queue_id;
    uint32_t next_mutex_id;
    uint32_t next_semaphore_id;
    uint32_t next_event_group_id;
    uint32_t next_timer_id;
    uint64_t next_wait_sequence;
    uint32_t task_count;
    uint32_t ready_task_count;
    uint32_t waiting_task_count;
    uint32_t timer_count;
    /* Result slot of the import running now, between its begin and end. */
    uint32_t* import_return_slot;
    OsOutputPort output_port;
    uint8_t initialized;
    uint8_t time_update_initialized;
    uint8_t preempt_requested;
    uint8_t clock_wakeup_armed;
    uint8_t processing_time_events;
    uint32_t clock_armed_tick_ms;
    OsLastError last_error;
} OsState;

struct OsTask
{
    uint32_t id;
    char name[OS_TASK_NAME_MAX];
    OsTaskState state;
    OsTaskExitReason exit_reason;
    uint32_t exit_code;
    uint32_t base_priority;
    uint32_t priority;
    uint32_t wake_tick_ms;
    OsTaskWaitType wait_type;
    union OsTaskWaitObject
    {
        OsQueueHandle queue;
        OsMutexHandle mutex;
        OsSemaphoreHandle semaphore;
        OsEventGroupHandle event_group;
        /* Whichever of them, to compare (os_select_waiter). */
        const void* any;
    } wait_object;
    uint64_t wait_sequence;
    uint8_t* wait_queue_item;
    uint8_t wait_queue_has_wasm_output;
    uint32_t wait_queue_wasm_output_address;
    uint32_t wait_bits;
    uint8_t wait_clear_on_exit;
    uint8_t wait_for_all;
    uint8_t wait_has_timeout;
    uint8_t wait_has_return_slot;
    uint32_t wait_return_offset;
    OsWaitReturnKind wait_return_kind;
    uint32_t last_wait_value;
    OsStatus last_wait_status;
    /* OS_TASK_WAIT_ANY: the objects waited for. */
    OsWaitTarget* wait_targets;
    uint32_t wait_target_count;
    /* Owned by the guest ABI layer (handle table). */
    void* abi_state;

    uint32_t notification_value;
    uint32_t notification_clear_on_exit;
    uint8_t notification_pending;
    uint8_t notification_take_clear_count;

    uint8_t* wasm_bytes;
    uint32_t wasm_size;
    const char* entry_function_name;
    /* The entry name of a restored task, which entry_function_name points at. */
    char* restored_entry_name;
    uint32_t stack_size;
    /* Most interpreter stack used, kept after the runtime is released. */
    uint32_t stack_peak_bytes;
    /* The program's name from its wasm-rtos.app section, or NULL. */
    char* app_name;
    /* Why the task failed (OS_TASK_EXIT_WASM_ERROR), or NULL. */
    char* error_text;
    OsValue* entry_args;
    uint32_t entry_arg_count;

    WmRuntime* wasm_runtime;
    WmModule* wasm_module;
    WmInstance* wasm_instance;
    WmFunc* wasm_entry_function;
    /* The entry function's results, in slots, written when it returns. */
    uint32_t* wasm_results;
    /* The code WASI proc_exit gave. */
    uint32_t wasi_exit_code;
    uint8_t wasm_started;
    OsValue* entry_return_values;
    uint32_t entry_return_count;
    uint32_t entry_return_code;
    uint8_t wasm_needs_resume;
    uint8_t delete_requested;
    uint32_t run_count;
    uint64_t fuel_used;
    /* Fuel a stop request took back during the current slice; it was not spent. */
    uint64_t fuel_taken_back;

    /* Started through os_task_spawn: its process state; NULL for a task the host made. */
    OsProcess* process;
    /* The child it waits for (OS_TASK_WAIT_CHILD): any task may start children. */
    uint32_t wait_child_id;

    /* Swapped out: the interpreter state is in swap storage, not RAM. */
    uint8_t swapped;
    /* 0 when it was swapped out before it started: it starts afresh. */
    /* Swapped out: its state in the page store; its memory stays in its store (paged out). */
    OsPageImage swap_image;
    /* What a wait delivered while swapped out, applied when it comes back. */
    uint8_t swap_return_pending;
    uint32_t swap_return_offset;
    uint32_t swap_return_value;

    /* The loader that built it (decision 16) and what it made, or NULL for the kernel's own. */
    const OsLoader* loader;
    void* loader_process;
    /*
     * What the task has in the interpreter (decision 18): its runtime,
     * instances, memory, the module it parsed for itself; made with the
     * task's first instance, freed with the task.
     */
    WmStore* store;
    /* At most this many bytes of linear memory and tables (os_task_set_memory_limit); 0: none. */
    size_t memory_limit;

    struct OsTask* previous;
    struct OsTask* next;
};
struct OsImportLink;
/* The memory a task's store keeps while it has no instance (swapped out), or NULL. */
WmMemory* os_task_kept_memory(OsTaskHandle task);

/* Settings a program declares about itself in its wasm-rtos.app section. */
typedef struct OsAppMetadata
{
    uint32_t abi_version;
    uint32_t stack_size;
    const uint8_t* name;
    uint32_t name_length;
} OsAppMetadata;

/* Carries an OsSnapshotWrite/Read callback through the interpreter's stream calls. */
typedef struct OsSnapshotStream
{
    OsSnapshotWrite write;
    OsSnapshotRead read;
    void* context;
    OsStatus status;
} OsSnapshotStream;

/* A snapshot in a caller's buffer; with no buffer it only counts. */
typedef struct OsSnapshotBuffer
{
    uint8_t* data;
    uint32_t size;
    uint32_t used;
} OsSnapshotBuffer;

/* Longest failure text a task keeps. */
#define OS_TASK_ERROR_MAX 192U

/* Imports no host function answers, counted while a program is linked; the first is named in the error. */
typedef struct OsImportLink
{
    /* The program being linked. */
    const WmModule* program;
    uint32_t missing;
    const char* module;
    uint32_t module_length;
    const char* name;
    uint32_t name_length;
} OsImportLink;

/*
 * A program processes run, loaded once and shared by all of them (program.c,
 * docs/decisions.md 9): its bytes, which the kernel copied or a file system
 * image holds, and its module, parsed while some process of it has an
 * instance.
 */
struct OsProgram
{
    OsProgram* next;
    const uint8_t* bytes;
    uint32_t size;
    uint8_t* owned_bytes;
    OsFsImage file;
    /* Processes holding the program. */
    uint32_t references;
    /* Parsed while one of them has an instance: the engine says when the last goes (decision 18). */
    WmModule* module;
};

/* The programs loaded now, linked through next. */
OsProgram* os_programs(void);

/* The loaded program with these bytes, taking one more reference; else NULL. */
OsProgram* os_program_find(const uint8_t* bytes, uint32_t size);
/*
 * A program for bytes the kernel copies: a loaded one with the same bytes,
 * or a new one with a copy. One reference for the caller.
 */
OsStatus os_program_from_bytes(const uint8_t* bytes, uint32_t size, OsProgram** out_program);
/* The same for bytes the kernel already owns (malloc): kept for a new program, freed when one is found. */
OsStatus os_program_adopt(uint8_t* owned_bytes, uint32_t size, OsProgram** out_program);
/* The same for a file: compared in pieces with the loaded programs of its size before it is read whole. */
OsStatus os_program_from_path(const char* path, OsProgram** out_program);
void os_program_release(OsProgram* program);
/* The program's module for an instance: parsed when no process has one; freed after the last instance of it. */
WmResult os_program_module_take(OsProgram* program, WmModule** out_module);

/*
 * A copy of a buffer's bytes, with what writing it back takes; a kept one is
 * in a list. A kept pinned buffer has no bytes, only its range to unpin.
 */
struct HwGuestKept
{
    struct HwGuestKept* next;
    uint32_t address;
    uint32_t length;
    uint32_t task_id;
    uint16_t access;
    uint16_t pinned;
    uint8_t data[];
};

typedef struct OsObjectFields
{
    char** name;
    uint32_t* guest_refs;
    uint8_t* guest_owned;
} OsObjectFields;

#define OS_OBJECT_FIELDS_OF(object, out) \
    do { (out)->name = &(object)->name; (out)->guest_refs = &(object)->guest_refs; \
         (out)->guest_owned = &(object)->guest_owned; } while (0)

#define OS_FIND_NAMED(list_head, type_name)                                         \
    do {                                                                            \
        type_name object = NULL;                                                    \
        for (object = (list_head); object != NULL; object = object->next)           \
        {                                                                           \
            if (os_object_name_matches(object->name, name, name_length))            \
            {                                                                       \
                return object->id;                                                  \
            }                                                                       \
        }                                                                           \
        return 0U;                                                                  \
    } while (0)

/* ---- os.c: the kernel's start and the imports programs link to ------------------------------------------- */
extern const char os_exit_trap[];
extern OsState g_os;
WmResult os_resolve_import(void* context, const char* module, uint32_t module_length, const char* name,
                           uint32_t name_length, uint8_t kind, WmExtern* out);
WmResult os_loader_host_import(void* context, const WmModule* importing, const char* module, uint32_t module_length,
                               const char* name, uint32_t name_length, WmFunc** out);

/* ---- load.c: a task's program ---------------------------------------------------------------------------- */
OsStatus os_read_app_metadata(const uint8_t* bytes, uint32_t size, OsAppMetadata* out_metadata);
OsStatus os_task_create_wasm(
    OsTaskHandle task,
    uint8_t* wasm_bytes,
    uint32_t wasm_size,
    const char* entry_function_name,
    uint32_t stack_size
);
OsStatus os_capture_entry_return_value(OsTaskHandle task);
OsStatus os_call_entry_function(OsTaskHandle task, WmResult* out_result);
/*
 * What the task made in the interpreter goes; keep_memory 1 leaves its memory in the task's store (swapped
 * out, or a swap-in that failed).
 */
void os_task_drop_wasm(OsTaskHandle task, uint8_t keep_memory);

/* ---- memory.c: a task's memory --------------------------------------------------------------------------- */
OsStatus os_task_get_memory_address(
    OsTaskHandle task,
    const void* memory,
    uint32_t byte_count,
    uint32_t* out_wasm_address
);
int os_store_growing(void* host, WmStore* store, uint8_t kind, size_t bytes);

/* ---- error.c: errors ------------------------------------------------------------------------------------- */
void os_task_record_error(OsTaskHandle task);
OsStatus os_wasm_snapshot_result_to_status(WmResult result);
void os_clear_last_error(void);
void os_set_last_error(OsTaskHandle task, const char* phase, WmResult result, OsStatus status);
OsStatus os_wasm_result_to_status(WmResult result);

/* ---- object.c: named objects ----------------------------------------------------------------------------- */
uint8_t os_object_fields(OsObjectType type, uint32_t id, OsObjectFields* out);
uint8_t os_object_name_matches(const char* object_name, const char* name, uint32_t name_length);
OsStatus os_object_set_name(OsObjectType type, uint32_t id, const char* name);

/* ---- task.c: tasks --------------------------------------------------------------------------------------- */
/* A task made from a module's bytes; takes process (a spawned task's, else NULL) on every path. */
OsStatus os_task_initialize(
    OsTaskHandle* out_task,
    uint8_t* wasm_bytes,
    uint32_t wasm_size,
    const char* entry_function_name,
    OsValue* entry_args,
    uint32_t entry_arg_count,
    const char* task_name,
    uint32_t stack_size,
    uint32_t priority,
    OsProcess* process
);
uint32_t os_task_stack_bytes(OsTaskHandle task);
uint32_t os_task_stack_peak(OsTaskHandle task);
void os_task_free(OsTaskHandle task);
int os_task_is_in_list(OsTaskHandle task);
uint8_t os_task_is_dead(OsTaskHandle task);
void os_recalculate_task_counters(void);
void os_task_free_return_values(OsTaskHandle task);
void os_set_task_dead(OsTaskHandle task);
void os_record_task_exit(OsTaskHandle task, OsTaskExitReason reason, uint32_t code);
void os_request_task_stop(OsTaskHandle task);
void os_destroy_task(OsTaskHandle task);

/* ---- sched.c: the clock, waits and the scheduler --------------------------------------------------------- */
void os_preempt_for_higher_priority_ready_task(void);
OsTaskHandle os_select_waiter(OsTaskWaitType wait_type, const void* object);
OsStatus os_begin_task_wait(
    OsTaskHandle task,
    OsTaskWaitType wait_type,
    uint32_t timeout_ms
);
void os_complete_task_wait(
    OsTaskHandle task,
    OsStatus status,
    uint32_t value
);
void os_cancel_task_wait(OsTaskHandle task, OsStatus status);
void os_clear_task_wait(OsTaskHandle task);
void os_clear_queue_wait(OsTaskHandle task);
OsStatus os_prepare_wait_return(OsTaskHandle task, uint32_t* raw_return);
void os_clear_wait_return(OsTaskHandle task);
OsStatus os_sync_clock_before_deadline(void);
void os_clock_rearm(void);
void os_set_task_ready(OsTaskHandle task);
void os_set_task_waiting(OsTaskHandle task, uint32_t wake_tick_ms);
void os_set_task_suspended(OsTaskHandle task);
uint8_t os_time_reached(uint32_t now, uint32_t target);
OsStatus os_import_wait_begin(uint32_t* raw_return);
WmResult os_import_wait_end(uint8_t abi);
void os_wake_any_waiters(void);

/* ---- queue.c: queues ------------------------------------------------------------------------------------- */
void os_queue_free_all(void);

/* ---- mutex.c: mutexes ------------------------------------------------------------------------------------ */
void os_mutex_free_all(void);
void os_recompute_task_priorities(void);
void os_release_task_mutexes(OsTaskHandle task);

/* ---- semaphore.c: semaphores ----------------------------------------------------------------------------- */
void os_semaphore_free_all(void);

/* ---- event.c: event groups ------------------------------------------------------------------------------- */
int os_event_group_is_in_list(OsEventGroupHandle event_group);
void os_event_group_free_all(void);

/* ---- timer.c: software timers ---------------------------------------------------------------------------- */
void os_timer_free_all(void);
void os_timer_delete_for_task(OsTaskHandle task);
void os_process_timers(void);

/* ---- snapshot.c: snapshots and swapping a task out ------------------------------------------------------- */
uint8_t os_task_snapshot_is_busy(OsTaskHandle task);
void os_swap_discard(OsTaskHandle task);

#endif

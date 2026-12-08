# wasm-rtos

**A real-time kernel that runs WebAssembly programs the way an operating
system runs executables**, on microcontrollers with no MMU. Programs are
ordinary `.wasm` files built from C, C++ or Arduino sketches; the same file
runs on an ESP32, an STM32 and in the browser simulator at
<https://wasm-rtos.github.io>.

## What makes it different

- **Preemption without a timer interrupt.** Programs are interpreted by
  [wasm-rtos-vm](https://github.com/wasm-rtos/wasm-rtos-vm), which counts
  every WebAssembly instruction (fuel). The scheduler gives each program a
  slice of instructions, so a plain `int main` with an endless loop still
  shares the processor, and a program cannot block the others. Programs
  are not rewritten or instrumented first: the interpreter counts by
  itself.
- **The same work costs the same everywhere.** A program uses the same fuel
  on every device, so `os_task_get_fuel_used` compares programs where time
  would compare boards.
- **Isolation without memory protection hardware.** Each program has its
  own memory and reaches the kernel only through checked calls; a program
  that crashes ends alone, and the pins and devices it held come back.
- **Memory larger than RAM.** With a page store (an SD card, SPI RAM, FRAM,
  flash) a program's memory stays in one block while RAM has room and is
  paged in 4 KiB frames when it has not, and a waiting program can leave RAM
  altogether. A 640 KiB program runs on an ESP32 with 250 KiB
  free.
- **Programs stop at any instruction and move.** A program between two
  slices can be saved and continued in a new task, also on another device:
  its position is in the module's terms, not the host's.
- **Processes as in an OS.** Programs start other programs from memory or a
  file path with arguments, wait for their exit codes, and can share
  `dylink.0` libraries through a loader that joins the kernel
  ([wasm-rtos-dylink](https://github.com/wasm-rtos/wasm-rtos-dylink)).
- **No platform code in the kernel.** A board gives it a clock and the
  devices it has, through small ports; a build carries only the drivers its
  board uses.

## Features

- Priority scheduler with fuel preemption, delays, suspend/resume and
  software timers.
- Queues, mutexes (with priority inheritance), semaphores and event groups,
  for the host and for guest programs; task notifications for the host.
- Loader: detects the entry point (`_start`, `app_main`, `main`) and checks
  every function import when the program is loaded, not when it is first
  called.
- WASI preview 1 for programs, including arguments.
- Paging to several stores at once (an SD card and a computer on the cable,
  say), by priority, which may change while programs run; a store leaves
  with its frames moved elsewhere, or is lost and takes only the programs
  that had frames on it.
- Processes: programs start other programs from memory or from a file path,
  wait for them and stop them. Processes of the same program share it: its
  bytes and parsed module are loaded once, found by their contents.
- Virtual file system behind the WASI file calls, with a read-only tar
  driver. Files from memory-mapped storage run without a copy.
- Loaders (decision 16): other ways of making a program out of modules
  join as parts (an `OsLoader`). `dylink.0` shared libraries are
  one, in wasm-rtos-dylink: every process gets its own copy of a library's
  data, as with ELF shared objects, and a linked task is saved and read
  back as any.
- Snapshots: a program between two slices can be saved and continued in a
  new task, also on another device.
- Deep sleep without losing work: the whole system (every program with what
  it waits for, the queues, mutexes, semaphores, events and timers it
  shares, its children and open files) is saved before the device loses its
  RAM and restored after, with the pins, buses, serial ports and other
  devices programs hold set up again; programs go on where they were, the
  clock with the time slept, and need nothing written for it. A pin a
  program waits on wakes the board.
- Paging: with a page store, programs' memory is a cache in RAM of frames
  (4 KiB by default), so programs may have more memory than the board has RAM, and a
  waiting program can leave RAM altogether and come back when it runs.

## Building

Each part has the same three folders: `include/` is what firmware
includes (here `wasm-rtos/os.h` and `wasm-rtos/fs.h`), `source/` is built
and never included, `program/` is what programs include. Compile the
kernel's sources together with the device library and the interpreter:

```sh
git clone --recurse-submodules https://github.com/wasm-rtos/wasm-rtos
cc -std=c11 -Iinclude -Ihw/include -Ivm/include your_main.c \
    source/*.c hw/source/*.c vm/source/*.c -lm
```

In a clone made without `--recurse-submodules`, run `git submodule update
--init` to get the interpreter and the devices.

Then give the kernel a clock ([docs/porting.md](docs/porting.md)) and the
board's devices (`hw/docs/porting.md`).

### Kernel options

| Option | Default | Effect |
|---|---|---|
| `OS_FS_MAX_MOUNTS` | 8 | mount points |
| `OS_FS_MAX_FILES` | 16 | open files per process |
| `OS_MAX_SPAWNED_TASKS` | 16 | processes alive at once |
| `OS_ABI_MAX_HANDLES` | 32 | handles one program may hold |
| `HW_MAX_DRIVERS` | 16 | drivers at once |
| `OS_TASK_SLICE_FUEL` | 10000 | interpreter work per scheduler slice |
| `OS_DEFAULT_STACK_SIZE` | 8 KiB | interpreter stack when neither creator nor program picks one |

A system is the list of parts its host gives `os_init`, and a build
carries only what the list names (decision 20; the engine's decision 35):
the objects programs share (`os_all_objects`, or `os_queues`,
`os_mutexes`...), WASI (`os_wasi`), a file system (`OsMount`, `OsTar`),
processes (`os_processes`; not listed, `os_task_spawn*` answer
`OS_STATUS_UNSUPPORTED` and the guest's `proc` spawn, wait and kill
`-WR_EUNSUPPORTED`), paging and swap (`OsPageStore`), code images
(`OsCodeStore`), the interpreter's register loop and paging (`wm_fast`,
`wm_paging`), the board (hw), tables of host functions (`WmHostImports`).
Each part is a constant structure whose first field is its kind (or the
kind alone), the list pointers to them. The file system needs 32-bit
pointers: a host on an 8-bit chip lists none.

```c
static const OsClockPort clock = { &os_clock_port, board_now_ms, NULL, NULL, NULL };
static const OsTar apps = { &os_tar, "/apps", apps_tar, sizeof(apps_tar) };
static const WmPart* const system_parts[] = {
    &wm_fast, &wm_paging, &os_all_objects, &os_wasi.part, &os_processes,
    &clock.part, &apps.part,
    &board.part,                                /* a WmPartList: the board's ports and devices */
};
os_init(system_parts, WM_COUNT(system_parts));
```

### Devices

Pins, buses, displays and the rest are the device library,
[wasm-rtos-hw](https://github.com/wasm-rtos/wasm-rtos-hw), in `hw/` (a
submodule, like the interpreter in `vm/`). A board lists what it has
(`HwPin`, `HwDisplay`, `HwI2cBus`...), so a build
carries exactly the drivers its board uses; a program that imports an
interface no driver offers still loads, and those calls return
`-WR_EUNSUPPORTED`. The limits of each device and drivers of your own are in
its README and `hw/docs/porting.md`.

## API

What firmware calls to run programs on the kernel (`#include "wasm-rtos/os.h"`,
`wasm-rtos/fs.h`): its
types, constants, structures and calls. `os.h` describes each call in
detail, and also holds what only the kernel's own parts use.

### Results and handles

```c
typedef HwStatus OsStatus;   /* OS_STATUS_OK is 0 */
#define OS_STATUS_OK                    HW_STATUS_OK
#define OS_STATUS_ERROR                 HW_STATUS_ERROR
#define OS_STATUS_INVALID_ARGUMENT      HW_STATUS_INVALID_ARGUMENT
#define OS_STATUS_OUT_OF_MEMORY         HW_STATUS_OUT_OF_MEMORY
#define OS_STATUS_WASM_ERROR            HW_STATUS_WASM_ERROR         /* the program's: os_get_last_error_result */
#define OS_STATUS_TASK_DEAD             HW_STATUS_TASK_DEAD
#define OS_STATUS_TASK_NOT_FOUND        HW_STATUS_TASK_NOT_FOUND
#define OS_STATUS_NO_READY_TASKS        HW_STATUS_NO_READY_TASKS     /* os_schedule: nothing to run now */
#define OS_STATUS_BUFFER_TOO_SMALL      HW_STATUS_BUFFER_TOO_SMALL
#define OS_STATUS_UNSUPPORTED           HW_STATUS_UNSUPPORTED
#define OS_STATUS_OUT_OF_BOUNDS         HW_STATUS_OUT_OF_BOUNDS
#define OS_STATUS_QUEUE_FULL            HW_STATUS_QUEUE_FULL
#define OS_STATUS_QUEUE_EMPTY           HW_STATUS_QUEUE_EMPTY
#define OS_STATUS_TIMEOUT               HW_STATUS_TIMEOUT
#define OS_STATUS_BUSY                  HW_STATUS_BUSY
#define OS_STATUS_LIMIT_REACHED         HW_STATUS_LIMIT_REACHED
#define OS_STATUS_FILE_NOT_FOUND        HW_STATUS_FILE_NOT_FOUND
#define OS_STATUS_READ_ONLY             HW_STATUS_READ_ONLY

typedef struct OsTask* OsTaskHandle;
typedef struct OsQueue* OsQueueHandle;
#define OS_WAIT_FOREVER UINT32_MAX

typedef enum OsValueType
{
    OS_VALUE_TYPE_I32 = 1,
    OS_VALUE_TYPE_I64 = 2,
    OS_VALUE_TYPE_F32 = 3,
    OS_VALUE_TYPE_F64 = 4
} OsValueType;
typedef struct OsValue
{
    OsValueType type;
    union OsValueData
    {
        uint32_t i32;
        uint64_t i64;
        float f32;
        double f64;
    } value;
} OsValue;
```

### Start, time and output

```c
OsStatus os_init(const WmPart* const* parts, uint32_t count);   /* the kernel, then the parts in order */
void     os_shutdown(void);                                /* detaches every part, the last first */
OsStatus os_schedule(void);   /* run the programs, a slice at a time */
/* Parts of the interpreter (wasm-rtos-vm): wm_fast, its register loop, programs 2-3 times faster
 * (not listed: they run in place, it is not linked); wm_paging, memory in frames when the heap has
 * no block that large (a page store brings it in; not listed: memory is one block). */

/* The board's millisecond clock; arm_wakeup and cancel_wakeup, both or neither, let the board sleep until due. */
typedef uint32_t (*OsClockNowMsFunction)(void* context);
typedef void (*OsClockArmWakeupFunction)(void* context, uint32_t delay_ms);
typedef void (*OsClockCancelWakeupFunction)(void* context);
typedef struct OsClockPort
{
    WmPart part;   /* os_clock_port */
    OsClockNowMsFunction now_ms;
    OsClockArmWakeupFunction arm_wakeup;
    OsClockCancelWakeupFunction cancel_wakeup;
    void* context;
} OsClockPort;
OsStatus os_clock_poll(void);     /* the clock moved: due timers and wakeups */
OsStatus os_clock_wakeup(void);   /* the wakeup armed fired */
void     os_tick(uint32_t milliseconds);   /* or drive time yourself */
uint32_t os_get_tick_ms(void);
uint32_t os_get_next_wakeup_ms(void);      /* OS_WAIT_FOREVER: nothing due */

/* Where programs' stdout and stderr go: write gets the task that wrote, for a log per program. */
typedef struct OsOutputPort   /* not listed: the C library's stdout and stderr */
{
    WmPart part;   /* os_output_port */
    void* context;
    void (*write)(void* context, uint32_t task_id, uint32_t fd, const void* data, uint32_t size);
} OsOutputPort;
```

### Tasks and processes

```c
typedef enum OsTaskPriority
{
    OS_TASK_PRIORITY_IDLE = 0,
    OS_TASK_PRIORITY_LOW = 1,
    OS_TASK_PRIORITY_NORMAL = 5,
    OS_TASK_PRIORITY_HIGH = 10,
    OS_TASK_PRIORITY_REALTIME = 20
} OsTaskPriority;
typedef enum OsTaskState
{
    OS_TASK_READY = 0,
    OS_TASK_RUNNING,
    OS_TASK_WAITING,
    OS_TASK_SUSPENDED,
    OS_TASK_DEAD
} OsTaskState;
typedef enum OsTaskExitReason
{
    OS_TASK_EXIT_NONE = 0,
    OS_TASK_EXIT_RETURNED,
    OS_TASK_EXIT_EXPLICIT,
    OS_TASK_EXIT_DELETED,
    OS_TASK_EXIT_WASM_ERROR
} OsTaskExitReason;

/* A task of the bytes, which the host keeps; entry NULL: _start, app_main or main; stack_size 0: the program's. */
OsStatus os_task_create(OsTaskHandle* out_task, uint8_t* wasm_bytes, uint32_t wasm_size,
                        const char* entry_function_name, const char* task_name, uint32_t stack_size,
                        uint32_t priority);
OsStatus os_task_create_with_args(OsTaskHandle* out_task, uint8_t* wasm_bytes, uint32_t wasm_size,
                                  const char* entry_function_name, OsValue* entry_args, uint32_t entry_arg_count,
                                  const char* task_name, uint32_t stack_size, uint32_t priority);
/* Processes: the part os_processes; not listed, the calls below answer OS_STATUS_UNSUPPORTED. */
/* A process, with arguments: from bytes, or from a file (its processes share one program). */
OsStatus os_task_spawn(OsTaskHandle* out_task, const uint8_t* wasm_bytes, uint32_t wasm_size,
                       const char* const* argv, uint32_t argc, uint32_t priority, uint32_t stack_size);
OsStatus os_task_spawn_path(OsTaskHandle* out_task, const char* path, const char* const* argv, uint32_t argc,
                            uint32_t priority, uint32_t stack_size);
OsStatus os_task_delete(OsTaskHandle task);

OsStatus os_task_suspend(OsTaskHandle task);
OsStatus os_task_resume(OsTaskHandle task);
OsStatus os_task_abort_wait(OsTaskHandle task);   /* its wait ends with -WR_EABORTED */
OsStatus os_task_set_priority(OsTaskHandle task, uint32_t priority);
uint32_t os_task_get_priority(OsTaskHandle task);        /* raised while it holds a mutex a higher one waits for */
uint32_t os_task_get_base_priority(OsTaskHandle task);

OsTaskState      os_task_get_state(OsTaskHandle task);
OsTaskExitReason os_task_get_exit_reason(OsTaskHandle task);
uint32_t         os_task_get_exit_code(OsTaskHandle task);
OsStatus         os_task_get_return_value(OsTaskHandle task, OsValue* out_value);
uint32_t         os_task_get_return_value_count(OsTaskHandle task);
OsStatus         os_task_get_return_values(OsTaskHandle task, OsValue* out_values, uint32_t max_values,
                                           uint32_t* out_value_count);

uint32_t     os_task_get_id(OsTaskHandle task);
OsTaskHandle os_task_find_by_id(uint32_t task_id);
uint32_t     os_task_get_id_list(uint32_t* out_task_ids, uint32_t max_task_ids);
uint32_t     os_task_get_parent_id(OsTaskHandle task);
const char*  os_task_get_name(OsTaskHandle task);
const char*  os_task_get_app_name(OsTaskHandle task);   /* from the program's metadata, else its task name */
uint32_t     os_get_task_count(void);

/* The program's memory, by its addresses. */
OsStatus os_task_read_memory(OsTaskHandle task, uint32_t wasm_address, uint8_t* out_buffer, uint32_t byte_count);
OsStatus os_task_write_memory(OsTaskHandle task, uint32_t wasm_address, const uint8_t* buffer, uint32_t byte_count);
```

### Queues

Programs share queues, mutexes, semaphores, event groups and timers among
themselves ([the program interface](#program-interface)); the host passes
data to and from programs through queues.

```c
OsStatus os_queue_create(OsQueueHandle* out_queue, uint32_t item_size, uint32_t item_count);
void     os_queue_delete(OsQueueHandle queue);
OsStatus os_queue_set_name(OsQueueHandle queue, const char* name);   /* programs open it by this name */
OsStatus os_queue_send(OsQueueHandle queue, const void* item);       /* OS_STATUS_QUEUE_FULL */
OsStatus os_queue_receive(OsQueueHandle queue, void* out_item);      /* OS_STATUS_QUEUE_EMPTY */
OsStatus os_queue_receive_wait(OsQueueHandle queue, void* out_item, uint32_t timeout_ms);   /* from a task */
uint32_t os_queue_get_count(OsQueueHandle queue);
```

### What programs import: tables in the list

A program imports functions by module and name. They come from tables of
the engine's (`WmHostImports`, wasm-rtos-vm) the host lists, asked in the
order listed (decision 20): a build carries the tables its host lists and
no others. The kernel's own interfaces are asked first; WASI is a table
too.

```c
extern const WmHostImports os_wasi;   /* WASI preview 1, clocks, standard streams, arguments, random, exit, and the
                                       * file calls when a file system is mounted; other WASI calls answer ENOSYS */

/* signature: the result's letter or v for none, then the parameters': "i(iI*)" is
 * i32 f(i32, i64, address); i i32, I i64, f f32, F f64, * an address in the program's memory */
static const WmHostImport board_functions[] = { { "led", "v(i)", led }, { "millis", "i()", millis } };
static const WmHostImports board_env = { &wm_host_imports, "env", board_functions, WM_COUNT(board_functions), NULL };
/* &board_env.part in os_init's list, or attached later */
OsTaskHandle os_task_get_current(void);       /* inside a host function: the task that called it */

/* One that makes the program wait: os_host_wait_begin(raw_return), then a waiting call
 * (os_queue_receive_wait, os_task_delay_ms), and return os_host_wait_end(); the program blocks,
 * the others run, and the result slot gets the wait's status when it wakes. */
OsStatus os_host_wait_begin(uint32_t* result_slot);
WmResult os_host_wait_end(void);
OsStatus os_task_delay_ms(uint32_t delay_ms);

/* Writing one:
 *   OS_HOST_FUNCTION(name)                  declares it
 *   OS_HOST_RETURNS(type)                   first in it: its result slot, raw_return
 *   OS_HOST_ARG(type, name)                 the next argument
 *   OS_HOST_RETURN(value)                   sets the result and returns
 *   OS_HOST_CHECK_ADDR(address, length)     a range outside the program's memory traps
 *   OS_HOST_LOAD32(address), _LOAD64        a value of the program's memory
 *   OS_HOST_STORE8(address, value), _STORE32, _STORE64
 *   OS_HOST_COPY_FROM(address, out, length), OS_HOST_COPY_TO(address, data, length) */
```

### Files

Read-only, by path: a driver of the board's own, or a tar image served in
place (a program in flash runs without a copy).

```c
#define OS_FS_PATH_MAX 256U
#define OS_FS_NAME_MAX 100U
typedef enum OsFsType
{
    OS_FS_TYPE_FILE = 1,
    OS_FS_TYPE_DIRECTORY = 2
} OsFsType;
typedef struct OsFsStat
{
    OsFsType type;
    uint64_t size;
} OsFsStat;
typedef struct OsFsDirEntry
{
    OsFsType type;
    char name[OS_FS_NAME_MAX + 1U];
} OsFsDirEntry;

typedef struct OsFsDriver
{
    OsStatus (*stat)(void* context, const char* path, OsFsStat* out_stat);
    OsStatus (*open)(void* context, const char* path, void** out_handle);
    OsStatus (*read)(void* context, void* handle, uint64_t offset, void* buffer, uint32_t length,
                     uint32_t* out_read);
    void (*close)(void* context, void* handle);
    OsStatus (*read_dir)(void* context, const char* path, uint32_t index, OsFsDirEntry* out_entry);
    const uint8_t* (*map)(void* context, void* handle, uint64_t* out_size);   /* optional: in addressable memory */
} OsFsDriver;
/* mounted at "/sd", "/apps"; unmounted when detached */
typedef struct OsMount { WmPart part; const char* path; const OsFsDriver* driver; void* context; } OsMount;   /* os_mount */
OsStatus os_fs_stat(const char* path, OsFsStat* out_stat);
OsStatus os_fs_read_dir(const char* path, uint32_t index, OsFsDirEntry* out_entry);   /* entry index, in a stable order */

/* a read-only ustar archive, served in place */
typedef struct OsTar { WmPart part; const char* path; const uint8_t* image; uint32_t size; } OsTar;   /* os_tar */
```

### Memory larger than RAM

A page store is storage for programs' memory in frames (4 KiB by
default): an SD card, SPI RAM, FRAM, flash. Memory is promised only as far
as every frame could have a slot.

```c
typedef struct OsPageStore
{
    WmPart part;           /* os_page_store: the first listed turns paging on and gives the RAM budget */
    uint32_t priority;     /* the highest with room first */
    void* context;
    uint32_t slots;
    uint32_t ram_frames;   /* frames kept in RAM; 0: as many as the heap holds */
    OsStatus (*write)(void* context, uint32_t slot, const void* frame);
    OsStatus (*read)(void* context, uint32_t slot, void* frame);
    OsStatus (*read_start)(void* context, uint32_t slot, void* frame);          /* optional: in the background */
    OsStatus (*finish)(void* context, uint32_t slot);
    OsStatus (*write_start)(void* context, uint32_t slot, const void* frame);
    void* ram;                                                                 /* optional: a region for frames */
    void (*drop)(void* context, uint32_t slot);                                /* optional */
} OsPageStore;
OsStatus os_page_store_priority(const OsPageStore* store, uint32_t priority);
OsStatus os_page_store_remove(const OsPageStore* store);   /* its frames go elsewhere; OS_STATUS_BUSY without room */
OsStatus os_page_store_lost(const OsPageStore* store);     /* gone (a card pulled out): its programs end */
/* A store in RAM, frames compressed (one at a time) */
typedef struct OsCompressedStore { WmPart part; uint32_t priority; void* region; uint32_t bytes; } OsCompressedStore;
uint32_t os_page_ram_bytes(const OsPageStore* store);       /* the RAM its frames take */
void     os_page_read_done(uint32_t slot, OsStatus status);    /* a read_start ended */
void     os_page_write_done(uint32_t slot, OsStatus status);   /* a write_start ended */

typedef struct OsPageStats
{
    uint32_t reserved_frames; /* frames promised to programs */
    uint32_t limit_frames;    /* how many can be promised: the slots */
    uint32_t ram_frames;      /* frames in RAM */
    uint32_t stored_frames;   /* slots in use (a frame in RAM may keep one, holding a copy) */
    uint32_t stores;          /* frames written to the store so far */
    uint32_t loads;           /* frames read back so far */
} OsPageStats;
typedef struct OsPageStoreStats
{
    uint32_t priority;
    uint32_t slots;
    uint32_t used_slots;
    uint32_t stores;
    uint32_t loads;
} OsPageStoreStats;
OsStatus os_page_get_stats(OsPageStats* out_stats);
OsStatus os_page_get_store_stats(const OsPageStore* store, OsPageStoreStats* out_stats);

/* A whole program out of RAM while it waits, and back when it runs. */
OsStatus os_task_swap_out(OsTaskHandle task);
OsStatus os_task_swap_in(OsTaskHandle task);
uint8_t  os_task_is_swapped(OsTaskHandle task);
/* Short of RAM, a task waits until RAM is given up; the host says when it gave some up. */
void     os_memory_freed(void);
```

### Code in flash

A code store keeps decoded code in storage the processor reads (flash,
PSRAM), written while nothing runs; programs and the libraries a loader
links to them then run their code from there with no RAM for it.

```c
typedef struct OsCodeStore
{
    WmPart part;           /* os_code_store; brings in the register loop */
    uint32_t priority;
    void* context;
    const uint8_t* base;   /* where the processor reads it */
    uint32_t size;
    uint32_t erase_size;
    OsStatus (*erase)(void* context, uint32_t offset, uint32_t size);
    OsStatus (*write)(void* context, uint32_t offset, const void* data, uint32_t size);
} OsCodeStore;
typedef struct OsCodeStoreStats
{
    uint32_t priority;
    uint32_t size;
    uint32_t used;   /* bytes of images and their headers */
    uint32_t images; /* images in it, of this firmware or an older one */
    uint32_t mapped; /* modules mapped from it since the store was added */
} OsCodeStoreStats;
OsStatus os_code_store_priority(const OsCodeStore* store, uint32_t priority);
OsStatus os_code_store_get_stats(const OsCodeStore* store, OsCodeStoreStats* out_stats);
```

### Snapshots and deep sleep

```c
/* A task between two slices, saved and read into a new task of the same module, also on another device. */
OsStatus os_task_get_snapshot_size(OsTaskHandle task, uint32_t* out_size);
OsStatus os_task_save_snapshot(OsTaskHandle task, uint8_t* buffer, uint32_t buffer_size, uint32_t* out_size);
OsStatus os_task_load_snapshot(OsTaskHandle task, const uint8_t* buffer, uint32_t buffer_size);

/* The whole system, before the board loses its RAM in deep sleep, and back at start. */
typedef OsStatus (*OsSnapshotWrite)(void* context, const void* data, uint32_t size);
typedef OsStatus (*OsSnapshotRead)(void* context, void* data, uint32_t size);
typedef OsStatus (*OsModuleFind)(void* context, const char* task_name, const uint8_t** out_bytes,
                                 uint32_t* out_size);   /* the bytes a task was made from */
OsStatus os_system_save(OsSnapshotWrite write, void* context);
OsStatus os_system_restore(OsSnapshotRead read, void* context, OsModuleFind find, void* find_context,
                           uint32_t slept_ms);
```

### Measuring and errors

```c
typedef struct OsTaskMemoryUsage
{
    uint32_t stack_bytes;            /* interpreter value stack now: it grows as calls need */
    uint32_t stack_limit_bytes;      /* what it may grow to: the size the task was given */
    uint32_t stack_peak_bytes;       /* the most of it the task has used, also after it ends */
    uint32_t linear_memory_bytes;    /* the program's linear memory, with spare room from memory.grow */
    uint32_t resident_memory_bytes;  /* the part of it in RAM now: all of it, or the pages touched when paged */
    uint32_t stored_memory_bytes;    /* the part of it only a page store holds */
    uint32_t block_memory_bytes;     /* with a page store: all of it while it is one block, reached at full speed; else 0 */
    uint32_t code_bytes;             /* its module's predecoded code made so far (a cache tasks share, not in interpreter_bytes) */
    uint32_t interpreter_bytes;      /* all interpreter allocations, see above */
    uint32_t interpreter_peak_bytes; /* the most interpreter_bytes has been */
    uint32_t image_bytes;            /* kernel copy of the module; 0 when it runs in place or the host owns it */
    uint32_t swap_bytes;             /* size of its state in the page store while swapped out, else 0 */
    uint32_t kernel_bytes;           /* task control block */
    uint32_t total_bytes;
} OsTaskMemoryUsage;
OsStatus os_task_get_memory_usage(OsTaskHandle task, OsTaskMemoryUsage* out_usage);
OsStatus os_task_set_memory_limit(OsTaskHandle task, uint32_t bytes);   /* of its memory and tables; 0: none */
uint64_t os_task_get_fuel_used(OsTaskHandle task);   /* WebAssembly instructions: the same on every device */

/* Why the last call failed, or how a task ended. */
OsStatus    os_get_last_error_status(void);
const char* os_get_last_error_phase(void);    /* "parse_module", "call", "swap_in"... */
const char* os_get_last_error_result(void);   /* the interpreter's error, "trap: ..." */
const char* os_get_last_error_task_name(void);
const char* os_task_get_error(OsTaskHandle task);
```

## Program interface

What a program calls of the operating system, for C and C++ in
[`program/wasm-rtos.h`](program/wasm-rtos.h); its devices (pins, displays,
buses and the rest) are the device library's, in
[wasm-rtos-hw](https://github.com/wasm-rtos/wasm-rtos-hw#program-interface).
ABI 1.x is frozen at 1.8: a program built for any 1.x runs on every 1.x
kernel, older or newer. The rules behind the calls, for other languages and
for checking a kernel, are [docs/abi.md](docs/abi.md); programs that use
them, built and run in CI, are in
[wasm-rtos-examples](https://github.com/wasm-rtos/wasm-rtos-examples).

### Build and run

Any compiler that makes WebAssembly works. With clang and a WASI C library
([wasi-sdk](https://github.com/WebAssembly/wasi-sdk)):

```sh
clang --target=wasm32-wasip1 -O2 -I wasm-rtos/program blink.c -o blink.wasm
```

`main` is the program; its return value is the exit code. A program built
without a C library (`--target=wasm32 -nostdlib`) exports `app_main`
instead. The board decides how programs get there: built into the
firmware, from flash, from an SD card, or started by another program
([processes](#processes)).

### Rules every call follows
- **Results.** Every `wr_` call returns an `int32_t`: zero or a value on
  success, a negative error otherwise (`-WR_ETIMEOUT`, `-WR_EINUSE`...,
  see [Errors](#errors)). A bad argument never crashes the program or the
  kernel: it is an error.
- **Handles.** What a program opens or creates is a handle, a small
  positive number of its own. `wr_close(handle)` gives one back; every
  handle closes when the program ends. A program holds up to 32 handles.
- **Waiting.** A call that waits takes a timeout in milliseconds;
  `WR_WAIT_FOREVER` waits as long as it takes and 0 does not wait. Only the
  calling program waits: the others run meanwhile.

- **Strings** are a pointer and a length. Calls taking a name have an
  `_open` form for a NUL-terminated string: `wr_queue_open("readings", size, capacity)`.
- **Newer calls on older kernels.** A program built with a newer 1.x header
  loads everywhere; a call the kernel does not have returns
  `-WR_EUNSUPPORTED`, so a program checks instead of failing to load.

### Time, sleeping, output, files

Example: [`hello.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/hello.c).

Plain C through WASI: `printf`, `fopen`, `clock_gettime`, `usleep`,
`sched_yield`, `argc`/`argv`, `exit`. Sleeping pauses only the calling
program. Output goes where the board sends it (a serial port, a log per
program); files are read-only, what the board mounts under `/` (`/sd`,
`/apps`); random numbers come from the board's generator where it has one.
Without a C library:

```c
uint64_t wr_time_ms(void);                    /* kernel time in ms, counting on through deep sleep */
void     wr_sleep_ms(uint32_t milliseconds);  /* the others run meanwhile */
void     wr_yield(void);                      /* the rest of this time slice to the others */
```

### Waiting for several things

Example: [`wait.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/wait.c).

```c
#define WR_WAIT_FOREVER 0xFFFFFFFFu

/* The index of the first ready handle: a queue with an item, a semaphore that can be taken, an event
 * group with a bit set, an expired timer, an ended child, and the devices' handles (wasm-rtos-hw).
 * Takes nothing. */
int32_t wr_wait_any(const int32_t* handles, uint32_t count, uint32_t timeout_ms);
int32_t wr_close(int32_t handle);   /* every handle closes when the program ends */
```

### Timers

Example: [`timers.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/timers.c).

```c
#define WR_TIMER_PERIODIC 1u   /* else it fires once */

int32_t wr_timer_create(uint32_t period_ms, uint32_t flags);   /* stopped */
int32_t wr_timer_start(int32_t timer);
int32_t wr_timer_stop(int32_t timer);
int32_t wr_timer_set_period(int32_t timer, uint32_t period_ms);
int32_t wr_timer_read(int32_t timer);   /* expirations since the last read, and resets that */
```

### Mutexes, semaphores, event groups, queues

Example: [`sensor.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/sensor.c) and [`logger.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/logger.c).

Programs share these and nothing else. A name opens the object of that
name, or creates it; length 0 makes a private one; other parameters for an
existing name are `-WR_EMISMATCH`. An object goes with the last handle.

```c
/* Mutexes: one program at a time; the holder's priority is raised while a higher one waits. */
int32_t wr_mutex_create(const char* name, uint32_t name_length);
int32_t wr_mutex_lock(int32_t mutex, uint32_t timeout_ms);   /* -WR_EBUSY: this program holds it (not recursive) */
int32_t wr_mutex_unlock(int32_t mutex);                      /* -WR_ENOTOWNER: another one holds it */

/* Semaphores: a count up to max_count. */
int32_t wr_semaphore_create(const char* name, uint32_t name_length, uint32_t max_count, uint32_t initial_count);
int32_t wr_semaphore_take(int32_t semaphore, uint32_t timeout_ms);
int32_t wr_semaphore_give(int32_t semaphore);                /* -WR_EFULL at max_count */

/* Event groups: 24 bits programs set and wait for. */
#define WR_EVENT_ALL   1u          /* event-wait: every bit, not any */
#define WR_EVENT_CLEAR 2u          /* event-wait: clear the bits waited for */
#define WR_EVENT_BITS  0x00FFFFFFu
int32_t wr_event_create(const char* name, uint32_t name_length);
int32_t wr_event_set(int32_t event, uint32_t bits);          /* the bits after */
int32_t wr_event_clear(int32_t event, uint32_t bits);        /* the bits before */
int32_t wr_event_get(int32_t event);
int32_t wr_event_wait(int32_t event, uint32_t bits, uint32_t flags, uint32_t timeout_ms);   /* the bits then */

/* Queues: items of item_size bytes, copied in and out. */
int32_t wr_queue_create(const char* name, uint32_t name_length, uint32_t item_size, uint32_t capacity);
int32_t wr_queue_send(int32_t queue, const void* item, uint32_t timeout_ms);   /* timeout 0, full: -WR_EFULL */
int32_t wr_queue_receive(int32_t queue, void* item, uint32_t timeout_ms);      /* timeout 0, empty: -WR_EEMPTY */

/* For a NUL-terminated name: */
#define wr_mutex_open(name)                       wr_mutex_create((name), wr_strlen(name))
#define wr_semaphore_open(name, max, initial)     wr_semaphore_create((name), wr_strlen(name), (max), (initial))
#define wr_event_open(name)                       wr_event_create((name), wr_strlen(name))
#define wr_queue_open(name, item_size, capacity)  wr_queue_create((name), wr_strlen(name), (item_size), (capacity))
```

### Processes

Example: [`spawn.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/spawn.c).

Priority 0 is the parent's, and a child never runs above its parent;
stack size 0 lets the child's metadata or the kernel choose.

```c
typedef struct wr_str
{
    const char* text;
    uint32_t length;
} wr_str;
wr_str wr_cstr(const char* text);   /* one argument from a NUL-terminated string */

int32_t wr_spawn(const void* module, uint32_t module_length, const wr_str* args, uint32_t argc,
                 uint32_t priority, uint32_t stack_size);                          /* a handle to the child */
int32_t wr_spawn_path(const char* path, uint32_t path_length, const wr_str* args, uint32_t argc,
                      uint32_t priority, uint32_t stack_size);
#define wr_spawn_path_cstr(path, args, argc, priority, stack) \
    wr_spawn_path((path), wr_strlen(path), (args), (argc), (priority), (stack))
int32_t wr_wait(int32_t child, uint32_t timeout_ms);   /* its exit code, -WR_ETRAPPED or -WR_EKILLED; then close it */
int32_t wr_kill(int32_t child);
int32_t wr_self(void);     /* this program's process id */
int32_t wr_parent(void);   /* the parent's, 0 for none */
```

### Program metadata

Each at most once, at file scope. A program that overflows its stack traps
and ends alone; the board's tools report the most a program used, so the
size can be set from a measurement.

```c
WR_APP_NAME("Clock");        /* the name shown for the program */
WR_APP_STACK_SIZE(4096);     /* its interpreter stack in bytes, unless whoever starts it picks one */
WR_APP_ABI_VERSION();        /* the ABI version it was written for */
```

### When the device sleeps

A board may save everything, sleep deeply and go on where it stopped. To a
program this is a long pause between two instructions: the clock includes
the sleep, a timeout that fell due during it ends at once, handles, queues,
timers, children and open files are as they were, and devices are set up
again as the program left them. What happened during the sleep (edges,
key presses, serial bytes) is lost, except what woke the board.

### Errors

```c
/* Calls return their negatives. */
#define WR_EFAULT       1   /* a pointer or range lies outside the program's memory */
#define WR_EINVAL       2   /* an argument is invalid */
#define WR_EBADH        3   /* not an open handle of the right kind */
#define WR_ENOMEM       4   /* out of memory */
#define WR_ELIMIT       5   /* too many handles, processes or arguments */
#define WR_ENOTFOUND    6   /* no such file or name */
#define WR_ETIMEOUT     7   /* the timeout ran out */
#define WR_EABORTED     8   /* the wait was cancelled */
#define WR_EBUSY        9   /* the wait was cancelled because the program was suspended */
#define WR_ENOTOWNER    10  /* the mutex belongs to another program */
#define WR_EFULL        11  /* the queue or semaphore is full */
#define WR_EEMPTY       12  /* the queue is empty */
#define WR_EUNSUPPORTED 13  /* not available on this device or build */
#define WR_ETOOLONG     14  /* a string is too long */
#define WR_EBADPROGRAM  15  /* the module cannot be loaded */
#define WR_EISDIR       16  /* the path is a directory */
#define WR_ENOTDIR      17  /* a path component is not a directory */
#define WR_EDEAD        18  /* the process has already ended */
#define WR_EMISMATCH    19  /* a named object exists with other parameters */
#define WR_ETRAPPED     20  /* proc wait: the child trapped */
#define WR_EKILLED      21  /* proc wait: the child was killed */
#define WR_EINUSE       22  /* another program uses it */
#define WR_ENACK        23  /* i2c: the address or a byte was not acknowledged; onewire: no presence pulse */
#define WR_EBUS         24  /* the bus failed: lost arbitration, stuck lines */
```

## Inside

How the kernel's files divide the work, one topic each, and how a
program's start and its calls go through them:
[docs/architecture.md](docs/architecture.md).

## Examples

[wasm-rtos-examples](https://github.com/wasm-rtos/wasm-rtos-examples) has
small, complete hosts and programs for every layer: the interpreter alone,
a mini OS of the interpreter and the devices, and this kernel with tasks,
queues and devices, each built and run in CI.

## Tests

Isolated tests, one directory per feature, live in
[wasm-rtos-tests](https://github.com/wasm-rtos/wasm-rtos-tests) and run on
every change, also under AddressSanitizer and UndefinedBehaviorSanitizer.

## Arduino

[wasm-rtos-libraries](https://github.com/wasm-rtos/wasm-rtos-libraries) (`arduino/`) builds Arduino sketches and libraries into
programs: `Arduino.h`, `Serial`, `Wire` and `SPI` on top of the guest ABI.
It is a library inside the program, not part of the kernel.

## License

The kernel and the interpreter are released into the public domain (see
`LICENSE`).

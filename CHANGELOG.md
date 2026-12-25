# Changelog

## Unreleased

- **Tasks of the same bytes share a module** (decision 30), as processes of one program do: 33 small tasks at once
  on an ESP32 instead of 20. The bytes given to `os_task_create` stay unchanged until the last task of them is
  deleted; a module is charged to no task.

- **The interpreter's two loops** (decision 29; wasm-rtos-vm decision 73): a system lists `wm_loop_tape` (fast) or
  `wm_loop_place` (small) where it listed `wm_fast`, and no program loads without one. A task or a whole system
  saved on one goes on on the other. A program takes about half the RAM it did. **Gone**: code stores
  (`OsCodeStore`, `os_code_store_priority`, `os_code_store_get_stats`, `OS_CODE_MAX_STORES`, `OS_CODE_QUIET_MS`),
  as the interpreter has no code images. `stack_size` bounds values and calls together. A saved system is
  version 4: where a wait's answer goes is the interpreter's to say (`wm_answer`), not an offset in a stack.

- **A page store's slots by memory and frame** (decision 28; wasm-rtos-vm decision 71): the engine names a
  frame by its memory and index, and `page.c` keeps which slot holds it in a table of runs of 64 frames, made
  when frames are reserved so that taking a frame out of RAM needs no heap; about what the engine's array of
  slots cost.

- **A page store's slots are an object** (wasm-rtos-vm decisions 68-70): `OsPageStore.io` is an object of
  kind `os_page_io` (`OS_PAGE_WRITE` `i(ib)`, `OS_PAGE_READ` `i(iB)`, optional `OS_PAGE_READ_START` and
  `OS_PAGE_WRITE_START` `i(ih)`, `OS_PAGE_FINISH` `i(i)`, `OS_PAGE_DROP` `v(i)`), native or a .wasm module's
  exports, instead of the context and six function pointers. The compressed store is such an object.

- **Code images are an object** (wasm-rtos-vm decision 70): the kernel's
  code images are told of modules through an object of kind
  `wm_code_images`, a module a handle (`h`, `H` when freed) and its bytes
  a buffer.

- **Devices' ports are objects** (wasm-rtos-vm decision 68, wasm-rtos-hw):
  the vm and hw submodules move to them. An import the kernel does not
  know is answered by a function of its own signature, which the engine
  now writes (`wm_module_import_signature`) instead of the ABI's copy.
  Every kind's initializer is designated (`.name =`, `.attach =`).

- **The kernel's parts are the default engine's**: every kind is marked
  `default_engine` (wasm-rtos-vm decision 67), so another engine refuses
  them before they change the one kernel. The output and clock ports'
  detach clears only the port the part set. A loader or a clock attached
  before `os_init` is refused (`OS_REASON_NOT_STARTED`) instead of
  starting the kernel inside its attach; `os_loader_add` no longer
  starts it.

- **The kernel state holds programs and profiling hooks** (decision 26).
  Paging owns its VM descriptors and each compressed store's descriptor.

- **Kernel state grouped by owner**: clock and output ports, file
  system state and code store slots (decision 25). Test firmware flash
  decreased by 364 bytes on ESP32 and 344 on Black Pill. Static RAM
  stayed the same.

- **Parts' kinds have `first`** (wasm-rtos-vm decision 38): every kind sets
  it, 0; the engine attaches allocators first wherever they are listed, so
  the host's list for `os_init` may name its allocator anywhere.

- **Errors are the engine's codes** (wasm-rtos-vm decision 37): `OsStatus` and
  `OS_STATUS_...` are gone, every call returns 0 or `-WM_E...`; the kernel's
  reasons are 0x2000 on (`os_reasons.def`), their texts the part
  `os_error_texts`; the last error keeps code and reason. A loader's "not mine"
  is `OS_NOT_MINE`. The ABI is unchanged.

- **The scheduler no longer runs the clock's events when the millisecond has
  not changed** (decision 24): a poll in the same millisecond, and
  `os_schedule` without a clock, do nothing. A hardware wakeup that fired
  before the millisecond turned is armed again by `os_clock_wakeup`. A
  queue's round trip: computer 169 → 145 us, Black Pill 73 → 59 ms for 500.

- **A system is a list of parts** (decision 23; the engine's decision 35):
  `os_init(parts, count)` takes everything a host used to add by a call,
  as constant structures whose first field is their kind and a list of
  pointers to them — the objects programs share (`os_all_objects`, or
  `os_queues`, `os_mutexes`, `os_semaphores`, `os_events`, `os_timers`),
  `os_wasi`, `os_processes`, `OsClockPort`, `OsOutputPort`, `OsLoader`,
  `OsProfile`, `OsMount`, `OsTar`, `OsPageStore` and `OsCodeStore` (with a
  priority), `OsCompressedStore`, the engine's and the board's parts, and
  tables of host functions (`WmHostImports`, which replace `OsImports` and
  `os_import_add`). The calls they replace are no longer public. Each kind
  lives in its topic's file; the kernel knows no kind by name (the kinds
  of objects bring their own release, tick, wait and save). Xtensa: a
  build without objects 8.2 KB smaller; with all of them 788 bytes larger
  (the mechanism), 8 bytes more RAM.

- **Kernel objects share what they have in common** (no change in
  behavior or in the saved system's format): a queue, mutex, semaphore,
  event group and timer each start with `OsObject` (id, name, holds, place
  in its kind's list), the kernel keeps one list and one next id per kind
  (`OS_OBJECTS`, `OS_NEXT_ID`), and adding, removing, finding, checking
  and freeing objects are written once in `object.c` instead of five
  times; naming and holding them needs no switch over kinds. 506 lines
  less; Xtensa 861 bytes smaller, Cortex-M4 552; the same RAM and speed.

- **A file for each kind of object** (code moved word for word, no change
  in behavior; Xtensa 46 bytes smaller): `sync.c` (2260 lines) is now
  `queue.c`, `mutex.c`, `semaphore.c`, `event.c` (event groups),
  `notify.c` (task notifications) and `timer.c`, each with its API and its
  own helpers; choosing the waiter to wake (`os_select_waiter`) moved to
  `sched.c`, naming an object (`os_object_set_name`) to `object.c`.
  `process.c` holds what `os_processes_add` adds — spawning programs at
  run time, waiting for and killing children, reclaiming them; `task.c`
  keeps tasks and how they end, `os_task_initialize` shared with it.
  Functions that lay in another topic's file moved to their own: programs'
  output (`os_output_port_set`) from `snapshot.c` to `os.c`, beside WASI;
  `os_task_snapshot_is_busy` to `snapshot.c`; `os_request_preempt` to
  `sched.c`; the task counts to `task.c`, the timer count to `timer.c`.
  The tar file system (`os_fs_tar_driver`) left `fs.c` for `tar.c`.

- **Three folders, by who includes what**, as in the interpreter and the
  devices: `include/wasm-rtos/` is what firmware includes
  (`#include "wasm-rtos/os.h"`, `wasm-rtos/fs.h`); `source/` is the
  kernel, built and never included, with its own `os_kernel.h`,
  `os_internal.h` and `wasi.h`; `program/wasm-rtos.h` (was `include/`) is
  what programs include. A build takes `source/*.c hw/source/*.c
  vm/source/*.c` with `-Iinclude -Ihw/include -Ivm/include`. The
  directory `wasm-rtos/` in the include name keeps `fs.h` and `os.h` apart
  from a platform's own (Arduino's `FS.h` on a case-blind file system).
  Nothing else changed: names, the ABI, the object code.

- **The interpreter's headers from its `include/`** (wasm-rtos-vm's
  include/ folder): the kernel includes `vm/include/wm.h`, `wm_heap.h` and
  `wm_wasi.h`; a build adds `-Ivm/include` where it added `-Ivm/source`.
  The sources are built as before (`vm/source/*.c`).

- **One topic a file** (no change in behavior): `os.c` held the kernel's
  start and imports, a task's program, its memory, errors and named
  objects; they are now `os.c`, `load.c`, `memory.c`, `error.c` and
  `object.c`, the time and wait helpers in `sched.c`. `os_kernel.h` lists
  what each file offers the others under its name, every file opens with
  its topic, and `docs/architecture.md` maps them and how a program's start
  and calls go through them. The kernel's code is no larger (Xtensa -O2
  353 bytes smaller, Cortex-M4 -Os 12).

- **A call with a handle is cheaper**: the calling task's handles are read
  from the kernel's state, not through two calls into other files, on
  every call that takes a handle (pins, buses, queues, mutexes and the
  rest). An ESP32 `gpio.set` 3450 -> 3250 ns, 19 instructions fewer a
  call on a computer; the code is smaller (Xtensa 92 bytes, Cortex-M4 4).

- **A profile of what runs** (decision 22): `os_profile_add` counts the
  calls and time of every host function programs import, named by the
  import, times each slice and samples the program's function where it
  stopped; `os_profile_report` gives the period's table. Added by a call,
  on the host's clock and tables.

- **On wasm-rtos-vm decision 33** (2026-12-03): a call within an instance
  needs no object of the function, so a task takes less heap (on the
  board checks: ESP32 315 bytes a program, Black Pill 278, 12 programs at
  once where 11 fitted) and calls are faster (fib(24) 7 to 9 percent). A
  trap's trace names its functions by module and index (`WmTraceFrame`).

- **A loader's libraries get the calls the kernel does not have** (decision
  16, "The importing module", 2026-12-03): `OsLoader.build`'s `host` is an
  `OsLoaderHost`, which gets the module importing, so a library's import
  of a WASI call the kernel does not answer links to `ENOSYS`, and one of
  a newer kernel minor to `-WR_EUNSUPPORTED`, as a program's does. A
  position-independent program with the WASI SDK's `libc.so` links.
- **A loader is told the program's path** (decision 16, 2026-12-02):
  `OsLoader.build` gets the path the program was started by, NULL for one
  given as bytes, so wasm-rtos-dylink finds libraries where the program's
  runtime paths say, `$ORIGIN` its directory (its decision 4).
- **Code images for every module** (decision 11, 2026-12-02; wasm-rtos-vm
  decision 31): the interpreter tells the code stores of each module it
  loads and frees, so a loader's libraries (dylink.0) get images as
  programs do. Before, only modules the kernel parsed itself had them.
- **The interpreter's register loop is added by a call** (wasm-rtos-vm
  decision 29): a host that wants programs two to three times faster calls
  `wm_fast_add()` at start; without it every program runs in place and the
  loop is not linked (Cortex-M4, a host that only runs programs: 105.5 to
  70.6 KB of flash). `os_code_store_add` adds it, as code images are its
  records.
- **The interpreter's paging is added by a call** (wasm-rtos-vm decision
  30): `wm_paging_add()`, or a page store, which adds it. Without it a
  program's memory is one block from the heap or the program is not made;
  a host whose heap may be cut up adds the call (Cortex-M4, a host that
  only runs programs, with neither: 64.9 KB of flash).
- **The last two kernel options go** (decision 20):
  `OS_HAS_MEMORY_ACCOUNTING` (`interpreter_bytes` in
  `os_task_get_memory_usage` is there whenever the interpreter is built
  with `WM_STORE_BYTES=1`, 0 otherwise) and `OS_HAS_COMPRESSED_STORE`
  (`os_page_store_compressed` is in every build; a host that does not
  call it carries none of it).
- **Processes are there once a host adds them** (decision 20):
  `OS_HAS_PROCESSES` is gone; a host calls `os_processes_add()` after
  `os_init`. Without it `os_task_spawn` and `os_task_spawn_path` answer
  `OS_STATUS_UNSUPPORTED`, the guest's `proc` spawn, spawn-path, wait and
  kill `-WR_EUNSUPPORTED` (as a build without processes did), and a
  build carries none of them (Cortex-M4: 2.5 KB less flash for a host
  that only runs programs; with processes, 256 bytes more). A process's
  state is apart from its task, only for tasks started so: a task is 24
  bytes smaller on a 32-bit chip. A saved system is as before.
- **Code stores are there once a host adds one** (decision 20):
  `OS_HAS_CODE_STORES` is gone; `os_code_store_add` sets the calls the
  rest of the kernel makes to them, so a build whose host adds none
  carries none of them (Cortex-M4: 2.4 KB less flash for a host that only
  runs programs; with a store, 72 bytes more). They no longer need
  processes: a task the host makes from its own bytes has its image too.
- **Paging and swap are there once a host sets a page store** (decision
  20): `os_page_store_set` sets the calls the scheduler makes to them, so
  a build whose host sets none carries none of the page store, the swap
  or the interpreter's snapshots (Cortex-M4: 11.9 KB less flash and
  0.6 KB less static RAM for a host that only runs programs; with a page
  store, 40 bytes more).
- **What programs import is added by a call** (decision 20): tables of
  functions under a module name, in flash, added after `os_init` by
  `os_import_add` (`OsImport`, `OsImports`, `OS_IMPORTS`) and asked in
  that order; a build carries the tables its host adds. **WASI is a
  table**: a host adds `os_import_add(&os_wasi)`, and without it a WASI
  program does not load (12 KB less flash on a Cortex-M4). **Gone**:
  `OS_HAS_WASI`, `os_host_import_register` and `os_host_import_clear_all`
  (a node and three strings in RAM for each function).
- **The file system is there once a host mounts one** (decision 20):
  `OS_HAS_FS` and `OS_FS_TAR` are gone; a build whose host mounts none
  carries none of it, and its WASI file calls answer ENOSYS. A saved
  system is version 3: a task's open files are always written.
- **A running task short of heap swaps a task left alone out first**
  (decision 19), as a task coming back from swap does, and tries again;
  it waits only when none can go. With wasm-rtos-vm decision 28 (where a
  task stopped is read with no heap), swapping a task out to make room
  no longer needs the heap that is short.
- **Tasks' interpreter stacks grow as calls need** (wasm-rtos-vm decision
  27): a task's stack starts at 512 bytes and grows up to the size it was
  given. `OsTaskMemoryUsage.stack_limit_bytes` is that size;
  `stack_bytes` is what the stack has now. The kernel no longer keeps a
  pointer to the stack (it moves when it grows) nor fills it to find the
  peak: the interpreter does.
- **Making room needs no room the heap has not** (decision 19): a task's
  state goes to the store and back through a frame made as programs' are
  (wasm-rtos-vm `wm_frame_get`), the state read back gets room like the
  rest, the kernel no longer empties the code cache, and a running task
  short of heap for its code waits (`wm_memory_wait`) instead of ending,
  also at its first call. `os_memory_freed`: the host says it gave RAM
  up, and the tasks waiting for it try again.
- **Short of RAM, a task waits to come back instead of ending** (decision
  19): out of memory when a task is built (new, back from swap,
  restored), the code cache's records go, then a task left alone swaps
  out, and the build runs again; a task with still no room to come back
  waits, swapped out, until a task ends, is deleted or swaps out. One
  loop in place of three retries inside the build. Out of heap while a
  task is created, `os_task_create` answers `OS_STATUS_OUT_OF_MEMORY`
  (it was `OS_STATUS_WASM_ERROR`). A task back from swap gets what it
  had whatever its memory limit (`os_task_set_memory_limit` holds growth):
  a limit lowered below its memory and tables no longer keeps it out.
- **Helpers for chips move to wasm-rtos-libraries**: `wr_ds18b20_convert`
  leaves `include/wasm-rtos.h` for `devices/wasm-rtos-devices.h` there;
  the ABI's constants (`WR_DS18B20_FAMILY`) and calls stay.
- **A task is a store** (decision 18, on wasm-rtos-vm decision 25):
  everything a task makes in the interpreter is in one store, freed with
  it. A program's module shared by its processes is the engine's,
  charged to none of them, freed after its last instance: deleting the
  process that parsed it first no longer writes into freed memory under
  `OS_HAS_MEMORY_ACCOUNTING` (with the interpreter's `WM_STORE_BYTES=1`).
  `os_task_set_memory_limit`: a task's linear memory and tables held to a
  limit, asked by the interpreter before they grow; over it the task is
  refused alone, in every build. Swapping out keeps the memory in the
  store, so a program importing its loader's memory swaps out too.
  `OsLoader.build` is given the store. The accounting header, its global
  and `OS_HEAP_ENTER` go.
- **A loader's task swaps out as any** (decision 17): back from swap the
  loader builds on the memory kept apart (`OsLoader.build`'s `memory`)
  and nothing starts again. A program that imports a memory its loader
  made still answers `OS_STATUS_UNSUPPORTED`.
- **Loaders** (decision 16): other ways of making a program out of
  modules join the kernel as drivers do, `os_loader_add` with three steps
  that are the interpreter's (build, start, free). A task is offered to
  each, the kernel's own last. A loader's task is saved, put to deep sleep
  and read back as any (its snapshot holds every linked instance,
  wasm-rtos-vm decision 23).
- **dylink.0 leaves the kernel** for wasm-rtos-dylink, a loader
  (`os_dylink_add`, `os_dylink_add_library`): `OS_HAS_DYLINK` and the
  `os_wasm_library_*` calls are gone. A dylink.0 program now shares its
  parsed module with its other processes, as any program.
- **Idle tasks make no code of their own** (vm decision 21): a task at
  `OS_TASK_PRIORITY_IDLE` uses the predecoded code other tasks made and
  runs the rest in place, so it takes no memory or time from them for
  code; above idle, or while it inherits a priority through a mutex, it
  is as fast as any. Results and fuel are the same either way. A
  function whose code finds no room now runs in place instead of failing
  the call.
- **Each layer holds what is its own** (decision 15):
  - WASI without files is the interpreter's (`vm/source/wm_wasi.h`); the
    kernel gives it kernel time, task sleeps, the output port, arguments
    and exit. File calls stay the kernel's. Programs see no change.
  - Device imports are bound by the devices' library
    (`hw_driver_resolve`); the devices' part of `include/wasm-rtos.h` is
    `hw/include/wasm-rtos-hw.h`, which it includes.
  - The host's RTOS is out of `os.h`: semaphores, event groups, mutexes,
    timers, notifications and the queue calls programs use through the
    ABI are the kernel's own (`os_internal.h`). Hosts keep queues to pass
    data to programs.
  - The public API at 1.0 in `docs/api-1.0.txt`, checked in CI.
- **Devices in a library of their own** (decision 14): pins, buses,
  displays, input devices, analog inputs and outputs, PWM, serial ports,
  pulse trains, 1-Wire and counters moved to wasm-rtos-hw, a submodule at
  `hw/`, with the prefix `hw_` (`os_gpio_add_pin` is `hw_gpio_add_pin`,
  `OsDriver` is `HwDriver`, `driver.h` is `hw/hw_driver.h`). Nothing they do
  changed, nor the ABI. Builds add `hw/*.c` and `-Ivm/source`. Ports move
  to the new names; the old ones are gone.
- **The interpreter updated** to wasm-rtos-vm with the register loop
  (its decisions 7 to 16): programs run about a third faster on an ESP32
  and a Black Pill (CoreMark in the system 17.5 to 22.6 on an ESP32),
  with fuel and snapshots exact as before; decoded code can be kept in
  flash or PSRAM (code images); fuzzed, with snapshots checked as modules
  are.
- **Snapshots are format 2**: a system saved for deep sleep or a task
  swapped out by an older firmware is not read back after the update; it
  is refused, and the system starts afresh (decision 6).
- `os_host_load32` and `os_host_load64` take a memory that is not
  `const`: reading paged memory may bring a frame in.
- **Code stores** (decision 11): storage the processor reads as memory,
  internal flash or PSRAM, added with a priority (`os_code_store_add`),
  where programs' decoded code is kept as code images: written when no
  task is ready (`os_code_store_write_pending`), mapped when a program's
  module is parsed, so code needs no RAM and a program starts without
  predecoding. A build whose host adds none carries none of them.
- **Sleeping tasks' memory written ahead** (decision 13): with nothing to
  run for 20 ms and RAM for frames three quarters full, the scheduler
  writes one frame of a task that sleeps 1 s or more to the store, kept in
  RAM; when room is needed its block leaves with no write (26 frames in
  the test, none after).
- **A compressed page store** (decision 12): `os_page_store_compressed`
  keeps frames compressed in RAM (WKdm, about half their size) as a page
  store above slower ones; a frame that does not fit there goes to the
  next store. Page stores get an optional `drop`. A program of 192 KB in
  32 KB of RAM wrote 577 frames to its slow store alone, 96 with it.
- **Fixed**: a program whose instantiation failed once its imports were
  linked (a data segment out of bounds, say) left its instance and its
  memory behind; now they are freed, and a memory kept through a swap goes
  back to the task.

## 1.0.0 — 2026-11-13

The first release. **Guest ABI 1.x is frozen at 1.8**: a program built for
any 1.x runs on every 1.x kernel ([`docs/abi.md`](docs/abi.md),
[`docs/abi-1.8.txt`](docs/abi-1.8.txt)).

- **Programs as executables.** `.wasm` files start like executables: the
  entry point is found, every import is checked at load, processes start
  others from memory or by path, wait for them and stop them. Processes of
  one program share it, loaded once. `dylink.0` libraries are shared, with
  data per process.
- **A scheduler with preemption by fuel**: priorities, delays, suspend and
  resume, software timers, a tickless clock; queues, mutexes with priority
  inheritance, semaphores, event groups and notifications, for the host
  and for programs.
- **The guest ABI 1.8**: handles, synchronization, timers, waiting on
  several objects, processes, and devices by name: GPIO, displays, input
  (keys, rotary, touch), I2C, SPI and 1-Wire buses, analog inputs and
  outputs, PWM, serial ports, pulse trains, pulse counters and encoders.
  Newer minor versions load; calls a kernel lacks return
  `-WR_EUNSUPPORTED`; every WASI call links. `tools/check-abi.py` holds the
  kernel to the frozen list in CI.
- **WASI preview 1**, with a virtual file system (a read-only tar driver;
  files run in place where they can be mapped).
- **Drivers as modules**: a board registers the devices it has; buses can
  work in the background (DMA), only the calling program waiting.
- **Memory larger than RAM.** Programs' memory is paged to up to four page
  stores at once, by priority, which may change while programs run; a
  store leaves with its frames moved, or is lost and takes only the
  programs on it. Memory stays one block while it fits; frames come from a
  pool set aside; whole tasks swap out. Memory use is reported per task.
- **Deep sleep.** The whole system (tasks, their waits, objects, timers,
  files, the devices they hold) is saved before the RAM goes and restored
  after, with the clock going on; programs wake by a watched pin.
- **Portable snapshots** of a single task.
- Built in every configuration and run under sanitizers in CI.

Decisions: [`docs/decisions.md`](docs/decisions.md).

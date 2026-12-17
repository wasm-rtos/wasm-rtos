# The kernel's map

Where each thing lives, and how a program's start and one of its calls go
through the files. Each file is one topic; its first lines say which. The
reasons behind the parts are in [decisions.md](decisions.md), the calls
programs make in [abi.md](abi.md), what a board fills in in
[porting.md](porting.md).

## Layers

```
program (.wasm)                     imports wasm-rtos:kernel/... and WASI
  │
  ├─ vm/      the interpreter       runs it, counts its fuel, pages its memory
  │                                 (vm/docs/internals.md)
  ├─ kernel   source/               tasks, waiting, imports, files, paging policy
  ├─ hw/      the devices           pins, buses, displays, input... (hw/include/hw.h)
  └─ port     the board's           fills the ports hw/ and the kernel ask for
```

The kernel and the devices meet in two headers: `hw/include/hw_host.h` is
what the devices need from an operating system (the kernel implements it
in `hw_host.c` and `os_internal.h`); `hw/include/hw_driver.h` is how a
device's calls reach programs through handles (`abi.c`).

## Headers

Three folders, by who includes what: `include/` firmware, `source/` the
kernel itself (never included from outside), `program/` programs. The
interpreter (`vm/`) and the devices (`hw/`) have the same three.

| Header | For |
|---|---|
| `include/wasm-rtos/os.h` | the host: the parts it can list, and everything it can call |
| `include/wasm-rtos/fs.h` | the host: file systems as parts (`OsMount`, `OsTar`) |
| `program/wasm-rtos.h` | programs: the kernel's calls (the ABI) |
| `source/os_internal.h` | the kernel's files and the ABI layer, and the devices' names for kernel calls |
| `source/os_kernel.h` | the kernel's own files: their structures, then what each file offers the others, grouped by file |
| `source/wasi.h` | WASI's numbers the file calls use |

## Files

All in `source/`. A part's kind (wm.h, the engine's decision 35) lives in
the file of its topic: `os_clock_port` in `sched.c`, `os_page_store` in
`page.c`, `os_mount` in `fs.c`, `os_queues` in `queue.c`; `parts.c` holds
only the ready-made ones.

| File | Topic |
|---|---|
| `os.c` | start and shutdown; the imports programs link to: host functions, the host's tables and loaders, WASI on kernel time, resolving imports |
| `load.c` | a task's program: its metadata, its module loaded and instantiated, its entry function checked and called, all of it let go |
| `memory.c` | a task's memory: its limit and use, reading and writing it, the program memory a call works on (`os_guest_*`) |
| `error.c` | the last error, a task's error, the interpreter's results as statuses |
| `object.c` | what every kernel object shares (`OsObject`): its list, id, finding it; names, found by name, held and let go |
| `task.c` | tasks: create, delay, suspend, priorities, what is known of them, how they end |
| `process.c` | processes: programs spawned at run time, waited for and reclaimed (`os_processes`) |
| `sched.c` | the clock, waits and the scheduler that runs task slices |
| `queue.c` | queues: items of one size copied in and out |
| `mutex.c` | mutexes: one owner, its priority raised to its waiters' |
| `semaphore.c` | semaphores: a count taken and given |
| `event.c` | event groups: bits tasks wait for, any or all |
| `notify.c` | task notifications: a value sent straight to one task |
| `timer.c` | software timers: at expiry they notify a task or count |
| `abi.c` | the calls programs import: handles, and each call's checks |
| `program.c` | programs processes share, loaded once |
| `fs.c` | the virtual file system: mounts, open files, the WASI file calls |
| `tar.c` | a file system in a tar archive: read only, files mapped where the archive lies |
| `page.c` | paging: which frame leaves RAM, page stores, the promise of a slot |
| `compress.c` | a page store in RAM, compressed |
| `code.c` | code stores: decoded code kept where the processor reads it |
| `snapshot.c` | a task's snapshot, and swapping it out |
| `system.c` | the whole system saved and restored (deep sleep) |
| `profile.c` | the profile of what runs |
| `parts.c` | ready-made parts: every kind of object as one (`os_all_objects`) |
| `hw_host.c` | the two kernel calls the devices know by other names |

## Kernel state

`OsState` holds tasks, objects, scheduler state and the optional service
hooks. `OsPorts` holds the selected clock and output implementations. The
two port pointers start at empty implementations, keeping the rest of
the kernel state zero initialized. The file system, code stores and page
stores have their own state structures in their respective files.

This state is the host's one kernel, on the default engine: tasks make
their stores with `wm_store_new`, failures keep their reason there, and
`os_shutdown` detaches the default engine's parts. Every kind of part of
the kernel is marked `default_engine` (wasm-rtos-vm decision 67), so
another engine refuses it before it changes this state. A clock or a
loader is refused before `os_init` (`OS_REASON_NOT_STARTED`): `os_init`
would otherwise run inside its attach, detaching the parts of the call
in progress. Several kernels on one host would need contexts of their
own per engine; nothing asks for that yet.

## A program starts

1. `os_task_create` (`task.c`) makes the task; `os_read_app_metadata`
   (`load.c`) reads what the program asks for (stack, ABI version).
2. `os_task_create_wasm` → `os_task_build` (`load.c`): the module is loaded
   (`program.c` shares it between processes), checked against the imports
   it may have, and instantiated with `os_resolve_import` (`os.c`) linking
   each import to a host function, a host table, WASI or a loader's library.
3. Its entry function is found and checked; the task is ready.
4. `os_schedule` (`sched.c`) gives it slices of fuel; the first calls the
   entry function (`os_call_entry_function`, `load.c`), the next ones
   resume it (`wm_resume`).

## A program's call

`gpio.set` from a program, for example:

1. The interpreter (`vm/`) reaches the import and calls its host function.
2. The device's call (`hw/gpio.c`, `hw_gpio_call_set`) finds the handle
   (`hw_driver_handle_get`, `abi.c`): the calling task's table.
3. The device checks the pin and calls the board's port (an object of kind `hw_gpio_port`).
4. The result goes back to the program; a call that waits (a queue, a
   timeout, a transfer in the background) parks the task in `sched.c`
   until it is woken.

## Where to look

| For | Look in |
|---|---|
| a new call programs make | `program/wasm-rtos.h`, `wit/`, `docs/abi.md`, then `abi.c` or the device's file in `hw/source/` |
| something the host adds by a call | `include/wasm-rtos/os.h`, then the file of its topic above |
| why a task waits or does not run | `sched.c` |
| a program that does not start | `load.c`, then `error.c` for what was recorded |
| memory, limits, swap | `memory.c`, `page.c`, `snapshot.c` |
| a device | `hw/source/`, its own file (`gpio.c`, `bus.c`, `uart.c`...) |

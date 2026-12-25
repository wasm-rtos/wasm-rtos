# Decisions

Why the kernel is the way it is: each entry says what was decided, why, and
what was considered instead. New entries start as **Proposed** and are
discussed before any code; once built they say what was measured. The
engine's own decisions are in `vm/docs/decisions.md`.

## 1. Only WebAssembly is loaded at run time

**Decided.** Programs, libraries and anything a device loads after it is
built are `.wasm`. Native code is only what the port builds into its
firmware: the kernel, drivers, host functions.

**Why.** One format runs on every chip, is checked before it runs, is
stopped by fuel, and is saved and moved as plain data. A native module would
need a loader and relocations per processor, could not be stopped or saved,
and could break the kernel.

**Instead.** Loading native modules (ELF or the like) for speed: per chip,
unsafe, and every guarantee above stops at them.

## 2. Tasks are preempted by fuel

**Decided.** A task runs for a slice of fuel (`OS_TASK_SLICE_FUEL`
instructions, engine decision 1); then the scheduler picks again. No timer
interrupt stops a program.

**Why.** A program stops at an instruction boundary, where its whole state
is data: it can be saved, swapped out or moved there. Slices are the same on
every device and in the simulator.

**Instead.** A timer interrupt and a stack per task: needs per-processor
context switching, and a program stopped anywhere cannot be saved.

## 3. Drivers join by what the platform registers

**Decided.** The kernel knows no driver by name; a platform registers the
drivers it has (`os_driver_add`), and a program importing an interface no
driver offers still loads and gets `-WR_EUNSUPPORTED`.

**Why.** A build carries only the drivers its board uses, and one program
runs on boards with and without a device.

## 4. Under pressure, a cold waiting block leaves RAM first

**Decided (2026-11-12).** When frames are needed, the kernel sends out the
block of a task that waits with no deadline or one at least
`OS_PAGE_COLD_MS` away; then single frames by CLOCK; then any block.

**Why.** The first rule tried, "frames of tasks other than the running one
first", made programs take their frames back from each other: on an ESP32
with an SD card store, 126 to 223 reads against 111 when every memory was
paged. With cold blocks first, 111 to 112, and the runs no slower than all
paged.

## 5. Frames come from a pool the page store sets aside

**Decided and built (2026-11-12).** The kernel makes the engine's frame
pool (engine decision 6) from the page store's RAM budget plus the frames a
store writing in the background may have on their way out
(`os_page_ram_bytes`), or from the region the platform names
(`OsPageStore.ram`). A transfer in the background pins a block as it pins a
paged memory.

## 6. The whole system is saved before deep sleep and restored after

**Decided and built in the kernel (2026-11-13); devices and boards next.**

### Problem

A task snapshot (`os_task_write_snapshot`) holds only the program inside
the engine: position, stack, globals, tables, memory. Everything the kernel
knows about the task is lost: what it waits for and until when, its
handles, the queues, mutexes, semaphores, event groups and timers it shares
with others, its notifications, its children, its open files, the devices
it owns. So only a task that waits for nothing and has no timer can be
saved (`os_task_snapshot_is_busy`), that is, one that only computes.

A device that sleeps deeply (an ESP32 in deep sleep, a board switched off)
loses all RAM, the kernel's included. To go on after it wakes as if it had
not slept, everything has to be saved, not one task.

Swapping a task out (`os_task_swap_out`) does not have this problem: the
task stays in the kernel and only its memory leaves RAM.

### Decision

The kernel saves the whole system to a stream and restores it into a
freshly started kernel. It is the host's choice when: typically when the
kernel has nothing to do for longer than sleeping and waking take.

```c
OsStatus os_system_save(OsSnapshotWrite write, void* context);

/* The module of a task the host created; the snapshot checks it is the same one. */
typedef OsStatus (*OsModuleFind)(void* context, const char* task_name,
                                 const uint8_t** out_bytes, uint32_t* out_size);

OsStatus os_system_restore(OsSnapshotRead read, void* context,
                           OsModuleFind find, void* find_context,
                           uint32_t slept_ms);
```

- **When.** Between slices only (no task running), from the host. The
  stream goes wherever the host writes it: flash, an SD card, external RAM
  that keeps power.
- **What is saved.** Plain numbers and names, no addresses, in a versioned
  format of its own, like engine snapshots:
  - every task, dead ones too (a parent may not have collected its exit
    code): id, name, state, priorities, what it waits for (the object by
    type and id, bits, the place of the result in its memory, the time
    left), notifications, process fields (parent, child it waits for,
    argv), fuel used, and its engine snapshot. A swapped-out task is
    brought back first (its state only: its memory stays paged);
  - every queue, mutex, semaphore, event group and timer: id, name,
    references, owner, contents (items, owner task, count, bits, period
    and time left);
  - the next ids, so objects made after the restore do not collide;
  - open files: path and position;
  - each driver's objects, through two new optional calls in `OsDriver`:
    `save` writes which object a task holds and how it is set up, and
    `restore` sets the device up again (the next step: until then a task
    holding a device cannot be saved).
- **Modules are not saved.** A task started from a path is opened from the
  same path again; one the kernel copied (`os_task_spawn`) is the kernel's
  only copy, so it goes into the stream. For a task the host created, the
  kernel asks `find` by task name. The stream keeps each module's size and
  hash (FNV-1a, as engine snapshots), and a module of other bytes is
  refused.
- **Time.** The kernel's clock and every deadline are saved as they are,
  so the time left is kept. On restore the clock goes on from where it was
  plus `slept_ms` (the host knows how long it slept: an ESP32's sleep timer
  does): what fell due during the sleep is delivered at once, and programs
  see the clock go on, not start again.
- **Two kinds of failure.** After a restore the system has to be in a
  state it could have reached without sleeping.
  - *The stream itself* is cut, unreadable, of another format or version,
    or does not agree with itself (a wait names an object it does not
    hold): nothing in it can be trusted. The restore fails, the kernel is
    left as it was before the restore, and the host starts afresh.
  - *The world outside changed* for one task: its module was replaced or
    removed, a file it had open is gone, a device it holds cannot be set
    up. Only that task is not restored. It ends as a task that traps ends:
    dead, with `OS_TASK_EXIT_WASM_ERROR`, the error phase `"restore"` and
    the reason; its mutexes are released, its handles closed, a parent
    waiting for it gets its exit; the other tasks go on. Its memory, stack
    and code are never made, so it keeps only its record (344 bytes on an
    ESP32, and its error text) until the host deletes it or its parent
    collects it. The kernel does not start the program again by itself:
    the host sees why and decides.
- **Refused to save**, with the reason in the last error:
  - a transfer in the background or a page being read or written: the
    host tries again after the next slice;
  - a device whose driver has no `save` and an object a task holds open:
    it could not be set up again;
  - a task of a dylink.0 program: its engine snapshot is not supported yet.
- **The host's own part.** Before `os_system_restore` the host does what it
  does at start: `os_init`, the clock, the page store, its drivers, host
  imports, dylink libraries. Objects the host made come back with their ids
  and names; it finds them by id or by name instead of creating them.
  Waits of the host itself do not exist (only tasks wait), so nothing of
  the host's is lost.

### Why

- Saving everything needs no line between one task and the others: a queue
  shared by two tasks is saved once, with both of them.
- Every piece is already data: the engine's state is portable, objects have
  ids, waits name objects, results go to offsets in a program's memory.
  What is missing is writing it down.
- It is the base for moving one task to another device later (the next
  decision): the same writing of objects and waits, then a line drawn at
  names.

### Instead

- **All or nothing** for every failure: after a program on the card is
  replaced, every task would be lost, not the one whose program changed.
  Systems that save a whole image refuse a broken image and start afresh,
  as here; for a resource gone outside, they lose only what depended on it
  (a device, an object) or the group of processes sharing it. A task here
  can end alone, as it does when it traps, so only it is lost.
- **Light sleep only**, RAM kept: no saving needed, but an ESP32 then draws
  around a milliampere instead of microamperes, and a board switched off
  loses everything anyway.
- **Each task saves itself** (a program writes its own state to a file and
  reads it at start): every program has to be written for it, and waits,
  handles and shared objects still cannot be saved by a program.
- **Saving the RAM as it is** (an image of the kernel's memory): ties the
  image to one firmware build and one address layout, saves heap free
  space too, and devices still have to be set up again.

### Costs

- The stream holds every task's memory that is not zero. With a page store
  on an SD card most of it is already there; writing it again is the first
  version, referring to the store's slots is a later one.
- Drivers get two optional calls. Until a driver has them, a task holding
  one of its objects blocks saving.
- Code: `system.c`, about 1500 lines, half of them reading and checking
  the stream; the handles and open files write and read themselves
  (`abi.c`, `fs.c`). An open file now keeps its path, as an open directory
  did.

### Checks

- `wasm-rtos-tests/tests/system_snapshot`: eight programs from one module
  share a queue the host made, a mutex, a semaphore and an event, wait for
  a periodic timer, a child started from a file and a file read 5 bytes at
  a time; the host's timer notifies one of them, and one is a process the
  kernel keeps a copy of. Each returns a hash of what it saw and when.
  - Saved once after 10 ms, with the locker asleep holding the mutex, the
    contender, the parent and the reader waiting, and the consumer swapped
    out; `os_shutdown`, started again, restored: every program ends with
    the result of the run never stopped, the ticker was notified as often,
    the host finds its queue by its id, and a queue made afterwards gets an
    id of its own.
  - Saved, shut down and restored after every millisecond (57 times): the
    same results.
  - A sleeper saved 30 ms into a sleep of 100 ms and restored with
    `slept_ms` 50 wakes 21 ms later (the 1 ms step of the test) and sees
    100 ms go by.
  - A stream cut in half, and one of another version: nothing restored,
    and the kernel starts tasks with id 1 and runs them.
  - Restored with the locker's module changed, the file shorter and the
    child's program gone: the locker and the reader end with
    `restore: its module changed` and `restore: a file it had open
    changed`; the contender gets the mutex and ends; the parent gets its
    child's end and ends; the four others end with the results of the run
    never stopped.
  - Each rule broken on purpose, 13 of them (the clock, the time slept, a
    wait's object, the next ids, a queue's items, a mutex's owner, a
    timer's task, a notification, a lost task left alive, the module's
    hash, a file's position, the handles, a cut stream taken): the test
    fails every time.
- Under AddressSanitizer this found that `os_shutdown` freed tasks still
  in the list: releasing the last one's handles could delete a shared
  object, which looked at the freed ones. Fixed, as in `system.c`.
- Mac, the test's eight programs mid-way (9 tasks with the child): a stream
  of 29582 bytes, saved in 0.63 ms and restored in 0.39 ms.
- Boards (next): an ESP32 in real deep sleep with the stream on the SD
  card or in flash, and a Black Pill reset with the stream in flash;
  measured, size and time to save and restore.

### Then

- **Moving one task** to another device or a browser: its own unnamed
  objects go with it, shared ones are opened again by name, devices do not
  move.
- The stream refers to frames already in the page store instead of copying
  them.

## 7. Drivers save their devices; a watched pin wakes the board

**Decided and built (2026-11-13); checked on an ESP32 and a Black Pill.**

### Problem

Decision 6 saves the whole system, but refuses while a program holds a
device (a pin, a bus device, a serial port, a display...): the kernel does
not know what the device's driver keeps or how to set the hardware up
again. On a real board almost every program holds one, so deep sleep is of
little use without it. And a program that waits for a button sleeps
forever: the board only wakes by its timer.

### Decision

**Drivers write and read their own state.** `OsDriver` gets two optional
calls:

```c
/* Write every object a task holds, by name, and how it is set up. */
void (*save)(OsSystemStream* stream);
/* Read them back and set the hardware up again through the port. */
void (*restore)(OsSystemStream* stream);
```

- Objects are saved **by name** (`"led"`, `"i2c0"`, `"uart1"`), not by
  slot: after the sleep the platform registers its devices again, and the
  name finds the same one.
- A handle to a device saves as its driver's interface and the object's
  id; a wait for a device (`wait.any`, a serial port's signal wait) the
  same. Each driver's part of the stream is in chunks, so the part of a
  driver the firmware no longer has is skipped and its devices are gone.
  After the drivers restore, the kernel maps each handle and wait to the
  id its device has now.
- Restoring a device that **is not there** (the firmware no longer
  registers that name) or that **the port refuses to set up** is the
  world changed for the task holding it (decision 6): only that task ends,
  `restore: a device it held is gone` or `... cannot be set up`.
- `gpio` restores first: PWM, pulse, DAC and SPI chip select take pins.
- A driver with no `save` still blocks saving while a task holds one of its
  objects; the drivers below all get one.

What each driver keeps, and what the sleep loses:

| Driver | Saved and set up again | Lost in the sleep |
|---|---|---|
| gpio | owner, mode (output, pull, open drain, active low), output level, edges watched, edges not yet read | edges during the sleep (except the one that woke it) |
| i2c | owner and address of each device; the bus frequency | — |
| spi | owner, mode, frequency, chip select pin | — |
| 1-Wire | owner of the bus or device | a strong pull-up (and the conversion it powered) |
| uart | owner, baud, format, bytes received and not yet read | bytes that arrived during the sleep |
| adc | the handles (nothing is set up) | — |
| dac | owner, the value written | — |
| pwm | owner, frequency, duty | — |
| counter | owner, what it counts, filter, watch window, when it was last polled, the count (set back into the port) | counts during the sleep, unless the hardware keeps counting |
| pulse | owner, direction and idle level | — |
| input | owner, events not yet read; keys held are released | presses during the sleep (except the one that woke it) |
| display | owner, brightness | the pixels, if the display loses power: see below |

**A display's pixels** are in the display, not in the kernel. A display
that keeps power in the sleep keeps its image. One that loses it comes back
blank, and the kernel cannot redraw it without a copy of every pixel; the
port says which (`OsDisplayInfo`, a flag *keeps its image*), and for one
that does not, saving is refused while a program holds it, as now. Keeping
a framebuffer for that is a later choice, not this one.

**Waking by a pin.** Before it sleeps, the port asks which pins programs
are waiting on:

```c
/* Pins (the port's numbers) some program watches, and the edges. */
uint32_t os_gpio_wake_pins(OsGpioWake* out, uint32_t max);
```

and arms them as wake sources along with the timer
(`os_get_next_wakeup_ms`). After the restore it tells the kernel which pin
woke it, `os_gpio_edge(pin, edges)` as an interrupt handler does, and the
waiting program sees the edge. A chip that can wake only by level, or only
from some pins, arms what it can; the port documents which.

### Why

- Each driver already knows what it keeps and how its port sets it up;
  the kernel cannot know it for every device. Two calls per driver keep
  `system.c` free of device code.
- By name, because the platform's registration is the one thing that is
  the same after the sleep; slots could differ with another firmware.
- Waking by a pin makes the common case (a button, a sensor's alert line)
  work without the program knowing the board slept.

### Instead

- **Release every device before sleeping** and let programs reopen them:
  every program would have to be written for it.
- **Save the port's registers**: per chip, and some state (a display's
  memory, a bus device's own registers) is not in the chip at all.

### Checks

- `wasm-rtos-tests/tests/system_devices`: six programs hold a pin they
  set and a button they wait on, a PWM output, an analog output and input,
  a counter they watch, a serial port, a keypad, an I2C and an SPI device,
  a 1-Wire bus, a display and a pulse channel, with fake ports standing in
  for the hardware. A press and a key arrive just before the save.
  - Saved after 9 ms; the button is the one wake pin, falling edge; the
    hardware cleared as at power-on; the firmware after the sleep
    registers its pins in another order. Restored: the hardware is in the
    same state as before (pin modes and levels, PWM frequency and duty,
    analog output, counter mode and count, pulse channel, serial speed and
    format, brightness), the SPI device and its chip select are the
    program's again; with the press that woke the board reported after
    the restore, every program ends with the result of the run never
    stopped, and the serial line carried the same bytes.
  - After the sleep the firmware has no counter and the PWM port refuses
    to start: those two programs end, `restore: a device it held is gone`
    and `... cannot be set up`; the pin and analog output the second held
    are free again; the other four end with the results of the run never
    stopped.
  - A display that does not keep its picture: saving is refused and the
    error says why.
  - Each rule broken on purpose, 17 of them (a pin's level, its unread
    edges, pins found by slot instead of name, the wake pin's edge, PWM
    duty, analog output, the count, the counter's poll phase, unread serial
    bytes, the serial format, unread key events, brightness, handles left
    at old ids, the chip select, a device gone ignored, the display check,
    a broken device keeping its pin): the test fails every time.
- `system_snapshot` (decision 6) and the whole suite pass unchanged, also
  under the sanitizers; every CI configuration builds with `-Werror`.
- Mac, the test's six programs with every device held: a stream of 4144
  bytes, saved in 0.25 to 0.31 ms and restored in 0.28 to 0.32 ms.
- ESP32 (no external RAM), two programs from one module: one sleeps six
  times for 4 s and checks its 16 KiB of memory each time, the other
  waits for presses of GPIO33 (a wire to GND). Whenever the kernel had
  nothing to do for over a second the port saved the system to the SD
  card, armed the wake pins `os_gpio_wake_pins` gave and the timer, and
  went into deep sleep; at start it restored. In one run of 8 starts:
  6 ticks with the memory intact 6 times, the board woken once by the
  wire and the press delivered, the ticks at 4207, 8416, 12625, 16830,
  21038 and 25244 ms on the programs' clock, also the one after the
  press (the board then slept 3229 ms, the time left). Stream 17523 to
  17894 bytes; saved to the card in 106 to 240 ms, restored in 61 to
  73 ms, about 200 ms of the chip's own start before that.
- On that board, two programs with pages of 64 KiB did not fit: the
  second needed another 64 KiB in one piece, and the heap's largest was
  110580 bytes with the first's in it. Built with pages of one byte
  (`-Wl,--page-size=1`) both fit.
- The ESP32 wakes by level, not by edge: a wire still touching GND would
  wake it at once for a press already seen. The port does not sleep while
  a wake pin is at the level that wakes it (`docs/porting.md`).
- Black Pill, the same two programs, its KEY button (PA0) as the pin:
  when the kernel had nothing to do for over a second the port erased the
  last flash sector (128 KiB), saved the system into it, waited as if
  asleep until the time was up or KEY was pressed, and reset the chip,
  losing the RAM; at start it restored. 9 starts: 6 ticks with the memory
  intact 6 times, at 4004, 8009, 12014, 16019, 20025 and 24029 ms, two
  presses that woke the board delivered (it then slept 2796 and 3692 ms,
  the time left). Stream 17524 to 17896 bytes, written in 79 to 84 ms
  after about 1 s of erasing the sector (the chip's clock stands still
  while flash erases; measured on the host), restored in 40 ms.

### Work, all of it

| # | What | Where | Status |
|---|---|---|---|
| 1 | `save`/`restore` in `OsDriver`; handles and waits for devices saved; a lost device ends its task | `driver.h`, `abi.c`, `system.c` | done |
| 2 | The twelve drivers above | `gpio.c`, `bus.c` (i2c, spi, 1-Wire), `uart.c`, `adc.c`, `dac.c`, `pwm.c`, `counter.c`, `pulse.c`, `input.c`, `display.c` | done |
| 3 | `os_gpio_wake_pins`; the display flag | `gpio.c`, `os.h`, `display.c` | done |
| 4 | Test: programs holding every kind of device, saved and restored, the fake ports set up the same way, results equal; a device gone ends its task; a watched pin listed and its edge delivered | `wasm-rtos-tests` | done |
| 5 | Each rule broken on purpose: the test fails | | done, 17 rules |
| 6 | Boards: an ESP32 in deep sleep, woken by its timer and by a button, the stream on the SD card; a Black Pill reset, the stream in flash; size and time measured | `esp32-test` (local) | done |
| 7 | `docs/porting.md` (the sleep loop with wake pins), this decision with the results, the roadmap | | done |

Not in this work: a framebuffer for displays that lose power; dylink.0
programs; moving one program to another device.

## 8. ABI 1.x is frozen at 1.8

**Decided and built (2026-11-13).**

### Problem

Version 1.0 promises that a program built for ABI 1.x keeps working on
every 1.x kernel (`docs/abi.md`). The promise is only as good as what holds
it: today nothing stops a change from renaming a call, reordering its
arguments or changing what it returns. And a review of the 76 calls
before freezing them found four behaviours that would be hard to live with
for a whole major version.

The review: every call is the same in `wit/kernel.wit`,
`include/wasm-rtos.h` and the kernel's tables (name, arguments, the minor
version that added it); unknown flags give `-WR_EINVAL` and unknown
properties `-WR_EUNSUPPORTED` everywhere; names are checked as UTF-8. What
is not right:

1. **A program built with a newer header does not load on an older
   kernel.** The header names every import `@1.8.0`; a 1.9 header will name
   them all `@1.9.0`, and a 1.8 kernel refuses those names, so a program
   that uses only 1.0 calls stops loading on every device not yet updated,
   just because it was rebuilt.
2. **Unknown WASI calls fail the load.** A program importing a WASI call
   the kernel does not answer (a socket call, or a file call on a build
   without files) does not load at all, against the rule that what a build
   leaves out returns an error instead.
3. **A program can start a child above its own priority** (`proc.spawn`
   passes the priority through), so any program can take the processor
   from everything else.
4. **Gaps in the text:** `wait.any` lists only kernel objects, not the
   devices that can be waited for; `-WR_EBUSY` also means "you already hold
   this mutex"; the rule on unknown flags is followed but not written; the
   WASI calls answered are not listed; nothing says what a program sees
   when the device sleeps (decisions 6 and 7).

### Decision

**What is frozen.** For all of 1.x: every call of 1.8 with its import
name, arguments, result and meaning; the error codes; the layouts in
memory (ops, events, search state, items); property numbers and flag bits;
the metadata keys; the WASI calls the kernel answers. A minor version may
only add: calls, properties, flags, error codes, metadata keys, WASI calls
answered. Anything else is 2.0.

**The four fixes, before freezing:**

1. **Newer minor versions load.** The kernel accepts
   `wasm-rtos:kernel/<interface>@1.N.0` for any N. A call it has answers
   whatever minor the program names; a call it does not have (added after
   its version) returns `-WR_EUNSUPPORTED`, as an absent device does. A
   program checks, as it already does for devices. Metadata stating a newer
   minor still loads; only another major fails.
2. **Every WASI preview 1 call links.** The ones the kernel answers are
   listed in `docs/abi.md`; every other one, and the file calls on a build
   without files, returns `ENOSYS` (52).
3. **A child's priority is at most its parent's**: a higher one is lowered
   to the caller's base priority. The host still creates tasks at any
   priority.
4. **The text**: `wait.any` lists every handle that can be waited for;
   `-WR_EBUSY` gets its second meaning (`mutex-lock` on a mutex the program
   holds); the rules say unknown flags are `-WR_EINVAL` and unknown
   properties `-WR_EUNSUPPORTED`, so a later flag or property is detected
   on an older kernel; the WASI list; a section "When the device sleeps":
   the clock goes on, what each device keeps and what it loses.

**What holds the promise.** `tools/check-abi.py` in the kernel, run by its
CI: the three descriptions agree with each other, and every call of the
frozen list `docs/abi-1.8.txt` (interface, name, arguments, minor) is still
there unchanged. A later minor version appends to its own list; removing or
changing a line fails CI.

### Why

- A promise that CI checks survives the next refactoring; one in a
  document does not.
- Fix 1 decides how the ecosystem upgrades: the header can move to 1.9
  without making every rebuilt program fail on devices that have 1.8.
  Programs already ask before using a device; asking before using a new
  call is the same.
- Fix 2 is the existing rule (what a build leaves out returns an error)
  applied to WASI, where it was missing.
- Fix 3: a program must not be able to take more than its creator gave
  it; after the freeze a change here would break programs that rely on it.

### Instead

- **Newer minor fails to load, with a clear message**: simple, but every
  header update would split devices into "has the newest kernel" and "runs
  nothing rebuilt".
- **Freeze without a check**: the next change to a driver's table could
  break programs silently.
- **Recursive mutexes** instead of documenting `-WR_EBUSY`: more state in
  every mutex, and C libraries that need recursion build it themselves.

### Work, all of it

| # | What | Where | Status |
|---|---|---|---|
| 1 | Newer minor versions load; calls the kernel does not have return `-WR_EUNSUPPORTED` | `abi.c` | done |
| 2 | Every WASI preview 1 call links; the rest return `ENOSYS` | `abi.c`, `fs.c` | done |
| 3 | A child's priority at most its parent's | `abi.c` / `task.c` | done |
| 4 | `docs/abi.md`: what is frozen, the rules on flags and properties, `wait.any`, `-WR_EBUSY`, the WASI list, when the device sleeps; a dead `#if` in `abi.c` | `docs/abi.md`, `abi.c` | done |
| 5 | `tools/check-abi.py`, `docs/abi-1.8.txt`, a CI step | kernel | done |
| 6 | Test `abi_freeze`: a program importing all 76 calls loads on the default build and on the one without files and processes; imports named `@1.0.0` and `@1.9.0` load, a call 1.8 does not have returns `-WR_EUNSUPPORTED`; an unanswered WASI call returns `ENOSYS`; a child asked above its parent runs at the parent's priority | `wasm-rtos-tests` | done |
| 7 | Each rule broken on purpose: the test or the check fails | | done |
| 8 | Roadmap, README | `.github`, kernel | with the merge |

Not in this work: boards (nothing here depends on one); new calls (they
come in later minor versions).

## 9. Processes of one program share it

**Decided and built (2026-11-13).**

### Problem

Every process carries its own copy of its program: the module's bytes
(read from the file when the file system cannot map it, as on an SD card)
and the parsed module with its decoded code. A program that starts itself
as a child, or a shell that starts the same tool twice, pays for the
program twice. On an ESP32 without PSRAM a 40 KB program written with
`printf` takes about 70 KB of heap to start; a second process of it does
not fit next to the first (measured: the parent starts, its child gets
`-WR_ENOMEM`), although nothing in the second copy differs from the first.

### Decision

**A program is loaded once and shared.** The kernel keeps the programs
its processes run: the bytes (a mapping of the file, or the kernel's
copy) and the parsed module. A process holds a reference to its program; the program goes when
the last process of it is deleted.

- **The same bytes, not the same name.** A program is found by its size
  and its contents, compared byte by byte with each loaded program of
  that size. `spawn-path` compares the file as it reads it, in pieces,
  before anything is copied: a file of the same contents shares the loaded
  program, a file that changed since is loaded as a new one (the
  processes of the old one keep running it). `spawn` from bytes compares
  them where they are, and copies them only when no loaded program has
  them. A process restored after a sleep finds its program the same way.
- **The module is parsed once**, and its decoded code is the code cache's
  as before, shared by every process of the program. It is freed while no
  process of the program has an instance (all of them swapped out or
  ended), and parsed again when one comes back, as now.
- **What stays per process**: its instance, memory, stack, handles,
  arguments, everything a process owns today.
- **Not shared**: programs the host creates from its own bytes
  (`os_task_create`: the host owns those bytes), and `dylink.0` programs
  (each process links its libraries).
- `os_task_get_memory_usage` still reports the program's image and code
  for each of its processes; new `os_get_program_count` says how many
  programs are loaded.

### Why

- A program's bytes and parsed module never change while it runs; one
  copy serves every process of it, as an operating system shares a
  program's text between processes.
- Comparing the contents rather than trusting the path keeps the rule
  that a process runs the program it was started with: replacing the file
  while it runs changes nothing for it. Comparing bytes rather than a hash
  cannot mistake two programs, and costs the same: the file is read once
  either way.
- On the boards this is the difference between one and two processes of a
  `printf` program; on every board it makes a second start cheap.

### Instead

- **Share by path**: cheaper to look up, but a file replaced on the card
  would be mistaken for the running program.
- **Keep copies, make programs smaller**: every C program that prints
  would pay twice, and the board would run one of them.
- **Share only the bytes**: the parsed module and its code are most of
  the cost.

### Work, all of it

| # | What | Where | Status |
|---|---|---|---|
| 1 | Loaded programs: find by size and hash, references, the module parsed while a process has an instance | new `program.c`, `os_kernel.h` | done |
| 2 | `spawn-path` compares the file in pieces before copying; `spawn` compares the bytes before copying | `task.c`, `fs.c` | done |
| 3 | Processes use their program's bytes and module; swapping out and snapshots release and take the module; deleting releases the program | `os.c`, `task.c`, `snapshot.c` | done |
| 4 | A restored process finds its program by size and contents | `system.c` | done |
| 5 | `os_get_program_count`; docs (`os.h`, README) | `os.h`, README | done |
| 6 | Test `program_share`: two processes of one file share one program; a changed file is a second program and the first runs on; spawn from bytes shares; all swapped out frees the module and it comes back; restore shares; the count goes to 0; each rule broken on purpose fails the test | `wasm-rtos-tests` | done |
| 7 | ESP32: the tour with its child from the SD card; heap before and after, with and without sharing | board tests (local) | done |

Measured on the ESP32 (no PSRAM, the tour example from the SD card, 40 KB
with `printf`): without sharing its child got `-WR_ENOMEM` with 12 or 16
frames of RAM for programs; with it the tour and its child run with 16.

## 10. Several page stores, and one going away

**Decided and built (2026-11-13).**

### Problem

The kernel pages programs' memory to one store (`os_page_store_set`). A
board often has more than one place for frames: an ESP32 with a card and a
computer on its cable, a chip with PSRAM and a card. With one store the
port must pick, and a board whose card is full cannot use the computer.
And nothing says what happens when a store goes: today a frame that cannot
be read makes its program trap with "exhaustion: ... could not move a
frame", which reads like running out of memory.

### Decision

**Stores are added with a priority**, as swap areas are on Linux
(`swapon -p`):

```c
OsStatus os_page_store_add(const OsPageStore* store, uint32_t priority);
OsStatus os_page_store_priority(const OsPageStore* store, uint32_t priority);
OsStatus os_page_store_remove(const OsPageStore* store);   /* gracefully */
OsStatus os_page_store_lost(const OsPageStore* store);     /* it is gone */
```

`os_page_store_set` stays: it sets the RAM budget (the store's
`ram_frames` and `ram`) and makes that store the only one; stores added
after it give slots only (their RAM fields must be 0). Up to
`OS_PAGE_MAX_STORES` (4).

- **One space of slots.** Each store's slots follow the previous one's:
  the interpreter still sees a frame's slot as one number, and the kernel
  knows which store it is on. The promise that every frame has a slot
  counts the slots of all stores.
- **Where a dirty frame goes:** the store with the highest priority that
  has a free slot; between stores of equal priority, one after the other
  (their writes then overlap when they write in the background). Each
  store keeps writing like a log from its own head.
- **Priorities change while it runs** (`os_page_store_priority`): frames
  written from then on follow the new order; frames already stored stay
  where they are. The port gives the defaults; the person changes them
  from the page (below) or a script.
- **Removing a store** (`os_page_store_remove`): every frame on it comes
  back into RAM and is written to another store when it leaves again, and
  every swapped-out task's state on it is copied to another; then the store
  is forgotten. Refused (`OS_STATUS_BUSY`) when the other stores lack the
  slots, and nothing is moved.
- **A store that is gone** (`os_page_store_lost`, when the port knows: a
  card pulled out, a cable unplugged): its frames are lost. Every task with
  a frame or its state on it ends now, as a trap, with the error
  `page store gone`; every other task goes on; its slots are forgotten.
- **A read that fails** ends the task that needed the frame with
  `page store: a frame could not be read`, not an "exhaustion" (which made
  the kernel drop the code cache and try again, for nothing).
- `os_page_get_stats` counts all stores; `os_page_get_store_stats` gives
  one store's slots, used slots, writes and reads.

**Where the person sets them.** The board port lists its stores to the
page over the cable (decision 3 of the site) and takes a new priority for
one; the page's Board section shows each store (name, priority, slots
used, writes, reads) with its priority to edit. The script does the same
(`stores`, `priority <store> <n>`). On the page, a chip of one's own may
have several stores with priorities, so a board with, say, PSRAM and a
card can be tried before it exists.

The interpreter gains two calls the kernel needs to move frames:
`wm_memory_frame_slot` (a frame's slot) and `wm_memory_frame_unstore`
(forget a frame's slot and count it dirty, so it is written to a new one
when it leaves RAM).

### Why

- A board's places for frames differ in speed and lifetime; the fastest
  that has room should take the next frame, the others only when it is
  full, and a store that comes and goes (a computer on a cable) must not
  take the programs that never used it.
- One space of slots keeps the interpreter unchanged in how it pages;
  only the kernel knows there are several stores.
- Linux's rules (priorities, equal ones taking turns, `swapoff` bringing
  pages back) are known and have held for decades.

### Instead

- **One store made of several by the port**: every port would write the
  same code, and the kernel could not tell which programs a lost store
  takes with it.
- **Copy every frame to two stores** (a mirror): a lost store then costs
  nothing, but every write is twice, on chips where writes are what is
  slow.
- **A lost store ends every program**: simpler, and wrong for a computer
  on a cable that only some programs used.

### Work, all of it

| # | What | Where | Status |
|---|---|---|---|
| 1 | `wm_memory_frame_slot`, `wm_memory_frame_unstore`; a test | `wasm-rtos-vm` | done |
| 2 | Stores in a list with priorities and slot ranges; where a frame goes; per-store logs, background work and statistics | `page.c` | done |
| 3 | `os_page_store_add`, `os_page_store_priority`, `os_page_store_remove` (frames and swapped states moved, or BUSY), `os_page_store_lost` (owners end), `os_page_get_store_stats`; the read-failure error | `page.c`, `snapshot.c`, `os.h` | done |
| 4 | Test `page_stores`: a full store spills to the next; equal priorities take turns; removing moves frames and states with the bytes intact, and is refused without room; a lost store ends its owners and only them; a save and restore with two stores; each rule broken on purpose | `wasm-rtos-tests` | done |
| 5 | ESP32 port: the card first, the computer on the cable after it; the cable gone is a lost store; STORES and PRIORITY commands; `board.py stores`, `priority`; measured: a program larger than the card's share | board tests (local) | done |
| 6 | The page: the board's stores in the Board section with priorities to edit; a chip of one's own with several stores and priorities | `wasm-rtos.github.io` | done |
| 7 | README, `os.h`; the roadmap | kernel, `.github` | done |

Checked (2026-11-13). Test `page_stores`: 32 checks; ten ways of breaking
the rules (priority ignored, no turns, no room check, swapped states or
frames left behind, a leaving store still written to, a lost store ending
nobody or everybody, a failed read reported as exhaustion, an image not
moved) each fail it. On the ESP32 with its card (priority 2) and the
computer on the cable (priority 1), a program walking 256 KB:

| | Result |
|---|---|
| card above the computer | 448 frames out, 396 in, all on the card; 21 s |
| the computer raised to 3 | the same frames on the computer; 68 s over the cable |
| one program on each, then the cable silent | the computer's ends with `page store gone`, the card's runs to its end |
| the cable back | the computer's store returns, empty, at the priority last set |

## 11. Programs' decoded code in stores the processor reads

**Decided and built (2026-11-21). Gone (2026-12-25): decision 29.**

### Problem

The interpreter can keep a module's decoded code (its records) in storage
the processor reads as memory, internal flash or PSRAM, as a code image
(wasm-rtos-vm decision 15): a function without records in RAM runs from
it, 3% slower on an ESP32, 6% on a Black Pill, instead of two to three
times slower once the code cache has let it go; and with no RAM for code
at all a program still runs at nearly full speed. CoreMark's records are
15 KB of RAM. The kernel does not use it yet: every program's code is in
the heap, among programs' memory, and a board with more programs than
RAM runs some of them slowly.

### Decision

**Code stores, added with a priority**, as page stores are (decision 10):

```c
typedef struct OsCodeStore
{
    void* context;
    const uint8_t* base;   /* where the processor reads it */
    uint32_t size;         /* bytes */
    uint32_t erase_size;   /* bytes a write needs erased first (a flash sector); 0 for RAM */
    OsStatus (*erase)(void* context, uint32_t offset, uint32_t size);   /* NULL for RAM */
    OsStatus (*write)(void* context, uint32_t offset, const void* data, uint32_t size);
} OsCodeStore;

OsStatus os_code_store_add(const OsCodeStore* store, uint32_t priority);
OsStatus os_code_store_priority(const OsCodeStore* store, uint32_t priority);
OsStatus os_code_store_get_stats(const OsCodeStore* store, OsCodeStoreStats* out);
```

Up to `OS_CODE_MAX_STORES` (2). The port adds them: on an ESP32 an app
partition mapped as data (`esp_partition_mmap`) and, where there is one,
PSRAM; on a Black Pill the last flash sectors.

- **One image a module's bytes**: any module the interpreter loads (since
  2026-12-02, below: a program's, shared by its processes (decision 9),
  the module a task the host made from its own bytes parses for itself, a
  loader's library). When a module is parsed, the stores are
  searched for an image of its bytes, by their size and CRC-32, and it is
  mapped (`wm_code_image_map`) before the first instance: then nothing is
  predecoded to start. Tasks of the same bytes find the same image; it is
  looked for again just before one is written. The interpreter refuses an image of another build
  or module; the kernel then treats it as missing.
- **Written once, in the background.** A module without an image is
  noted; the scheduler writes its image when no task is ready
  (`wm_code_image_write` through the store's `write`), into the store with
  the highest priority that has room, and maps it. Writing CoreMark's
  takes 128 ms on an ESP32: never in a program's slice.
- **Laid out as a log.** A store holds images one after the other, each
  after a small header (magic, the program's size and CRC-32, the image's
  size), aligned to the store's `erase_size`. A store found more than
  three quarters full when it is added (at start, when no image is mapped)
  is erased, and images are written again as programs load: erasing it
  later would pull mapped records from under the code cache. Images of an
  older firmware are refused by the interpreter and go with that erase.
- **When nothing is ready, nor due soon**: the scheduler writes one image
  each time it finds no task ready and none due within `OS_CODE_QUIET_MS`
  (500 ms): a first try on the ESP32 wrote while tasks slept 100 ms, and
  ten sleeps took 1077 ms. A host whose tasks are never quiet that long
  calls `os_code_store_write_pending()` where a pause suits it.
- **Only with predecoding.** Code stores are built where the interpreter
  predecodes (`OS_HAS_CODE_STORES`, off on AVR): the Uno and every build
  running in place have none of it, not a byte.
- **Not removed while running.** A mapped image is read by the code cache
  at any call, so stores are only added, at start; internal flash and
  PSRAM do not go away.
- **Seen from the page and the script** later, with the simulator's work,
  as page stores are: each store's priority, bytes used, images
  (`os_code_store_get_stats`).

### Why

- RAM is what limits programs on these boards, and flash is plentiful (a
  Black Pill has four times more of it); code read where it lies costs a
  few percent.
- Priorities as for page stores: one rule for the person setting up a
  board, and PSRAM (faster, lost at reset) and flash (slower, kept across
  resets and deep sleep, so a program starts without predecoding) differ
  in the same ways page stores do.
- Writing when nothing is ready keeps programs' timing as it is; a
  program runs from RAM until its image is there.

### Instead

- **Images in page stores**: page stores are read in slots into RAM, so
  the records would come back into the heap, which is what this avoids.
- **Images made on a computer and flashed with the firmware**: only the
  programs known then, and the build must be the same.
- **An image per process**: processes of a program share its module and
  so its records (decision 9).

### Checks

- `wasm-rtos-tests/tests/code_store`, stores in RAM made to look like
  flash (sectors of 4 KiB erased to 0xFF; a write over bytes not erased
  fails): the image is written while the program sleeps and mapped; found
  again when the program loads anew and after a restart, so nothing is
  predecoded to start; an image with one byte changed is refused and a new
  one written; of two empty stores the one of priority 5 takes it; a store
  filled to its last sector is erased when it is added again. 19 checks;
  the suite's 88 tests pass, also with every memory paged.
- ESP32, the kernel's board checks with a code store of 256 KiB of the
  second app partition mapped as data: 19 of 19 pass. One image was
  written (the checks' program, 8 KiB with its header) and mapped 43
  times: every task of those bytes maps the same image. Programs at once
  stay 18: what they lack room for is a module each, as tasks the host
  makes parse their own (decision 9), not code. With images written while
  tasks slept 100 ms, ten such sleeps took 1077 ms: hence
  `OS_CODE_QUIET_MS`.

### Every module (2026-12-02)

The user, on whether libraries get images: «а 1 работает для любых OsLoad
мы же делали так чтобы можно было хоть в dylink хоть потом с нашей
собственной либы это грузить»; on the way: «делай».

- **The gap**: the kernel looked for an image where it parsed a module
  itself, for a program and for a task's own bytes. A loader (decision 16)
  parses its libraries itself (`wm_module_load`), so dylink.0 libraries,
  and those of any loader after it, never had one, and ran two to three
  times slower once the code cache let them go.
- **The interpreter tells** (wasm-rtos-vm decision 31): the first code
  store sets `wm_set_code_images`, and the interpreter says of every
  module it loads, whoever loads it, and of every one it frees. The image
  is looked for then; a module without one is kept in a list of those that
  want one, until its image is written or it is freed. The kernel's two
  places that parsed and then looked, and a task's and a program's record
  of their image, are gone; so is `module_shared`, which only kept a
  program's module from being looked at twice.
- **Instead**: a call of the kernel's for loaders (`os_module_load` in
  place of `wm_module_load`): each loader, now and later, would have to
  know of it, which is how dylink's libraries were missed.
- **What it costs**: a module's CRC is found each time it is loaded where
  a store has an image of its size (before, once a program or task): 0.04
  ms for CoreMark's 7.8 KB on a Mac, twice the parse, against predecoding
  it saves. A module whose image could not be written (no room) is tried
  again after it is loaded again.
- **Checks**: `code_store` also loads a module itself, outside any task:
  noted, forgotten when freed before an instance, written and mapped with
  one, mapped when loaded anew (31 checks). wasm-rtos-dylink's test: with a
  code store in RAM, a linked task's program and library both get their
  image, and a later task maps both (main: only the program's).

## 12. Frames compressed in RAM, a page store above slower ones

**Decided and built (2026-11-21).**

### Problem

A program whose memory does not fit in RAM pages to a store, on these
boards an SD card: a few milliseconds a frame, and the card wears. Much of
what programs keep compresses well, and RAM holds more of it compressed
than plain.

### Decision

- **A compressed page store**, as zram is in Linux:
  `os_page_store_compressed(store, region, bytes)` makes a page store of
  a region of RAM the host gives, and the host adds it with
  `os_page_store_add` at a priority above its slower stores (decision 10).
  Frames go to it first; one that does not fit goes to the next store.
- **WKdm**, Wilson and Kaplan's algorithm for memory, as macOS uses: each
  32-bit word is zero, one of 16 recent words, the same but for its low
  10 bits, or new. A frame of one word repeated is kept as the word.
- **Not every frame**: one that compresses to more than three quarters of
  itself is refused (random data; zswap refuses badly compressing pages
  the same way), and so is one when the region is full. The store says so
  with `OS_STATUS_BUFFER_TOO_SMALL`, and the kernel gives the frame to the
  store of the next priority: one rule for "does not fit", whatever the
  store.
- **Chunks of 128 bytes**: a compressed frame is a chain of them, so the
  region never needs a free run of any size and never fragments. A slot
  takes 4 bytes of the region and a chunk 2 more for its link.
- **Let go as soon as unneeded**: page stores get an optional `drop`, told
  when a slot holds nothing anyone needs (the frame's memory went, or the
  frame was written elsewhere), never for a slot only freed while a new
  write is chosen. The compressed store frees its chunks then.

### Why

Measured on frames of real program memories (CoreMark at three points of
its run, a C program with a heap of structs with pointers and strings, a
table of numbers and text), 4 KiB each:

| | WKdm | LZ4 (table of 2 KB) | zero words only |
|---|---:|---:|---:|
| size, dense data | 51% | 57% | 81% |
| frames to half or less | 22% | 60% | 6% |
| ESP32, compress a frame | 458 µs | 1297 µs | |
| ESP32, decompress a frame | 432 µs | 228 µs | |
| RAM of its own | 64 B | 2 KB | |

WKdm keeps more in the same RAM, compresses three times faster than LZ4
and needs almost no memory; it decompresses slower, and still ten times
faster than an SD card reads. The best of the two for each frame was 43%,
for two compressions a frame.

### Instead

- **LZ4** (zram's default): faster to decompress, but larger results here,
  three times slower to compress and 2 KB of table. A second algorithm
  later, if programs with text show it worth it.
- **Writing compressed frames back to the slow store when the region
  fills** (zswap): keeps the hot ones compressed, at the price of a store
  of stores. As built, a full region sends new frames down (zram).

The store itself, on an ESP32 at 240 MHz with the frames gathered: a
write takes 421 µs and a read 417 µs a frame, chunks and all; one frame of
16 was refused. Reaching the frame by words, not bytes, mattered: with
4-byte memcpy through a byte pointer the compiler stored byte by byte and
a read took 634 µs.

### Checks

`wasm-rtos-tests/tests/page_compressed`: 300 frames from one word repeated
to random words written and read through the store itself, all that fit
coming back byte for byte (197 fit, 103 refused); a program of 192 KB in
32 KB of RAM over a slow store: the slow store wrote 577 frames alone and
96 under a compressed store of 256 KB, the 96 being exactly its frames of
random words; its result the same; the store empty when it ends and a
second run the same. The suite's 89 tests pass, also with every memory
paged.

## 13. Sleeping tasks' memory written ahead, while nothing runs

**Decided and built (2026-11-21).**

### Problem

When a task needs room and RAM is full, the kernel takes the block of a
task that sleeps out of RAM whole: all its frames written there and then,
the whole system waiting meanwhile. In the test below, 26 frames: about
11 ms through the compressed store on an ESP32 (decision 12), several
times that to an SD card.

### Decision

- When no task is ready and none is due within `OS_PAGE_CLEAN_QUIET_MS`
  (20 ms), the scheduler writes one frame of the memory of a sleeping task
  to the store ahead (`wm_memory_clean`, wasm-rtos-vm decision 17), kept in
  RAM. One frame at a time: a task that wakes waits for one write at most.
- Only tasks that wait with no deadline or one `OS_PAGE_CLEAN_COLD_MS`
  (1 s) away or more: a task that runs again soon would make the copies
  stale, each a write for nothing and wear on a card.
- Only while RAM for frames is three quarters full or more: with room to
  spare frames may never need to leave.
- When room is needed, the sleeper's block then leaves RAM with no write;
  frames changed since are written then as before.

### Why

As Linux's kswapd and flusher threads clean pages before reclaim needs
them, and Windows' modified page writer. The kernel knows better than any
counter of touches which memory will not run for a while: the task's
wake-up time.

### Instead

- **Background writes (`write_start`) for the copies:** a store that
  writes with DMA would let the idle loop go on meanwhile; one frame at a
  time keeps the delay of a waking task to a write already, and no store
  here writes with DMA yet.
- **Writing whole blocks out ahead (swap out the sleeper):** frees RAM
  that may not be needed, and the task reads it all back when it wakes.

### Checks

`wasm-rtos-tests/tests/page_clean`: a task fills 100 KB and sleeps 3 s
in 40 frames of RAM (80% full); another comes and needs room. With no
quiet time before, 26 frames are written in its way; after 200 ms of
quiet, 26 were written ahead and none in its way; the sleeper's memory
reads back as it was both ways; with RAM to spare nothing is written
ahead.

## 14. Devices in a library of their own, `hw_`

**Decided and built (2026-11-22).**

### Problem

Pins, buses, displays, input devices, analog inputs and outputs, PWM,
serial ports, pulse trains, 1-Wire and counters are about half of the
kernel (`gpio.c`, `bus.c`, `display.c`, `input.c`, `uart.c`, `adc.c`,
`dac.c`, `pwm.c`, `pulse.c`, `counter.c`, `driver.h`: 7565 lines, and 684
lines of `os.h`). They are not the operating system: they are the
peripherals of the machine programs run on, as GPIO and I2C sit next to a
processor's core on a chip, not inside it. Kept in the kernel:

- someone who embeds the interpreter alone, or writes a small scheduler
  of their own (an 8-bit board, an operating system written in
  WebAssembly), cannot have the same devices and the same calls without
  taking the whole kernel;
- their API says `os_` (`os_gpio_add_pin`) though nothing in it is about
  the operating system;
- nothing marks what the devices need from the operating system. In
  fact they use about 30 functions of the kernel, in six groups (handles,
  the calling task, a program's memory, waiting, time, saving the
  system), but `driver.h` includes `os_internal.h`, so a driver may use
  anything.

### Decision

**Move them, change nothing they do.** This is a move and a rename; no
behaviour, no limit, no ABI changes.

- **A library of its own, `wasm-rtos-hw`**, a submodule of the kernel at
  `hw/` as the interpreter is at `vm/`. In it: the ten device files and
  the registry of drivers (`hw_driver.h`, today's `driver.h`).
- **Prefix `hw_`** for everything a port or a driver calls:
  `os_gpio_add_pin` → `hw_gpio_add_pin`, `os_i2c_port_set` →
  `hw_i2c_port_set`, `OsGpioPort` → `HwGpioPort`, `OS_GPIO_OUTPUT` →
  `HW_GPIO_OUTPUT`, `OsDriver` → `HwDriver`, `os_driver_add` →
  `hw_driver_add`. `wr_` stays the programs' header, `wm_` the
  interpreter's, `os_` the kernel's.
- **`hw_host.h`: what the devices need from the operating system**, the
  six groups and nothing else; the devices include only it and `hw.h`.
  The kernel is one implementation of it: its own functions compiled under
  these names (`os_internal.h`), no second copy and no call between, and
  `hw_host.c` for the two that are public kernel calls. Another scheduler
  implements the same functions and gets every device, every port and the
  ABI of devices as they are.
- **Status values**: `HwStatus` in `hw.h`; `OsStatus` is the same type
  (`OS_STATUS_OK` is `HW_STATUS_OK`), so a port returns the same values it
  returns today.
- **The kernel's own names stay**: `OS_HOST_FUNCTION` and the other
  `OS_HOST_*` for imports of one's own (`os_host_import_register`), with the
  parameter names programs' hosts use; the devices use `HW_HOST_*`.
- **The ABI does not move**: programs still import
  `wasm-rtos:kernel/gpio@1.8.0`; `docs/abi-1.8.txt` and
  `tools/check-abi.py` stay in the kernel and must pass unchanged.
- **Every user renamed at once**, with no old names kept: the kernel's
  tests, the browser simulator (`os/main.c`), the local ports (ESP32,
  Black Pill). All of them are ours; after 1.0 a rename like this would
  be 2.0.

### Why

- The layers then say what they are: interpreter (`wm_`), devices
  (`hw_`), operating system (`os_`), programs (`wr_`). As Rust's
  embedded-hal and Embassy keep drivers apart from any executor, and the
  Arduino libraries from any RTOS.
- The boundary is written down and the compiler holds it: a device that
  reaches past `hw_host.h` does not build.
- Done before 1.0, when every user of these names is ours.

### Instead

- **Inside the interpreter (`wm_`):** the interpreter would have to know
  owners, waits and sleep; it would grow past the 34.7 KB it takes on an
  Uno.
- **A folder in the kernel keeping `os_`:** less work, but the devices
  still read as part of the operating system and the boundary stays
  unwritten.
- **Old names kept as aliases:** nothing outside our repositories uses
  them yet.

### Not in this

Everything that would change what the devices do: a client API for
native drivers, named interrupts, one layer for interrupt-safe flags,
namespaces for drivers of one's own, providers, windows, I2C frequency
and buses on chosen pins. Each is its own decision.

### Checks

- The kernel's tests: 1729 checks pass, as before the move (the tests only
  renamed); every configuration of the kernel's CI builds and runs;
  `check-abi.py` passes against `docs/abi-1.8.txt` (it now reads the
  devices' tables in `hw/`).
- The devices build with only the interpreter's header (`-Ivm/source`),
  by clang and by GCC for Cortex-M4 and Xtensa, warnings as errors: a CI
  step in the kernel and in wasm-rtos-hw.
- Size of the kernel and the devices, objects at `-Os`: Cortex-M4 79 804 →
  79 762 bytes, Xtensa 105 210 → 105 132; static RAM the same (4 880 and
  4 928). A first version with a wrapper for each host call cost 568 bytes
  on Xtensa; the kernel's functions under the devices' names cost none.
- The browser simulator builds with the devices (Emscripten, no warning);
  the board firmwares build (ESP32 checks, Black Pill system and deep
  sleep). The simulator's page checks and the runs on the boards come with
  the simulator's update and the next board session.

### Work, all of it

| # | What | Where |
|---|---|---|
| 1 | New repository `wasm-rtos-hw`: the ten device files, `hw_driver.h`, `hw.h`, `hw_host.h`, README, CHANGELOG, CI | new repository |
| 2 | Kernel: `hw/` submodule, `hw_host.c`, device parts out of `os.h`, builds and CI | kernel |
| 3 | Rename in the kernel's tests | wasm-rtos-tests |
| 4 | Rename in the simulator | wasm-rtos.github.io |
| 5 | Rename in the local ESP32 and Black Pill ports, board checks | local |
| 6 | `docs/porting.md` → in `wasm-rtos-hw`; README of each repository; org README (repositories, Roadmap) | all |

## 15. Each layer holds what is its own: vm, devices, operating system

**Decided and built (2026-11-22)**, with one change while building:
WASI's file calls stay in the kernel for 1.0 (see "Built" below).

### Problem

After decision 14 the interpreter and the devices are libraries of their
own, but the line between them and the kernel is not where it should be,
so neither can be taken without the kernel for a small host of one's own
(a mini OS for an 8-bit board, a scheduler in WebAssembly):

1. **WASI is welded to the kernel**: about 400 lines of calls in `abi.c`
   (clocks, sleep, output, arguments, exit, random, the `ENOSYS` stubs)
   and 700 in `fs.c` (files) read the program's memory, lay out WASI's
   structures and map errors, all of which is WebAssembly's standard and
   nothing of this kernel's. Other engines keep WASI as a module of their
   own next to the engine (wasmtime-wasi, WAMR's libc-wasi, wasm3's
   `m3_api_wasi.c`, wasmer-wasix).
2. **Binding device imports to drivers** (`wasm-rtos:kernel/gpio` → a
   driver's call) is a loop over the drivers in `abi.c`: a host without
   the kernel cannot bind them.
3. **The devices' calls for programs** (`wr_gpio_open`...) are in the
   kernel's `include/wasm-rtos.h`.
4. **`hw_host.h` is all or nothing**: a host must give the 30 functions,
   saving the whole system for deep sleep included.
5. **The kernel's public API carries an RTOS for the host's own code**
   nobody outside uses (semaphores, event groups, mutexes, timers and task
   notifications for native code: 53 functions used by their own tests
   only, 11 by nothing at all), and would freeze it at 1.0.
6. **Only the ABI is frozen**: `wm.h`, `hw.h` and `os.h`, which ports and
   hosts are written against, have no rule.

Nothing in the interpreter is the kernel's, and the kernel uses only the
interpreter's public headers (`wm.h`, `wm_dylink.h`): that line holds.

### Decision

Move, change no behaviour, keep the ABI.

1. **WASI, a module of the interpreter** (`wm_wasi.c`, `wm_wasi.h`;
   wasm-rtos-vm decision 19): what WASI preview 1 says about memory,
   layouts and error numbers, and every call linking (`ENOSYS` for those
   the host does not answer). Below it a host interface, `WmWasiHost`:
   clocks, sleeping the calling program, yielding, the standard streams,
   arguments and environment, random bytes, exit; files an optional group
   (open, read, positioned read, seek, tell, close, status, directory
   entries, preopened directories). The kernel implements it over its
   scheduler, output port and file system; the WASI calls 1.8 answers stay
   the same, byte for byte.
2. **Binding device imports in the devices**: `hw_driver_resolve(module,
   name, ...)`, which the kernel calls for device interfaces and a host of
   its own passes to `wm_instantiate`.
3. **The devices' calls for programs** move to `hw/include/wasm-rtos-hw.h`;
   the kernel's `include/wasm-rtos.h` includes it, so programs build as
   before. Import names do not change (`wasm-rtos:kernel/gpio` is frozen).
4. **`hw_host.h` in groups**: saving the whole system is optional
   (`HW_HAS_SYSTEM`); without it drivers do not save, and a task holding
   one of their devices cannot be. **A simple host** in the devices,
   `hw_host_single.c`: one program, no scheduler, waits that poll the
   ports; a mini OS is the interpreter, the devices and that file.
5. **The host's RTOS out of `os.h`**: semaphores, event groups, mutexes,
   software timers and task notifications for native code, and five
   helpers of queues, two task snapshots, `os_task_delay_until`,
   `os_update_time_ms`, `os_page_store_done` and
   `os_code_store_write_pending`, into the kernel's internal header. The
   mechanisms stay (programs use them through the ABI). Named queues stay
   public: the host's way to talk to programs. `os_code_store_priority`
   stays and gets the test it lacks.
6. **The APIs frozen like the ABI**: in 1.x `wm.h`, `wm_wasi.h`, `hw.h`,
   `hw_driver.h`, `hw_host.h` and `os.h` only gain. A list of each
   header's declarations (`docs/api-1.0.txt` in each repository) and a CI
   step that fails when a line goes or changes, as `check-abi.py` does.

### Why

- Each layer then holds what is its own: the interpreter what WebAssembly
  and WASI say, the devices what a board has and how programs reach it,
  the kernel who runs, when and with what memory. A smaller host takes the
  layers it needs and writes the rest.
- WASI as a module with a host below is how mature engines keep it; the
  kernel keeps what only it can answer (time, sleeping one program, files).
- The public API promised at 1.0 is what ports and hosts use; what only
  tests use is no promise.

### Instead

- **WASI in the kernel, as now**: a mini OS would write WASI again.
- **WASI with its own file system in the interpreter**: files are the
  kernel's (its tar driver, files from mapped flash, snapshots of open
  files); the interpreter would carry what a board may not want.
- **Deleting the host's RTOS**: no risk to take before a release; hidden,
  it can still go later.

### Checks

- The kernel's tests pass unchanged in what they check (tests that used a
  hidden function include the internal header); `check-abi.py` passes.
- WASI: the same calls answer as before on every build (with files,
  without files, without WASI); a test of `wm_wasi` alone with a host of
  its own (clock, output, arguments, exit, a file of memory).
- The mini OS (`hw/examples/mini`): the interpreter, the devices, the
  simple host and WASI, a program printing and blinking; built in the
  devices' CI for the host and for an ATmega328P, its size reported.
- The API lists: every header checked in CI; changing a line fails.
- Boards: ESP32 and Black Pill system checks as before; the simulator
  builds and its checks pass.

### Built

- `wm_wasi.c` answers the calls without files (wasm-rtos-vm decision 19);
  the kernel gives it a `WmWasiHost` and the suite passes unchanged (1734
  checks). **The file calls stay in `fs.c`**: they work on the kernel's
  per-program table of open files, which snapshots save and the tar and
  flash drivers fill; a file group in `wm_wasi` needs a table of its own
  per program and a file interface below it, a new design rather than a
  move. It can join after 1.0 as an addition (`WmWasiHost` grows).
- The mini OS (`hw/examples/mini`) runs a program that blinks, waits for a
  button and prints through WASI: 48 KB of flash and 1.4 KB of static RAM
  on AVR (39 KB and 0.9 KB without WASI), more than an Uno has; its CI
  builds it for an ATmega2560.
- `hw_isr.h` replaced five copies of the interrupt-safe values; AVR, with
  no 32-bit atomics, turns interrupts off around them.

### Work, all of it

| # | What | Where |
|---|---|---|
| 1 | `wm_wasi.c/.h`, `WmWasiHost`, decision 19, test | vm |
| 2 | Kernel implements `WmWasiHost`; WASI out of `abi.c`/`fs.c` | kernel |
| 3 | `hw_driver_resolve`; kernel uses it | hw, kernel |
| 4 | `wasm-rtos-hw.h`; kernel header includes it | hw, kernel |
| 5 | `HW_HAS_SYSTEM`, `hw_host_single.c`, the mini OS example and its CI | hw |
| 6 | The host's RTOS into the internal header; test of `os_code_store_priority` | kernel, tests |
| 7 | API lists and CI checks | vm, hw, kernel |
| 8 | Tests, simulator, local ports, READMEs, `porting.md`, CHANGELOGs, org README | all |

## 16. Loaders join by what the platform registers: dylink.0 out of the kernel

**Decided and built (2026-11-27)**; loaded tasks do not swap yet (see
"Built" below). The user: «dylink из репо вытеснить и сделать
не по def а как .h… чтобы можно было сделать похожий например свой
механизм при желании», «мне просто понравилось решение с hw типа add
gpio и тд используем и делаем только то что нужно», «мне нужно
максимально элегантное решение». With wasm-rtos-vm decision 23.

### Problem

1. **One way of making a program out of modules, welded in.** dylink.0 is
   switched on by `OS_HAS_DYLINK`: 18 `#if` in `os.c`, `os.h`,
   `os_kernel.h`, `system.c` and `snapshot.c`, a task field
   (`wasm_dylink`), the libraries' registry (`os_wasm_library_register`)
   and its stack size (`OS_DYLINK_LINEAR_STACK_SIZE`). Another way (names
   without position-independent code, a memory per library, libraries
   from a card, the Component Model one day) means editing the kernel.
2. **A linked program cannot be saved**: `snapshot.c` and `system.c`
   answer `OS_STATUS_UNSUPPORTED` for it (snapshots, swap as state, deep
   sleep), because the interpreter's snapshots were of one instance.
3. **The flag is not how the rest joins.** Drivers join by what the
   platform registers (decision 3; `hw_gpio_add_pin` and the like): a
   build carries what it calls, the linker drops the rest. dylink is the
   one part chosen by a define.

Size and speed are not the problem: dylink.0 is about 7.4 KB on a
Cortex-M4 (`wm_dylink.c` 6630 bytes, its part of `os.c` 834 bytes and 16
of RAM) where it is used, nothing where not, and works only while a
program loads.

### Decision

**1. A loader is three functions, the interpreter's own steps**
(`wm_instantiate` with no runtime, `wm_instance_start`,
`wm_instance_free`), and joins the way drivers do:

```c
extern const char os_not_mine[];

typedef struct OsLoader {
    /*
     * Build the program's instances from its module, running none of
     * their code; os_not_mine when the module is not this loader's.
     * memory: kept apart (back from swap) to build on, its data not
     * written again; NULL for a new one. host: the kernel's imports.
     */
    WmResult (*build)(void* context, WmModule* program, WmMemory* memory, WmResolver host,
                      void* host_context, void** out_process, WmInstance** out_instance);
    /* What the build left to run: start functions, relocations, constructors. */
    WmResult (*start)(void* process, WmRuntime* runtime);
    void (*free)(void* process);
    void* context;
} OsLoader;

OsStatus os_loader_add(const OsLoader* loader);
```

The kernel asks the loaders in the order added, as Linux asks its
formats (`load_binary`, `-ENOEXEC` for the next); its own loader of one
module is last and always there, the path every program takes now. A
loader knows its programs by a custom section of its own (dylink.0's is
`dylink.0`), as Linux knows a format by its magic: that is a convention,
not something the kernel checks.

**2. Saving needs nothing from a loader.** The kernel calls `build`
where it instantiates now, `start` where it calls `wm_instance_start`
now (not after swap), and saves and loads the program's instance, which
covers every instance linked to it (vm decision 23). A loader that
builds the same group from the same modules, and keeps its state in
WebAssembly's objects rather than in C variables of its own, has
snapshots, swap and deep sleep with no line of its own; one that does
not, fails the interpreter's check (`wm_snapshot_invalid`), not
silently. The refusals of linked tasks go.

**3. dylink.0, a loader in a repository of its own** (wasm-rtos-dylink,
next to wasm-rtos-hw: a library of the system, not of programs, which
wasm-rtos-libraries' decision 1 keeps out):

```c
OsStatus os_dylink_add(void);                     /* the loader joins */
OsStatus os_dylink_add_library(const char* name, const uint8_t* bytes, uint32_t size);
```

Written on `wm.h` and `os.h` only. A build that does not call
`os_dylink_add` has none of it; one that does, the same dylink.0 as now
(`clang -pie` programs, `-shared` libraries, DynamicLinking.md).

**Leaves the kernel:** `OS_HAS_DYLINK` and its 18 `#if`,
`os_wasm_library_register` and its handle, `wasm_dylink`,
`OS_DYLINK_LINEAR_STACK_SIZE`, `os_dylink_find`,
`os_dylink_host_import`, the refusals in `snapshot.c` and `system.c`.

### Why

- Every kernel that runs more than one format does this: Linux
  (`register_binfmt`, and `binfmt_misc` at run time: Wine, qemu-user),
  XNU and FreeBSD (`execsw`, image activators), NuttX
  (`register_binfmt`), Zephyr (LLEXT, a subsystem one may leave out).
  The dynamic linker itself is outside the kernel (`ld.so`, `dyld`), as
  dylink.0 is outside V8 in the browser (Emscripten's JavaScript).
- It is how this kernel already takes drivers (decision 3): what a build
  carries is what its platform calls.
- Three functions that are the interpreter's three steps add no idea of
  their own; a loader is written by someone who knows `wm.h`.

### Instead

- **Keep `OS_HAS_DYLINK`.** One format, a define, unsaved.
- **A loader that says whether it can be saved, lists its instances or
  writes a recipe to rebuild them**: the interpreter finds the instances
  from their links and checks them; a loader only has to build the same
  thing twice.
- **One function `load` doing build and start together**: swap would run
  start functions over a kept memory.
- **dylink in wasm-rtos-libraries**: those libraries are built into a
  program's `.wasm`; this one is the system's.
- **A loader written in WebAssembly** (like `ld.so`, a program): it fits
  the same `OsLoader` through a small native bridge, but needs a linking
  API for programs, with handles and a rule for who may call it. Later,
  not for 1.0.

### Steps

| # | What | Where |
|---|---|---|
| 1 | vm decision 23 (reading, late linking, snapshots of linked instances) | vm |
| 2 | `OsLoader`, `os_loader_add`, `os_not_mine`; the kernel's own loader last; create, swap, snapshots and sleep through it | kernel |
| 3 | wasm-rtos-dylink: the loader on `wm.h`, `os_dylink_add`, `os_dylink_add_library`, tests, CI | new repository |
| 4 | `OS_HAS_DYLINK` and the rest out; `api-1.0.txt` | kernel |
| 5 | Tests: dylink programs from wasm-rtos-dylink; a linked program saved, swapped, slept and back | tests |
| 6 | Boards (ESP32, Black Pill): the checks before and after, sizes | local ports |
| 7 | `porting.md`, READMEs, CHANGELOGs, examples, org Roadmap | all |

### Built

- **Swap of a loader's task is not built**: its memory is the loader's
  process's (dylink.0 makes one memory for the program and its
  libraries), and the kernel keeps apart only an instance's own.
  `os_task_swap_out` answers `OS_STATUS_UNSUPPORTED` for it; `build`'s
  `memory` is NULL until a loader can take a memory kept apart. Snapshots
  and deep sleep work.
- A loader's program shares its parsed module with the program's other
  processes (decision 9 had dylink.0 programs parse their own; nothing in
  linking needs it).
- `os_dylink_add_library` keeps the caller's name as it keeps the bytes:
  a fixed table of `OS_DYLINK_MAX_LIBRARIES`, nothing allocated, nothing to
  free. `os_shutdown` forgets the loaders, as it forgets drivers; the
  libraries stay with the loader.
- `OS_MAX_LOADERS` is 4.
- Checked: the kernel's tests on the new interpreter, and wasm-rtos-dylink's
  test: the program alone and on the kernel, two tasks and two spawned
  processes of one program, a task stopped inside a library saved and
  read into another (it finishes in fewer slices, with the library's data
  it was saved with), the whole system saved and restored after a deep
  sleep, and without `os_dylink_add` the program does not load.

### The program's path (2026-12-02)

`build` gets the path the program was started by (`os_task_spawn_path`, a
guest's spawn-path), NULL for a program given as bytes: a loader finds
the program's own files by it (wasm-rtos-dylink decision 4: `$ORIGIN`
of the program's runtime paths, its libraries' directory). The path is the
process's (`image_path`), now set before the task is built, so a swap-in
and a restored system build with the same path.

### The importing module (2026-12-03)

The kernel gave a loader its functions by a resolver that did not know
whose import it was: a call the kernel does not have (a WASI call it does
not answer, a kernel call of a newer minor version) is made with the type
of the import asking for it, which the kernel reads from that module, and
for a loader's modules it had none. A library's such import stayed
missing, and a library that has one did not link: the WASI SDK's
`libc.so` imports every WASI call. Found running a program built with
`-fPIC -Wl,-pie` and that `libc.so` (wasm-rtos-dylink decision 6).

`build`'s `host` is an `OsLoaderHost`: it gets the module importing, and a
call the kernel does not have takes that module's import's type
(`ENOSYS` for WASI, `-WR_EUNSUPPORTED` for the kernel's calls), for a
library as for a program. Functions only, as before: a loader's other
imports are its own.

## 17. A loader's task swaps out as any

**Decided and built (2026-11-27).** The user: «да делай своп». Decision 16 left
swap of a loader's task unbuilt (`OS_STATUS_UNSUPPORTED`): a program
linked from modules could not leave RAM whole, which is what paging is
for.

### Problem

Swapping a task out saves its state (stack, calls, globals, tables, not
the memory), sends its memory's frames to the page store, keeps the
memory apart from the instance (`wm_instance_detach_memory`) and frees
the rest; it comes back by instantiating the module on that memory, with
no data written and no start function, and reading the state over it.
For a loader's task, two things are missing:

- `build` is always given no memory (`OsLoader.build`'s `memory` is
  NULL), so a task cannot come back on its own.
- A linked program's libraries cannot be rebuilt on a memory kept from
  before (wasm-rtos-vm decision 24 makes them).

Decision 16 put the refusal down to the memory being the loader's. That
holds only for a program that imports its memory (the loader makes it
then); a program built with `clang -pie` defines its memory and its
libraries import it, so the memory is the program instance's, and the
kernel keeps it apart as any.

### Decision

- **Swapping out** a loader's task is a swap like any: state, frames,
  memory kept apart, the loader's process freed (`free`). Where the
  program instance does not own its memory (it imports one the loader
  made), the memory cannot be kept apart: that task answers
  `OS_STATUS_UNSUPPORTED` and stays in RAM.
- **Coming back**, the kernel gives `build` the kept memory, as it gives
  it to `wm_instantiate_with_memory` for its own path, and does not call
  `start` (nothing runs again; the state is read over the instances).
  `OsLoader`'s signature is unchanged: `memory` is now used.
- **dylink.0** (wasm-rtos-dylink) builds on a kept memory: the program on
  its own memory and each library on the memory it imports, both with
  `wm_instantiate_with_memory`, the memory not sized again. A program
  that imports its memory is refused a kept one (the kernel gives it
  none).

### Why

A swapped-out program is one the board does not hold in RAM, whichever
way it was made; a loader that builds the same instances twice already
comes back from a snapshot (decision 16), and swap is the same with the
memory kept.

### Steps

| # | What | Where |
|---|---|---|
| 1 | wasm-rtos-vm decision 24 | vm |
| 2 | `build` given the kept memory; `start` only without one; the refusal goes; a memory not the instance's refused | kernel |
| 3 | dylink.0 on a kept memory | wasm-rtos-dylink |
| 4 | Tests: a linked task swapped out in the middle of a library's work comes back and ends as it would have, its frames from the store; swapped and slept; the test of wasm-rtos-dylink, the kernel's tests | dylink, tests |
| 5 | Boards: a linked task swapped out to the page store and back (ESP32, Black Pill) | local ports |
| 6 | `os.h`, README, CHANGELOG, Roadmap | all |

### Built

As on paper. A task whose program does not own its memory answers
`OS_STATUS_UNSUPPORTED` once its state is written (the state is dropped
and the task stays in RAM; its frames come back as they are touched).
Checked: wasm-rtos-dylink's test (a linked task stopped inside a library
swapped out with its frames on the store, back, ending as a run that
never left: the same result in the same slices; swapped out and then the
whole system saved and restored), the kernel's tests through
wasm-rtos-vm's `check.sh` (91/91, also paged), and on the boards a linked
task swapped out inside the library and back with 3 frames on the store
(ESP32, Black Pill).

## 18. A task is a store

**Decided and built (2026-11-28).** On wasm-rtos-vm decision 25: «я хочу
сделать правильней».

### Problem

What a task owns in the interpreter is held by five things of the
kernel's own: `wasm_module` with `module_shared`, `wasm_instance`,
`wasm_runtime`, `swapped_memory` while it is swapped out, and its
`memory_account`, to which every interpreter allocation is charged
through a global switched around each piece of work (`OS_HEAP_ENTER`,
six places) and an account pointer before each allocation. A program's
module shared by its processes (decision 9) is charged to the one that
parsed it; freed after that task is deleted, the kernel writes its count
into the freed task (AddressSanitizer: two tasks spawned of one program,
the first deleted, then the second). A program importing a memory its
loader made cannot swap out (decision 17: nobody owns the memory to keep
it apart). A task can be measured (`interpreter_bytes`, only with
`OS_HAS_MEMORY_ACCOUNTING`) but not held to a limit.

### Decision

**Each task is one store of the interpreter** (wasm-rtos-vm decision 25),
whose host is the task.

- **Made in it**: the task's runtime, its instance, the module of a task
  the host created from its own bytes (`os_task_create`), and whatever
  its loader builds. Deleting the task frees the store: one call instead
  of the module, instance and memory freed in their order.
- **Programs (decision 9)**: the program's module is the engine's, loaded
  with no store; the program asks to be told when its last instance goes
  (`wm_module_on_unused`) and frees it then. `module_users` and
  `module_shared` go; "freed while no process has an instance, parsed
  again when one comes back" is what the engine's count says.
- **Memory of a task**: `interpreter_bytes` is the store's bytes
  (`wm_store_bytes`) where the interpreter counts them (`WM_STORE_BYTES=1`,
  with `OS_HAS_MEMORY_ACCOUNTING`); what is shared
  (programs' modules, the code cache, host functions, WASI) is charged
  to no task, and the system reports it once (a field in the system's
  memory usage). `OS_HAS_MEMORY_ACCOUNTING`, `g_os_memory_account`,
  `OS_HEAP_ENTER` and the header before each allocation go.
- **A memory limit per task**: `os_task_set_memory_limit(task, bytes)`
  (0: none) of its linear memory and tables, kept in the task. The
  interpreter asks the kernel before the task's memory or a table is made
  or grows (`wm_set_store_growing`, the store's host is the task), as it
  asks the page store before frames are promised. Over it `memory.grow`
  and `table.grow` give -1 and a memory the task would need is not made;
  the other tasks and the kernel go on. Nothing is counted for it: every
  build has it, AVR too.
- **Swap (decisions 4, 17)**: swapping out releases the store
  (`wm_store_release`): everything but its memory goes, the memory's
  frames to the page store. Coming back, the instance is made in the
  same store on that memory. `swapped_memory` goes, and with it the
  detaching back on a failed swap-in; a program importing a memory its
  loader made swaps out as any (decision 17's `OS_STATUS_UNSUPPORTED`
  goes).
- **Loaders (decision 16)**: `build` is given the task's store and makes
  everything in it; back from swap it is given the store's memory, as
  now. `free` frees the loader's own state only: what it made in the
  store goes with the store. A loader written before (only dylink's)
  changes with it.
- **Host functions and WASI's** stay the kernel's, shared, made once,
  charged to no task (as now).

### Why

- The task is the process; the interpreter's store is its process: one
  owner, so the hole of decision 9 cannot happen, and five fields become
  one.
- A limit is what keeps one program from taking the heap from the others,
  the memory side of "one program does not take the system down".

### Instead

- **Charge shared modules to no task** (about 20 lines in `os.c`): fixes
  the hole only.
- **Keep the account pointer before each allocation, pointing to the
  store's account**: right, and no longer needed once the engine counts
  a store's bytes.
- **The limit in a program's wasm-rtos.app section**: later, on top of
  `os_task_set_memory_limit`; who may set it (the host, a parent) is
  that decision's.

### Steps

| # | What | Where | Status |
|---|---|---|---|
| 1 | vm decision 25 built | wasm-rtos-vm | done |
| 2 | A store per task; create, delete, the loader's `build` in it | `os.c`, `task.c` | done |
| 3 | Programs on `wm_module_on_unused` | `program.c` | done |
| 4 | Memory usage from the store; the accounting header and globals out; `os_task_set_memory_limit` | `os.c`, `os.h` | done |
| 5 | Swap and deep sleep through `wm_store_release`; a loader's memory swaps out | `snapshot.c`, `system.c` | done |
| 6 | Tests: two processes of a program, the first deleted (the hole); a task over its limit ends alone; swap of a program importing a loader's memory; memory usage of shared and own; the suite with every memory paged | wasm-rtos-tests, wasm-rtos-dylink | done |
| 7 | Boards: ESP32, Black Pill, the Uno's mini OS | board tests | ESP32 done |

### Built

- The task's store is made with its first instance and freed with the
  task; dying, the task's store gives back everything, memory included
  (`os_task_drop_wasm(task, 0)`); swapping out, all but the memory
  (`os_task_drop_wasm(task, 1)`), and a swap-in that fails does the same, so
  the task can come back later. The store frees the task's objects in its
  own order: the loader's instances before the module the task parsed for
  itself, which the first build freed too early (AddressSanitizer).
- `OsLoader.build` is given the task's store before the program: a loader
  built before (only dylink's) changes with it.
- A program's module is the engine's (`wm_module_load`, no store) and the
  program frees it when told of its last instance. The engine counts
  instances, not holders: after an instance that failed, the task asks
  for the program's module again before it tries once more.
- The global "account now", the six `OS_HEAP_ENTER` places, the account
  pointer before each allocation and the kernel's allocator go:
  `interpreter_bytes` is the store's (`OS_HAS_MEMORY_ACCOUNTING`, kept as
  the switch that reports it, which needs the interpreter's
  `WM_STORE_BYTES=1`: the kernel refuses to build otherwise).
- Built first with the limit as a number of every byte of the store, the
  count always on (vm decision 25): about 300 bytes more a task on the
  boards. Changed: the kernel answers the interpreter's question before
  growth, and the count is only for the report.
- Lines: 201 in, 301 out in the kernel's sources.

### Checks

- wasm-rtos-tests, 92 tests (91 and `task_store`), plain and with every
  memory paged; every configuration the CI builds, with `-Werror`.
  `task_store`, 11 checks, also under AddressSanitizer: two processes of
  one program, the one that parsed the module deleted first, the other
  ends (the hole of decision 9, reproduced before under AddressSanitizer
  with a program spawned twice); a task with its own module charged for
  it, a process of the program not; a task held to its memory and three
  pages more gets three, memory.grow then -1, it ends as it chose,
  another grows by 63.
- dylink's test, a program importing its memory swapped out and back
  (decision 17's `OS_STATUS_UNSUPPORTED` gone).
- Broken on purpose: the program's module charged to a task's store,
  swapping out that frees the memory, a module never freed: the suite
  fails; a failed swap-in that frees the memory: dylink's test fails.
- `instance_fail` and `code_store` fail under AddressSanitizer before
  this change as after (they measure the heap and time); plain, they
  pass.
- ESP32 as built now (growth asked, no header), the same board: 24 of 24,
  nothing leaked, 18 programs at once as before stores; with the card, a
  task linked with its library 29768 bytes of heap and the second 26704,
  28 more than before stores (29740, 26676; 30236 and 27104 with the
  header); 500 round trips 95 ms (88 before stores, 113 with the header:
  where the code lies in the flash cache, no work more a message).
- Black Pill as built now: the same 21 of 22 (CoreMark does not fit,
  before stores too), nothing leaked; a task with CoreMark's module 96
  bytes more than before stores (26776 free after it, 26872 before,
  26592 with the header); 500 round trips 74 ms as before; 10 programs at
  once (9 before: where the last creation fails moved, not a gain).
  As first built, with the header on every allocation:
- ESP32 (esp32dev), the kernel's board checks before and after, on the
  same board: 24 of 24 both, nothing leaked. A task takes about 340 bytes
  more of heap (the header before each allocation, the store): 17
  programs at once where 18 fitted. 500 round trips through queues 88 ms
  before, 113 after, every run the same; with `WM_STORE_BYTES=0` 95 ms
  and 18 programs. No allocation is made per message (about 8000 in the
  whole run of the checks, before and after alike on a computer), so the
  time is where the code lies in the 32 KiB flash cache, which moved the
  same exchange from 45 to 89 ms before when the interpreter's loop grew;
  CoreMark 21.40 before, 21.94 after.
- Black Pill (STM32F411, the engine's heap of 104 KiB), before and after:
  the same 21 of 22 (CoreMark does not fit, before as after); fib(24)
  318 ms both, 500 round trips 74 and 75 ms; 9 programs at once both; a
  task with CoreMark's module 280 bytes more.
- What a task costs, measured on a computer with the same heap (TLSF, an
  arena of 104 KiB) and the board checks' program: 12288 bytes before,
  12888 after, 12440 with `WM_STORE_BYTES=0`; 26 allocations live in a
  task (25 before: the store). The header is 16 bytes on 64-bit, 8 on the
  boards, and the heap takes for each block what it took before plus the
  header, no more: the cost is the header times the allocations a task
  keeps, about 2.5 percent on the boards. 8 tasks fit the arena before,
  7 after. Fewer, larger allocations would lower it, and the heap's own
  overhead with it.

## 19. Short of RAM, a task waits to come back instead of ending

**Decided and built (2026-11-30).** The user: «приступай».

### Problem

The scheduler brings a swapped-out task back before its slice; when the
heap has no room for its runtime, its instance or its state, the task
ended with an error ("swap_in: cannot recreate the runtime"). A program
that runs is never ended for want of memory: the one asking for more is
refused. Before the task ended the kernel freed only the code cache's
records, in three places of the build (the runtime, the module, the
instance), and a loader's build not at all. Nothing ever moved another
task out of RAM to make room for it.

### Decision

- **Room is made in one place**: `os_task_create_wasm` builds the task
  and, out of memory, makes room and builds it again, on the memory its
  store kept if it has one. The three retries inside the build go: one
  loop covers the runtime, the module, the instance, a loader's build and
  the state read back, for a new task, a swap-in and a restore alike.
- **Making room**: a task left alone swaps out (`os_task_swap_out_one`):
  one that waits with no deadline or one `OS_PAGE_CLEAN_COLD_MS` away or
  more (the rule decision 13 writes ahead by, now one function), not for
  a frame or a transfer, of a priority not above the one asking. The code
  cache is the interpreter's: it gives up records one at a time for what
  it makes, the kernel does not empty it (as first built it did; see
  Built).
- **With still no room, the task waits**: swapped out, in the wait it
  has for a frame read in the background (`OS_TASK_WAIT_PAGE`, marked as
  a wait for memory), from where it runs its swap-in again. A running
  task the interpreter stops for want of heap for its code
  (`wm_memory_wait`, wasm-rtos-vm decision 26) first swaps a task left
  alone out and tries again in its next slice, as a task coming back
  does; with none to swap out it waits the same way and goes on where it
  stood. Any other failure (the page store's) ends it
  as before.
- **Woken by RAM given up for good**: a task that ends, is deleted or
  swaps out (`os_task_drop_wasm`), or the host saying it gave some up
  (`os_memory_freed`: a buffer of its own, the code cache trimmed). A swap-in that failed gave back only
  what it took and wakes no one, so two tasks short of room do not wake
  each other in turn.

### Why

- Ending a running program for want of RAM is what the page store is
  there to avoid; the program's state and memory are safe in the store,
  so it can wait as long as it must.
- The kernel already knows which tasks are left alone (decision 13
  writes their memory ahead) and how to wait for memory (a frame read):
  both are reused, nothing new to wait on.

### Instead

- **A retry on a timer**: no wake points, but slices spent while nothing
  changed, and a wait that does not say why.
- **Wake on any `os_task_drop_wasm`**: two tasks short of room wake each
  other for ever (the test catches it).

### Steps

| # | What | Where |
|---|---|---|
| 1 | `os_make_room`, `os_task_swap_out_one` on the rule of `os_task_clean_one`; one loop in `os_task_create_wasm` | `os.c`, `snapshot.c` |
| 2 | Out of memory at swap-in: the task waits (`os_page_wait_begin`); woken in `os_task_drop_wasm` (`os_swapped_wait_end`) | `sched.c`, `os.c` |
| 3 | The state read back short of heap says so (`OS_STATUS_OUT_OF_MEMORY`, not a wasm error) | `page.c` |
| 4 | dylink.0: a memory that cannot grow says "out of memory", not "too large" | wasm-rtos-dylink |
| 5 | Tests: on a limited heap, a task waits swapped out, takes no slices, a deletion wakes it and it ends as it would have; two short of room do not wake each other; a task left alone leaves RAM for it, not one of a higher priority | wasm-rtos-tests `task_swap` |
| 6 | `os.h`, CHANGELOG | kernel |

### Built

As on paper.

- The cache's check of what it gave up is needed: records of functions
  on a call stack stay, and a loop on "the cache is not empty" never
  ended (the test hung before it).
- The engine's "exhaustion:" is now `OS_STATUS_OUT_OF_MEMORY` where a
  task is built (it was `OS_STATUS_WASM_ERROR`, and the retries read the
  text themselves): the loop sees a module or an instance short of heap,
  not only the runtime. A program's start function keeps
  `OS_STATUS_WASM_ERROR`: a call stack it exhausts is its own, no reason
  to swap others out. Found on the Black Pill, where the runtime fitted
  and the module did not; the computer's test now tries every step.
- A task's limit (decision 18) lowered below what it has: back from swap
  its instance's own tables are made anew and asked for, beside the
  memory it kept, and the kernel said no: the task waited for room that
  could never help, waking at every task that gave RAM up. Now a task
  coming back gets its own again whatever the limit (`os_store_growing`
  says yes while it is swapped out): a limit holds growth, and what a
  task has, out in the store or in RAM, is still its own. One condition;
  `task_swap` checks it with a program calling through a table.
- Lines: 107 in, 62 out in the kernel's sources (`os_internal.h` too),
  comments and braces counted.
- Changed after the growing stack's checks (wasm-rtos-vm 27) showed
  where making room itself needed room the heap had not:
  - The state written and read back through a frame made as programs'
    are (`wm_frame_get`, wasm-rtos-vm decision 26), not a buffer from
    the heap: the Black Pill refused `malloc 4096` with 2280 bytes free.
  - The state read back inside the loop that makes room, not after it:
    short of heap there, the task waited and nothing made room.
  - The code cache is no longer emptied first: swapping a task out writes
    its snapshot, which needs its function's tail, which the interpreter
    makes by giving up other records; an emptied cache had none to give
    (7 of 28 limits waited and 2 running tasks ended; with it left to the
    interpreter 4 waited).
  - A running task short of heap for its code waits (`wm_memory_wait`)
    instead of ending; the waiters are marked (`wait_bits`), woken by RAM
    given up, swapped out or not.
  - A task short of heap for its function's code at its very first call
    waits too (it ended: the interpreter stopped it only inside a call).
  - The host gives RAM up too: `os_memory_freed` wakes the waiters (the
    function that woke them already, made public); before, a task waited
    until another one gave some up.
  - Left: where even the tail of the task to swap out finds no room (1592
    bytes asked, 1464 free) the asker waits, never ends; a reserve for
    making room is to be measured on the boards first.
  - 2026-12-01, reviewed before 1.0 (the user: «плата зависала мне такое
    нельзя допустить в версии 1.0»): a receiver waiting for ever beside a
    sleeper, the heap held from 0 to 12 KB free in steps of 256 bytes;
    the sleeper waited for ever at 0 to 512 and at 2816 to 4096 bytes,
    nothing able to swap out. The interpreter now says where a task
    stopped with no heap (wasm-rtos-vm decision 28), and a running task
    short of heap swaps a task left alone out before it waits: it waits
    for ever only with 0 bytes free, where nothing can be swapped out. What
    the kernel does then (a reserve, a deadline, the host told) is open.

### Checks

- wasm-rtos-tests, 92 tests, plain and with every memory paged;
  `task_swap` 47 checks, also under AddressSanitizer and
  UndefinedBehaviorSanitizer. The heap of the test is the engine's
  through `wm_set_allocator`, with a limit: half of what a sleeper takes
  in RAM; and 32 limits from none to all but one 32nd of it, so that the
  heap runs out at each step of the build in turn: none ends, all 32
  come back (with exhaustion still a wasm error, 4 of 32 ended).
- Broken on purpose: no wait (the task ends), a wake on every drop (two
  wake each other), no swap-out of a task left alone (the sleeper never
  comes back): `task_swap` fails each time.
- dylink's test, 68 checks in its four builds.
- `instance_fail` and `code_store` fail under AddressSanitizer on `main`
  as on this branch (decision 18).
- ESP32 (esp32dev), the board checks with two more, on the chip's own
  heap taken in small blocks down to half of what a sleeper needs (25552
  bytes): 26 of 26, nothing leaked. The swapped-out sleeper waits, a
  deletion wakes it, it ends (1279 ms of sleeps in all, 300 of them
  waiting); a task waiting for ever on a queue swaps out for it. On
  `main` the same two fail: the sleeper ends with an error.
  Again after exhaustion became out of memory: 26 of 26.
- Black Pill (STM32F411, the engine's heap of 104 KiB): the same two
  pass (24024 bytes a sleeper; 1270 ms of sleeps); 23 of 24, CoreMark
  does not fit as before; 10 programs at once and 500 round trips in
  75 ms as before; nothing leaked.

## 20. What programs import is added by a call

**Decided (2026-12-01); its first part built (tables, WASI).** The user:
«я бы хотел уйти от define в пользу такого кода который может как
включаться в код так и подключаться через wasm… и скорость и память по
необходимости», and of this first step «тут и понятней и меньше кода».

### Problem

What a program imports reaches the kernel three ways:

- **The kernel's own interfaces** (`handle`, `sync`, `timer`, `wait`,
  `proc`): a table in flash (`g_abi_imports`), with `#if OS_HAS_FS` and
  `#if OS_HAS_PROCESSES` inside it.
- **WASI and files**: built in or not by `OS_HAS_WASI` and `OS_HAS_FS`,
  looked up by a fixed chain in `os_resolve_host_import`, each link under
  its own `#if`.
- **The host's functions**: `os_host_import_register` allocates a node in
  RAM and copies three strings into it for every function.

Devices already join another way, by a call (`hw_gpio_add_pin`): a build
carries the drivers its platform adds, and no flag says so.

What it costs:

- **Flash**: a host that only runs programs, on a Cortex-M4 at -O2,
  140.9 KB; without files 8.0 KB less, without WASI 12.0 KB less, without
  processes 6.2 KB less, without the three 121.8 KB. Only flags take them
  out.
- **Code**: 66 blocks of `#if OS_HAS_FS`, `OS_HAS_WASI` or
  `OS_HAS_PROCESSES` in the kernel.
- **Checks**: each set of flags is another build; the kernel's CI builds
  9 of them, and a set no one builds is never run.
- **RAM**: a node and three strings for each function a host registers.

### Decision

**One way: a table of functions under a module name, added by a call.**
The functions are in flash; what the kernel keeps in RAM is the table's
header, which links it to the others. A table not added is not linked:
a build carries what its host adds, as with devices.

```c
/* A function a program can import: its name, its signature, the host function. */
typedef struct OsImport
{
    const char* name;
    const char* signature;
    OsHostImportFunction function;
} OsImport;

/*
 * For a table that finds its functions itself (several module names,
 * versions): the function in *out, or *out NULL. With absent, asked after
 * every table found none: what it answers then (WASI: ENOSYS).
 */
typedef WmResult (*OsImportFind)(const WmModule* program, const char* module, uint32_t module_length,
                                 const char* name, uint32_t name_length, int absent, WmFunc** out);

/* Functions under one module name (NULL: any), in flash; the header is the kernel's to link (next). */
typedef struct OsImports
{
    const char* module;
    const OsImport* functions;
    uint32_t count;
    OsImportFind find;
    struct OsImports* next;
} OsImports;

#define OS_IMPORTS(MODULE, FUNCTIONS) \
    { (MODULE), (FUNCTIONS), (uint32_t)(sizeof(FUNCTIONS) / sizeof((FUNCTIONS)[0])), NULL, NULL }

/*
 * Programs created after this may import the table's functions. Tables are
 * searched in the order they were added, the first with the name links;
 * the table must outlive os_shutdown().
 */
OsStatus os_import_add(OsImports* imports);
```

A host:

```c
static OS_HOST_FUNCTION(blink) { hw_gpio_write(led, args[0].i32); return NULL; }
static const OsImport board[] = { {"blink", "(i)", blink} };
static OsImports board_imports = OS_IMPORTS("board", board);

os_init();                          /* the kernel's handle, sync, timer and wait */
os_import_add(&os_wasi);            /* WASI; its file calls when a file system is mounted */
os_processes_add();                 /* the proc interface: spawn, wait, exit codes (to be built) */
os_import_add(&board_imports);
```

- **The kernel's interfaces** stay versioned as they are (a program
  asking for a newer minor version gets its calls that this kernel lacks
  as absent functions); `os_init` adds `handle`, `sync`, `timer` and
  `wait`, which the scheduler needs anyway. `proc` is added by
  `os_processes_add`, which also brings in what a process needs.
- **Tables that find their own**: a table may give `find` instead of a
  list, for names it decides itself (the kernel's versioned interfaces,
  WASI's two module names). The kernel asks every table, then once more
  the ones with `find`, absent: what they answer for a name no table has.
- **WASI** is one table, `os_wasi`: the calls that need no file system
  (wasm-rtos-vm's `wm_wasi`, the kernel saying what they mean on the
  board) and the file calls on the file system mounted. Two tables were
  considered (`os_wasi_files` apart): both have `fd_read`, `fd_seek`,
  `fd_close`, and which answered would have hung on the order a host added
  them. Asked last (absent), it answers any other WASI call with ENOSYS,
  so a program built with a WASI C library loads; not added, a WASI
  program does not load: its imports are missing, as for any import.
- **Files**: the file system is there when a host mounts one
  (`os_fs_mount`, a tar image by `os_fs_tar` and so on), not by a flag.
- **Devices** stay as they are (`hw_gpio_add_pin`); **loaders** too
  (`os_loader_add`, dylink by `os_dylink_add`).
- **Goes**: `OS_HAS_FS`, `OS_HAS_WASI`, `OS_HAS_PROCESSES`, `OS_FS_TAR`,
  `os_host_import_register` and `os_host_import_clear_all`, and the chain
  in `os_resolve_host_import`: one loop over the tables added.
- **In parts**: (a) the tables, `os_import_add`, the kernel's interfaces
  and WASI as tables (`OS_HAS_WASI`, `os_host_import_register` go); (b)
  the file system by mounting (`OS_HAS_FS`, `OS_FS_TAR` go); (c)
  processes by `os_processes_add` (`OS_HAS_PROCESSES` goes): the
  scheduler reaps processes and a task holds a process's state only
  through what that call adds, so that a host without processes carries
  neither the code nor the RAM in every task.

**The same names from a .wasm module, the next steps.** A program cannot
tell a native table from a module that exports the same names. What
decides how a module joins is memory: most calls pass addresses in the
calling program's memory (`fd_write` its `iovec`s), which a module with a
memory of its own cannot read. So a module joins one of two ways.

- **As a library: an instance for each program, in its memory.** The
  module is a `dylink.0` library; the dylink loader places it in the
  program's memory and links its exports to the program's imports, as it
  links libraries now. The program's addresses are the library's too, and
  a call goes from instance to instance inside the interpreter, in both
  loops (wasm-rtos-vm decision 23), with no copy. Its own calls down (the
  console, the clocks) are imports from native tables, as any program's.
  The module is parsed once and shared, its code a cache as any; each
  program has its instance, and the instances linked to a program are in
  its snapshot and swap out with it (decision 17). For WASI, the C
  library and the like, where each program has its own state (its file
  descriptors).

  ```c
  os_dylink_add();
  static const DylinkProvider providers[] = {{"wasi_snapshot_preview1", "wasi.so"}};
  os_dylink_set_providers(providers, 1);   /* wasi.so added by bytes, or a file on a card */
  ```

- **As a service: one task for all, by messages.** For what is shared
  by the whole system (a file system on a card, a network): the module is
  a task of its own, with its own memory; programs reach it through named
  queues, requests and replies copied. A call costs a message and a
  switch of task; the service is isolated (if it fails, the system
  does not) and swaps out as any task. The kernel has all of this; what
  is new is only the messages a service understands.

| | Native table | Module as a library | Module as a service |
|---|---|---|---|
| Its code | the firmware's flash | a module in flash or on a card, parsed once | a module, a task |
| The program's memory | read directly | the same memory | not seen: copies |
| A call | a C call | a call between instances, interpreted | a message and a switch |
| RAM | none | an instance for each program | one task |
| For | everything hot | WASI, libraries | files, network, shared state |

The first step builds native tables only; libraries next (the dylink
loader as it is: built, wasm-rtos-dylink decision 5,
`os_dylink_set_providers`); services by their messages.

### Why

- **Smaller where a host needs less, with no flag**: the linker leaves
  out what is not added, as with devices.
- **Less code, one way**: the three ways become one table and one loop;
  the 66 `#if` blocks go.
- **Checked as it runs**: one build has every part, and a test adds them
  one by one in the program that runs; the CI's builds by flags go.
- **No RAM per function**: the functions are in flash; a table's header
  is 16 bytes on a 32-bit chip.
- **Speed**: a program's imports are linked once, when it is made; calls
  go straight to the host function, as now.

### Instead

- **Flags as now**: no code runs to choose, but each set is a build of
  its own, and the code says `#if` where it means "if added".
- **Names registered at run time, as `os_host_import_register`**: RAM for
  every function, and the code of every part linked whether used or not.
- **Weak symbols**: a part present or not by the linker alone; it depends
  on the toolchain, which the engine does not (vm decision 5).

### Built (part a)

- A host that only runs programs, Cortex-M4 at -O2, newlib-nano: 129.0 KB
  without `os_import_add(&os_wasi)`, 141.1 KB with it (140.9 KB before,
  WASI built in): 12.1 KB less with no flag; the one loop over the tables
  costs 0.2 KB.
- wasm-rtos-tests: the 44 tests whose programs use WASI add `os_wasi`;
  the 6 that registered functions add tables; `wasi_puts` checks a WASI
  program does not load without `os_wasi`, and `custom_import` that of
  two tables with one name the first added links it. The kernel's 92
  tests pass, also sanitized; dylink's 68 checks; every example.

### Built (part b)

- The file system is there once a host mounts one: the first
  `os_fs_mount` sets `g_os.fs`, the file system's calls the rest of the
  kernel makes (a task's files released and saved, WASI's file calls,
  a program from a path); `OS_HAS_FS` and `OS_FS_TAR` go, and their 30
  `#if` blocks. dylink's library directory joined so already
  (`os_dylink_set_directory`); its guards go.
- A saved system (`OS_SYSTEM_VERSION` 3) always holds a task's open
  files, none without a file system; read where none is mounted, one
  saved with files open is refused, as one of other features was.
- Cortex-M4, -O2: with `os_wasi` and nothing mounted 133.7 KB (141.1 KB
  in part a: the file system came with WASI); with a tar image mounted
  146.0 KB; adding nothing 127.2 KB.
- `abi_freeze` mounts an empty tar image to have files, its minimal copy
  mounts none (it was built without them); the kernel's 92 tests, dylink's
  68 checks.
- Part (c), and Xtensa and AVR, measured when built.

### Built (paging and swap)

- Paging and swap join as the file system did: `os_page_store_set` sets
  `g_os.page`, the calls the rest of the kernel makes (background reads
  and writes polled, a frame cleaned ahead of need, a task's block back
  in, a task swapped in or a task left alone out, a swapped task's state
  read, what it kept dropped), and the page store's end clears it. A
  swapped-out task means it is set: only a page store swaps one out.
  With none set each of those calls did nothing; now none is made.
- Cortex-M4, -O2, a host that only runs programs: 126.2 to 114.3 KB of
  flash, 2.4 to 1.7 KB of static RAM; the page store, the swap and the
  interpreter's snapshots (7.0 KB) are no longer linked. With a page
  store set, 40 bytes of flash and 8 of RAM more. `os_task_save_snapshot`
  and `os_system_save` still bring snapshots in when a host calls them.

### Built (code stores)

- `OS_HAS_CODE_STORES` goes (decision 11 built them only with processes
  and predecoding): the first `os_code_store_add` sets `g_os.code`, the
  calls the rest of the kernel makes (a module parsed, an image written
  when nothing is ready, the stores' end). With none added each did
  nothing; now none is made. Where the interpreter does not predecode,
  an image is never wanted, as before.
- Without processes a task the host made from its own bytes gets its
  image too: its `OsCodeImage` (8 bytes) left the processes' fields.
- Cortex-M4, -O2, a host that only runs programs: 114.3 to 111.9 KB of
  flash; with a code store added, 72 bytes more than before.

### Built (processes)

- `OS_HAS_PROCESSES` goes: `os_processes_add()` sets `g_os.proc`, the
  calls the rest of the kernel makes (dead tasks no one collects freed
  between slices, a parent and children told of a death, a process's
  state released, a program's module taken) and the guest's spawn,
  spawn-path, wait and kill, which the ABI table reaches through it and
  answers `-WR_EUNSUPPORTED` without. `os_task_spawn` answers
  `OS_STATUS_UNSUPPORTED` without it.
- A process's state (program, path, arguments, parent, reaping) is an
  `OsProcess` only a spawned task has; `wait_child_id` stays in the task,
  as any task may start children. The count of processes is the tasks
  that have one, counted at a spawn: no counter to keep. `OsTask` on
  Cortex-M4: 336 to 312 bytes.
- A saved system keeps its layout: the processes' fields are there when
  processes are added, as when they were built in.
- Cortex-M4, -O2, a host that only runs programs: 111.9 to 109.4 KB of
  flash; with processes added and a spawn, 256 bytes more than before.


### Built (the last two options)

- `OS_HAS_MEMORY_ACCOUNTING` goes: it only chose whether to ask the
  interpreter for a task's store bytes, which `wm_store_bytes` answers 0
  for where the interpreter does not count them. `interpreter_bytes` is
  there whenever the interpreter is built with `WM_STORE_BYTES=1`.
- `OS_HAS_COMPRESSED_STORE` goes: the compressed store was already added
  by a call (`os_page_store_compressed`), so a host that does not call it
  carries none of it; it builds on AVR too.
- The kernel has no build options for parts left: only numbers (limits,
  slice fuel, stack size).

## 21. WASI from a .wasm module, for every program

**Proposed (2026-12-03), measured on a prototype: not built, as it costs more RAM than it saves flash.** The user: «я хочу чтобы wasi мог
быть и в прошивке и в .wasm»; the calls it uses down as an interface of
their own, not in the ABI.

### Problem

WASI is native: the calls without files are wasm-rtos-vm's (`wm_wasi.c`,
3491 bytes on a Cortex-M4 at -O2), the file calls the kernel's (`fs.c`,
4430), with 362 of glue in `os.c`: about 8.3 KB of flash on every board
whose host adds `os_wasi`, whether its programs call much of it or not.

Decision 20 lets the same names come from a .wasm module, as a library
of the program: wasm-rtos-dylink decision 5 (`os_dylink_set_providers`).
That joins only `dylink.0` programs (built with `-fPIC -Wl,-pie`), and
on the boards those are few: the C library built so (`libc.so` of
wasi-sdk) puts 204 KB of data into each program. An ordinary program
has its addresses fixed by the linker, so a module that lives in its
memory would overwrite it; a module with a memory of its own cannot read
the program's `iovec`s.

### Decision

**A module that works in the program's memory and owns none of it.**

- **The module** (`wasi.wasm`) imports the program's memory and has no
  data segments, no memory of its own and no stack in memory: what it
  keeps between calls is in its globals; what a call works on are the
  program's addresses it is given (`fd_write`'s `iovec`s, a path, a
  `filestat` to fill), read and written directly with loads and stores.
  It exports the WASI calls, under the names programs import.
- **Under it, one interface of the kernel's**, its own import module
  (`wasm-rtos:wasi-host@1.0.0`), not part of the ABI (decision 8: no
  program is meant to import it, and it can change with the module).
  Its calls are what only the board can do: the clocks, sleeping and
  yielding, the console, the arguments, random bytes, exit, and the file
  system's operations on descriptors the kernel keeps (`OsFsProcess`, as
  now: saved with the task, released with it). Each takes addresses in
  the program's memory, the calling instance's memory to a host
  function: the console and a file read or write go to and from the
  program's bytes, no copy.
- **Added by a call**, as everything a program imports (decision 20):

  ```c
  static OsImportWasm wasi = {"wasi_snapshot_preview1", wasi_wasm, sizeof(wasi_wasm), NULL};
  /* or {"wasi_snapshot_preview1", NULL, 0, "/lib/wasi.wasm"}: a file on a mounted file system */
  os_import_add_wasm(&wasi);
  os_wasi_host_add();      /* the interface under it */
  ```

  The module is parsed once, the engine's, as a program's module
  (decision 18), its code a cache with images as any (decision 11). A
  host that adds neither carries none of it; one that adds `os_wasi`
  instead has WASI native, as now. Both cannot answer one program: the
  first table added with the name links (decision 20).
- **Each task its instance**, in its store, made when its program
  imports from the module's name: the program is instantiated with those
  imports left unlinked and its start function waiting, the module's
  instance is made on the program's memory, its exports are linked to the
  program's imports (`wm_instance_link_function`), then the program
  starts. A task whose program imports nothing of it has none.
- **Swap and deep sleep as a library's**: the module's instance is
  linked to the program, so it is in the program's snapshot (wasm-rtos-vm
  decision 23), its globals with it, and a task stopped inside a WASI
  call goes on there. Back from swap it is made again on the kept memory
  (`wm_instance_new_with_memory`, wasm-rtos-vm decision 24). The store
  still has one memory: `os_task_kept_memory` and the release loop do not
  change.
- **Checked**: at load, the kernel refuses a module that defines a
  memory, imports more than one, or has data segments. That it has no
  stack in memory cannot be seen at load; `wasi.wasm` is built in the CI
  with a check that it has no `__stack_pointer`.
- **One source for both**: the WASI logic is written once, on two macros
  for the program's memory: natively they read and write through the
  interpreter (`wm_memory_read`, paged memory), in the module they are
  loads and stores. The native WASI and `wasi.wasm` are two builds of it.
- **Fuel**: what the module does is the program's, counted by the
  interpreter as any of its instructions; the native calls cost none.

### Why

- **Every program, any compiler**: an ordinary WASI program, as built by
  wasi-sdk, runs on it unchanged; nothing is rebuilt for it (the vision:
  one .wasm everywhere).
- **Nothing new in the interpreter, no second memory**: the pieces are
  those libraries use (a module on an imported memory, links made after,
  rebuilt on a kept memory, snapshots of a group). A module with a memory
  of its own would need a second memory in every task, at least a page of
  it, and the kernel's rebuild after swap made for two memories.
- **No copies**: the module and the kernel's calls work on the program's
  bytes where they are.
- **Flash only for what is used**: the logic on a card or in flash as a
  module, the board's part native.

### Instead

- **A memory of its own and calls that copy** (the first sketch of this
  decision): `wasi.wasm` built as any C program, and primitives
  `program_read`/`program_write` like `copy_from_user`. Every task gets a
  second memory (64 KiB pages unless built with 1-byte pages), the
  rebuild after swap must handle two, and every `iovec` is copied twice.
- **The calls under it in the ABI, 1.9**: every program could call them,
  and they would have to stay as they are forever.
- **Only as a library of `dylink.0` programs** (built): not ordinary
  programs, which most are.
- **As a service, a task for all**: fits shared things (a file system on
  a card); WASI's state is each program's, and every call would be a
  message and a switch of task.

### Open

- What `wasi-host` holds exactly: the file calls are mostly WASI's
  without the `iovec` loops, the layouts and the errors; the list is
  fixed when step 2 is measured.
- `wasi_unstable`, the older name: a second `OsImportWasm` of the same
  module, or a list of names in one.
- Whether wasm-rtos-dylink's providers take the same module (it has no
  data and no addresses of its own, so it needs no `dylink.0`).

### Measured

A prototype on a copy (step 2): the kernel's file calls as `wasi-host`
(open, read, seek, close, stat, readdir), the calls without files (now,
sleep, yield, write, arg, exit), the loader (`os_import_add_wasm`, the
checks, an instance per task, linking) and `wasi.wasm` in C, all of
WASI preview 1 that the native one has.

- **Flash**, a host linked whole (Cortex-M4, -O2, newlib-nano,
  `--gc-sections`, a file system mounted, one program): 81824 bytes
  with `os_wasi`, 76808 with `wasi-host` and the loader: **4.9 KB
  less**. By part: the file calls 10430 to 7426 bytes; `wm_wasi.c`
  (3864) and its glue in `os.c` (362) to 679; the loader 535.
- **`wasi.wasm`**: 3286 bytes at -Oz. In the firmware's flash it takes
  back most of that: **1.6 KB less** in all. Only on a card is the whole
  4.9 KB saved.
- **RAM**, the interpreter's allocations (a computer, 64-bit; the
  boards' from the sizes on a Cortex-M4): the parsed module about 9 KB
  shared (64-bit); an instance per task **3.1 KB** (64-bit), about
  **1.8 KB on a board**: a function object for each of its 48 functions
  (`WmFunc`, 24 bytes on a Cortex-M4) and their tables. The native WASI
  takes no RAM per task. Decoded for the fast loop, 6.5 KB more,
  shared.
- What C puts where: a `static` variable is in linear memory, the
  program's here, and a local array whose address is taken makes a
  stack there (`__stack_pointer`, a data segment): the first build had
  both. A WebAssembly global (`__attribute__((address_space(1)))`)
  keeps the module's state out of memory, but clang drops its
  initializer. The checks at load and in the CI are needed.

**What it means**: on the boards RAM is shorter than flash (ESP32 320
KB of RAM to 4 MB of flash, Black Pill 128 KB to 512 KB). 4.9 KB of
flash, with the module on a card, costs about 5 KB of RAM shared and
1.8 KB for each program that uses WASI: 18 programs at once on the
ESP32, about 37 KB. Not worth it as it is. It would be with
function objects made only for the functions linked or called (most
programs call a few WASI functions), a change in the interpreter that
every module would gain from (libraries too); measured before deciding.

**Function objects made lazily, the ceiling** (the same day): an
instance's own functions are one block, `own_funcs` (24 bytes each on a
Cortex-M4), read directly by `call` in both loops (`inst->funcs[i]`).
Made on first use, `wasi.wasm`'s 1176 bytes a task fall to about 150
for the five or so functions a program calls: a task about 0.6 KB
instead of 1.6, the rest the instance and its arrays. The parsed module
stays: about 9 KB on a computer, its records of each function
(`WmCode`), types and exports, roughly half that on a board, against no
RAM for the native WASI. And each call would check for a missing object
in the hot loop. So laziness does not change the answer: 4.9 KB of
flash, with the module on a card, still costs about as much RAM shared
and 0.6 KB a task. Not built; the native WASI stays, and this decision
is kept as the record of why.

**After wasm-rtos-vm decision 33** (built the same night, not lazily: a
call within an instance needs no object at all): `wasi.wasm`'s instance
3360 to 800 bytes on a computer, about 0.4 KB a task on a board. The
parsed module stays, so the answer stays.

### Steps

| # | What | Where | Status |
|---|---|---|---|
| 1 | The paper (this) | docs | proposed |
| 2 | On a copy: the WASI logic on the two macros, built native and as `wasi.wasm`; flash measured on a Cortex-M4 (native `os_wasi` against `wasi-host` and the module's loader). Go on only if a host saves several KB | worktree | measured: 4.9 KB of flash (1.6 with the module in flash) for about 5 KB of RAM and 1.8 KB a task |
| 3 | `os_import_add_wasm`, the instance per task, linking, the checks at load | `os.c` | |
| 4 | `os_wasi_host_add`, the interface | `fs.c`, `os.c` | |
| 5 | Swap, deep sleep, the pager's snapshot with the module's instance | `os.c`, `snapshot.c`, `system.c` | |
| 6 | Tests: the suite's WASI programs on the module and native; swapped out inside a WASI call and back; a module with data or its own memory refused | wasm-rtos-tests | |
| 7 | Boards: ESP32, Black Pill; `wasi.wasm` from flash and from the card | board tests | |

## 22. A profile of what runs

**Decided and built (2026-12-04).** The user, after an Arduino display
library ran unmodified but slowly on an ESP32: «делай сначала
профилировщик», before optimizing anything.

### Problem

Where a program's time goes on a board was guessed: its own code, the
host functions it calls (the kernel's interfaces, a driver, the board's
port), or how often it calls them. Guesses that day were wrong twice
(paged memory, the bus's frequency); the board's own clock measured the
port alone.

### Decision

`os_profile_add(&profile)`, a profiler that samples, as `perf` does, with
exact counts of the calls out:

```c
static OsProfileCall calls[48];
static OsProfileSample samples[128];
static OsProfile profile = {cycles, 240, calls, 48, samples, 128};   /* the clock, its units in a microsecond */
os_profile_add(&profile);           /* before the programs it is to see */
...
os_profile_report(line, NULL);      /* the period since the last report, one line at a time */
```

- **Host functions**: the interpreter counts the calls and time of every
  host function made after it (wasm-rtos-vm decision 34); the kernel names
  each by the first import linked to it (`module.name`), when a program is
  linked, so the kernel's interfaces, the devices', WASI's and a host's
  own are all seen alike.
- **Slices**: each is timed; where it stopped (fuel, a yield, a wait) is a
  sample of the program's function (`wm_frames`). Samples fall every
  slice's fuel, so they count where instructions go; the function's name
  is copied from the name section when its row is made, and outlives the
  program.
- **The report**: the period, the programs' share of it, host calls
  against wasm (the rest of the slices), the host functions by time
  (calls, total, each), the programs' functions by samples. The counts
  begin again after it.
- **The host's**: the clock (processor cycles on a board), the tables;
  none of it is allocated. A host that never calls it links none of it:
  the scheduler and the linker test one pointer.

### Why

- On an ESP32 drawing to an ST7735 through an unmodified Adafruit library,
  its first report named what the guesses had not: 74.5 us in each call of
  the bus, a third of the program's time in the Arduino core's
  `SPIClass::device()` (settings compared at every byte), and the
  program's code running at about 1 us an instruction where CoreMark runs
  at 53 ns.
- A host decides what to look at and when, as with every part added by a
  call.

### Instead

- **Exact time per wasm function**: a hook at every call and return in
  both loops; sampling costs nothing in them.
- **A timer interrupt sampling the program counter**: a port per board,
  and the interpreter's C frames say nothing of the program's.
- **The board's tools** (a debugger's trace, ESP-IDF's): per board, and
  blind to which program and function.

### Checks

- wasm-rtos-tests `profile`: added with no clock refused; a program
  yields 25 times and spins: its report names WASI's `sched_yield` with 25
  calls, and `spin` as where the samples fell, after the program ended;
  the slices timed; a second report has nothing. Broken on purpose
  (slices not timed): it fails.
- On an ESP32 with the display, the report above, every two seconds.

## 23. A system is a list of parts

**Decided (2026-12-05), built.** Before 1.0 the user wanted every piece
one that can be put in or left out, native or a `.wasm`, statically or
at run time, "like Lego bricks", and chose a list over a call for each
(«реально лучше чем add»). The engine's decision 35 defines the part;
this is the kernel's side. The user accepted the mechanism's cost («за
возможность добавлять динамически и не динамически конечно добавляем»)
and chose one model: the calls a part replaces leave the public API.

### Problem

Decision 20 added what programs import by a call; the rest came the same
way: `os_clock_port_set`, `os_output_port_set`, `os_loader_add`,
`os_processes_add`, `os_profile_add`, `os_fs_mount`, `os_page_store_set`
and `_add`, `os_code_store_add`, `os_import_add`, each board's dozens of
`hw_*` calls. A host's start was a sequence of calls whose order mattered,
and the kernel named every kind of object in its scheduler, its waits,
its shutdown and its save.

### Decision

- **`os_init(parts, count)`**: the kernel, then the host's list in order,
  then the kernel's own interfaces (asked first by programs) and its
  limit on what stores hold (after the list: an allocator in it comes
  first). Each part is a constant structure whose first field is its kind
  (or the kind alone), the list pointers to them; no macros (the engine's
  decision 35: the user turned down `OS_CLOCK(...)` and the like). An error
  shuts the kernel down again; `wm_part_failed` names the part.
  `os_shutdown` detaches every part, the last first.
- **The kernel's kinds**, each in its topic's file: `OsClockPort`
  (`sched.c`), `OsOutputPort`, `OsLoader` (`os.c`), `os_processes`
  (`process.c`), `OsProfile` (`profile.c`), `OsMount` (`fs.c`), `OsTar`
  (`tar.c`), `OsPageStore` (`page.c`), `OsCompressedStore`
  (`compress.c`), `OsCodeStore` (`code.c`), and the objects: `os_queues`,
  `os_mutexes`, `os_semaphores`, `os_events`, `os_timers` (a kind of
  object's own part kind is its first field, so one attach serves all
  five), all five as `os_all_objects` (`parts.c`). The engine's parts the
  kernel needs inside (the pager, the frame pool, code images, the
  profile) it attaches itself.
- **Objects by kind**: a kind of object carries what the kernel used to
  switch on (release, tick, the wait's readiness, holding for a snapshot,
  priority inheritance for mutexes); the kernel walks the kinds attached
  and names none. A program that imports calls of a kind not listed gets
  calls that answer `-WR_EUNSUPPORTED`.
- **Host functions**: the engine's tables (`WmHostImports`), so the
  kernel, the devices and a host give them the same way.

### Cost

- Xtensa: a build without objects 48956 → 40724 bytes (8.2 KB less);
  with all of them 49744 (+788 bytes, the mechanism, 1.6%), 8 bytes more
  RAM; queues and mutexes as fast as before.
- AVR (mini-os, Mega): 632 bytes of flash, 92 of RAM.

### Checks

- wasm-rtos-tests on lists everywhere, six gcc configurations with
  `-Werror`; `page_stores` attaches the first store from the list and a
  second later.

## 24. Nothing comes due within a millisecond

**Decided (2026-12-09), built.** The clock's events (timers, drivers'
time, waits that time out, priorities, the hardware alarm) run only when
the clock has moved.

### Problem

Every poll of the clock ran them, also when the millisecond had not
changed: twice for each slice the scheduler runs, the busiest path of the
kernel, to find nothing new.

### Decision

- **The rule**: every deadline is set at least one millisecond ahead. A
  wait with a timeout of 0 answers at once and never waits (queues,
  semaphores, mutexes, events, notifications, `wait_any`, children,
  devices through signals); `os_task_delay(0)` yields; a period that has
  already passed returns at once; timers have a period of at least 1. So
  between two polls in the same millisecond nothing can come due, and
  `os_update_time_ms` does nothing then; `os_schedule` without a clock
  does nothing either (`os_tick` moves time and runs the events).
- **What else the events did** is done where state changes: every call
  that wakes, blocks or ends a task recounts the tasks, recomputes
  inherited priorities and preempts. A timer whose task died is freed at
  the next millisecond.
- **The hardware alarm**: a wakeup that fires before the millisecond
  turned found the alarm spent and nothing to rearm it; `os_clock_wakeup`
  arms it again itself.
- **New code keeps the rule**: a deadline at the current millisecond
  would wait until the clock moves.

### Instead

- **A flag "something changed"** set by every call that touches a wait:
  one more thing to keep right everywhere, for nothing the rule does not
  already give.

### Measured

500 round trips through a queue between two programs (the board checks):

- Computer (Mac): 169 → 145 us, the median of 301 runs.
- Black Pill: 73 → 59 ms (before decision 23: 69); CoreMark and fib(24)
  the same.
- ESP32, five layouts of the same code in flash (as built, functions
  aligned to 16, 32, 64, 256 bytes of padding before the library): 106 →
  42, 34 → 29, 94 → 102, 130 → 46, 106 → 56 ms; median 106 → 46. The
  spread between layouts is the flash cache's, larger than the change.

### Checks

- wasm-rtos-tests, all, also with every memory paged; `software_timer`:
  a hardware wakeup in the same millisecond rearms the same deadline
  (fails without the rearm in `os_clock_wakeup`).
- Board checks: ESP32 27/27, Black Pill 25/25, nothing leaked.

## 25. Kernel state grouped by owner

**Proposed.** Keep the selected clock and output ports together as
`OsPorts`, alongside `OsState`, which owns scheduler and task state.
The port pointers use empty defaults, so they stay in initialized storage
separate from the zero-initialized kernel state. File and code stores
hold their state in structures. The optional list of pending code
images stays separate from the code store slots: joining them kept
an unused pointer in the Black Pill firmware.

### Measured

These builds pair the kernel at `84f9416` and VM at `d075325` before and
after grouping state. Firmware builds used the existing board test sets
and compiler flags.

| Test firmware | Flash before → after | Static RAM before → after |
|---|---:|---:|
| ESP32 | 453,768 → 453,404 bytes | 32,036 → 32,036 bytes |
| Black Pill | 208,088 → 207,744 bytes | 121,144 → 121,144 bytes |

Host kernel tests passed 94/94 in the normal and all-paged builds,
and 92/92 in the sanitizer build (the two usual exclusions from
`tools/check.sh`). Board run times are pending.

## 26. Programs, profiling and paging descriptors follow their owners

The kernel state contains the shared program list and the active
profiling hooks. The optional profiling code holds the profile
pointer and passes its address as the VM clock callback context.
Profile setup propagates a failure to attach the VM part.

A paging session owns its pager and frame-pool descriptors. Each
compressed store part has its own descriptor in the page registry.
The registry releases that descriptor on removal or shutdown. A
region already installed as a store cannot be initialized again.
Detaching a primary page store while its session is in use is refused.

The host tests exercise the existing paging and profiling paths. A
focused check uses two compressed regions, rolls their parts back on a
later failure and attaches them again.

## 27. A page store's slots are an object

`OsPageStore` keeps what the kernel needs to know of a store (its
priority, slots, RAM budget, region for frames) and points to its slots,
`io`: an object (wasm-rtos-vm decision 68) of kind `os_page_io`, native
or made of a .wasm module's exports, with the methods the store had as
function pointers. A frame is a buffer (vm decision 69): `write` takes it
(`i(ib)`), `read` fills it (`i(iB)`). `read_start` and `write_start` keep
the frame past the call until the store says the work ended, so they take
it as a handle (`i(ih)`, vm decision 70): the frame stays the kernel's,
and a .wasm store, which could not reach it, leaves them out. `finish`
(`i(i)`) and `drop` (`v(i)`) take the slot alone. The compressed store is
such an object, at the start of its region, and finds its state through a
pointer to itself, as its methods get the object const. A store is found
by its slots (`os_page_store_for_io`), as it was by its context.

Why: a part that does not fit a board's flash (an SD card's store on an
Uno) can then be a .wasm module read from storage, of the same kind as a
native store. The data stays in the part, not in the object: a .wasm
object is made by the engine and cannot carry the kernel's fields beside
it. The calls are on the paging path, line by line: one call of the
slots' object in place of one call through a function pointer, the
frame passed as a pointer and a length instead of a pointer, the
presence of an optional method read from the object's table instead of
the structure; what the store does with 4 KiB is the same.

Considered: the store's fields beside the object, first in one structure
(a .wasm store could not be one); one kind per method set (a store with
background reads and one without would be two kinds of the same thing);
the background frame as a buffer (a .wasm store would get a copy it
could not keep past the call).

### Measured

`page.c` 5,067 → 5,363 bytes on Cortex-M4, 5,633 → 5,941 on Xtensa, 6,713
→ 7,233 on RISC-V (`-Os`), of which the kind's description (names and
signatures of six methods) is about 130; `compress.c` +52 / +52 / +36.
Board test firmware: ESP32 456,044 → 456,472 bytes of flash, Black Pill
211,072 → 211,488, static RAM the same on both. On the computer
(`-O2`, six runs each) the paging tests take the same within their
noise: `page_store` 360–470 ms before, 370–420 after; `task_swap` 45–48
ms, 48–49. Black Pill board checks, before and after: 25 of 25 both,
CoreMark 10.98 and 11.00, fib(24) 304 ms both, a task swapped out to the
compressed store and back (3 frames written) and the swap waits passing
the same, queue round trips 59 and 58 ms. The ESP32 was not run.

`page_store_wasm` (wasm-rtos-tests) pages programs through a store made
of a .wasm module's exports: a program with 256 KiB more memory than RAM
holds and two sharing 8 frames read back what they wrote, normal, all
paged and under sanitizers. Every test of a store (`page_store`,
`page_stores`, `page_compressed`, `page_clean`, `task_swap` and others)
runs through native objects.

## 28. A page store's slots by memory and frame, in runs

The engine names a frame by its memory and index (wasm-rtos-vm decision
71); which slot holds its copy is the kernel's. `page.c` keeps a table
of runs of 64 frames of a memory, taken when the first of them is
stored: an entry (memory, run, slots) in an open-addressing table
(Fibonacci hash, linear probing, entries moved back on delete, at most
3/4 full), its 64 slots in an array of their own. A run goes back to
the spare ones when none of its frames has a slot. Runs and the table's
room are made when frames are reserved (`os_page_reserve`): the frames
reserved / 64 + 2 per memory with a pager + 2, as frames of a memory in
a row touch at most n / 64 + 2 runs; a reservation the heap cannot back
is refused, and spare runs are freed when fewer frames are reserved.
Taking a frame out of RAM then needs no heap. The pager's calls look
the slot up and run the same code as before (`os_page_write_slot`,
`os_page_write_start_slot`, `os_page_finish_slot`).
`os_page_frame_slot` replaces `wm_memory_frame_slot` for removing a
store and for ending the tasks of a lost one.

Why: the engine no longer keeps slots (a pager that computes places
needs none), so the kernel keeps its own. Made when a frame was first
stored, a run needed heap to take a frame out: the Black Pill's check
"short of heap at any amount beside a task left alone, a task never
waits for ever" failed at 0 bytes free, twice, as the frame that would
make room could not leave. Made at reservation, as the engine's array
was, it cannot.

Considered: runs made when first stored (2,672 bytes for 64 MiB
untouched, but the failure above); spare runs refilled after frames
leave (no promise: frames from the pool give no heap back); an entry
per frame stored (526,704 bytes for 16,384 frames stored, 6 times the
array); runs of 16 (116,976 for the same).

Measured (computer, 64-bit, 4 KiB frames, a memory of 1,024 pages,
engine and kernel): 80,112 bytes untouched or all stored, against
82,032 with the engine's array of slots (wasm-rtos-vm decision 71 has
the table). Kernel tests: 95 of 95, paged 95 of 95, 93 of 93 with
sanitizers; Black Pill board checks 25 of 25.

## 29. The engine's two loops; code stores go

**Decided and built (2026-12-25).**

The engine has two loops, each a part a host lists (wasm-rtos-vm decision
73): `wm_loop_tape` translates a module when it loads, `wm_loop_place` runs
the module's bytes as they are. The kernel is the same with either; without
one no program loads (`WM_REASON_NO_LOOP`).

### What changed

- **Code stores go** (decision 11), `code.c` and the scheduler's writing of
  images with them. The engine makes no code while a program runs, so there
  is no cache of it to back with images. What they gave, a program's code out
  of RAM, the loop in place gives without a store: it runs from flash, four
  to five times slower than the tape. A tape kept in flash would give both;
  open, until a board needs it.
- **Idle tasks are run as any** (the engine's decision 21 went): there is no
  code they could make.
- **A stack's size is for everything on it.** `stack_size` was for values,
  with a table of frames beside it; now it bounds values, locals and return
  addresses together, and what `os_task_get_memory_usage` reports as the
  most used is of the same.
- **The kernel keeps no place in a program's stack.** A wait that ends
  writes its result into the program's stack, and the kernel kept where, as
  an offset, also in a saved system. The two loops laid out a function of over
  250 slots differently: a system saved on one and restored on the other gave
  such a program its answer in another value's slot. The engine says where now
  (`wm_answer`), after a restore too; a saved system is version 4, older ones
  are refused.
- **A stack is as deep in either loop.** A call takes as much of it in both,
  and on every chip, so a `stack_size` that is enough for a program on one
  board is enough on another, and one that recurses without end ends at the
  same call.

### Checked

The tests, 93, in each loop: as they are, every memory paged, and 92 of them
sanitized. `system_snapshot` saves nine programs that wait in every way a
program can and restores them after every millisecond, 73 times, each time on
the other loop; one of them waits in a function of 303 values and above it,
which failed before `wm_answer`. `snapshot_portable` moves a program after
every slice, 6,054 times, to a kernel started anew with the other loop. Two
tests went with what they tested: `code_store`, `idle_in_place`.

### Measured

A firmware with every kind of object, processes, WASI, paging and a page
store for a Cortex-M4 (bytes; before: the register loop, or in place):

| | Flash, `-O2` | Flash, `-Os` | Static RAM |
|---|---:|---:|---:|
| Register loop, before | 137,527 | 109,207 | 2,376 |
| Tape | 126,807 | 103,727 | 2,116 |
| In place, before | 102,943 | 83,839 | 2,156 |
| In place | 100,623 | 83,207 | 2,116 |

What a program takes besides its own memory, with 32-bit pointers (bytes;
before: with its records in the code cache after 20 slices):

| Program | Before | Tape | In place |
|---|---:|---:|---:|
| CoreMark, 12.4 KB | 22,805 | 11,542 | 6,825 |
| matrices, 2.9 KB | 8,219 | 4,169 | 2,159 |
| SHA-256, 1.2 KB | 3,736 | 2,263 | 1,500 |
| `snapshot_portable`, 1.3 KB | 4,281 | 2,261 | 1,759 |
| `system_snapshot`, 5.1 KB | 5,124 | 5,613 | 3,490 |

The last runs one of the module's ten entries: before, only what ran was
decoded; now the whole module is, when it loads.

On the computer, `-O2`, under the kernel: CoreMark's program 4.85 ms before,
4.48 on the tape, 17.0 in place, for the same 12,401,098 instructions in the
same 1,241 slices. CoreMark swapped out and back: 43 and 258 us before, 59 and
185 on the tape, 40 and 65 in place. The deepest use of the C stack, a program
that starts another from a file: 2.1 KiB on the tape, 1.8 in place, about 2.5
before (Cortex-M4).

A Black Pill (STM32F411, 100 MHz), the board checks' firmware, 25 of 25 passed
in each:

| | Before | Tape | In place |
|---|---:|---:|---:|
| CoreMark | 11.00 | 12.25 | 3.08 |
| fib(24), ms | 304 | 276 | 929 |
| 500 round trips through queues, ms | 59 | 53 | 68 |
| Flash, bytes | 214,440 | 202,536 | 176,552 |
| Small programs at once | 11 | 10 | 12 |

An ESP32 (240 MHz, code from flash, one layout), 26 of 26 in each:

| | Before | Tape | In place |
|---|---:|---:|---:|
| CoreMark | 14.57 | 18.46 | 5.56 |
| fib(24), ms | 194 | 167 | 498 |
| Flash, bytes | 465,056 | 448,632 | 421,128 |
| Small programs at once | 24 | 20 | 24 |

The tape holds fewer small programs: each of these is a module of its own with
many entries, translated whole for one of them.

Four programs, one working, two talking through a queue, one waiting in a
function of 303 values, went as a saved system between each of those boards and
a computer with the other loop, and between the two boards, one on each loop
and then the other way round, every 1, 3 or 10 ms: 36 journeys, 1,908 moves,
the results of a run in one go each time.

## 30. Tasks of the same bytes share a module

**Decided and built (2026-12-25).**

A module is code; what a program changes is its instance's: that is how
WebAssembly divides them. Processes of one program have shared its module since
decision 9; tasks the host creates (`os_task_create`) each loaded their own.
With the tape, which translates a whole module when it loads, that took RAM: 20
small tasks fit an ESP32 where 24 did before decision 29.

Now they share one, kept with a count of its holders (`OsSharedModule`,
`load.c`), found by where the bytes lie and their size. Not by contents, as
programs are: the host owns these bytes, and only the same place is sure to be
there as long as a task of it is.

- The host leaves the bytes unchanged until the last task created from them is
  deleted; before, each task needed them as long as it lived.
- A module is charged to no task (`interpreter_bytes`), as a process's is.

Considered: looking for another task in the list that has the module, with no
count. Wrong: a task being made is not in the list yet, and short of heap it
has another swapped out, which then freed the module under it. `task_swap` makes
a task at 129 amounts of heap beside another of the same bytes; with the count
broken the memory checker stops it.

Small tasks of one module at once, on the boards:

| | Before 29 | Tape, 29 | Tape | In place, 29 | In place |
|---|---:|---:|---:|---:|---:|
| Black Pill | 11 | 10 | 16 | 12 | 16 |
| ESP32 | 24 | 20 | 33 | 24 | 34 |

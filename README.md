# wasm-rtos

**A real-time kernel that runs WebAssembly programs the way an operating
system runs executables**, on microcontrollers with no MMU. Programs are
ordinary `.wasm` files built from C, C++ or Arduino sketches; the same file
runs on an ESP32, an STM32 and in the browser simulator at
<https://wasm-rtos.github.io>.

```c
os_init();
os_clock_port_set(&clock);                              /* the board's millisecond clock */
os_task_create(&blink, blink_wasm, blink_size, NULL, "blink", 0, OS_TASK_PRIORITY_NORMAL);
os_task_spawn_path(&shell, "/sd/apps/shell.wasm", argv, 2, OS_TASK_PRIORITY_NORMAL, 0);
for (;;)
{
    os_clock_poll();
    os_schedule();                                      /* runs the programs, a slice at a time */
}
```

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
  join as drivers do (`os_loader_add`). `dylink.0` shared libraries are
  one, in wasm-rtos-dylink: every process gets its own copy of a library's
  data, as with ELF shared objects, and a linked task is saved and read
  back as any.
- GPIO by pin name from the device profile, one owner per pin, edges from
  interrupt handlers delivered to waiting programs.
- Devices for programs besides pins: displays, input devices, I2C, SPI and
  1-Wire buses, analog inputs and outputs, PWM, serial ports, pulse trains
  and counters, each lent to one program at a time.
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

Compile the kernel sources together with the device library and the
interpreter:

```sh
git clone --recurse-submodules https://github.com/wasm-rtos/wasm-rtos
cc -std=c11 -I. -Ivm/source your_main.c *.c hw/*.c vm/source/*.c -lm
```

In a clone made without `--recurse-submodules`, run `git submodule update
--init` to get the interpreter and the devices.

Then give the kernel a clock ([docs/porting.md](docs/porting.md)) and the
board's devices (`hw/docs/porting.md`).

### Kernel options

| Option | Default | Effect |
|---|---|---|
| `OS_HAS_PROCESSES` | 1 | `os_task_spawn*` and the guest `proc` interface (without it, `proc` calls return `-WR_EUNSUPPORTED`) |
| `OS_HAS_FS` | 1 | virtual file system (`fs.h`) and file-based spawning |
| `OS_FS_TAR` | `OS_HAS_FS` | read-only tar image driver |
| `OS_FS_MAX_MOUNTS` | 8 | mount points |
| `OS_FS_MAX_FILES` | 16 | open files per process |
| `OS_HAS_WASI` | 1 | the WASI preview 1 calls (arguments, exit, clocks, standard streams, files) |
| `OS_HAS_MEMORY_ACCOUNTING` | 0 | full per-task interpreter memory in `os_task_get_memory_usage` |
| `OS_MAX_SPAWNED_TASKS` | 16 | processes alive at once |
| `OS_ABI_MAX_HANDLES` | 32 | handles one program may hold |
| `HW_MAX_DRIVERS` | 16 | drivers at once |
| `OS_TASK_SLICE_FUEL` | 10000 | interpreter work per scheduler slice |
| `OS_DEFAULT_STACK_SIZE` | 8 KiB | interpreter stack when neither creator nor program picks one |

The file system needs 32-bit pointers; build 8-bit targets with
`OS_HAS_FS=0`.

### Devices

Pins, buses, displays and the rest are the device library,
[wasm-rtos-hw](https://github.com/wasm-rtos/wasm-rtos-hw), in `hw/` (a
submodule, like the interpreter in `vm/`). A board registers what it has
(`hw_gpio_add_pin`, `hw_display_add`, `hw_i2c_add_bus`...), so a build
carries exactly the drivers its board uses; a program that imports an
interface no driver offers still loads, and those calls return
`-WR_EUNSUPPORTED`. The limits of each device and drivers of your own are in
its README and `hw/docs/porting.md`.

## Programs

Every call a program can make, by topic. Programs include
[`include/wasm-rtos.h`](include/wasm-rtos.h) (C and C++); programs that
use them, built and run in CI, are in
[wasm-rtos-examples](https://github.com/wasm-rtos/wasm-rtos-examples). ABI
1.x is frozen at 1.8: a program built for any 1.x runs on every 1.x
kernel, older or newer. The rules behind the calls, for other languages
and for checking a kernel, are [docs/abi.md](docs/abi.md).

[Build and run](#build-and-run) ·
[rules](#rules-every-call-follows) ·
[time, sleeping, output, files](#time-sleeping-output-files) ·
[waiting for several things](#waiting-for-several-things) ·
[timers](#timers) ·
[mutexes, semaphores, event groups, queues](#mutexes-semaphores-event-groups-queues) ·
[processes](#processes) ·
[pins](#pins) · [displays](#displays) · [input](#input) · [I2C](#i2c) ·
[SPI](#spi) · [analog inputs](#analog-inputs) · [PWM](#pwm) ·
[serial ports](#serial-ports) · [pulse trains](#pulse-trains) ·
[1-Wire](#1-wire) · [counters](#counters) · [analog outputs](#analog-outputs) ·
[metadata](#program-metadata) · [deep sleep](#when-the-device-sleeps) ·
[errors](#errors)

### Build and run

Any compiler that makes WebAssembly works. With clang and a WASI C library
([wasi-sdk](https://github.com/WebAssembly/wasi-sdk)):

```sh
clang --target=wasm32-wasip1 -O2 -I wasm-rtos/include blink.c -o blink.wasm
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
- **Devices by name.** A program asks for `"led"`, `"i2c0"` or `"main"`,
  as the board names its devices, never for a pin number, so it runs on
  every board that has the device. A name the board does not have is
  `-WR_ENOTFOUND`; a kind of device it has none of is `-WR_EUNSUPPORTED`.
- **One owner.** A pin, a display, a serial port has one program at a time;
  another one asking gets `-WR_EINUSE`. Closing gives it back.
- **Strings** are a pointer and a length. Calls taking a name have a
  `_cstr` (or `_open`) form for a NUL-terminated string:
  `wr_gpio_open_cstr("led", flags)`.
- **Newer calls on older kernels.** A program built with a newer 1.x header
  loads everywhere; a call the kernel does not have returns
  `-WR_EUNSUPPORTED`, so a program checks instead of failing to load.

### Time, sleeping, output, files

Example: [`hello.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/hello.c).

These are plain C (WASI): `printf`, `fopen`, `clock_gettime`, `usleep`,
`sched_yield`, `getenv`, `argc`/`argv`, `exit`. Sleeping and yielding
pause only the calling program. Without a C library the header has:

| Call | |
|---|---|
| `uint64_t wr_time_ms(void)` | kernel time in milliseconds, counting on through deep sleep |
| `void wr_sleep_ms(uint32_t ms)` | sleep; the others run meanwhile |
| `void wr_yield(void)` | give the rest of the time slice to the others |

- **Output** (`stdout`, `stderr`) goes wherever the board sends it: a
  serial port, a log per program, the page in the browser.
- **Files** are read-only: what the board mounts under `/` (an SD card at
  `/sd`, programs in flash at `/apps`, as the board names them). Writing
  returns `EROFS`.
- **Arguments** are those the program was started with
  ([`wr_spawn`](#processes)); there are no environment variables.
- **Random numbers** (`getentropy`, `arc4random`) come from the board's
  generator where it gives one; otherwise from one that is not for secrets.
- Calls WASI has but the kernel does not answer (sockets) return `ENOSYS`.

### Waiting for several things

Example: [`wait.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/wait.c).

| Call | |
|---|---|
| `int32_t wr_wait_any(const int32_t* handles, uint32_t count, uint32_t timeout_ms)` | the index of the first handle that is ready |

A handle is ready when: a queue holds an item, a semaphore can be taken, an
event group has a bit set, a timer has expired since its last read, a child
process has ended, a watched pin had an edge, an input device has events, a
serial port has received bytes, a counter is outside its watch window.
Waiting takes nothing: take the item, read the timer afterwards. Mutexes and
other devices are `-WR_EBADH` here.

### Timers

Example: [`timers.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/timers.c).

| Call | |
|---|---|
| `int32_t wr_timer_create(uint32_t period_ms, uint32_t flags)` | a stopped timer; `WR_TIMER_PERIODIC` repeats, else it fires once |
| `int32_t wr_timer_start(int32_t timer)` | |
| `int32_t wr_timer_stop(int32_t timer)` | |
| `int32_t wr_timer_set_period(int32_t timer, uint32_t period_ms)` | |
| `int32_t wr_timer_read(int32_t timer)` | how many times it expired since the last read, and resets that |

A timer counts its expirations, so none is lost while the program is busy.
Wait for it with `wr_wait_any`.

### Mutexes, semaphores, event groups, queues

Example: [`sensor.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/sensor.c) and [`logger.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/logger.c).

Programs share these and nothing else. An object with a name is found by
every program that opens the name (the first one creates it); a name of
length 0 makes a private one. Opening a name with other parameters is
`-WR_EMISMATCH`. An object goes when the last program holding it closes it.

**Mutexes**: one program at a time in a section. The holder's priority is
raised while a higher-priority program waits for it. Not recursive.

| Call | |
|---|---|
| `int32_t wr_mutex_create(const char* name, uint32_t name_length)` | also `wr_mutex_open(name)` |
| `int32_t wr_mutex_lock(int32_t mutex, uint32_t timeout_ms)` | `-WR_EBUSY` if this program holds it already |
| `int32_t wr_mutex_unlock(int32_t mutex)` | `-WR_ENOTOWNER` if another program holds it |

**Semaphores**: a count of up to `max_count`.

| Call | |
|---|---|
| `int32_t wr_semaphore_create(const char* name, uint32_t name_length, uint32_t max_count, uint32_t initial_count)` | also `wr_semaphore_open(name, max, initial)` |
| `int32_t wr_semaphore_take(int32_t semaphore, uint32_t timeout_ms)` | |
| `int32_t wr_semaphore_give(int32_t semaphore)` | `-WR_EFULL` at `max_count` |

**Event groups**: 24 bits programs set and wait for.

| Call | |
|---|---|
| `int32_t wr_event_create(const char* name, uint32_t name_length)` | also `wr_event_open(name)` |
| `int32_t wr_event_set(int32_t event, uint32_t bits)` | the bits after |
| `int32_t wr_event_clear(int32_t event, uint32_t bits)` | the bits before |
| `int32_t wr_event_get(int32_t event)` | |
| `int32_t wr_event_wait(int32_t event, uint32_t bits, uint32_t flags, uint32_t timeout_ms)` | the bits when it was satisfied; any of `bits`, or all with `WR_EVENT_ALL`; `WR_EVENT_CLEAR` clears them |

**Queues**: items of a fixed size, copied in and out.

| Call | |
|---|---|
| `int32_t wr_queue_create(const char* name, uint32_t name_length, uint32_t item_size, uint32_t capacity)` | also `wr_queue_open(name, item_size, capacity)` |
| `int32_t wr_queue_send(int32_t queue, const void* item, uint32_t timeout_ms)` | with timeout 0, `-WR_EFULL` when full |
| `int32_t wr_queue_receive(int32_t queue, void* item, uint32_t timeout_ms)` | with timeout 0, `-WR_EEMPTY` when empty |

### Processes

Example: [`spawn.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/spawn.c).

| Call | |
|---|---|
| `int32_t wr_spawn(const void* module, uint32_t module_length, const wr_str* args, uint32_t argc, uint32_t priority, uint32_t stack_size)` | starts a program from bytes in memory; a handle to the child |
| `int32_t wr_spawn_path(const char* path, uint32_t path_length, const wr_str* args, uint32_t argc, uint32_t priority, uint32_t stack_size)` | from a file; also `wr_spawn_path_cstr(path, args, argc, priority, stack)` |
| `int32_t wr_wait(int32_t child, uint32_t timeout_ms)` | its exit code, `-WR_ETRAPPED` or `-WR_EKILLED`; then close the handle |
| `int32_t wr_kill(int32_t child)` | |
| `int32_t wr_self(void)` | this program's process id |
| `int32_t wr_parent(void)` | the parent's id, 0 for none |

Priority 0 is the parent's; a child never runs above its parent. Stack
size 0 lets the child's metadata or the kernel choose. `wr_cstr("text")`
makes one argument.

### Pins

Example: [`pins.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/pins.c).

| Call | |
|---|---|
| `int32_t wr_gpio_open(const char* name, uint32_t name_length, uint32_t flags)` | also `wr_gpio_open_cstr(name, flags)` |
| `int32_t wr_gpio_set(int32_t pin, uint32_t level)` | |
| `int32_t wr_gpio_get(int32_t pin)` | 0 or 1, outputs too |
| `int32_t wr_gpio_set_mode(int32_t pin, uint32_t flags)` | for pins that turn around |
| `int32_t wr_gpio_watch(int32_t pin, uint32_t edges)` | `WR_GPIO_RISING`, `WR_GPIO_FALLING`, or 0 to stop; then the pin is ready for `wr_wait_any` |
| `int32_t wr_gpio_events(int32_t pin)` | edges since the last call, and resets that |

Flags: `WR_GPIO_OUTPUT` (else an input), `WR_GPIO_PULL_UP`,
`WR_GPIO_PULL_DOWN`, `WR_GPIO_OPEN_DRAIN`, `WR_GPIO_ACTIVE_LOW`,
`WR_GPIO_INIT_HIGH` (the level an output starts at). Levels are as the
program sees them: on a pin wired active-low, 1 still means "on". Closing
gives the pin back as an input. Timing finer than the scheduler is what
[pulse trains](#pulse-trains) and the buses are for.

### Displays

Example: [`display.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/display.c).

| Call | |
|---|---|
| `int32_t wr_display_open(const char* name, uint32_t name_length, uint32_t flags)` | flags 0; also `wr_display_open_cstr(name)`; `"main"` is the primary one |
| `int32_t wr_display_get(int32_t display, uint32_t property)` | see below |
| `int32_t wr_display_write(int32_t display, uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint32_t format, const void* pixels, uint32_t length)` | a rectangle of pixels; `length` is exactly its bytes |
| `int32_t wr_display_fill(int32_t display, uint32_t x, uint32_t y, uint32_t width, uint32_t height, uint32_t format, uint32_t color)` | a rectangle of one color |
| `int32_t wr_display_flush(int32_t display)` | what was written shows no later than this |
| `int32_t wr_display_set_brightness(int32_t display, uint32_t level)` | 0-255 |

Properties: `WR_DISPLAY_WIDTH`, `_HEIGHT`, `_SHAPE` (`WR_DISPLAY_RECTANGLE`
or `WR_DISPLAY_ROUND`), `_FORMAT` (the panel's own, the fastest),
`_FORMATS` (`WR_DISPLAY_FORMAT_BIT(f)` of each accepted), `_DPI`,
`_BRIGHTNESS`. Formats: `WR_PIXEL_MONO1` (1 bit, rows of whole bytes,
leftmost pixel in the top bit), `WR_PIXEL_RGB565`, `WR_PIXEL_XRGB8888`.
The kernel does not convert: write a format the display accepts. A program
draws by rectangles, so it never needs a whole frame in memory; call
`wr_display_flush` when a frame is complete (e-paper shows it there).

### Input

Example: [`input.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/input.c).

| Call | |
|---|---|
| `int32_t wr_input_open(const char* name, uint32_t name_length, uint32_t flags)` | flags 0; also `wr_input_open_cstr(name)`: `"buttons"`, `"bezel"`, `"touch"`, `"keyboard"` |
| `int32_t wr_input_get(int32_t device, uint32_t property)` | `WR_INPUT_KIND`, `_WIDTH`, `_HEIGHT` (touch), `_STEPS_PER_TURN` (rotary) |
| `int32_t wr_input_read(int32_t device, wr_input_event* events, uint32_t max_events)` | how many events it moved; 0 for none, it never waits |

The device is ready for `wr_wait_any` while events wait. A
`wr_input_event` has `type`, `code`, `value`, `x`, `y` and `time_ms`:

| `type` | `code` | `value` |
|---|---|---|
| `WR_EVENT_KEY` | `WR_KEY_*`, `WR_BTN_*` (the Linux key codes) | `WR_KEY_RELEASED`, `_PRESSED`, `_REPEATED`, `_LONG_PRESS` |
| `WR_EVENT_ROTATE` | `WR_REL_DIAL` (a bezel), `WR_REL_WHEEL` | detents, positive clockwise |
| `WR_EVENT_TOUCH` | the finger, 0 for the first | `WR_TOUCH_DOWN`, `_MOVE`, `_UP`; position in `x`, `y` |
| `WR_EVENT_TEXT` | 0 | a Unicode code point typed |
| `WR_EVENT_DROPPED` | 0 | events lost before the next ones |

Long presses and repeats come from the kernel with the board's timings, so
they feel the same in every program.

### I2C

Example: [`i2c.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/i2c.c).

| Call | |
|---|---|
| `int32_t wr_i2c_open(const char* bus, uint32_t bus_length, uint32_t address, uint32_t flags)` | a device at a 7-bit address; flags 0; also `wr_i2c_open_cstr(bus, address)` |
| `int32_t wr_i2c_transaction(int32_t device, const wr_i2c_op* ops, uint32_t count)` | up to 16 ops, `WR_I2C_WRITE` or `WR_I2C_READ`; no ops: is anyone at the address |
| `int32_t wr_i2c_write(int32_t device, const void* data, uint32_t length)` | |
| `int32_t wr_i2c_read(int32_t device, void* data, uint32_t length)` | |
| `int32_t wr_i2c_write_read(int32_t device, const void* out, uint32_t out_length, void* in, uint32_t in_length)` | a register read: write, repeated start, read |

Programs share the bus, one program per address. Errors: `-WR_ENACK` (no
device, or it refused a byte), `-WR_EBUS`, `-WR_ETIMEOUT`. Only the calling
program waits for a transaction.

### SPI

Example: [`spi.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/spi.c).

| Call | |
|---|---|
| `int32_t wr_spi_open(const char* bus, uint32_t bus_length, const char* cs, uint32_t cs_length, uint32_t mode, uint32_t frequency_hz)` | also `wr_spi_open_cstr(bus, cs, mode, frequency_hz)` |
| `int32_t wr_spi_transaction(int32_t device, const wr_spi_op* ops, uint32_t count)` | 1 to 16 ops with chip select held: `WR_SPI_WRITE`, `_READ`, `_TRANSFER`, `_DELAY_US` |
| `int32_t wr_spi_write(int32_t device, const void* data, uint32_t length)` | |
| `int32_t wr_spi_transfer(int32_t device, const void* out, void* in, uint32_t length)` | send and receive at once |

With a chip select pin name (`"lcd-cs"`) the kernel drives it and programs
share the bus; with `""` the program takes the whole bus and drives chip
select through [pins](#pins). Mode `WR_SPI_MODE_0` to `_3`, plus
`WR_SPI_LSB_FIRST`; frequency 0 is the bus's fastest. Data/command and
reset lines are pins.

### Analog inputs

Example: [`analog.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/analog.c).

| Call | |
|---|---|
| `int32_t wr_adc_open(const char* name, uint32_t name_length, uint32_t flags)` | flags 0; also `wr_adc_open_cstr(name)` |
| `int32_t wr_adc_read(int32_t channel)` | the raw value |
| `int32_t wr_adc_read_mv(int32_t channel)` | millivolts, calibrated where the board can |
| `int32_t wr_adc_get(int32_t channel, uint32_t property)` | `WR_ADC_RESOLUTION`, `_MAX`, `_FULL_SCALE_MV` |

Reading changes nothing, so programs share a channel.

### PWM

Example: [`pwm.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/pwm.c).

| Call | |
|---|---|
| `int32_t wr_pwm_open(const char* name, uint32_t name_length, uint32_t frequency_hz, uint32_t flags)` | on a pin by its name; it starts off; also `wr_pwm_open_cstr(name, hz, flags)` |
| `int32_t wr_pwm_set_duty(int32_t output, uint32_t duty)` | 0 (off) to `WR_PWM_DUTY_MAX` (65535, fully on) on every chip |
| `int32_t wr_pwm_set_frequency(int32_t output, uint32_t frequency_hz)` | |
| `int32_t wr_pwm_get(int32_t output, uint32_t property)` | `WR_PWM_FREQUENCY` (what the hardware runs at), `WR_PWM_DUTY` |

`WR_PWM_ACTIVE_LOW` makes "on" the pin's low. No free channel is
`-WR_ELIMIT`.

### Serial ports

Example: [`uart.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/uart.c).

| Call | |
|---|---|
| `int32_t wr_uart_open(const char* name, uint32_t name_length, uint32_t baud, uint32_t format)` | also `wr_uart_open_cstr(name, baud, format)` |
| `int32_t wr_uart_read(int32_t port, void* buffer, uint32_t max)` | what has arrived, 0 for nothing; it never waits |
| `int32_t wr_uart_write(int32_t port, const void* data, uint32_t length)` | what fits in the send buffer: how many |
| `int32_t wr_uart_wait_writable(int32_t port, uint32_t timeout_ms)` | until there is room again |
| `int32_t wr_uart_write_all(int32_t port, const void* data, uint32_t length, uint32_t timeout_ms)` | all of it, waiting as needed |
| `int32_t wr_uart_get(int32_t port, uint32_t property)` | `WR_UART_BAUD`, `_AVAILABLE`, `_ERRORS` (since the last ask) |

Format 0 is 8 data bits, no parity, 1 stop bit; or `WR_UART_PARITY_EVEN`,
`_PARITY_ODD`, `_STOP_2`, `_DATA_7`, `_FLOW_RTS_CTS`. The port is ready for
`wr_wait_any` while received bytes wait (the kernel keeps 256).

### Pulse trains

Example: [`pulse.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/pulse.c).

Addressable LEDs, infrared remotes, echo sensors: timing finer than a
program keeps, done by hardware made for it.

| Call | |
|---|---|
| `int32_t wr_pulse_open(const char* name, uint32_t name_length, uint32_t flags)` | on a pin; `WR_PULSE_RECEIVE` captures, else it sends; `WR_PULSE_IDLE_HIGH`; also `wr_pulse_open_cstr(name, flags)` |
| `int32_t wr_pulse_send(int32_t channel, const uint32_t* items, uint32_t count, uint32_t carrier_hz)` | items `WR_PULSE_ITEM(high, ns)`; a carrier for infrared |
| `int32_t wr_pulse_send_bits(int32_t channel, const void* data, uint32_t length, uint32_t zero_high_ns, uint32_t zero_low_ns, uint32_t one_high_ns, uint32_t one_low_ns)` | bytes, each bit as a high and a low time |
| `int32_t wr_pulse_receive(int32_t channel, uint32_t* items, uint32_t max, uint32_t idle_ns, uint32_t timeout_ms)` | from the first edge until `idle_ns` without one: how many items |
| `int32_t wr_pulse_get(int32_t channel, uint32_t property)` | `WR_PULSE_RESOLUTION`, nanoseconds of one tick |
| `int32_t wr_ws2812_show(int32_t channel, const uint8_t* grb, uint32_t length)` | WS2812 LEDs: 3 bytes each, green, red, blue |
| `void wr_nec_encode(uint8_t address, uint8_t command, uint32_t items[WR_NEC_ITEMS])` | an NEC infrared frame, sent at `WR_NEC_CARRIER_HZ` |
| `int32_t wr_nec_decode(const uint32_t* items, uint32_t count, uint8_t* address, uint8_t* command)` | 0, or -1 when it is not one |

Item arrays must be 4-byte aligned.

### 1-Wire

Example: [`onewire.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/onewire.c).

| Call | |
|---|---|
| `int32_t wr_onewire_open(const char* bus, uint32_t bus_length, uint64_t rom, uint32_t flags)` | a device by its ROM code, or `WR_ONEWIRE_WHOLE_BUS`; flags 0; also `wr_onewire_open_cstr(bus, rom)` |
| `int32_t wr_onewire_transaction(int32_t device, const wr_onewire_op* ops, uint32_t count)` | up to 16 ops: `WR_ONEWIRE_WRITE`, `_READ`, `_WRITE_BITS`, `_READ_BITS`, `_POWER`, `_RESET` (whole bus) |
| `int32_t wr_onewire_search(const char* bus, uint32_t bus_length, wr_onewire_search_state* state, uint32_t flags)` | the next ROM code: 1, or 0 when there are no more; also `wr_onewire_search_cstr(bus, state, flags)` |
| `int32_t wr_onewire_write_read(int32_t device, const void* out, uint32_t out_length, void* in, uint32_t in_length)` | |
| `uint8_t wr_onewire_crc8(const void* data, uint32_t length)` | |
| `int32_t wr_ds18b20_convert(int32_t device)` | a DS18B20 temperature measurement, 750 ms |
| `int32_t wr_ds18b20_read(int32_t device, int32_t* millicelsius)` | its result in thousandths of a degree |

With a ROM code programs share the bus, and the kernel sends the reset and
match ROM before each transaction; with the whole bus the program sends
them itself (as Arduino's OneWire library does). `-WR_ENACK`: no device
answered.

### Counters

Example: [`counter.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/counter.c).

Pulse counters and quadrature encoders: the hardware counts, so no edge is
lost while the program is busy.

| Call | |
|---|---|
| `int32_t wr_counter_open(const char* name, uint32_t name_length, uint32_t mode, uint32_t filter_ns)` | also `wr_counter_open_cstr(name, mode, filter_ns)` |
| `int32_t wr_counter_read(int32_t counter, int32_t* count)` | a 32-bit count that wraps: subtract two reads for a distance |
| `int32_t wr_counter_set(int32_t counter, int32_t count)` | |
| `int32_t wr_counter_watch(int32_t counter, int32_t low, int32_t high)` | ready for `wr_wait_any` while the count is below `low` or above `high`; `INT32_MIN, INT32_MAX` stops |
| `int32_t wr_counter_get(int32_t counter, uint32_t property)` | `WR_COUNTER_KIND` (`_PULSE` or `_QUADRATURE`), `_MAX_HZ`, `_FILTER_NS` |

Modes: `WR_COUNTER_RISING`, `_FALLING`, `_BOTH` for a pulse counter;
`WR_COUNTER_X1`, `_X2`, `_X4` for an encoder. `filter_ns` is the shortest
pulse that counts (0: none).

### Analog outputs

Example: [`analog.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/analog.c).

| Call | |
|---|---|
| `int32_t wr_dac_open(const char* name, uint32_t name_length, uint32_t flags)` | flags 0; also `wr_dac_open_cstr(name)`; it starts at 0 |
| `int32_t wr_dac_write(int32_t output, uint32_t raw)` | up to `WR_DAC_MAX` |
| `int32_t wr_dac_write_mv(int32_t output, uint32_t mv)` | the nearest step, up to `WR_DAC_FULL_SCALE_MV` |
| `int32_t wr_dac_get(int32_t output, uint32_t property)` | `WR_DAC_RESOLUTION`, `_MAX`, `_FULL_SCALE_MV`, `_VALUE` |

### Program metadata

Each at most once, at file scope:

| Macro | |
|---|---|
| `WR_APP_NAME("Clock")` | the name shown for the program |
| `WR_APP_STACK_SIZE(4096)` | its interpreter stack in bytes, unless whoever starts it picks one |
| `WR_APP_ABI_VERSION()` | the ABI version it was written for |

A program that overflows its stack traps and ends alone; the board's tools
report the most a program used, so the size can be set from a measurement.

### When the device sleeps

A board may save everything, sleep deeply and go on where it stopped. To a
program this is a long pause between two instructions: the clock includes
the sleep, a timeout that fell due during it ends at once, handles, queues,
timers, children and open files are as they were, and devices are set up
again as the program left them. What happened during the sleep (edges,
key presses, serial bytes) is lost, except what woke the board.

### Errors

| Error | |
|---|---|
| `WR_EFAULT` | a pointer or range lies outside the program's memory |
| `WR_EINVAL` | an argument is invalid |
| `WR_EBADH` | not an open handle of the right kind |
| `WR_ENOMEM` | out of memory |
| `WR_ELIMIT` | too many handles, processes or arguments |
| `WR_ENOTFOUND` | no such file or name |
| `WR_ETIMEOUT` | the timeout ran out |
| `WR_EABORTED` | the wait was cancelled |
| `WR_EBUSY` | the wait ended because the program was paused; a mutex this program holds already |
| `WR_ENOTOWNER` | the mutex belongs to another program |
| `WR_EFULL` | the queue or semaphore is full |
| `WR_EEMPTY` | the queue is empty |
| `WR_EUNSUPPORTED` | not on this board, or a call newer than the kernel |
| `WR_ETOOLONG` | a string is too long |
| `WR_EBADPROGRAM` | the module cannot be loaded |
| `WR_EISDIR` | the path is a directory |
| `WR_ENOTDIR` | a path component is not a directory |
| `WR_EDEAD` | the process has already ended |
| `WR_EMISMATCH` | a named object exists with other parameters |
| `WR_ETRAPPED` | `wr_wait`: the child trapped |
| `WR_EKILLED` | `wr_wait`: the child was killed |
| `WR_EINUSE` | another program uses it |
| `WR_ENACK` | I2C: no device, or a byte was refused; 1-Wire: no device answered |
| `WR_EBUS` | the bus failed: lost arbitration, stuck lines |

## On a board

A board gives the kernel a clock, says where output goes, names its
devices, and runs the scheduler. These are the calls it uses; `os.h`
describes each, and [docs/porting.md](docs/porting.md) walks through
them.

| | |
|---|---|
| `os_init`, `os_shutdown` | start and stop |
| `os_clock_port_set`, `os_clock_poll` | the board's millisecond clock |
| `os_output_port_set` | where programs' output goes (a serial port, a log per program) |
| `os_fs_mount` | a file system at a path (`/sd`, `/apps`) |
| `os_page_store_set`, `os_page_store_add` | storage for memory larger than RAM (an SD card, SPI RAM, flash) |
| `os_task_create`, `os_task_spawn_path` | start a program from bytes or from a file |
| `os_schedule` | run the programs, a slice at a time |
| `os_get_next_wakeup_ms`, `os_system_save`, `os_system_restore` | deep sleep and waking where it stopped |
| `hw_gpio_add_pin`, `hw_i2c_add_bus`, `hw_display_add`, ... | the board's devices by the names programs ask for ([hw/docs/porting.md](hw/docs/porting.md)) |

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

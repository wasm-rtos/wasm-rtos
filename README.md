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
 * group with a bit set, an expired timer, an ended child, a watched pin that had an edge, an input
 * device with events, a serial port with bytes, a counter outside its window. Takes nothing. */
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

### Pins

Example: [`pins.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/pins.c).

Levels are as the program sees them: on a pin wired active-low, 1 still
means "on". Closing gives the pin back as an input.

```c
#define WR_GPIO_OUTPUT     0x01u  /* an output; without it an input */
#define WR_GPIO_PULL_UP    0x02u
#define WR_GPIO_PULL_DOWN  0x04u
#define WR_GPIO_OPEN_DRAIN 0x08u  /* outputs only */
#define WR_GPIO_ACTIVE_LOW 0x10u  /* the program's 1 is the pin's low */
#define WR_GPIO_INIT_HIGH  0x20u  /* an output starts at 1 */
#define WR_GPIO_RISING     0x01u  /* gpio-watch edges, as the program sees levels */
#define WR_GPIO_FALLING    0x02u

int32_t wr_gpio_open(const char* name, uint32_t name_length, uint32_t flags);
#define wr_gpio_open_cstr(name, flags) wr_gpio_open((name), wr_strlen(name), (flags))
int32_t wr_gpio_set(int32_t pin, uint32_t level);
int32_t wr_gpio_get(int32_t pin);                         /* 0 or 1, outputs too */
int32_t wr_gpio_set_mode(int32_t pin, uint32_t flags);    /* for pins that turn around */
int32_t wr_gpio_watch(int32_t pin, uint32_t edges);       /* then ready for wr_wait_any; 0 stops */
int32_t wr_gpio_events(int32_t pin);                      /* edges since the last call, and resets that */
```

### Displays

Example: [`display.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/display.c).

A program draws by rectangles, so it never needs a whole frame in memory.
The kernel does not convert pixels: write a format the display accepts, at
best its own.

```c
#define WR_DISPLAY_WIDTH      1u
#define WR_DISPLAY_HEIGHT     2u
#define WR_DISPLAY_SHAPE      3u  /* WR_DISPLAY_RECTANGLE or WR_DISPLAY_ROUND */
#define WR_DISPLAY_FORMAT     4u  /* the panel's own format, the fastest to write */
#define WR_DISPLAY_FORMATS    5u  /* WR_DISPLAY_FORMAT_BIT of every format display-write accepts */
#define WR_DISPLAY_DPI        6u  /* pixels per inch, 0 when unknown */
#define WR_DISPLAY_BRIGHTNESS 7u  /* 0-255; -WR_EUNSUPPORTED without brightness control */
#define WR_DISPLAY_RECTANGLE  0u
#define WR_DISPLAY_ROUND      1u  /* a circle inscribed in width x height */
#define WR_PIXEL_MONO1    1u      /* 1 bit a pixel, 1 = lit, rows of whole bytes, leftmost pixel in the top bit */
#define WR_PIXEL_RGB565   2u      /* uint16_t, red in the top 5 bits */
#define WR_PIXEL_XRGB8888 3u      /* uint32_t 0x00RRGGBB */
#define WR_DISPLAY_FORMAT_BIT(format) (1u << (format))

int32_t wr_display_open(const char* name, uint32_t name_length, uint32_t flags);   /* flags 0; "main" */
#define wr_display_open_cstr(name) wr_display_open((name), wr_strlen(name), 0)
int32_t wr_display_get(int32_t display, uint32_t property);
int32_t wr_display_write(int32_t display, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                         uint32_t format, const void* pixels, uint32_t length);   /* length: exactly its bytes */
int32_t wr_display_fill(int32_t display, uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                        uint32_t format, uint32_t color);
int32_t wr_display_flush(int32_t display);   /* what was written shows no later than this */
int32_t wr_display_set_brightness(int32_t display, uint32_t level);
```

### Input

Example: [`input.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/input.c).

Long presses and repeats come from the kernel with the board's timings,
so they feel the same in every program. Turns not read yet add up into one
event.

```c
#define WR_INPUT_KIND           1u  /* WR_INPUT_BUTTONS ... WR_INPUT_KEYBOARD */
#define WR_INPUT_WIDTH          2u  /* touch: x runs 0..width-1 */
#define WR_INPUT_HEIGHT         3u
#define WR_INPUT_STEPS_PER_TURN 4u  /* rotary: detents in a full turn, 0 when unknown */
#define WR_INPUT_BUTTONS  1u
#define WR_INPUT_ROTARY   2u
#define WR_INPUT_TOUCH    3u
#define WR_INPUT_KEYBOARD 4u

typedef struct wr_input_event   /* 16 bytes, little-endian */
{
    uint8_t type;      /* WR_EVENT_KEY ... WR_EVENT_DROPPED */
    uint8_t reserved;
    uint16_t code;     /* key: Linux key code; rotate: REL_* axis; touch: contact */
    int32_t value;     /* see the event types */
    uint16_t x;        /* touch position */
    uint16_t y;
    uint32_t time_ms;  /* kernel time, low 32 bits, when it happened */
} wr_input_event;

#define WR_EVENT_KEY     1u  /* value: WR_KEY_RELEASED, _PRESSED, _REPEATED or _LONG_PRESS */
#define WR_EVENT_ROTATE  2u  /* value: detents, positive clockwise */
#define WR_EVENT_TOUCH   3u  /* value: WR_TOUCH_UP, _DOWN or _MOVE; x, y */
#define WR_EVENT_TEXT    4u  /* value: a Unicode code point the keyboard typed */
#define WR_EVENT_DROPPED 5u  /* value: events lost before the ones that follow */
#define WR_KEY_RELEASED   0
#define WR_KEY_PRESSED    1
#define WR_KEY_REPEATED   2
#define WR_KEY_LONG_PRESS 3
#define WR_TOUCH_UP   0
#define WR_TOUCH_DOWN 1
#define WR_TOUCH_MOVE 2
/* Codes are the Linux input codes; the header names some: WR_KEY_ESC, _ENTER, _UP, _DOWN, _LEFT, _RIGHT,
 * _HOME, _POWER, _MENU, _BACK, _SELECT, WR_BTN_0, WR_REL_DIAL (a bezel), WR_REL_WHEEL, WR_REL_HWHEEL. */

int32_t wr_input_open(const char* name, uint32_t name_length, uint32_t flags);   /* flags 0 */
#define wr_input_open_cstr(name) wr_input_open((name), wr_strlen(name), 0)
int32_t wr_input_get(int32_t device, uint32_t property);
int32_t wr_input_read(int32_t device, wr_input_event* events, uint32_t max_events);   /* how many; 0: none */
```

### I2C

Example: [`i2c.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/i2c.c).

Programs share a bus, one program per address. Only the calling program
waits for a transaction.

```c
#define WR_I2C_WRITE 1u
#define WR_I2C_READ  2u
typedef struct wr_i2c_op   /* 12 bytes; a repeated start between a write and a read, a stop at the end */
{
    uint32_t kind;
    void* data;
    uint32_t length;
} wr_i2c_op;

int32_t wr_i2c_open(const char* bus, uint32_t bus_length, uint32_t address, uint32_t flags);   /* 7-bit; flags 0 */
#define wr_i2c_open_cstr(bus, address) wr_i2c_open((bus), wr_strlen(bus), (address), 0)
int32_t wr_i2c_transaction(int32_t device, const wr_i2c_op* ops, uint32_t count);   /* up to 16; none: anyone there? */
int32_t wr_i2c_write(int32_t device, const void* data, uint32_t length);
int32_t wr_i2c_read(int32_t device, void* data, uint32_t length);
int32_t wr_i2c_write_read(int32_t device, const void* out, uint32_t out_length, void* in, uint32_t in_length);
/* -WR_ENACK: no device, or a byte refused; -WR_EBUS; -WR_ETIMEOUT */
```

### SPI

Example: [`spi.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/spi.c).

With a chip select pin's name the kernel drives it and programs share the
bus; with `""` the program takes the whole bus and drives chip select
itself through [pins](#pins). Data/command and reset lines are pins.

```c
#define WR_SPI_WRITE    1u
#define WR_SPI_READ     2u   /* sends zeros */
#define WR_SPI_TRANSFER 3u   /* sends write and receives into read at once (may be the same buffer) */
#define WR_SPI_DELAY_US 4u   /* waits length microseconds, chip select held */
typedef struct wr_spi_op     /* 16 bytes */
{
    uint32_t kind;
    const void* write;
    void* read;
    uint32_t length;
} wr_spi_op;
#define WR_SPI_CPHA      0x01u
#define WR_SPI_CPOL      0x02u
#define WR_SPI_LSB_FIRST 0x04u
#define WR_SPI_MODE_0 0u
#define WR_SPI_MODE_1 WR_SPI_CPHA
#define WR_SPI_MODE_2 WR_SPI_CPOL
#define WR_SPI_MODE_3 (WR_SPI_CPOL | WR_SPI_CPHA)

int32_t wr_spi_open(const char* bus, uint32_t bus_length, const char* cs, uint32_t cs_length,
                    uint32_t mode, uint32_t frequency_hz);   /* 0 Hz, or above the bus's: its fastest */
#define wr_spi_open_cstr(bus, cs, mode, frequency_hz) \
    wr_spi_open((bus), wr_strlen(bus), (cs), wr_strlen(cs), (mode), (frequency_hz))
int32_t wr_spi_transaction(int32_t device, const wr_spi_op* ops, uint32_t count);   /* 1 to 16 */
int32_t wr_spi_write(int32_t device, const void* data, uint32_t length);
int32_t wr_spi_transfer(int32_t device, const void* out, void* in, uint32_t length);
```

### Analog inputs

Example: [`analog.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/analog.c).

Reading changes nothing, so programs share a channel.

```c
#define WR_ADC_RESOLUTION    1u  /* bits of a raw value */
#define WR_ADC_MAX           2u  /* the largest raw value */
#define WR_ADC_FULL_SCALE_MV 3u  /* the voltage of the largest raw value */

int32_t wr_adc_open(const char* name, uint32_t name_length, uint32_t flags);   /* flags 0 */
#define wr_adc_open_cstr(name) wr_adc_open((name), wr_strlen(name), 0)
int32_t wr_adc_read(int32_t channel);      /* raw */
int32_t wr_adc_read_mv(int32_t channel);   /* millivolts, calibrated where the board can */
int32_t wr_adc_get(int32_t channel, uint32_t property);
```

### PWM

Example: [`pwm.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/pwm.c).

```c
#define WR_PWM_DUTY_MAX   65535u  /* duty runs from 0 (off) to this (fully on) on every chip */
#define WR_PWM_ACTIVE_LOW 0x01u   /* pwm-open: "on" is the pin's low */
#define WR_PWM_FREQUENCY  1u      /* pwm-get: the frequency the hardware runs at */
#define WR_PWM_DUTY       2u      /* pwm-get: the duty last set */

int32_t wr_pwm_open(const char* name, uint32_t name_length, uint32_t frequency_hz, uint32_t flags);   /* starts off */
#define wr_pwm_open_cstr(name, frequency_hz, flags) wr_pwm_open((name), wr_strlen(name), (frequency_hz), (flags))
int32_t wr_pwm_set_duty(int32_t output, uint32_t duty);
int32_t wr_pwm_set_frequency(int32_t output, uint32_t frequency_hz);
int32_t wr_pwm_get(int32_t output, uint32_t property);
/* -WR_ELIMIT: no free channel */
```

### Serial ports

Example: [`uart.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/uart.c).

The port is ready for `wr_wait_any` while received bytes wait (the kernel
keeps 256; more are dropped and counted).

```c
/* uart-open format; 0 is 8 data bits, no parity, 1 stop bit. */
#define WR_UART_PARITY_EVEN  0x01u
#define WR_UART_PARITY_ODD   0x02u
#define WR_UART_STOP_2       0x04u
#define WR_UART_DATA_7       0x08u
#define WR_UART_FLOW_RTS_CTS 0x10u
#define WR_UART_BAUD      1u  /* uart-get: the speed the port runs at */
#define WR_UART_AVAILABLE 2u  /* received bytes waiting to be read */
#define WR_UART_ERRORS    3u  /* frame, parity and overrun errors and lost bytes since the last ask */

int32_t wr_uart_open(const char* name, uint32_t name_length, uint32_t baud, uint32_t format);
#define wr_uart_open_cstr(name, baud, format) wr_uart_open((name), wr_strlen(name), (baud), (format))
int32_t wr_uart_read(int32_t port, void* buffer, uint32_t max);          /* what has arrived; 0: nothing yet */
int32_t wr_uart_write(int32_t port, const void* data, uint32_t length);  /* what fits: how many */
int32_t wr_uart_wait_writable(int32_t port, uint32_t timeout_ms);        /* until there is room again */
int32_t wr_uart_write_all(int32_t port, const void* data, uint32_t length, uint32_t timeout_ms);
int32_t wr_uart_get(int32_t port, uint32_t property);
```

### Pulse trains

Example: [`pulse.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/pulse.c).

Addressable LEDs, infrared remotes, echo sensors: timing finer than a
program keeps, by hardware made for it. Item arrays must be 4-byte aligned.

```c
#define WR_PULSE_HIGH       0x80000000u   /* an item: the level, and nanoseconds in the low 31 bits */
#define WR_PULSE_TIME_MASK  0x7FFFFFFFu
#define WR_PULSE_RECEIVE    0x01u         /* pulse-open: capture; otherwise send */
#define WR_PULSE_IDLE_HIGH  0x02u         /* pulse-open: the level between trains */
#define WR_PULSE_RESOLUTION 1u            /* pulse-get: nanoseconds of one hardware tick */
#define WR_PULSE_ITEM(high, ns) ((uint32_t)((high) ? WR_PULSE_HIGH : 0u) | ((uint32_t)(ns) & WR_PULSE_TIME_MASK))

int32_t wr_pulse_open(const char* name, uint32_t name_length, uint32_t flags);
#define wr_pulse_open_cstr(name, flags) wr_pulse_open((name), wr_strlen(name), (flags))
int32_t wr_pulse_send(int32_t channel, const uint32_t* items, uint32_t count, uint32_t carrier_hz);
int32_t wr_pulse_send_bits(int32_t channel, const void* data, uint32_t length, uint32_t zero_high_ns,
                           uint32_t zero_low_ns, uint32_t one_high_ns, uint32_t one_low_ns);   /* MSB first */
int32_t wr_pulse_receive(int32_t channel, uint32_t* items, uint32_t max, uint32_t idle_ns,
                         uint32_t timeout_ms);   /* how many; -WR_ETIMEOUT when no edge comes */
int32_t wr_pulse_get(int32_t channel, uint32_t property);

/* WS2812 and alike: 3 bytes per LED in green, red, blue order. */
int32_t wr_ws2812_show(int32_t channel, const uint8_t* grb, uint32_t length);
/* Infrared, NEC: */
#define WR_NEC_ITEMS 67u
#define WR_NEC_CARRIER_HZ 38000u
void    wr_nec_encode(uint8_t address, uint8_t command, uint32_t items[WR_NEC_ITEMS]);
int32_t wr_nec_decode(const uint32_t* items, uint32_t count, uint8_t* address, uint8_t* command);   /* -1: not one */
```

### 1-Wire

Example: [`onewire.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/onewire.c).

With a ROM code programs share the bus and the kernel sends the reset and
match ROM before each transaction; with the whole bus the program sends
them itself (as Arduino's OneWire library does).

```c
#define WR_ONEWIRE_WRITE      1u   /* bytes, least significant bit first */
#define WR_ONEWIRE_READ       2u
#define WR_ONEWIRE_WRITE_BITS 3u   /* length single bits, packed least significant first */
#define WR_ONEWIRE_READ_BITS  4u
#define WR_ONEWIRE_POWER      5u   /* right after a write: a strong pull-up for length ms */
#define WR_ONEWIRE_RESET      6u   /* the whole bus only */
typedef struct wr_onewire_op       /* 12 bytes */
{
    uint32_t kind;
    void* data;
    uint32_t length;
} wr_onewire_op;
#define WR_ONEWIRE_WHOLE_BUS 0u    /* onewire-open rom: the whole bus, no other program on it */
#define WR_ONEWIRE_ALARM     0x01u /* onewire-search: only devices in alarm */
typedef struct wr_onewire_search_state   /* zero it to start; 16 bytes */
{
    uint64_t rom;          /* the ROM found last: family code in the low byte */
    uint32_t discrepancy;
    uint32_t done;
} wr_onewire_search_state;

int32_t wr_onewire_open(const char* bus, uint32_t bus_length, uint64_t rom, uint32_t flags);   /* flags 0 */
#define wr_onewire_open_cstr(bus, rom) wr_onewire_open((bus), wr_strlen(bus), (rom), 0)
int32_t wr_onewire_transaction(int32_t device, const wr_onewire_op* ops, uint32_t count);   /* up to 16 */
int32_t wr_onewire_search(const char* bus, uint32_t bus_length, wr_onewire_search_state* state,
                          uint32_t flags);   /* 1: found the next; 0: no more */
#define wr_onewire_search_cstr(bus, state, flags) wr_onewire_search((bus), wr_strlen(bus), (state), (flags))
int32_t wr_onewire_write_read(int32_t device, const void* out, uint32_t out_length, void* in, uint32_t in_length);
uint8_t wr_onewire_crc8(const void* data, uint32_t length);
/* -WR_ENACK: no device answered */

/* DS18B20 temperature sensors: */
#define WR_DS18B20_FAMILY 0x28u
int32_t wr_ds18b20_convert(int32_t device);                       /* a measurement, 750 ms */
int32_t wr_ds18b20_read(int32_t device, int32_t* millicelsius);   /* its result, thousandths of a degree */
```

### Counters

Example: [`counter.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/counter.c).

Pulse counters and quadrature encoders: the hardware counts, so no edge
is lost while the program is busy.

```c
#define WR_COUNTER_RISING  1u   /* counter-open modes: a pulse counter's edges */
#define WR_COUNTER_FALLING 2u
#define WR_COUNTER_BOTH    3u
#define WR_COUNTER_X1      4u   /* an encoder's steps per cycle of A and B */
#define WR_COUNTER_X2      5u
#define WR_COUNTER_X4      6u
#define WR_COUNTER_KIND      1u /* counter-get: WR_COUNTER_PULSE or WR_COUNTER_QUADRATURE */
#define WR_COUNTER_MAX_HZ    2u /* the fastest edges it counts, 0 when unknown */
#define WR_COUNTER_FILTER_NS 3u /* the glitch filter the hardware set */
#define WR_COUNTER_PULSE      1u
#define WR_COUNTER_QUADRATURE 2u

int32_t wr_counter_open(const char* name, uint32_t name_length, uint32_t mode, uint32_t filter_ns);
#define wr_counter_open_cstr(name, mode, filter_ns) wr_counter_open((name), wr_strlen(name), (mode), (filter_ns))
int32_t wr_counter_read(int32_t counter, int32_t* count);   /* 32 bits that wrap: subtract two reads */
int32_t wr_counter_set(int32_t counter, int32_t count);
int32_t wr_counter_watch(int32_t counter, int32_t low, int32_t high);   /* ready while below low or above high;
                                                                           INT32_MIN, INT32_MAX stops */
int32_t wr_counter_get(int32_t counter, uint32_t property);
```

### Analog outputs

Example: [`analog.c`](https://github.com/wasm-rtos/wasm-rtos-examples/blob/main/programs/analog.c).

One program per output; it starts at 0 and switches off when closed.

```c
#define WR_DAC_RESOLUTION    1u  /* bits of a raw value */
#define WR_DAC_MAX           2u  /* the largest raw value */
#define WR_DAC_FULL_SCALE_MV 3u  /* the voltage of the largest raw value */
#define WR_DAC_VALUE         4u  /* the raw value last written */

int32_t wr_dac_open(const char* name, uint32_t name_length, uint32_t flags);   /* flags 0 */
#define wr_dac_open_cstr(name) wr_dac_open((name), wr_strlen(name), 0)
int32_t wr_dac_write(int32_t output, uint32_t raw);   /* up to WR_DAC_MAX */
int32_t wr_dac_write_mv(int32_t output, uint32_t mv); /* the nearest step */
int32_t wr_dac_get(int32_t output, uint32_t property);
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

## On a board

A board gives the kernel a clock, says where programs' output goes,
mounts its files, names its devices and runs the scheduler. These are the
calls it uses; `os.h` describes each and holds the rest (statistics,
snapshots of single tasks, loaders), and [docs/porting.md](docs/porting.md)
walks through them.

```c
/* Start, and run the programs a slice at a time. */
OsStatus os_init(void);
void     os_shutdown(void);
OsStatus os_schedule(void);   /* OS_STATUS_NO_READY_TASKS: nothing to run now */

/* The board's millisecond clock; arm_wakeup and cancel_wakeup may be NULL (both or neither). */
typedef uint32_t (*OsClockNowMsFunction)(void* context);
typedef void (*OsClockArmWakeupFunction)(void* context, uint32_t delay_ms);
typedef void (*OsClockCancelWakeupFunction)(void* context);
typedef struct OsClockPort
{
    OsClockNowMsFunction now_ms;
    OsClockArmWakeupFunction arm_wakeup;
    OsClockCancelWakeupFunction cancel_wakeup;
    void* context;
} OsClockPort;
OsStatus os_clock_port_set(const OsClockPort* port);
OsStatus os_clock_poll(void);           /* the clock moved: due timers and wakeups */
void     os_tick(uint32_t milliseconds);   /* or drive time yourself */

/* Where programs' output goes: write gets the task that wrote, so a board can keep a log per program. */
typedef struct OsOutputPort
{
    void* context;
    void (*write)(void* context, uint32_t task_id, uint32_t fd, const void* data, uint32_t size);
} OsOutputPort;
OsStatus os_output_port_set(const OsOutputPort* port);

/* Files, read-only, at a path (fs.h): a driver of your own, or a tar image served in place. */
OsStatus os_fs_mount(const char* path, const OsFsDriver* driver, void* context);
OsStatus os_fs_tar_init(OsFsTar* tar, const uint8_t* image, uint32_t size);
extern const OsFsDriver os_fs_tar_driver;

/* Programs: from bytes (flash, RAM) or from a file; NULL argv with argc 0, stack_size 0: the program's own. */
OsStatus os_task_create(OsTaskHandle* out_task, uint8_t* wasm_bytes, uint32_t wasm_size,
                        const char* entry_function_name, const char* task_name, uint32_t stack_size,
                        uint32_t priority);   /* entry "_start" for WASI programs */
OsStatus os_task_spawn_path(OsTaskHandle* out_task, const char* path, const char* const* argv, uint32_t argc,
                            uint32_t priority, uint32_t stack_size);
OsStatus    os_task_delete(OsTaskHandle task);
OsTaskState os_task_get_state(OsTaskHandle task);   /* OS_TASK_DEAD once it has ended */
uint32_t    os_task_get_exit_code(OsTaskHandle task);
/* priority: OS_TASK_PRIORITY_IDLE 0, _LOW 1, _NORMAL 5, _HIGH 10, _REALTIME 20 */

/* Memory larger than RAM: slots of a frame each on an SD card, SPI RAM or flash; ram_frames kept in RAM. */
typedef struct OsPageStore
{
    void* context;
    uint32_t slots;
    uint32_t ram_frames;
    OsStatus (*write)(void* context, uint32_t slot, const void* frame);
    OsStatus (*read)(void* context, uint32_t slot, void* frame);
    OsStatus (*read_start)(void* context, uint32_t slot, void* frame);          /* optional: in the background */
    OsStatus (*finish)(void* context, uint32_t slot);
    OsStatus (*write_start)(void* context, uint32_t slot, const void* frame);
    void* ram;                                                                 /* optional: a region for frames */
    void (*drop)(void* context, uint32_t slot);                                /* optional */
} OsPageStore;
OsStatus os_page_store_set(const OsPageStore* store);                     /* the first, with the RAM budget */
OsStatus os_page_store_add(const OsPageStore* store, uint32_t priority);  /* more, the highest first */
void     os_page_read_done(uint32_t slot, OsStatus status);               /* a read_start ended */
void     os_page_write_done(uint32_t slot, OsStatus status);              /* a write_start ended */

/* Deep sleep: save everything when there is nothing to do for long, restore at start. */
uint32_t os_get_next_wakeup_ms(void);   /* OS_WAIT_FOREVER: only a pin will wake it */
typedef OsStatus (*OsSnapshotWrite)(void* context, const void* data, uint32_t size);
typedef OsStatus (*OsSnapshotRead)(void* context, void* data, uint32_t size);
typedef OsStatus (*OsModuleFind)(void* context, const char* task_name, const uint8_t** out_bytes,
                                 uint32_t* out_size);   /* the bytes a task was made from */
OsStatus os_system_save(OsSnapshotWrite write, void* context);
OsStatus os_system_restore(OsSnapshotRead read, void* context, OsModuleFind find, void* find_context,
                           uint32_t slept_ms);
```

Devices join by the names programs ask for, through the device library's
ports (`hw.h`; every kind, its call and its limits are in
[hw/README.md](hw/README.md#devices) and [hw/docs/porting.md](hw/docs/porting.md)).
Pins, for one:

```c
typedef struct HwGpioPort
{
    void* context;
    HwStatus (*configure)(void* context, uint32_t pin, uint32_t flags);
    HwStatus (*write)(void* context, uint32_t pin, uint8_t level);
    HwStatus (*read)(void* context, uint32_t pin, uint8_t* out_level);
} HwGpioPort;
HwStatus hw_gpio_port_set(const HwGpioPort* port);
HwStatus hw_gpio_add_pin(const char* name, uint32_t pin, uint32_t capabilities, uint32_t options);
/* capabilities: HW_GPIO_CAN_INPUT, _OUTPUT, _PULL_UP, _PULL_DOWN, _OPEN_DRAIN, _EDGES, _PWM, _PULSE */
void     hw_gpio_edge(uint32_t pin, uint32_t edges);   /* from its interrupt: HW_GPIO_EDGE_RISING, _FALLING */
```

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

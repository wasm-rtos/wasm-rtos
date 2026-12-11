# Rules of wasm-rtos

The one place for the rules of every repository of wasm-rtos: the engine
(wasm-rtos-vm), the devices (wasm-rtos-hw), the kernel (wasm-rtos),
dylink.0 (wasm-rtos-dylink), the Arduino core (wasm-rtos-libraries), the
tests, the examples and the site. For people and for agents alike.
`docs/decisions.md` in each repository says why something was built and
what it measured; the rules are only here. A new rule is added here, not
in a decision or a README.

## 1. What the project is

- **One `.wasm`, the same everywhere.** A program is built once and the
  same file runs on an ESP32, a Black Pill, an Uno, a computer and the
  browser. No per-board build of a program.
- **The interpreter counts fuel itself**: any compiler's `.wasm` is
  metered the same on every device, with no tool run on a computer first.
- **Programs are isolated**: memory in frames that move to a store and
  back (paging, swap to the device one chooses); a program that fails or
  runs out of memory does not take the system down.
- **Programs run in place**, from flash or an SD card, without a copy.
- **Short of RAM, the system steps down, never kills**: memory in one
  block, then in frames, then compressed, then in slower stores, and only
  then the one asking is refused; no overcommit, and a running program is
  never ended for memory another asks for.
- **A system is a list of parts**, native or `.wasm`; what no list names is
  not linked.
- **Judge a change by these first.** A small board short of RAM is solved
  by a page store (the same file), not by rebuilding the program.

## 2. Code

### Plain, standard C

- **The code is C11** (`-std=c11` in every build), and any C11 compiler
  builds it.
- **Ask the compiler what it can do, never its name.** What a compiler
  adds (a builtin, an attribute) is asked for in one place of a brick's
  config (`__has_builtin`, `__has_attribute`) and has a plain C fallback.
  Only computed goto still depends on the GNU C dialect (`__GNUC__`), as no
  test can ask for it; a `switch` elsewhere.
- **Standard C where it says the same thing**: `memcpy`, not a builtin; a
  function a header gives every file is `static inline`; a compile-time
  check is `_Static_assert`.
- **POSIX only in tools** that need it, which define `_POSIX_C_SOURCE`
  themselves; never in the bricks.

### No platform, no board

- **No platform's name in the sources**: no `__AVR__`, `__XTENSA__`,
  `ESP_PLATFORM` or the like, and no section, attribute, padding,
  alignment or link order for one board or one flash cache. (Existing
  ones are removed one by one, each proven to cost nothing.)
- **The user chooses**: what a chip needs (code in fast RAM, reading flash,
  turning interrupts off) is a role the code names (`WM_HOT`, `WM_IMM`),
  empty by default, that the user defines; or the user places a function
  with the linker. The library never chooses for a platform.
- **Boards' sets are the user's**, not presets in the libraries.
- **Speed is won by less work**, never by moving code to faster memory on
  one board: that hides the cause and proves nothing for the others.
- **No tuning of code layout per processor**: no handler aligned or laid
  out by hand for one toolchain; it moves again with the next change.

### Bricks and parts

- **Each brick (vm, hw, kernel, dylink) holds what is its own** and is
  built and tested alone. The engine runs without the kernel (an Uno);
  the devices without the kernel (a host of one's own).
- **A brick reads only its own switches**; another brick's values come
  through its API (`wm_frame_size()`), never its macros.
- **One thing, one mechanism.** What several bricks need (memory, errors,
  time, saving state, what a brick asks of its host) is made once, in the
  lowest brick they all use, and every brick uses that; no brick keeps a
  variant of its own. When a second brick needs what one brick has, it
  moves down and both use it. Two mechanisms stay only where the things
  really differ, and the reason is written in a decision.
- **A lower brick knows nothing of an upper one**: no names, codes or
  concepts of the kernel in the engine or the devices.
- **What can be added or left out is a part**: a constant structure whose
  first field is its kind, a list of pointers to them; no macros to build
  entries, no `*_add()` calls. Not listed means not linked: 0 bytes.
- **Rule for part or setting**: what code reaches through one pointer on a
  cold path (loading, a trap, a miss, attaching) is a part; what sits in
  the instruction loop is a setting.
- **Parts can come at run time** (`wm_part_attach`) and can be `.wasm`:
  a `.wasm` part costs no firmware.
- **Layers keep pointers to parts, not copies**; a part lives while
  attached. When what a part guarantees changes (how long it lives), how
  the layers store it is revisited in the same step.
- **Typed structures over APIs built by macros.**
- **Policy belongs to the host**, the engine asks (how much a program may
  have).

### Settings

- **A setting is named by what it does**, with one default for everyone,
  and its README line says what it gives and costs.
- **All on by default**: the full standard WebAssembly; a small build
  turns things off itself.
- **`#if X`, not `#ifdef X`**, values 0 or 1; checks that settings agree
  (`#error`) at the end of the config file.
- **Each brick has one config file** with every switch it has.

### Where code lives

- **A function lives in the file of its topic**; one in another topic's
  file is a layout bug, moved word for word, with the file's opening, the
  shared header's sections and the map updated.
- **Each file opens by saying what it holds** (and the format of what it
  works on).
- **Do not split functions**: code that serves one function stays inside
  it with a short comment per step; a piece becomes a function only when
  used from two places or when it belongs to another topic.
- **`#if` out of the middle of logic** where a value can do it
  (`if (WM_X)`).

### Hot code

- **The loop in place is the reference**: its cases, one per instruction,
  are what a person reads to learn an instruction. Faster paths may be
  clever; `fuzz_diff` keeps them doing what the cases do.
- **Functions where the compiler makes the same code**: `static inline`
  is checked by types and reads as C; macros only where C has nothing
  else (labels, `goto`, a list), one level of them.
- **Every trick has a name and one place**: a macro or function, a
  comment saying why, the decision it comes from.
- **One description, many uses**: what can be made from the list of
  instructions (`wm_ops.def`, `wm_defs.def`) is made from it.

### Less, clear, fast, small

- **Less code, clear code, more speed, less memory**, all four.
- **Elegant means the idiom the code already has**, extended; not a new
  mechanism. Prefer deleting code.
- **Before a workaround, find the mechanism meant to solve it** and why it
  did not apply; a workaround is called one.
- **Before a new design, read the decisions**: the question may be
  settled already.
- **A better design wins over keeping the API**: propose it and make it,
  every host and repository moved with it.
- **Gains are made in the code, not by compiler flags.** A gain in size
  or speed is a change to the code, measured with the flags a board
  already builds with; a flag (`-flto`, `-mcall-prologues`, another `-O`)
  is the user's choice in their set, never counted as the library's gain
  nor needed for its budgets.

## 3. Standards

- **Standard parts stay standard**: WebAssembly, WASI, the C standard,
  the dynamic-linking conventions (`dylink.0`). A standard runtime must
  still load the same `.wasm`.
- **Our own additions only when really needed**, in our custom section
  (`wasm-rtos.app`) that others skip; a program without them still works
  through the standard path.
- **Only practices proven in industry and in the literature of operating
  systems.**
- **No edits to third-party libraries**, not even upstream: gains come
  from our layers (engine, kernel, ports, our Arduino core).

## 4. Changing code

- **Only real gains**: a change is worth making when it is faster beyond
  the noise, smaller at the same speed, or less and clearer code. No
  micro-optimization inside the noise, and no chasing a percent or two
  that register allocation or layout move by themselves.
- **No-lose first**: a redesign is discussed once, thoroughly; then only
  changes that cost nobody are made. A change that saves memory for one
  system but costs cycles or bytes for another waits.
- **Proof of "no loss"**: the same machine code (objects compared byte for
  byte across the compilers: clang; GCC for Xtensa, ARM, RISC-V, AVR), or
  measurements on the computer, a Black Pill and an ESP32.
- **The paths of swap, the scheduler, page waits and saving the system**
  change only for a real gain, each change argued line by line; never a
  few lines of cosmetics.
- **Experiments on copies**, never in a repository's files.
- **Measure, do not guess**: a cause or a cost is stated after measuring
  the thing itself, not a leftover of another test.
- **A rejected idea is written down**: what was tried, its numbers and
  why it lost go into that repository's `docs/experiments.md` (started
  when a repository has none), so nobody tries it again without knowing.

## 5. Measuring

- **Measurements are written down**, board by board: each decision's
  "Measured", and the CHANGELOG.
- **ESP32 numbers in the normal mode**, code from flash through its
  cache. Layout alone moves a result there (CoreMark ±4%, a queue test
  several times over): one ESP32 build against another is a result only
  over several layouts, or confirmed on a Black Pill and the computer.
- **Speed in CI by counts**, not time: machine instructions per
  WebAssembly instruction against the pull request's base; over 2% worse
  fails unless the pull request has the label `slower-ok`.
- **A board's result is fresh**: no compiler error in the log, the
  firmware's time is now, a string only the new code has. A failed build
  leaves the old firmware printing its old results.

## 6. Tests

- **The spec suite, the fuzzers and the boards' checks** run on every
  change; every bug found by fuzzing keeps its input in the regressions.
- **Each rule a test checks is broken on purpose once**: the test must
  fail.
- **Standard C alone is built and tested** (no builtin, attribute or
  computed goto).

## 7. Documentation

- **A README is that brick's user API**, as C: the types, constants,
  structures and calls a user of that layer needs, a short comment where
  it says more than the name. Never internal functions.
- **Every example is in wasm-rtos-examples**; each topic of a README links
  to its example instead of showing code.
- **Every declaration in a README is checked against the header.**
- **Each thing in its own repository**: devices only in hw, the kernel
  only in wasm-rtos, the engine only in vm.
- **No other project named** as the source of an idea or a comparison in
  the repositories (docs, comments, commits, pull requests); standards
  the project follows are not sources. Existing mentions are changed only
  when the user says so.
- **Decisions** say what was decided, why, what was considered, what was
  measured; never a rule.
- **Code, comments, commits and pull requests in English.**

## 8. Git and the order of work

- **Nothing is committed, pushed or merged without the user's word.**
- **A merge goes in order**: vm and hw, then dylink, then the kernel, then
  tests and examples; each pull request merged once its CI is green.
- **Submodules follow at once**: after a merge, every repository whose
  submodule points at what moved is moved to the new `main` in the same
  order, through a pull request; merged branches are deleted.

## 9. Working with the user

- **Say why a mechanism is needed first** (what cannot work without it),
  then the options, with a recommendation.
- **Name who uses a practice** when proposing it, in the conversation.
- **Ask before what cannot be undone** or is seen outside: deleting,
  pushing, merging, publishing.

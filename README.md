# LuaX: A Lua to C++ Transpiler

LuaX is a transpiler that converts Lua 5.4 source code into C++20, allowing you to compile Lua scripts into standalone native executables. It bridges the gap between Lua's dynamic flexibility and C++'s performance and portability.
* It is also an experiment in vibe-coding. The vast majority of the code is written *solely* by AI.

## Milestones

### M2 in progress · December 29, 2026

**M2 recorded lower median execution times than Lua 5.4.6 in all 29
measured runtime cases** on the test machine. The narrowest lead was
about 2% on `pairs`. Calls and closures still took longer than in M1.

On x86-64, table headers shrank from 112 to 80 bytes. Objects
now share a metamethod cache through their metatable, and the cycle
collector no longer copies the entire graph of references.

Compared with M1 on the same source tree, peak memory fell by **34%**
in both self-transpilation modes. The following medians cover 15 runs
from startup to exit, excluding C++ compilation.

| Self-transpilation | M2 wall time | Lua 5.4.6 wall time | M2 peak RSS | Lua 5.4.6 peak RSS |
|---|---:|---:|---:|---:|
| Raw C++ | 130.21 ms | 152.19 ms | 25.5 MiB | 25.4 MiB |
| Formatted C++ | 145.70 ms | 179.10 ms | 26.9 MiB | 27.1 MiB |

Peak RSS for 120,000 instances sharing a metatable fell from 42.0 to
17.2 MiB. Lua 5.4 used 15.0 MiB. See the [timings and remaining gaps](profile.md#smaller-tables-and-faster-lookups-2026-12-29)
or [repeat the benchmark](benchmarks/README.md#shared-metatables).

**Rebuild generated C++ programs with their matching runtime.** The
internal table and string layouts changed. Keep each executable beside
the `liblua5.4.so.0` from its build.

### M1 achieved · December 28, 2026

**Compiled LuaX translated its own source faster than Lua 5.4.6 in both
output modes.** Both engines produced byte-identical files within each mode.

| Self-transpilation | Compiled LuaX | Lua 5.4.6 | Time saved |
|---|---:|---:|---:|
| Raw C++ (`-t -r`) | **149.44 ms** | 152.03 ms | 1.7% |
| Formatted C++ (`-t`) | **162.80 ms** | 179.13 ms | 9.1% |

These are median wall times over 15 runs on an AMD Ryzen 9 8940HX running
Ubuntu 24.04. Timing covers startup through process exit, including file
writes. C++ compilation is excluded. The raw lead was small. In a separate check, LuaX finished
first in 10 of 13 raw runs and all 13 formatted runs.

The M1 changes to generic loops and nested function calls eliminated
892,850 retain/release pairs per raw run. These optimizations apply to
compiled Lua programs generally. See the [performance record](profile.md#generic-iteration-and-nested-helpers-2026-12-28)
or [run the comparison](benchmarks/README.md#self-transpilation).

## Features

*   **Lua 5.4 Support**: Supports a wide range of Lua 5.4 syntax and semantics.
*   **Standard Library**: Includes implementations for most Lua standard libraries:
	*   `math`: Full support (trigonometry, random, etc.).
	*   `string`: Pattern matching, formatting, and manipulation.
	*   `table`: Sorting, packing/unpacking, and manipulation.
	*   `io`: File I/O, `popen`, `tmpfile`, `lines`, and more.
	*   `os`: System interaction, date/time, and execution.
	*   `utf8`: UTF-8 string support.
	*   `coroutine`: On Linux, generated C++20 state machines suspend without
	    worker threads. Other platforms temporarily retain the thread backend
	    until the state-machine runtime is validated there. The removed
	    `coroutine.create_parallel`/`coroutine.await` extension remains deferred
	    for a later, stability-focused design.
	*   `package`: Static Lua dependencies plus Linux Lua 5.4 C-module
	    loading through `package.loadlib`, C searchers, and `package.loaded`.
*   **C++ Integration**: Generates readable C++ code that uses a custom runtime library (`LuaValue`, `LuaObject`) to emulate Lua's dynamic typing.
	*	Because the emitted code is C++, it can be much easier to integrate your own custom libraries into this version of Lua.
	*   Existing `LuaValueVector` callback signatures remain supported. The name now aliases `LuaSmallResults`, with four inline result slots and pooled overflow storage.
	*   `LuaCallable::start`, `LuaCallContext`, `LuaTask`, and `lua_call_async` provide the resumable call surface; callbacks that only implement synchronous `call(...)` continue to work through the default adapter.
	*   As in Lua 5.4, a legacy synchronous callback cannot yield across its C++
	    boundary. Resumable callbacks must use the continuation-aware
	    `LuaCallable::start(...)` interface.
*   **Standalone Executables**: Compiles your Lua scripts directly into native
    binaries. Generated projects reuse a configuration-keyed
    `.luax-cache/libluax_runtime` build instead of recompiling the runtime for
    every program. `--static-runtime` links that runtime into the executable
    while retaining the adjacent Lua 5.4 module shim.
*   **Lua 5.4 C Modules (Linux)**: Generated executables ship a versioned
    `liblua5.4.so.0` beside the executable and use an `$ORIGIN` runtime path.
    Existing modules linked against the system Lua 5.4 ABI can load unchanged;
    `lua.h`, `lauxlib.h`, `lualib.h`, `lua.hpp`, CMake install rules, and
    pkg-config metadata are provided for modules rebuilt against LuaX.
*   **Managed Memory**: Intrusive reference counting immediately reclaims
    acyclic objects, while deferred trial deletion collects unreachable cycles
    involving tables, metatables, closures, userdata, and suspended coroutine
    frames. Small tables store their first field inline and promote to an
    open-addressed map after eight fields or on hash iteration. Instances
    share one lazy metamethod cache per metatable. A single-owner slab
    allocator uses 64 KiB pages for tables, strings, callables, closure
    environments, userdata, result spills, coroutine objects and frames, and C
    API states. Oversized, over-aligned, shutdown-time, and foreign-thread
    allocations use a self-describing global fallback.

## Prerequisites

*   **Lua 5.4**: Required to run the transpiler script (`src/luax.lua`).
*   **C++ Compiler**: A C++20 compliant compiler (e.g., `clang++`, `g++`).
*   **CMake**: For the build process.

## Quick Start

### Building and Running a Lua Script

To transpile and compile a Lua script (e.g., `tests/main.lua`):

```bash
# Standard compilation
lua5.4 src/luax.lua tests/main.lua -o build/my_program -b build -k
```

This command will:
1.  **Transpile** `tests/main.lua` and its dependencies into C++ source files within the `build/` directory.
2.  **Compile** the generated C++ code alongside the LuaX runtime library.
3.  **Produce** an executable named `build/my_program`.
4.  **Preserve** the intermediate C++ files (due to the `-k` or `--keep` flag).

**Available Options:**
*   `-o, --output`: Set the path/name of the resulting executable.
*   `-b, --build-dir`: Specify where intermediate files are stored (default is `build`).
*   `-k, --keep`: Preserve the generated C++ code after compilation.
*   `-t, --translate-only`: Generate C++ source files but skip the compilation/binary step.
*   `-r, --raw` skips formatting the generated C++ files.
*   `-O, --opt-level <0|2|3>`: Select the generated C++ optimization level (default is `3`).
*   `--lto`: Enable link-time optimization for the generated target.
*   `--native`: Enable architecture-specific tuning with `-march=native`.
*   `--alloc-stats`: Emit opt-in object, size-class, and slab-page allocation
    counters at process exit.
*   `--sanitize`: Build the generated program and cached runtime with
    AddressSanitizer and UndefinedBehaviorSanitizer.
*   `--static-runtime`: Link the cached `libluax_runtime.a` into the executable
    while keeping `liblua5.4.so.0` beside it for binary C modules.

Then, simply run the executable:

```bash
./build/my_program
```

### Examples

Check out the `tests/` directory for sample scripts:
*   `tests/main.lua`: General feature test.
*   `tests/test_io_missing.lua`: Tests for IO functions (`popen`, `tmpfile`, etc.).
*   `tests/test_coroutines.lua`: Tests for coroutine functionality.

## Architecture

LuaX works by traversing the Lua AST (Abstract Syntax Tree) and generating equivalent C++ code.
*   **`src/luax.lua`**: The main entry point and build orchestrator.
*   **`src/translator.lua`**: Parses Lua code into an AST.
*   **`src/cpp_translator.lua`**: Converts the AST into C++ code.
*   **`lib/`**: Contains the C++ runtime library (`LuaValue`, `LuaObject`, `LuaCoroutine`, etc.) and standard library implementations (`math.cpp`, `io.cpp`, etc.).

## Limitations

*   **`debug` Library**: Not implemented.
*   **Runtime Lua Chunks**: `load`, `loadfile`, `dofile`, bytecode loading, and
    bytecode dumping are unsupported because LuaX is ahead-of-time compiled.
    These C API entry points return documented errors instead of pretending to
    accept input. `require` supports translated Lua dependencies and Linux C
    modules.
*   **C API Scope**: The core Lua 5.4 module API, continuations, userdata
    finalization, registry references, and auxlib buffers are supported. Deep
    debug-hook fidelity and resuming threads created directly with
    `lua_newthread` are outside the first compatibility release and return
    neutral values or explicit errors.
*   **Thread Ownership**: A `lua_State` is owned by the thread that creates it
    for its lifetime. Concurrent or foreign-thread C API use is rejected.
*   **Garbage Collection**: Cycle collection is incremental and
    allocation-threshold driven, with `collectgarbage("collect")` available for
    a full pass. It is deliberately a hybrid collector rather than a complete
    tracing-GC replacement.
*   **Table capacity** is limited to 2,147,483,647 slots in the contiguous
    array part. Larger sparse integer keys can still use the hash part.
*   **Performance varies by workload.** See the [M2 measurements](profile.md#smaller-tables-and-faster-lookups-2026-12-29)
    for timing and peak memory comparisons with Lua 5.4.

### Build System Philosophy

LuaX uses two complementary build approaches:

1. **For Development** (CMake): The root `CMakeLists.txt` builds
   `libluax_runtime.a`, the versioned Lua 5.4 compatibility shim, and
   installable pkg-config metadata. Allocation telemetry, sanitizers, native
   tuning, and LTO are configuration options.

2. **For User Programs** (Generated CMake): The transpiler (`src/luax.lua`)
   generates a CMake project containing only translated sources. It builds the
   matching runtime configuration once under `.luax-cache/`, reuses it for
   later programs, includes only standard-library headers actually referenced
   by the translation, and installs an `$ORIGIN` Lua 5.4 shim beside the result.

This separation ensures that:
- Users can transpile Lua programs from anywhere without setup
- Developers get full IDE support when working on the runtime

## License

[Apache 2.0](LICENSE)

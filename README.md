# LuaX: A Lua to C++ Transpiler

LuaX is a transpiler that converts Lua 5.4 source code into C++20, allowing you to compile Lua scripts into standalone native executables. It bridges the gap between Lua's dynamic flexibility and C++'s performance and portability.
* It is also an experiment in vibe-coding. The vast majority of the code is written *solely* by AI.

## Milestones
- M1: Self-compilation achieves identical, if not faster, performance running natively than interpreted (see [profile.md](./profile.md))
	- Note that the advantages aren't currently significant, but we plan to close the performance gap further.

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
*   **Standalone Executables**: Compiles your Lua scripts directly into native binaries.
*   **Lua 5.4 C Modules (Linux)**: Generated executables ship a versioned
    `liblua5.4.so.0` beside the executable and use an `$ORIGIN` runtime path.
    Existing modules linked against the system Lua 5.4 ABI can load unchanged;
    `lua.h`, `lauxlib.h`, `lualib.h`, `lua.hpp`, CMake install rules, and
    pkg-config metadata are provided for modules rebuilt against LuaX.
*   **Managed Memory**: Intrusive reference counting immediately reclaims
    acyclic objects, while deferred trial deletion collects unreachable cycles
    involving tables, metatables, closures, userdata, and suspended coroutine
    frames. Table properties use compact open-addressed storage, and metamethod
    cache storage is allocated only when a table has a metatable.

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
*   `-O, --opt-level <0|2|3>`: Select the generated C++ optimization level (default is `3`).
*   `--lto`: Enable link-time optimization for the generated target.
*   `--native`: Enable architecture-specific tuning with `-march=native`.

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
*   **Garbage Collection**: Cycle collection is incremental and
    allocation-threshold driven, with `collectgarbage("collect")` available for
    a full pass. It is deliberately a hybrid collector rather than a complete
    tracing-GC replacement.
*   **Speed**: Mostly faster depending on what you are trying to do, but there may be some edge cases where the transpiler/runtime just don't handle it well.

### Build System Philosophy

LuaX uses two complementary build approaches:

1. **For Development** (CMake): The root `CMakeLists.txt` builds the versioned
   Lua 5.4 compatibility runtime and generates installable pkg-config metadata.

2. **For User Programs** (Generated CMake): The transpiler (`src/luax.lua`)
   generates a CMake project containing translated sources and the compatible
   runtime library.

This separation ensures that:
- Users can transpile Lua programs from anywhere without setup
- Developers get full IDE support when working on the runtime

## License

[Apache 2.0](LICENSE)

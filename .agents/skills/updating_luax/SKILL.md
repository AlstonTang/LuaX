---
name: updating_luax
description: Use when changing, debugging, testing, or benchmarking LuaX, its Lua 5.4 to C++20 transpiler, generated programs, runtime, standard library, or C module support.
---

# Updating LuaX

Run commands from the repository root. Check `git status --short` and inspect the affected source and tests. Preserve unrelated edits. Use `lua5.4 src/luax.lua --help` for current flags.

## Choose the layer

| Task | Start here |
|---|---|
| CLI, dependencies, incremental generation, generated CMake | `src/luax.lua` |
| Lexing, parsing, AST structure | `src/tokenizer.lua`, `src/translator.lua`, `src/node.lua` |
| Type inference, closures, coroutine lowering, emitted C++ | `src/cpp_translator.lua` |
| Generated C++ formatting | `src/formatter.lua` |
| Values, calls, tables, memory and coroutines | `include/lua_value.hpp`, `include/lua_object.hpp`, runtime code in `lib/` |
| Standard library and Lua 5.4 C API | Library files under `include/` and `lib/`, `lib/lua_capi.cpp`, `tooling/lua54.map` |
| Runtime build and ABI | Root `CMakeLists.txt`, `pkgconfig/`, generated project settings in `src/luax.lua` |

For a general speed request, prioritize faster **compiled user programs**. Capture a baseline before editing. Inspect the generated C++ for a representative Lua workload, then trace the costly operations into code generation or the C++ runtime. Faster self-transpilation alone establishes only a compiler improvement.

## Build and inspect

Use Lua 5.4, a C++20 compiler, CMake, and Python 3 for the test tools. This checkout uses `/usr/lib/LuaX/` as its runtime root in `src/luax.lua`. Check generated include and library paths when comparing checkouts.

Run these commands in one Bash session for a clean self-build that preserves any existing `build/`. Recreate `work` after changing the generator. The incremental check can reuse stale C++ when only the compiler or formatting flags change.

```bash
mkdir -p .luax-cache/tmp
export TMPDIR="$PWD/.luax-cache/tmp"
work=$(mktemp -d "$TMPDIR/luax.XXXXXX")
compiler="$work/self/luax"
lua5.4 src/luax.lua -t src/luax.lua -b "$work/self" -o "$compiler"
cmake -S "$work/self" -B "$work/self"
cmake --build "$work/self" -j4
```

If `build/` is disposable, `./clean_compile_self.sh` deletes and recreates it. To use that build, keep the workspace setup above and set `compiler=./build/luax`.

Use the native compiler to generate itself and compile a focused fixture. Substitute the relevant test as needed.

```bash
"$compiler" -t src/luax.lua -b "$work/native" -o "$work/native/luax"
"$compiler" tests/test_runtime_fastpaths.lua -k -b "$work/fixture" -o "$work/fixture/program"
"$work/fixture/program"
```

- `-t` generates sources only. Add `-r` to inspect raw C++ or isolate formatting costs. Use a fresh directory for each mode.
- `-k` preserves intermediates. Without it, a successful compile removes the entire `-b` directory. Always specify a dedicated build directory, especially when running `./build/luax`.
- Root CMake builds the runtime. Generated CMake projects configure and build a shared configuration-specific runtime cache under `.luax-cache/`. Rerun configuration after runtime edits. Keep each executable beside its own `liblua5.4.so.0`, including with `--static-runtime`.
- Fix emitted code at its source. Compare a small failing program under Lua 5.4 and LuaX. Inspect generated calls, temporaries, and control flow before adding instrumentation. Keep logging out of hot loops.

## Verify the change

Add a regression case for the behavior being changed. For optimizations, exercise both the fast path and its fallback. Check evaluation order, multiple returns and nil padding, metamethod overrides, cache invalidation, and yields where relevant. Preserve ownership and GC roots across suspension.

Choose checks by scope. Run the supported suite and differential checks for broad runtime or code generation changes.

```bash
python3 tooling/run_test_suite.py --luax "$compiler" --match runtime_fastpaths
python3 tooling/run_test_suite.py --luax "$compiler"
python3 tooling/check_lua54_differential.py --luax "$compiler"
python3 tooling/check_determinism.py --luax "$compiler"
python3 tooling/check_codegen_modes.py
```

- The suite compiles `tests/test_*.lua` separately. It skips `test_parallel.lua` because the parallel coroutine extensions are deferred. Standalone C++ tests need separate runs. Check `git status` for new fixtures hidden by `.gitignore`.
- Determinism compares raw native and Lua-generated files. For formatter changes also compare formatted output and run `tests/test_formatter.lua`. The code generation mode check exercises synchronous and resumable output through Lua 5.4.
- For ownership and allocation changes, rerun the differential command separately with `--sanitize` and `--alloc-stats`. Use `./tooling/check_slab_allocator.sh` for allocator changes.
- Use `python3 tooling/check_runtime_cache.py` for cache and linking changes and `./tooling/check_capi_compat.sh` for Linux C module compatibility.
- The shell checks hardcode `/tmp`, and `io.tmpfile()` uses the platform C library. Setting `TMPDIR` may only help the compiler and Python tools. Report environment limits, test adaptations, and skipped checks explicitly.

## Measure performance fairly

Build baseline programs with the original headers and runtime before making changes. Preserve their executables and adjacent libraries in separate directories. An older compiler binary can still compile against the current checkout's headers and runtime.

```bash
python3 tooling/runtime_benchmarks.py --luax "$compiler" --quick --runs 1 --warmups 0
python3 tooling/runtime_benchmarks.py --luax "$compiler" --compare-lua lua5.4 --check --output "$work/results.json"
```

- Use quick mode for smoke tests only. The full run defaults to one warm-up and seven measured runs. Match hardware, compiler flags, inputs, seeds and loop counts. Keep other builds idle during timing.
- `--compare-lua` verifies numeric checksums against the interpreter. In `interpreted_groups`, `luax_speedup` is interpreter median CPU time divided by compiled median CPU time. Values above 1 favor LuaX.
- `--check` applies the regression threshold in `benchmarks/runtime_baseline.json` to the comparable non-coroutine groups. `--reference-luax PATH` switches that gate to a live comparison. Verify runtime isolation before relying on it. See `benchmarks/README.md` for details.
- Report representative medians, regressions, and the comparison baseline. Include targeted measurements for changes outside the standard workloads. Separate execution time from startup, transpilation, and compilation. Leave historical baselines intact unless explicitly updating them.

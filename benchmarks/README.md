# LuaX modernization benchmarks

This directory contains the versioned performance baseline used by the runtime
modernization work packages. The baseline values were recorded on the platform
documented in `runtime_baseline.json`; compare commits on the same machine, power
profile, compiler, and build settings.

## Self-transpilation

On December 28, 2026, compiled LuaX reached [milestone M1](../README.md#milestones).
It translated its own sources in less time than Lua 5.4.6 in both raw and
formatted mode. The [performance record](../profile.md#generic-iteration-and-nested-helpers-2026-12-28)
reports the 15-run comparison and a separate 13-run stage profile.
The [M2 comparison](../profile.md#smaller-tables-and-faster-lookups-2026-12-29)
also measures peak resident memory against a preserved M1 build.

To repeat the stage profile, run the following from the repository root
on Linux with Python 3.9+, GNU `stdbuf` and the usual LuaX build tools.
Install GNU `time` at `/usr/bin/time` to include peak memory use.
The `lua5.4` command builds a fresh native compiler before timing starts.
Leave other builds idle during profiling.

```bash
mkdir -p .luax-cache/tmp
export TMPDIR="$PWD/.luax-cache/tmp"
work=$(mktemp -d "$TMPDIR/self.XXXXXX")
lua5.4 src/luax.lua -k src/luax.lua -b "$work/self" -o "$work/luax"
python3 tooling/profile_self.py --luax "$work/luax" --warmups 2 --runs 13 > "$work/profile.json"
grep -E '"(raw|formatted|lua|native|median_wall_ms)"' "$work/profile.json"
```

The profiler rotates engine and mode order, starts each translation in a
fresh directory, and checks that both engines produce byte-identical files
within each mode. Formatted runs use `-t`. Raw runs add `-r` to skip the
C++ formatter. Compare `median_wall_ms` for the full process, including
startup, writes and exit. Use `median_cpu_ms` to investigate individual
stages. The profiler line-buffers output to measure the time from the
completion message to exit, so its medians can differ from the 15-run
wall-time comparison.

## Runtime benchmarks

The benchmark driver covers fixed/dynamic calls, tables, methods, metatables,
mixed runtime work, coroutine creation, resume/yield round trips, nested
coroutines, closures, multi-result calls, allocation-heavy work, maximum RSS,
generated source size, and build time. Every timed workload emits and verifies an
observable checksum. Seven measured runs and one warm-up are used by default.

```sh
python3 tooling/runtime_benchmarks.py --luax ./build/luax
python3 tooling/runtime_benchmarks.py --luax ./build/luax --check
python3 tooling/runtime_benchmarks.py --luax ./build/luax --compare-lua lua5.4
python3 tooling/runtime_benchmarks.py --luax ./build/luax --reference-luax /path/to/previous/luax --check
python3 tooling/runtime_benchmarks.py --luax ./build/luax --quick --runs 1 --warmups 0
```

`--compare-lua` runs each fixture with the same loop count, seed, and mode
under Lua 5.4 and checks that its checksum matches LuaX. The
`interpreted_groups` section reports the ratio of interpreted to compiled
median CPU time as `luax_speedup`. Values above 1 favor LuaX. These timings
exclude compilation and process startup.

`--check` fails when the geometric mean of comparable non-coroutine runtime
groups is more than 5% slower than `runtime_baseline.json`. Coroutine timing is
reported separately because package 3 has its own 10x acceptance gate. Quick
runs deliberately cannot be used as a regression gate because their loop counts
differ from the baseline.

For a sequential work-package gate, pass the previous package's executable with
`--reference-luax`. The driver still reports the versioned baseline ratios, but
uses a live geometric-mean comparison for the pass/fail decision. This controls
for CPU frequency and host-load drift without rewriting historical medians.

The recorded pre-state-machine 10,000-yield LuaX baseline is 0.0659 seconds.
Package 3 must reduce this to at most 0.00659 seconds and create 500 suspended
coroutines without creating worker threads.

The final Package 3 Linux x86-64 gate used seven measured runs after one warm-up.
Its 10,000-yield median was 0.002655 seconds (24.8x faster than the recorded
baseline), and 500 coroutine creations took 0.000117 seconds. The live Package 2
reference comparison reported a 1.02568 non-coroutine geometric-mean ratio
(2.57% regression), below the 5% limit. The allocation workload reached 4,196
KiB maximum RSS; the benchmark fixture generated 33,596 bytes and built in
2.663 seconds. Deterministic self-generation produced 3,878,271 bytes of C++ and
headers.

The final Package 4 Linux x86-64 gate also used seven measured runs after one
warm-up. The shim-isolated audit against a clean Package 3 executable reported
a 0.95908 non-coroutine geometric-mean ratio (4.09% faster, below the 5%
limit). Its 10,000-yield median was 0.002914 seconds (22.6x faster than the
original 0.0659-second baseline). The allocation workload took 0.048144 seconds
and reached 4,148 KiB maximum RSS; the benchmark fixture generated 33,948 bytes
and built in 3.152 seconds. Deterministic self-generation produced 3,899,051
bytes of C++ and headers.

Package 4 additionally gates cycle reclamation for self-referential tables,
recursive closures, metatable cycles, userdata cycles, and suspended coroutine
frames. The base `LuaObject` is 104 bytes on the supported 64-bit Linux target,
and an empty table does not allocate a metamethod-cache sidecar.

The final Package 5 Linux x86-64 shim-isolated audit reported a 0.98453
non-coroutine geometric-mean ratio against a clean Package 4 executable (1.55%
faster, within the 5% limit). Its 10,000-yield median was 0.003047 seconds
(21.6x faster than the original baseline). The allocation workload took
0.058370 seconds and reached 4,608 KiB maximum RSS; the benchmark fixture
generated 33,948 bytes and built in 3.272 seconds. Deterministic self-generation
produced 3,911,850 bytes of C++ and headers.

The final Package 6 Linux x86-64 shim-isolated gate reported a 1.00229
non-coroutine geometric-mean ratio against a clean Package 5 executable (0.23%
regression, below the 5% limit). Its 10,000-yield median was 0.003515 seconds
(18.7x faster than the original baseline), and 500 suspended coroutine
creations took 0.000361 seconds. The allocation workload took 0.053262 seconds
and reached 4,800 KiB maximum RSS. Required-header generation reduced the
benchmark fixtures to 22,336 and 33,948 bytes; their cached-runtime builds took
2.117 and 2.309 seconds respectively. Deterministic self-generation produced
3,937,086 bytes of C++ and headers.

Package 6 uses 64 KiB page-backed slabs with the telemetry-derived
32/64/96/128/192/256/512/1024-byte classes. Each class retains at most two empty
pages, excess empty pages are unmapped, and foreign-thread, oversized,
over-aligned, and shutdown-time work uses the global fallback. The allocator
manager is implemented once in `libluax_runtime`, so generated code and the
Lua 5.4 shim cannot diverge into separate page owners.

`tooling/check_runtime_cache.py` verifies that a second translated program does
not rebuild the runtime archive, that both shared and static artifacts exist,
that shared and `--static-runtime` executables run, and that generated CMake no
longer lists runtime sources. `tooling/check_slab_allocator.sh` covers
alignment, size-class reuse, page reclamation, bounded retention, every
fallback, remote frees, and shutdown under normal and ASan/UBSan builds.

Run `tooling/check_capi_compat.sh` for the Package 5 ABI gate. It builds a C
fixture once against the host system `liblua5.4.so.0` and once against LuaX,
loads both through the LuaX shim, exercises the C API and yielding
continuations, and verifies the SONAME, `LUA_5.4` symbol node, and generated
executable `$ORIGIN` runpath with `readelf`.

## Correctness and toolchain gates

Run these gates before recording new baseline values:

```sh
./clean_compile_self.sh
c++ -std=c++20 -Iinclude tests/test_small_results.cpp -o /tmp/luax-small-results-test && /tmp/luax-small-results-test
python3 tooling/run_test_suite.py --luax ./build/luax
python3 tooling/check_determinism.py --luax ./build/luax
python3 tooling/check_lua54_differential.py --luax ./build/luax
python3 tooling/check_lua54_differential.py --luax ./build/luax --sanitize
python3 tooling/check_lua54_differential.py --luax ./build/luax --alloc-stats
./tooling/check_capi_compat.sh
./tooling/check_runtime_cache.py
./tooling/check_slab_allocator.sh
```

The suite gate compiles every `tests/test_*.lua` program in isolation. It
explicitly skips `test_parallel.lua` because its non-Lua-5.4
`coroutine.create_parallel` and `coroutine.await` extension calls were removed
for core stability. The fixture is retained for a later compatibility package;
use `--include-unsupported` to demonstrate the current known failure.

`--sanitize` passes `-fsanitize=address,undefined` and
`-fno-omit-frame-pointer` through the generated CMake project. Leak detection is
disabled for this gate because the current runtime intentionally has
process-lifetime library globals; ASan memory diagnostics and all UBSan
diagnostics remain fatal.

`--alloc-stats` defines `LUAX_ALLOC_STATS=1`. At clean process exit the runtime
writes counters to standard error for tables, strings, callables, coroutines,
each pool size class, and the oversized allocator fallback. Each record includes
allocation, deallocation, current-live, peak-live, and requested-byte counts.
Normal builds compile the counter calls to inline no-ops.

The Lua 5.4 differential fixture covers direct and aliased yields, resume values,
nested coroutines, metamethod yields, normalized errors, dead-coroutine behavior,
and wrapping. Output is whitespace-normalized before comparison so the gate
checks semantics rather than `print` separators.

## Small table lifetime

`table_lifetime.lua` keeps a batch of two-element tables alive, then drops
the batch and requests a full collection. The modes cover literal construction,
growth from empty, and self-references. Each row gives the mode, final value
(checksum), and cumulative CPU seconds at the end of construction, after
dropping the batch, and after collection. GNU time reports peak process RSS.

```bash
mkdir -p .luax-cache/tmp
work=$(mktemp -d "$PWD/.luax-cache/tmp/tables.XXXXXX")
./build/luax benchmarks/table_lifetime.lua -k -b "$work/build" -o "$work/tables"
for mode in pairs grow cycle; do
    /usr/bin/time -f '%M KiB' "$work/tables" 120000 "$mode"
    /usr/bin/time -f '%M KiB' lua5.4 benchmarks/table_lifetime.lua 120000 "$mode"
done
```

## Shared metatables

`shared_metatable.lua` constructs 120,000 live instances sharing one
metatable. It changes an inherited field before each of four passes.
The expected sum is 1,200,000. The last column gives CPU seconds for
construction and all four passes. GNU time measures peak process RSS
through exit, including any cleanup after the timed loop.

```bash
mkdir -p .luax-cache/tmp
export TMPDIR="$PWD/.luax-cache/tmp"
work=$(mktemp -d "$TMPDIR/shared.XXXXXX")
./build/luax benchmarks/shared_metatable.lua -k -b "$work/build" -o "$work/shared"
/usr/bin/time -f '%M KiB' "$work/shared" 120000
/usr/bin/time -f '%M KiB' lua5.4 benchmarks/shared_metatable.lua 120000
```

For comparisons across revisions, build each program with that revision's
headers and keep its matching `liblua5.4.so.0` beside it. Warm up each
program once, alternate run order and compare the medians of 11 runs.

## Record and array access

`record_access.lua` visits 1,024 rows per pass. The `fields` case reads a
named field on a different record each iteration. The `tags` case compares
an array element with a string literal. The `array` case checks the truth
of each row. Timings use CPU seconds and exclude setup and the checksum
assertion. Run each compiler in a separate directory with matching headers
and runtime, then alternate executions when comparing medians.

```bash
mkdir -p .luax-cache/tmp
work=$(mktemp -d "$PWD/.luax-cache/tmp/records.XXXXXX")
./build/luax benchmarks/record_access.lua -k -b "$work/build" -o "$work/records"
for mode in fields tags array; do
    "$work/records" 2500 "$mode"
    lua5.4 benchmarks/record_access.lua 2500 "$mode"
done
```

## Numeric updates and nested arrays

`numeric_updates.lua` times four common operations. The `counter` case
increments a field on one record. The `scatter` case cycles through 128
records at the same site. The `defaults` case calls one arithmetic helper
with both one and two arguments. The `nested` case reads a fixed column
from 128 rows per pass. Each mode asserts its checksum outside the timed
interval and prints the mode, checksum and CPU seconds.

```bash
mkdir -p .luax-cache/tmp
work=$(mktemp -d "$PWD/.luax-cache/tmp/numbers.XXXXXX")
./build/luax benchmarks/numeric_updates.lua -k -b "$work/build" -o "$work/numbers"
for mode in counter scatter defaults nested; do
    count=3000000
    if [ "$mode" = nested ]; then count=20000; fi
    "$work/numbers" "$count" "$mode"
    lua5.4 benchmarks/numeric_updates.lua "$count" "$mode"
done
```

## Type checks and recursive calls

`recursive_calls.lua` has three independent workloads. The `type` loop
checks mixed array elements. The `tree` loop makes 63 calls per iteration
without captures. The `walk` loop defines a recursive function that
captures a fresh table on each iteration. It includes one final full
collection in the timed interval to charge deferred cleanup to the loop.
Each mode checks its result and prints the checksum and CPU seconds.

```bash
mkdir -p .luax-cache/tmp
work=$(mktemp -d "$PWD/.luax-cache/tmp/recursive.XXXXXX")
export TMPDIR="$work"
./build/luax benchmarks/recursive_calls.lua -k -b "$work/build" -o "$work/calls"
for mode in type tree walk; do
    case "$mode" in
        type) count=1500000 ;;
        tree) count=25000 ;;
        walk) count=70000 ;;
    esac
    "$work/calls" "$count" "$mode"
    lua5.4 benchmarks/recursive_calls.lua "$count" "$mode"
done
```

## Generic iteration and nested helpers

`iterator_calls.lua` measures `pairs` on a 32-field table, a custom Lua
iterator over 32 keys, a nested caller using a small lookup helper, and a
local function capturing a row and a multiplier. All four modes verify
the checksum after timing and print CPU seconds.

```bash
mkdir -p .luax-cache/tmp
work=$(mktemp -d "$PWD/.luax-cache/tmp/iteration.XXXXXX")
export TMPDIR="$work"
./build/luax benchmarks/iterator_calls.lua -k -b "$work/build" -o "$work/iteration"
for mode in pairs custom helper capture; do
    case "$mode" in
        pairs) count=50000 ;;
        custom) count=30000 ;;
        helper) count=60000 ;;
        capture) count=350000 ;;
    esac
    "$work/iteration" "$count" "$mode"
    lua5.4 benchmarks/iterator_calls.lua "$count" "$mode"
done
```

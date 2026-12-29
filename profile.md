# LuaX performance history

**[Milestone M1](README.md#milestones) · December 28, 2026.** Compiled
LuaX recorded lower median self-transpilation times than Lua 5.4.6 for
both raw and formatted C++. Raw mode skips the formatter, so its narrow
lead shows that the speedup extends beyond formatting.

The profiles below follow the work from the earliest timings through M2 development.
Each comparison uses the source tree at the time of measurement.

- [December 27 profile](#self-transpilation-profile-2026-12-27) shows the
  original gap in both modes.
- [Raw mode investigation](#raw-self-transpilation-profile-2026-12-28)
  traces reference counting and the cost of shutdown.
- [Direct recursion and cached type names](#direct-recursive-calls-and-cached-type-names-2026-12-28)
  brought raw self-transpilation to parity.
- [Generic iteration and nested helpers](#generic-iteration-and-nested-helpers-2026-12-28)
  covers the M1 results, including memory use and remaining bottlenecks.
- [Smaller tables and faster lookups](#smaller-tables-and-faster-lookups-2026-12-29)
  compares M2 development builds with M1 and Lua 5.4.6.

Measurements used an AMD Ryzen 9 8940HX laptop running Ubuntu 24.04 LTS
in performance mode. Thermal throttling and system load can affect small
differences. [Repeat the stage profile](benchmarks/README.md#self-transpilation)
on the same machine when comparing builds.

# Interpreter transpilation speed
(Running `lua5.4 src/luax.lua -t src/luax.lua -b build -o build/luax`)
---
```
Executing: mkdir -p build
Transpiling src/luax.lua at 0.00848...
Tokenizing src/luax.lua at 0.008519...
Done Tokenizing src/luax.lua at 0.010315...
Generating AST for src/luax.lua at 0.010321...
Done Generating AST for src/luax.lua at 0.01156...
Generating C++ code for src/luax.lua at 0.011566...
Done Generating C++ code for src/luax.lua at 0.018969...
Generating hpp code for src/luax.lua at 0.018982...
Done Generating hpp code for src/luax.lua at 0.018991...
Formatting C++ Code for src/luax.lua at 0.018996...
Done Formatting C++ Code for src/luax.lua at 0.022668...
Formatting hpp Code for src/luax.lua at 0.022673...
Done Formatting hpp Code for src/luax.lua at 0.022699...
Writing transpiled output for src/luax.lua at 0.022702...
Done writing and done transpiling src/luax.lua at 0.022803...
Transpiling src/cpp_translator.lua at 0.022862...
Tokenizing src/cpp_translator.lua at 0.02316...
Done Tokenizing src/cpp_translator.lua at 0.03981...
Generating AST for src/cpp_translator.lua at 0.039817...
Done Generating AST for src/cpp_translator.lua at 0.056186...
Generating C++ code for src/cpp_translator.lua at 0.056194...
Done Generating C++ code for src/cpp_translator.lua at 0.188659...
Generating hpp code for src/cpp_translator.lua at 0.188673...
Done Generating hpp code for src/cpp_translator.lua at 0.188678...
Formatting C++ Code for src/cpp_translator.lua at 0.188681...
Done Formatting C++ Code for src/cpp_translator.lua at 0.297471...
Formatting hpp Code for src/cpp_translator.lua at 0.297483...
Done Formatting hpp Code for src/cpp_translator.lua at 0.297496...
Writing transpiled output for src/cpp_translator.lua at 0.297499...
Done writing and done transpiling src/cpp_translator.lua at 0.298587...
Transpiling src/translator.lua at 0.298712...
Tokenizing src/translator.lua at 0.29875...
Done Tokenizing src/translator.lua at 0.303533...
Generating AST for src/translator.lua at 0.303541...
Done Generating AST for src/translator.lua at 0.306534...
Generating C++ code for src/translator.lua at 0.306538...
Done Generating C++ code for src/translator.lua at 0.33499...
Generating hpp code for src/translator.lua at 0.334997...
Done Generating hpp code for src/translator.lua at 0.335003...
Formatting C++ Code for src/translator.lua at 0.335005...
Done Formatting C++ Code for src/translator.lua at 0.352825...
Formatting hpp Code for src/translator.lua at 0.352832...
Done Formatting hpp Code for src/translator.lua at 0.35285...
Writing transpiled output for src/translator.lua at 0.352854...
Done writing and done transpiling src/translator.lua at 0.353183...
Transpiling src/formatter.lua at 0.353353...
Tokenizing src/formatter.lua at 0.353376...
Done Tokenizing src/formatter.lua at 0.353788...
Generating AST for src/formatter.lua at 0.353792...
Done Generating AST for src/formatter.lua at 0.354095...
Generating C++ code for src/formatter.lua at 0.354099...
Done Generating C++ code for src/formatter.lua at 0.356562...
Generating hpp code for src/formatter.lua at 0.356569...
Done Generating hpp code for src/formatter.lua at 0.356574...
Formatting C++ Code for src/formatter.lua at 0.356577...
Done Formatting C++ Code for src/formatter.lua at 0.35822...
Formatting hpp Code for src/formatter.lua at 0.358226...
Done Formatting hpp Code for src/formatter.lua at 0.358243...
Writing transpiled output for src/formatter.lua at 0.358247...
Done writing and done transpiling src/formatter.lua at 0.358364...
Transpiling src/node.lua at 0.358474...
Tokenizing src/node.lua at 0.358499...
Done Tokenizing src/node.lua at 0.358959...
Generating AST for src/node.lua at 0.358964...
Done Generating AST for src/node.lua at 0.359294...
Generating C++ code for src/node.lua at 0.359299...
Done Generating C++ code for src/node.lua at 0.361367...
Generating hpp code for src/node.lua at 0.361372...
Done Generating hpp code for src/node.lua at 0.361377...
Formatting C++ Code for src/node.lua at 0.36138...
Done Formatting C++ Code for src/node.lua at 0.364169...
Formatting hpp Code for src/node.lua at 0.364174...
Done Formatting hpp Code for src/node.lua at 0.364185...
Writing transpiled output for src/node.lua at 0.364187...
Done writing and done transpiling src/node.lua at 0.364262...
Transpiling src/tokenizer.lua at 0.364316...
Tokenizing src/tokenizer.lua at 0.364346...
Done Tokenizing src/tokenizer.lua at 0.368505...
Generating AST for src/tokenizer.lua at 0.368514...
Done Generating AST for src/tokenizer.lua at 0.370024...
Generating C++ code for src/tokenizer.lua at 0.370029...
Done Generating C++ code for src/tokenizer.lua at 0.380169...
Generating hpp code for src/tokenizer.lua at 0.380174...
Done Generating hpp code for src/tokenizer.lua at 0.38018...
Formatting C++ Code for src/tokenizer.lua at 0.380184...
Done Formatting C++ Code for src/tokenizer.lua at 0.385456...
Formatting hpp Code for src/tokenizer.lua at 0.38546...
Done Formatting hpp Code for src/tokenizer.lua at 0.385476...
Writing transpiled output for src/tokenizer.lua at 0.385479...
Done writing and done transpiling src/tokenizer.lua at 0.385593...
Transpilation complete. C++ files located in: build
```

# Native transpilation speed
(Running `./build/luax -t src/luax.lua -b build_native -o build_native/luax`)
```
Executing: mkdir -p build_native
Transpiling src/luax.lua at 0.008363...
Tokenizing src/luax.lua at 0.008419...
Done Tokenizing src/luax.lua at 0.00951...
Generating AST for src/luax.lua at 0.009514...
Done Generating AST for src/luax.lua at 0.013773...
Generating C++ code for src/luax.lua at 0.013914...
Done Generating C++ code for src/luax.lua at 0.031573...
Generating hpp code for src/luax.lua at 0.031579...
Done Generating hpp code for src/luax.lua at 0.031589...
Formatting C++ Code for src/luax.lua at 0.031592...
Done Formatting C++ Code for src/luax.lua at 0.034976...
Formatting hpp Code for src/luax.lua at 0.03498...
Done Formatting hpp Code for src/luax.lua at 0.035008...
Writing transpiled output for src/luax.lua at 0.035012...
Done writing and done transpiling src/luax.lua at 0.035098...
Transpiling src/cpp_translator.lua at 0.035301...
Tokenizing src/cpp_translator.lua at 0.035482...
Done Tokenizing src/cpp_translator.lua at 0.071281...
Generating AST for src/cpp_translator.lua at 0.071287...
Done Generating AST for src/cpp_translator.lua at 0.26695...
Generating C++ code for src/cpp_translator.lua at 0.270759...
Done Generating C++ code for src/cpp_translator.lua at 1.580703...
Generating hpp code for src/cpp_translator.lua at 1.580721...
Done Generating hpp code for src/cpp_translator.lua at 1.580737...
Formatting C++ Code for src/cpp_translator.lua at 1.58074...
Done Formatting C++ Code for src/cpp_translator.lua at 1.987145...
Formatting hpp Code for src/cpp_translator.lua at 1.987161...
Done Formatting hpp Code for src/cpp_translator.lua at 1.987186...
Writing transpiled output for src/cpp_translator.lua at 1.987189...
Done writing and done transpiling src/cpp_translator.lua at 1.988081...
Transpiling src/translator.lua at 1.988834...
Tokenizing src/translator.lua at 1.988886...
Done Tokenizing src/translator.lua at 2.018551...
Generating AST for src/translator.lua at 2.018557...
Done Generating AST for src/translator.lua at 2.075575...
Generating C++ code for src/translator.lua at 2.076606...
Done Generating C++ code for src/translator.lua at 2.335727...
Generating hpp code for src/translator.lua at 2.335741...
Done Generating hpp code for src/translator.lua at 2.335754...
Formatting C++ Code for src/translator.lua at 2.335758...
Done Formatting C++ Code for src/translator.lua at 2.407059...
Formatting hpp Code for src/translator.lua at 2.40707...
Done Formatting hpp Code for src/translator.lua at 2.407115...
Writing transpiled output for src/translator.lua at 2.40712...
Done writing and done transpiling src/translator.lua at 2.40735...
Transpiling src/formatter.lua at 2.407753...
Tokenizing src/formatter.lua at 2.407807...
Done Tokenizing src/formatter.lua at 2.41273...
Generating AST for src/formatter.lua at 2.412742...
Done Generating AST for src/formatter.lua at 2.42211...
Generating C++ code for src/formatter.lua at 2.422188...
Done Generating C++ code for src/formatter.lua at 2.449011...
Generating hpp code for src/formatter.lua at 2.44902...
Done Generating hpp code for src/formatter.lua at 2.449031...
Formatting C++ Code for src/formatter.lua at 2.449033...
Done Formatting C++ Code for src/formatter.lua at 2.45488...
Formatting hpp Code for src/formatter.lua at 2.454887...
Done Formatting hpp Code for src/formatter.lua at 2.454901...
Writing transpiled output for src/formatter.lua at 2.454904...
Done writing and done transpiling src/formatter.lua at 2.455014...
Transpiling src/node.lua at 2.455142...
Tokenizing src/node.lua at 2.455177...
Done Tokenizing src/node.lua at 2.458111...
Generating AST for src/node.lua at 2.458117...
Done Generating AST for src/node.lua at 2.465044...
Generating C++ code for src/node.lua at 2.46514...
Done Generating C++ code for src/node.lua at 2.495687...
Generating hpp code for src/node.lua at 2.495697...
Done Generating hpp code for src/node.lua at 2.495706...
Formatting C++ Code for src/node.lua at 2.495709...
Done Formatting C++ Code for src/node.lua at 2.50454...
Formatting hpp Code for src/node.lua at 2.504547...
Done Formatting hpp Code for src/node.lua at 2.50456...
Writing transpiled output for src/node.lua at 2.504563...
Done writing and done transpiling src/node.lua at 2.504686...
Transpiling src/tokenizer.lua at 2.5048...
Tokenizing src/tokenizer.lua at 2.504834...
Done Tokenizing src/tokenizer.lua at 2.521139...
Generating AST for src/tokenizer.lua at 2.521146...
Done Generating AST for src/tokenizer.lua at 2.556147...
Generating C++ code for src/tokenizer.lua at 2.556528...
Done Generating C++ code for src/tokenizer.lua at 2.692739...
Generating hpp code for src/tokenizer.lua at 2.692749...
Done Generating hpp code for src/tokenizer.lua at 2.692759...
Formatting C++ Code for src/tokenizer.lua at 2.692762...
Done Formatting C++ Code for src/tokenizer.lua at 2.714647...
Formatting hpp Code for src/tokenizer.lua at 2.714655...
Done Formatting hpp Code for src/tokenizer.lua at 2.714676...
Writing transpiled output for src/tokenizer.lua at 2.714679...
Done writing and done transpiling src/tokenizer.lua at 2.714811...
Transpilation complete. C++ files located in: build_native
```

# Deterministic transpilation optimization results (2026-07-17)

Environment:

- Linux 7.0.0-28-generic x86_64
- GCC 13.3.0
- Lua 5.4.6
- Fresh `/tmp` build directory for every measured run
- Ten runs per mode; values below are wall-clock medians from `/usr/bin/time`

Commands (with a different fresh directory for each run):

```sh
lua5.4 src/luax.lua -t src/luax.lua -b /tmp/luax-bench -o /tmp/luax-bench/luax
lua5.4 src/luax.lua -r -t src/luax.lua -b /tmp/luax-bench -o /tmp/luax-bench/luax
./build/luax -t src/luax.lua -b /tmp/luax-bench -o /tmp/luax-bench/luax
./build/luax -r -t src/luax.lua -b /tmp/luax-bench -o /tmp/luax-bench/luax
```

| Mode | Previous baseline | New median | Result |
| --- | ---: | ---: | ---: |
| Lua 5.4, formatted | approximately 0.21 s | 0.16 s | approximately 24% faster |
| Lua 5.4, raw | 0.11-0.12 s | 0.11 s | stable |
| Native, formatted | 0.195 s | 0.15 s | approximately 23% faster |
| Native, raw | 0.11-0.12 s | 0.115 s | stable |

The formatted self-transpilation target was exceeded in both execution modes. Raw
transpilation did not achieve a repeatable 5% improvement, so no raw-speed claim is
made. No measured mode regressed by more than 3% relative to the stated baseline.

Generated self-transpiler source size:

- Formatted `.cpp` and `.hpp`: 1,046,660 bytes
- Raw `.cpp` and `.hpp`: 961,130 bytes

Determinism and verification:

- Lua 5.4 and native self-transpilation produced byte-identical generated `.cpp`
  and `.hpp` files.
- Re-generating `CMakeLists.txt` with Lua 5.4 and native execution in the same build
  directory produced byte-identical output.
- `clean_compile_self.sh` completed, the native self-transpilation compiled, and
  `tests/main.lua`, `tests/test_patterns.lua`, and `tests/test_call_abi.lua` passed
  after native transpilation.

# Generated runtime fast paths (2026-07-18)

Environment:

- Linux 7.0.0-28-generic x86_64
- GCC 13.3.0
- Lua 5.4.6
- `-O3`, C++20, two compile jobs for compile-time measurements
- Ten runs per runtime group, with the median reported below

The benchmark is `tests/benchmark_runtime.lua`. Its loop count and selector come
from command-line arguments, each run prints an observable checksum, and compared
groups use the same seeds in the baseline and optimized build.

```sh
./bench 1000000 101 calls
./bench 1000000 101 tables
./bench 1000000 101 methods
./bench 2000000 101 metatables
./bench 1000000 101 mixed
```

The baseline was commit `9d28957`. Both executables were generated from their
respective translators and compiled directly with GCC against their respective
runtime headers and sources.

| Runtime group | Baseline median | Optimized median | Improvement |
| --- | ---: | ---: | ---: |
| Fixed/dynamic/adapted calls | 0.06211 s | 0.05150 s | 17.1% |
| Literal and dynamic table access | 0.07688 s | 0.02831 s | 63.2% |
| Method calls | 0.03501 s | 0.02506 s | 28.4% |
| Functional `__index` | 0.09485 s | 0.07919 s | 16.5% |

The targeted-group geometric-mean improvement is 34.7%. The optimized mixed
suite median was 0.16919 s. Arithmetic metamethods are included in the mixed
checksum but not compared with `9d28957`, because that baseline did not implement
their Lua semantics. Checksums matched for every directly compared run.

| Representative check | Baseline | Optimized | Change |
| --- | ---: | ---: | ---: |
| Formatted interpreter self-transpilation, ten-run median | 0.16 s | 0.16 s | 0.0% |
| Generated self-transpiler `.cpp` + `.hpp` | 1,046,660 bytes | 1,042,716 bytes | -0.4% |
| Clean self-transpiler CMake build, 2 jobs | 19.54 s | 22.13 s | +13.3% |

Verification commands:

```sh
./clean_compile_self.sh
./build/luax -t src/luax.lua -b /tmp/luax-native -o /tmp/luax-shared/luax
cmake -S /tmp/luax-native -B /tmp/luax-native
cmake --build /tmp/luax-native -j2
./build/luax tests/test_runtime_fastpaths.lua -b /tmp/runtime-test -o /tmp/runtime-test-bin
./build/luax tests/test_call_abi.lua -b /tmp/call-test -o /tmp/call-test-bin
```

Lua 5.4 and native self-transpilation produced byte-identical `.cpp`, `.hpp`,
and `CMakeLists.txt` output. The native output compiled successfully. The runtime
differential test, call ABI test, main integration test, pattern test, and
formatter test all passed after native transpilation.

Retained experiments:

- Separate structural and semantic versions, so value overwrites retain cached
  addresses while metamethod handler caches still observe mutations.
- Per-site literal, dynamic, method, assignment, and safe table-backed `__index`
  caches.
- Versioned call, length, arithmetic, comparison, equality, concatenation,
  `__index`, and `__newindex` handlers with small allocation-free calls.
- Direct fixed-arity calls with Lua-compatible missing and extra arguments, plus
  source-compatible discard overloads.

Rejected experiment:

- One named global declaration per access-site cache. It grew representative
  source to 1,338,839 bytes and exceeded the 3% self-transpilation regression
  allowance. Deterministic cache arrays retained the runtime wins and removed
  both regressions.

# Runtime modernization baseline (2026-07-18)

The machine-readable baseline and reproduction commands now live in
`benchmarks/runtime_baseline.json` and `benchmarks/README.md`. The current
thread-backed coroutine takes approximately 0.0659 seconds for 10,000
resume/yield round trips. Calls, tables, methods, metatables, and mixed-workload
medians are the same values recorded in the generated-runtime-fast-path table
above. Modernization packages use a maximum 5% geometric-mean runtime regression
gate.

Package 1 also establishes compile-time `LUAX_ALLOC_STATS` telemetry, generated
ASan/UBSan builds, deterministic native/Lua 5.4 generation comparison, and a Lua
5.4 differential coroutine fixture. These are instrumentation and acceptance
gates; the state-machine coroutine, cycle collector, C-module ABI, and slab
allocator remain separate later packages.

# Call, closure, and result foundation (2026-07-18)

Package 2 replaces the result-vector implementation with `LuaSmallResults`,
which stores zero through four `LuaValue` results inline and uses pooled overflow
storage. `LuaValueVector` remains a source-compatible alias. A focused allocator
test confirms that four results perform no pool allocation and the fifth result
uses the pool.

The runtime now exposes synchronous-compatible `LuaTask`, `LuaCallContext`,
`LuaCallable::start`, and `lua_call_async` entry points. Generated generic and
fixed-arity closure bodies share one `LuaClosureEnvironment`; recursive call
cells keep their managed `LuaValue` edge in that traceable environment rather
than capturing a `shared_ptr<LuaValue>` independently in each entry point.
Metatables are retained by their owning table and released on replacement or
destruction. The unused `INDEX_STRING_VIEW` and nonfunctional `get_if` paths were
removed.

The clean self-hosted build, 22 supported integration programs, Lua 5.4
differential cases, ASan/UBSan, allocation telemetry, and deterministic
generation all pass. The final benchmark reports a 0.45% non-coroutine
geometric-mean regression against the recorded medians and a 0.53% regression
against a live package-1 control, both within the 5% gate. Earlier unpaired runs
varied as the host CPU power state changed; `--reference-luax` provides the
authoritative sequential-package comparison without rewriting the historical
baseline.

# Coroutine lowering regression fix (2026-08-10)

Whole-program coroutine capability detection now keeps programs with no access
to the coroutine library on the synchronous code-generation path. The
self-hosted compiler emits no async callable factories, while the Lua 5.4
coroutine differential fixture still emits 46. Dynamic `_G` access remains a
conservative opt-in to coroutine lowering.

Seven-run wall-clock medians on the current host with a fresh output directory
for every run:

| Mode | Median |
| --- | ---: |
| Lua 5.4, formatted | 0.2255 s |
| Native, formatted | 0.3990 s |
| Lua 5.4, raw | 0.1629 s |
| Native, raw | 0.3429 s |

This reduces the freshly observed native self-transpilation regression from
approximately 3 seconds formatted and 2.4 seconds raw to 0.40 and 0.34 seconds,
respectively. Generated self-host C++ and headers total 1,275,452 bytes. A clean
self-hosted build completes in 27.52 seconds instead of 1–2 minutes.

The runtime-side fix removes the full live-object registry copy from every
incremental GC step and uses globally unique, block-allocated table layout
versions so access caches cannot accept recycled slot addresses. Native and Lua
5.4 generation are byte-identical; the 23 supported integration programs, 26
Lua 5.4 differential cases, ASan/UBSan differential, allocation telemetry, and
memory/cycle foundation checks pass.

# Self-transpilation profile (2026-12-27)

Lua 5.4.6 finished first in all 16 measured pairs for each mode. Compiled
LuaX took 7.0% longer with formatting and 16.8% longer with raw output.
Both engines generated byte-identical files within each mode. The six C++
sources and six headers totaled 1,354,474 bytes formatted and 1,244,815 raw.

| Output | Engine | Wall median | Middle 50% | Through completion message | Message to exit | Median peak RSS |
|---|---|---:|---:|---:|---:|---:|
| Formatted | Lua 5.4 | 176.3 ms | 174.7–179.6 ms | 169.0 ms | 7.3 ms | 26.7 MiB |
| Formatted | LuaX | 188.6 ms | 186.6–191.9 ms | 172.4 ms | 16.3 ms | 44.3 MiB |
| Raw | Lua 5.4 | 147.5 ms | 145.9–148.8 ms | 141.7 ms | 5.6 ms | 25.2 MiB |
| Raw | LuaX | 172.2 ms | 171.1–173.1 ms | 156.2 ms | 16.0 ms | 42.8 MiB |

The formatted gap was about 3.4 ms at the completion message and 12.3 ms
at process exit. The final interval includes runtime teardown and process
exit. It does not isolate garbage collection. A separate run without forced
line buffering also favored Lua 5.4 (178.1 vs 189.3 ms formatted, 148.0 vs
175.1 ms raw).

## Where the CPU time went

| Stage | Formatted Lua 5.4 | Formatted LuaX | Raw Lua 5.4 | Raw LuaX |
|---|---:|---:|---:|---:|
| Tokenization | 26.1 ms | 10.3 ms | 26.0 ms | 10.0 ms |
| AST construction | 21.2 ms | 33.0 ms | 21.0 ms | 33.0 ms |
| Last AST to first C++ generation | 4.2 ms | 7.5 ms | 4.3 ms | 7.3 ms |
| C++ generation | 79.2 ms | 95.3 ms | 79.2 ms | 95.6 ms |
| Formatting sources and headers | 26.9 ms | 15.9 ms | — | — |
| File writes | 0.6 ms | 0.6 ms | 0.7 ms | 0.6 ms |

The largest native CPU costs relative to Lua were C++ generation and AST
construction. Faster tokenization and formatting offset most of this in
formatted mode. Stage times use the compiler's `os.clock()` markers summed
across modules per run. The interval between parsing and generation includes
the coroutine capability scan. Header generation took under 0.1 ms per run
at the median. CPU and wall times have different scopes, and each column
uses independent medians.

## Reproduction

Measured on Linux x86-64, AMD Ryzen 9 8940HX, GCC 13.3.0, default `-O3`,
without LTO, native tuning, sanitizers or allocation telemetry. With a current
self-build, run from the repository root on Linux with GNU `stdbuf` and
`/usr/bin/time` for RSS reporting.

```bash
mkdir -p .luax-cache/tmp
TMPDIR="$PWD/.luax-cache/tmp" python3 tooling/profile_self.py --luax ./build/luax \
  --warmups 2 --runs 16 > .luax-cache/self-profile-detail.json
```

Each invocation starts a new process with `-t src/luax.lua` and a fresh
build directory. Raw runs add `-r`. The driver rotates engine and mode order,
uses line-buffered output to observe the completion message, and checks
generated files outside the timed interval. Wall time includes process
startup, timing wrappers, generation, file writes and exit. It excludes
CMake and C++ compilation.

# Table storage and cycle collection (2026-12-27)

This follow-up compares the builds immediately before and after the memory
changes on the same machine as the self-transpilation profile above. Each
build used its matching headers and adjacent runtime. Each measurement is
the median of 11 runs after one warm-up, alternating execution order.

## Compiled program measurements

`benchmarks/table_lifetime.lua` keeps 120,000 tables alive together and
then releases them. CPU time includes an explicit full collection. RSS is
the process peak from GNU time. The two compilers generated identical C++
for this fixture. The small-table allocation, including the pool header,
fell from 224 to 144 bytes for a two-element array on this build. The
128-byte table body became 112 bytes, leaving space for two inline values
in the 128-byte pool bucket. The pool header fell from 32 to 16 bytes.

| Table workload | Before CPU | After CPU | Before RSS | After RSS |
|---|---:|---:|---:|---:|
| Two-element literal | 21.26 ms | 16.16 ms | 34.3 MiB | 25.3 MiB |
| Grow from empty | 25.71 ms | 17.40 ms | 34.5 MiB | 25.3 MiB |
| Self-reference | 34.62 ms | 24.23 ms | 41.5 MiB | 28.9 MiB |

At one million iterations and seed 101, the geometric mean of the five
standard runtime time ratios was 0.997. Table access used 7.1% less CPU
time and calls used 1.3% less. Methods took 1.3% longer, metatables 3.2%
longer and mixed work 2.8% longer. On the modernization fixture with the
same count and seed, allocations took 6.6% less time, multiple returns were
essentially unchanged and closures took 6.3% longer. The benefit was
concentrated in workloads that keep many small tables live.

## Self-transpilation

Each invocation used a fresh output directory, the same current source
tree and `-t`. The three engines produced byte-identical files within each
mode. Times include startup and exit and exclude C++ compilation.

| Mode | Previous LuaX | Updated LuaX | Lua 5.4.6 | Previous LuaX RSS | Updated LuaX RSS |
|---|---:|---:|---:|---:|---:|
| Formatted | 189.46 ms | 177.53 ms | 180.01 ms | 44.4 MiB | 40.8 MiB |
| Raw | 175.25 ms | 163.53 ms | 150.01 ms | 42.5 MiB | 38.9 MiB |

The formatted LuaX and interpreter medians were within 1.4% of each other.
Lua 5.4 retained the lead on raw output.

## Integer array reads and record fields (2026-12-27)

Compared the preceding memory-optimized build with checked field offsets,
native integer subscripts and borrowed slots for truth and string tests.
Each entry is a median of nine alternating runs after one warm-up on the
machine above. Both builds used their own headers and runtime.

| CPU time for 2,500 passes of `benchmarks/record_access.lua` | Before | After | Reduction |
|---|---:|---:|---:|
| Field on successive records | 26.04 ms | 20.08 ms | 22.9% |
| Array value compared to a literal | 11.81 ms | 8.80 ms | 25.5% |
| Array truth test | 6.99 ms | 4.08 ms | 41.6% |

The standard five groups at one million iterations and seed 101 changed
little overall. Tables and mixed work took 0.2% longer, methods 0.5%,
calls 1.7% and metatables 2.0%. The fixture above isolates the operations
that benefited.

Self-transpilation wall times on the same source tree, excluding compilation,
were 176.04 to 178.31 ms formatted and 165.79 to 158.80 ms raw. Lua 5.4
took 178.90 and 149.82 ms respectively. The updated compiler and Lua 5.4
produced byte-identical output in both modes. The older compiler emitted
different C++ because it predates these code generation changes.

## Method receivers and value assignment (2026-12-27)

The next build borrows stable local method receivers in synchronous code
and skips reference-count changes on copies with identical bits. Moves
extract the source before releasing the previous owner. Measurements use
the same nine-run protocol as above, comparing with the immediately
preceding build. CPU times use 1,000,000 iterations and seed 101.

| Workload | Before (ms) | After (ms) | Time change |
|---|---:|---:|---:|
| Calls | 17.21 | 18.03 | +4.8% |
| Tables | 11.03 | 11.45 | +3.9% |
| Methods | 14.88 | 13.76 | −7.6% |
| Metatables | 22.21 | 21.52 | −3.1% |
| Mixed | 117.67 | 110.46 | −6.1% |
| Closures | 7.85 | 6.47 | −17.6% |
| Allocations | 68.97 | 66.72 | −3.3% |
| Multiple returns | 19.37 | 18.26 | −5.7% |

Self-transpilation changed little between compiled builds. Formatted wall
time went from 176.30 to 175.14 ms and raw from 161.73 to 160.80 ms.
Lua 5.4 measured 185.50 and 148.84 ms in this run. The formatted interpreter
time varied across runs. Both modes produced byte-identical output between
the new build and Lua 5.4. Peak RSS remained higher for LuaX at 41.0 versus
26.6 MiB formatted and 38.6 versus 25.0 MiB raw.

## Numeric calls, field updates and nested array reads (2026-12-28)

The baseline is commit `4100b00`. Each build used its own headers, executable
and adjacent runtime with default optimization. Compiled program timings
are median CPU milliseconds over 11 runs after one warm-up, alternating
order and checking matching numerical results. The standard runtime and
modernization groups use one million iterations and seed 101.

A direct local function with a single arithmetic return can use native
operands at a call site even when other calls omit arguments. The generated
code still evaluates surplus arguments. Synchronous numeric field updates
with literal operands check an own slot once. Nested array reads can borrow
the row until an operation might invoke Lua. The new benchmark in
`benchmarks/numeric_updates.lua` covers these operations separately.

| Workload | Before (ms) | Updated (ms) | Time change |
|---|---:|---:|---:|
| Calls | 18.128 | 8.520 | -53.00% |
| Tables | 11.051 | 10.718 | -3.01% |
| Methods | 13.549 | 15.103 | +11.47% |
| Metatables | 21.524 | 18.817 | -12.58% |
| Mixed | 110.151 | 95.786 | -13.04% |
| Closures | 6.473 | 6.561 | +1.36% |
| Allocations | 66.752 | 65.521 | -1.84% |
| Multi return | 17.934 | 15.805 | -11.87% |
| Counter | 16.641 | 8.559 | -48.57% |
| Scatter | 93.045 | 68.370 | -26.52% |
| Defaults | 69.490 | 27.261 | -60.77% |
| Nested | 15.479 | 10.578 | -31.66% |
| Fields | 20.440 | 19.772 | -3.27% |
| Tags | 8.442 | 8.043 | -4.73% |
| Array | 3.697 | 3.652 | -1.22% |

The geometric mean of the five standard runtime time ratios was 0.827.
Methods regressed despite the gain on mixed work. All 11 standard and
modernization groups beat Lua 5.4 in the separate seven-run comparison,
including methods at 1.18×. The benchmark gate and checksum checks passed.

Counter, scatter and defaults use three million iterations. Nested uses
20,000 passes over 128 rows. In a separate seven-run comparison Lua 5.4
took 24.73, 45.67, 110.84 and 16.80 ms respectively. Scatter remains
slower than the interpreter. Fields, tags and array use 2,500 passes of
`record_access.lua`.

### Self-transpilation

Each engine translated the current tree into a fresh directory with
`-t`. The updated compiler and Lua 5.4 generated identical files in both
modes. The old binary used its earlier code generator. Wall medians for
11 runs include startup and exit and exclude C++ compilation.

| Output | Previous LuaX | Updated LuaX | Lua 5.4 | Updated peak RSS | Lua peak RSS |
|---|---:|---:|---:|---:|---:|
| Formatted | 176.96 ms | 179.68 ms | 180.51 ms | 41.2 MiB | 27.0 MiB |
| Raw | 164.74 ms | 165.65 ms | 150.56 ms | 39.0 MiB | 25.5 MiB |

A separate nine-run stage profile measured formatted AST construction
at 29.64 ms in LuaX versus 22.41 ms in Lua 5.4 and C++ generation at
95.44 versus 80.99 ms. Tokenization took 9.23 versus 26.93 ms and source
formatting took 15.26 versus 26.59 ms. The wall interval from the completion
message to exit was 12.57 versus 7.44 ms.

The runtime test for a receiver rebound inside `__index` passes when the
callback references the same binding. An existing limitation persists in
both builds for escaped Lua closures that capture a local by value. In that
case rebinding inside the closure can leave the outer local unchanged.

### Raw self-transpilation profile, 2026-12-28

At `3a76f73`, LuaX took **164.92 ms** versus **153.11 ms** for Lua 5.4.6
in raw mode. LuaX lost all 13 raw pairs. Roughly half of the gap appeared
after the completion message. In formatted mode the same builds took 179.45
and 184.35 ms respectively. Formatting itself took 15.37 versus 26.70 ms
of CPU time, which explains why the raw comparison looks so different.

The release comparison used `python3 tooling/profile_self.py --runs 13
--warmups 2` with the O3 self-build, fresh directories, alternating order
and no C++ compilation. Each mode produced byte-identical files between
engines. Raw C++ sources and headers totaled 1,233,305 bytes. Median peak
RSS was 39.1 MiB for LuaX and 25.5 MiB for Lua.

| Raw interval | LuaX ms | Lua 5.4 ms | LuaX minus Lua ms |
|---|---:|---:|---:|
| Tokenizing, CPU | 9.13 | 26.83 | −17.70 |
| Building the AST, CPU | 30.25 | 21.92 | +8.33 |
| Last AST to first C++ generation, CPU | 6.84 | 4.39 | +2.45 |
| Generating C++, CPU | 96.96 | 82.94 | +14.02 |
| Start to completion message, wall | 153.13 | 147.12 | +6.01 |
| Completion message to exit, wall | 11.91 | 6.44 | +5.47 |

Each row uses independent medians. CPU stages exclude startup, some work
between modules, output and shutdown. The wall intervals include those costs.

#### Where allocation and reference traffic went

A separate, single-threaded counting build took snapshots at the progress
messages. The pool includes large fallback requests. Ordinary C++ `operator
new` covers additional storage such as string buffers and vectors. The
columns measure cumulative requests, so they cannot be read as live memory.
The copy column counts bytes through the instrumented libstdc++ 13
`char_traits<char>::copy` and `move` paths in the generated code and runtime.
It excludes operations such as single-character writes and copies inside
prebuilt libraries. Retains and releases count actual intrusive reference
operations, excluding numbers and interned strings.

| LuaX stage | Pool requests | Pool MiB | Ordinary new calls | New MiB | Retains | Releases | String copy bytes |
|---|---:|---:|---:|---:|---:|---:|---:|
| Tokenizing | 98,413 | 8.27 | 2,073 | 1.37 | 263,015 | 201,321 | 346,514 |
| AST | 103,155 | 14.15 | 21,256 | 7.77 | 1,606,222 | 1,427,000 | 935 |
| Last AST to first C++ | 37,300 | 1.71 | 17,400 | 2.45 | 326,866 | 314,339 | 438,877 |
| C++ generation | 413,212 | 43.94 | 87,072 | 31.38 | 4,670,423 | 4,665,103 | 30,191,741 |
| Local destruction after message | 0 | 0 | 1 | <0.01 | 0 | 77,790 | 89 |
| Runtime cleanup through pool cleanup | 0 | 0 | 27 | 3.68 | 58,468 | 182,229 | 0 |

Lua 5.4 used a separate `lua_setallocf` probe. Its fresh allocations and
reallocations have different boundaries from LuaX pool and C++ requests.
Resize bytes are the full requested new sizes. Lua's string counts use the
allocator's new-object tag and LuaX counts owned `LuaString` objects, which
exclude interned strings.

| Stage | Lua fresh calls | Lua fresh MiB | Lua resizes | Resize MiB | Tables, LuaX / Lua | Strings, LuaX / Lua |
|---|---:|---:|---:|---:|---:|---:|
| Tokenizing | 73,119 | 2.90 | 15,339 | 2.82 | 36,218 / 36,218 | 57,018 / 773 |
| AST | 223,086 | 10.49 | 73,630 | 2.22 | 101,039 / 101,039 | 6 / 12 |
| Last AST to first C++ | 350 | 0.02 | 1 | 0.01 | 6 / 4 | 37,278 / 323 |
| C++ generation | 351,163 | 47.91 | 16,325 | 9.28 | 96,059 / 96,059 | 222,826 / 61,776 |

Because `perf` recording was unavailable, a process CPU timer sampled the
release executable across 100 fresh raw translations. The percentages
below are approximate shares of instruction-pointer samples in each stage.
They cannot establish how much time an optimization will save.

- **AST construction** spent 28% of 3,168 samples in table construction,
  pool allocation and GC registration. The parser built 37,505 five-element
  array literals plus 63,534 small tables. String copying was negligible.
- **C++ generation** spent 14% of 9,781 samples in property access, flat
  maps, key hashing and equality, and 6% in Lua pattern matching. It
  acquired 376,744 return buffers, 358,684 at depths beyond the eight
  inline slots. The overflow deque reuses slots. These counts measure
  accesses, not fresh allocations.
- **Built-in `type()`** allocated 36,775 owned strings during the interval
  before C++ generation and 102,144 more during generation. In
  `lib/init.cpp`, `lua_type` boxes the `std::string` from
  `get_lua_type_name` even when the caller only compares it to `"table"`.

#### Why exit was expensive

The 46 incremental collection steps visited 2,944 nodes and collected 66.
The final full collection examined 58,530 nodes and collected 58,468.
Only 188 of the collected nodes belonged to cycles. Most were ordinary
objects reachable from cycles. A single three-object cycle reached 53,441
nodes. The generated recursive `scan` in `analyze_overrides` captures its
call cell and analysis tables. The cell owns the callable, which owns the
environment, keeping the captured tables and their AST references alive.

Two diagnostic switches in one isolated O3 binary tested that explanation.
One cleared just this recursive call cell after the last invocation of
`scan`. The other reused fixed type names inside the built-in `type`.
Each configuration ran twice for warm-up and 20 times in rotating order.
All 88 runs matched the raw release output byte for byte. The diagnostic
build had its own timing hooks and control. Only compare rows within this
table. The last column is the median of paired wall differences.

| Diagnostic configuration | Final nodes collected | Full GC CPU ms | Local destruction CPU ms | Wall ms | Paired wall change ms |
|---|---:|---:|---:|---:|---:|
| Control | 58,468 | 10.07 | 3.39 | 172.91 | — |
| Clear the scan cell | 487 | 0.06 | 9.79 | 169.24 | −3.99 |
| Reuse type names | 58,474 | 10.16 | 3.35 | 169.75 | −2.81 |
| Both | 494 | 0.06 | 9.70 | 165.30 | −7.35 |

Clearing the cycle moved much of the work into reference-counted
destruction. The two probes together improved 19 of 20 pairs. Neither
probe was part of the profiled release. The general codegen opportunity is to avoid
strong self-references for recursive functions proven unable to escape.
An escaping closure must keep recursion working after its defining scope
returns. Reusing built-in type names is a smaller independent runtime
change. These results give both changes a stronger basis than replacing
the collector or allocator wholesale.

### Direct recursive calls and cached type names, 2026-12-28

The follow-up implements both optimizations for compiled programs. A
synchronous recursive local used only as a direct callee receives the
lambda itself by reference. Its scratch results stay in that invocation's
stack frame. This avoids both the owning cycle and a thread-local buffer
lookup on every recursive call. Passing the function as a value, capturing
it in another function or allowing it to suspend keeps the owning path.

The built-in `type` now reuses interned names. The one-argument dispatch
path checks the resolved function pointer before skipping the result
buffer, so aliases benefit and replacements still run.

#### Reference traffic

The same counters as above measured one fresh raw run of each compiler on
the updated input tree. The baseline was the saved pre-change build at
`3a76f73`. Its input here includes the new code generator, so the counts
differ slightly from the earlier profile. Each compiler emits its own
version of the generated C++.

| Per raw run | Previous LuaX | Updated LuaX | Reduction |
|---|---:|---:|---:|
| Retains | 7,020,151 | 6,400,228 | 8.8% |
| Releases | 7,020,120 | 6,400,197 | 8.8% |
| Pool requests | 661,900 | 505,491 | 23.6% |
| Owned strings | 324,692 | 177,787 | 45.2% |
| Measured string copy bytes | 32,253,981 | 28,057,132 | 13.0% |
| Objects reclaimed by final full GC | 59,300 | 498 | 99.2% |
| Generated C++ and header bytes | 1,233,985 | 1,150,740 | 6.7% |

The final collection has less work because reference counting releases
more objects as locals go out of scope. Releases between the completion
message and runtime cleanup rose from 77,577 to 197,280. AST construction
still makes 1,617,284 retains and C++ generation makes 4,210,669.

#### Release timings

Wall medians across 15 measured runs per configuration after one warm-up
include startup and teardown. Each translation used a fresh directory and
excluded C++ compilation. Lua 5.4 and updated LuaX produced identical
files within each output mode.

| Output | Previous LuaX | Updated LuaX | Lua 5.4 | Updated peak RSS | Lua peak RSS |
|---|---:|---:|---:|---:|---:|
| Raw | 165.32 ms | 153.04 ms | 152.92 ms | 38.4 MiB | 25.2 MiB |
| Formatted | 181.29 ms | 169.10 ms | 182.69 ms | 40.6 MiB | 27.0 MiB |

Raw output was effectively tied. A separate 13-run stage profile put
LuaX at 153.19 ms versus 154.10 ms for Lua 5.4, with LuaX ahead in nine
pairs. LuaX still spent more CPU time building the AST (30.41 versus
22.83 ms) and emitting C++ (88.85 versus 80.80 ms). Tokenization took
9.31 versus 25.56 ms. The wall interval after the completion message
was 8.38 versus 6.26 ms.

The standalone `benchmarks/recursive_calls.lua` results use 11 measured
runs per engine after one warm-up, alternating order and matching numeric
checksums. Times are median CPU milliseconds.

| Workload | Iterations | Previous LuaX | Updated LuaX | Lua 5.4 |
|---|---:|---:|---:|---:|
| Mixed type checks | 1,500,000 | 84.321 | 36.094 | 38.410 |
| Binary tree recursion | 25,000 | 10.668 | 10.468 | 20.883 |
| Recursive walk with captured table and final GC | 70,000 | 41.544 | 5.579 | 11.583 |

The five standard runtime workloads used byte-identical application
executables with their respective shared libraries. The geometric mean
of updated/previous CPU times was 1.011 in 11 runs and 1.003 in a
25-run repeat. The largest repeat regression was tables at +1.49%.
The separate seven-run regression gate passed, with matching checksums
and all 11 workloads ahead of Lua 5.4 by 1.11× to 7.07×.

### Generic iteration and nested helpers, 2026-12-28

The baseline here is the saved build with direct recursion and cached
type names from the preceding section. Both compilers processed the same
updated Lua sources. Each used its own generated code, headers and shared
library. The diagnostic builds counted operations separately from the
release builds used for timing.

Three sources of repeated reference counting stood out in the raw trace.

- Generic loops rebuilt the argument array on every iteration, then
  copied each result into the body. Generated loops now keep the state and
  control in the argument array, move out results and keep control separate
  from the first loop variable. The runtime borrows the key for `next` and
  writes the pair into inline result storage. It also follows sparse integer
  keys in the hash part instead of restarting iteration at the first hash key.
- Nested functions called simple local helpers through the variadic
  adapter. For example, the parser called `peek` about 119,000 times.
  Eligible calls now use the fixed-arity entry point. Expanding calls can
  still use the adapter, and both paths share the captured environment.
- A nested local helper allocated a closure environment on each visit to
  `collect_captured_names`. The generator now borrows bindings on the stack
  for synchronous local helpers when all uses are direct calls within
  the enclosing scope. Escaping functions retain owning environments.

| One fresh raw run | Previous LuaX | Updated LuaX | Reduction |
|---|---:|---:|---:|
| Retains | 6,401,388 | 5,508,538 | 13.9% |
| Releases | 6,401,357 | 5,508,507 | 13.9% |
| AST construction retains | 1,617,486 | 1,432,890 | 11.4% |
| C++ generation retains | 4,212,225 | 3,522,112 | 16.4% |
| C++ generation closure environments | 37,457 | 30 | 99.9% |
| All pool requests | 505,295 | 466,208 | 7.7% |
| Generated C++ and headers in bytes | 1,150,758 | 1,108,119 | 3.7% |

The reduction was 892,850 retains and 892,850 releases. Both versions
collected 526 objects by cycle detection across the entire run. The
remaining references still include owning stores into tables and results.

The fixed-arity `peek` still accounts for 357,702 AST retains. The three
sites are the boxed parameter copy (119,239), the intermediate array
read (119,239) and the returned token (119,224). Any further borrowing
needs to keep values alive if an indexing metamethod replaces a table
slot. In C++ generation, 2,030,745 retains shared the same out-of-line
`LuaValue` copy constructor in this trace. The immediate return address
does not distinguish its callers.

#### Release results

Both compilers and Lua 5.4.6 translated the current tree with `-t` into
fresh directories. Each measurement includes startup and exit and excludes
C++ compilation. The wall times below are medians of 15 runs after one
warm-up, with alternating order. Updated LuaX and Lua 5.4 generated
byte-identical files in both modes.

| Output | Previous LuaX | Updated LuaX | Lua 5.4 | Updated peak RSS | Lua peak RSS |
|---|---:|---:|---:|---:|---:|
| Raw | 154.05 ms | 149.44 ms | 152.03 ms | 38.2 MiB | 25.2 MiB |
| Formatted | 167.72 ms | 162.80 ms | 179.13 ms | 40.2 MiB | 26.9 MiB |

The new `benchmarks/iterator_calls.lua` workloads use 11 alternating runs
after one warm-up. The table reports median CPU milliseconds, excluding
startup and compilation. All three engines produced matching checksums.

| Workload | Iterations | Previous LuaX | Updated LuaX | Lua 5.4 |
|---|---:|---:|---:|---:|
| Pairs over 32 fields | 50,000 | 44.709 | 32.595 | 35.057 |
| Custom iterator over 32 keys | 30,000 | 46.185 | 43.731 | 30.221 |
| Nested caller, 32 lookups per pass | 60,000 | 69.175 | 68.759 | 62.704 |
| Direct helper with two captures | 350,000 | 15.961 | 5.817 | 37.048 |

The largest gains were 63.6% less time for the captured helper and 27.1%
less for `pairs`. The nested lookup workload changed by less than 1%.
Lua 5.4 remained faster on that workload and the custom iterator.

A separate 13-run `tooling/profile_self.py` comparison put LuaX ahead in
10 raw pairs (149.31 versus 153.34 ms) and all 13 formatted pairs (164.83
versus 180.62 ms). The raw margin was small. Native tokenization took
9.74 versus 25.61 ms of CPU time, but AST construction took 30.20 versus
22.61 ms and C++ generation took 84.44 versus 80.94 ms. The median wall
interval after the completion message was 8.86 versus 5.95 ms.

The five standard runtime groups used byte-identical application binaries
with their respective shared libraries. The geometric mean of the
updated/previous times was 1.0068 in 11 alternating runs and 1.0053 in
a 25-run repeat. Metatables took 2.57% longer on the repeat. The other
four groups changed by less than 0.2% each. The separate seven-run
regression gate passed, and the 11 standard and modernization groups
ran 1.13× to 7.23× as fast as Lua 5.4 with matching checksums.

### Smaller tables and faster lookups (2026-12-29)

M2 aims to reduce both execution time and peak memory across compiled Lua
programs. M1 (`ac2df14`) provides the baseline. All changes in this round
are in the C++ runtime or the C++ emitted for ordinary Lua constructs.

#### Where the memory went

The largest single saving in early raw self-transpilation trials came
from sharing metamethod lookups. The old runtime allocated a 152-byte
cache on each instance that looked up a metamethod. A diagnostic run
counted 37,853 allocations of that size. Sharing one lazy cache per
metatable reduced median peak RSS from 38.1 to 32.5 MiB. Keeping cycle
candidates at the front of the object registry brought it to 31.1 MiB.

Three further changes reduced storage and the cost of collection.

- On x86-64 the table header shrank from 112 to 80 bytes. A table uses
  the same space for one field, a short field list, or a pointer to a
  hash map. Dense array size and capacity use 32-bit counters. One bit
  marks inline storage, limiting the dense part to 2³¹ − 1 elements.
- The allocator finds each block's owner from its aligned 64 KiB page.
  This removes a 16-byte header from each slab allocation. A table with
  two inline array slots now fits in a 96-byte block.
- The cycle collector counts incoming references, then revisits reachable
  nodes to mark their children. It avoids copying all the edges and reuses
  the snapshot to hold unreachable objects. The extra traversal trades
  CPU work on live graphs for lower temporary memory use.

#### Generated code and lookups

Integer loops with a floating upper or lower limit now round that limit
once in the direction required by Lua. The control variable stays integral
when both the start and step are known integers. This matters for loops
that use the counter to compute a table index.

A nested read such as `rows[key][1]` can borrow a present row while
reading an array slot. The runtime takes ownership before a fallback
can invoke Lua and remove that row. For `rows[i].field` it checks that
the cached position still contains the correct key in the new row.
Dynamically built strings remember
their interned identity once used as keys. In-place concatenation clears
that identity. A nonrecursive local iterator also avoids allocating a
recursive closure cell, and a plain table length goes directly to an
integer.

Direct calls with simple numeric returns can feed arithmetic without
boxing intermediate results. For multiple returns, generated code saves
the numeric tuple and keeps ordinary Lua locals available for closures
and dynamic uses. Reassigned locals always read the updated binding.

#### Self-transpilation

M1, M2 and Lua 5.4.6 each translated the same checkout in fresh directories.
The figures are medians of 15 alternating runs after one warm-up, from
process startup through exit, including writes and excluding C++ compilation.
M2 and Lua 5.4 produced identical files within each mode. M1 ran its own
older generator, so its emitted C++ can differ.

| Mode | M1 wall | M2 wall | Lua wall | M1 peak RSS | M2 peak RSS | Lua peak RSS |
|---|---:|---:|---:|---:|---:|---:|
| Raw | 147.96 ms | 130.21 ms | 152.19 ms | 38.5 MiB | 25.5 MiB | 25.4 MiB |
| Formatted | 158.70 ms | 145.70 ms | 179.10 ms | 40.6 MiB | 26.9 MiB | 27.1 MiB |

M2 reduced peak RSS by about a third in each mode. The remaining
differences from Lua 5.4 are too small to claim a consistent memory lead.

A separate 13-run stage profile with two warm-ups put M2 ahead in all
13 pairs in each mode. Raw wall medians were 128.93 ms for M2 and
152.50 ms for Lua 5.4. The raw CPU medians for tokenization were 8.55
and 25.47 ms, respectively. Parsing remained slower in M2 (24.00 versus
22.69 ms), and C++ generation was close (80.71 versus 80.08 ms).

#### Table memory and lifetime

These are medians of 11 alternating runs after one warm-up, with
120,000 tables live at once. The first three rows measure CPU time from
construction through explicit full collection. The last measures
construction and four passes reading an inherited field. GNU time
reports peak RSS for the entire process. All checksums matched.

| Workload | M1 CPU | M2 CPU | Lua CPU | M1 peak RSS | M2 peak RSS | Lua peak RSS |
|---|---:|---:|---:|---:|---:|---:|
| Two-element literals | 15.67 ms | 11.64 ms | 13.65 ms | 25.4 MiB | 17.0 MiB | 17.0 MiB |
| Grown from empty | 17.58 ms | 13.38 ms | 20.24 ms | 25.3 MiB | 16.9 MiB | 16.8 MiB |
| Self-references | 24.06 ms | 16.32 ms | 21.10 ms | 28.8 MiB | 17.0 MiB | 20.5 MiB |
| Shared metatable | 34.21 ms | 13.73 ms | 17.18 ms | 42.0 MiB | 17.2 MiB | 15.0 MiB |

The [shared metatable workload](benchmarks/README.md#shared-metatables)
showed the largest reduction from M1, about 59% in peak RSS. Lua 5.4
still used about 2.2 MiB less than M2 there.

#### Other compiled workloads

The table gives median CPU milliseconds over 11 alternating runs after
one warm-up. Each program used the headers and library from its own build.
All three engines produced matching checksums. The final column divides
Lua 5.4 time by M2 time.

| Workload | Iterations | M1 | M2 | Lua 5.4 | Speedup |
|---|---:|---:|---:|---:|---:|
| `pairs` | 50,000 | 32.25 | 34.21 | 34.84 | 1.02× |
| `custom` | 30,000 | 44.28 | 24.87 | 30.01 | 1.21× |
| `helper` | 60,000 | 68.42 | 35.55 | 63.72 | 1.79× |
| `capture` | 350,000 | 5.78 | 5.11 | 37.15 | 7.27× |
| `counter` | 3,000,000 | 8.62 | 9.42 | 20.96 | 2.22× |
| `scatter` | 3,000,000 | 70.89 | 31.38 | 43.64 | 1.39× |
| `defaults` | 3,000,000 | 27.96 | 19.80 | 109.92 | 5.55× |
| `nested` | 20,000 | 10.77 | 11.50 | 17.50 | 1.52× |
| `fields` | 2,500 | 20.21 | 12.89 | 19.33 | 1.50× |
| `tags` | 2,500 | 8.11 | 8.15 | 24.58 | 3.02× |
| `array` | 2,500 | 3.58 | 3.73 | 14.95 | 4.01× |
| `type` | 1,500,000 | 35.66 | 20.29 | 37.10 | 1.83× |
| `tree` | 25,000 | 10.22 | 10.07 | 20.71 | 2.06× |
| `walk` | 70,000 | 5.56 | 5.52 | 11.23 | 2.04× |

The narrowest lead was `pairs`. A 21-run repeat measured 33.71 ms for
M2, 34.60 ms for Lua and 31.87 ms for M1.

#### Runtime suite and remaining gaps

The seven-run [runtime benchmark](benchmarks/README.md#runtime-benchmarks)
passed its historical regression check. The 11 groups had matching
checksums and speedups of 1.07× to 5.34× over Lua 5.4. Together with
the 18 focused cases above, M2 had lower median execution time than
Lua 5.4 in all 29 measured cases on this machine. The close results
may change with host load or hardware.

A separate comparison with M1 used 11 alternating runs at one million
iterations and seed 101. The geometric mean of M2/M1 times for calls,
tables, methods, metatables and mixed work was 1.0483. Mixed work took
7.5% less time, but calls went from 8.59 to 11.92 ms. In the modernization
fixtures closures went from 6.60 to 9.59 ms and multiple returns from
15.74 to 17.29 ms. The integer loop change exposes more mixed integer
and floating-point arithmetic at boxed call boundaries. These cases
remain targets for optimization.

The 200,000-iteration allocation workload creates short-lived tables and
closures. In 11 alternating runs its median process peak was 4.50 MiB
for M1, 4.52 MiB for M2 and 2.32 MiB for Lua 5.4. The large savings for
many simultaneously live tables do not carry over to this workload.

#!/usr/bin/env python3
"""Reproducible LuaX runtime benchmark and regression gate."""

from __future__ import annotations

import argparse
from decimal import Decimal
import json
import math
import pathlib
import statistics
import subprocess
import tempfile
import time


ROOT = pathlib.Path(__file__).resolve().parents[1]
DEFAULT_BASELINE = ROOT / "benchmarks" / "runtime_baseline.json"


def run(command: list[str], *, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        command,
        cwd=ROOT,
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=True,
    )


def compile_lua(luax: pathlib.Path, source: pathlib.Path, work: pathlib.Path, name: str) -> tuple[pathlib.Path, float, int]:
    # Every generated executable has an $ORIGIN Lua 5.4 shim. Keep compared
    # packages in separate output directories so the later build cannot
    # overwrite the earlier package's liblua5.4.so.0.
    output_dir = work / name
    output_dir.mkdir()
    build_dir = output_dir / "build"
    executable = output_dir / "program"
    started = time.perf_counter()
    run([str(luax), str(source), "-b", str(build_dir), "-o", str(executable), "-k"])
    build_seconds = time.perf_counter() - started
    generated_bytes = sum(path.stat().st_size for path in build_dir.glob("*.cpp"))
    generated_bytes += sum(path.stat().st_size for path in build_dir.glob("*.hpp"))
    return executable, build_seconds, generated_bytes


def parse_sample(output: str, expected_mode: str) -> tuple[str, float]:
    for line in reversed(output.splitlines()):
        fields = line.split()
        if fields and fields[0] == "BENCH":
            fields = fields[1:]
        if len(fields) == 3 and fields[0] == expected_mode:
            return fields[1], float(fields[2])
    raise RuntimeError(f"no benchmark record for {expected_mode!r} in output:\n{output}")


def measure(
    executable: pathlib.Path, count: int, seed: int, mode: str, warmups: int, runs: int,
    *, interpreter: str | None = None,
) -> dict[str, object]:
    command = [str(executable), str(count), str(seed), mode]
    if interpreter:
        command.insert(0, interpreter)
    for _ in range(warmups):
        run(command)

    samples: list[float] = []
    checksum: str | None = None
    for _ in range(runs):
        completed = run(command)
        current_checksum, elapsed = parse_sample(completed.stdout, mode)
        if checksum is None:
            checksum = current_checksum
        elif checksum != current_checksum:
            raise RuntimeError(f"unstable checksum for {mode}: {checksum} != {current_checksum}")
        samples.append(elapsed)

    return {
        "count": count,
        "seed": seed,
        "checksum": checksum,
        "median_seconds": statistics.median(samples),
        "samples_seconds": samples,
    }


def measure_rss(executable: pathlib.Path, count: int, seed: int) -> int | None:
    time_program = pathlib.Path("/usr/bin/time")
    if not time_program.exists():
        return None
    with tempfile.NamedTemporaryFile() as measurement:
        run([
            str(time_program), "-f", "%M", "-o", measurement.name,
            str(executable), str(count), str(seed), "allocations",
        ])
        measurement.seek(0)
        return int(measurement.read().decode("ascii").strip())


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--luax", type=pathlib.Path, default=ROOT / "build" / "luax")
    parser.add_argument(
        "--reference-luax", type=pathlib.Path,
        help="also benchmark a previous-package LuaX binary and use the live paired result for --check",
    )
    parser.add_argument(
        "--compare-lua", nargs="?", const="lua5.4", metavar="INTERPRETER",
        help="run the same workloads under Lua (default lua5.4) and verify numeric checksums",
    )
    parser.add_argument("--baseline", type=pathlib.Path, default=DEFAULT_BASELINE)
    parser.add_argument("--runs", type=int, default=7)
    parser.add_argument("--warmups", type=int, default=1)
    parser.add_argument("--quick", action="store_true", help="scale loop counts down for a smoke run")
    parser.add_argument("--check", action="store_true", help="fail if geometric-mean regression exceeds the baseline limit")
    parser.add_argument("--output", type=pathlib.Path, help="also write the JSON result to this path")
    args = parser.parse_args()

    baseline = json.loads(args.baseline.read_text())
    scale = 0.02 if args.quick else 1.0
    if args.quick and args.check:
        parser.error("--quick cannot be combined with --check")

    with tempfile.TemporaryDirectory(prefix="luax-modernization-bench-") as temp:
        work = pathlib.Path(temp)
        runtime_exe, runtime_build, runtime_size = compile_lua(
            args.luax.resolve(), ROOT / "tests" / "benchmark_runtime.lua", work, "runtime"
        )
        modernization_exe, modernization_build, modernization_size = compile_lua(
            args.luax.resolve(), ROOT / "tests" / "benchmark_modernization.lua", work, "modernization"
        )
        reference_exe: pathlib.Path | None = None
        if args.reference_luax:
            reference_exe, _, _ = compile_lua(
                args.reference_luax.resolve(), ROOT / "tests" / "benchmark_runtime.lua", work, "reference-runtime"
            )

        results: dict[str, object] = {
            "schema_version": 1,
            "runs": args.runs,
            "warmups": args.warmups,
            "quick": args.quick,
            "build_seconds": {
                "runtime": runtime_build,
                "modernization": modernization_build,
            },
            "generated_bytes": {
                "runtime": runtime_size,
                "modernization": modernization_size,
            },
            "groups": {},
        }

        groups = results["groups"]
        assert isinstance(groups, dict)
        for mode in ("calls", "tables", "methods", "metatables", "mixed"):
            config = baseline["groups"][mode]
            count = max(1, int(config["count"] * scale))
            groups[mode] = measure(runtime_exe, count, config["seed"], mode, args.warmups, args.runs)

        reference_groups: dict[str, object] = {}
        if reference_exe:
            for mode in ("calls", "tables", "methods", "metatables", "mixed"):
                config = baseline["groups"][mode]
                count = max(1, int(config["count"] * scale))
                reference_groups[mode] = measure(
                    reference_exe, count, config["seed"], mode, args.warmups, args.runs
                )
            results["reference_groups"] = reference_groups

        modernization_groups = {
            "coroutine_create": (500, 101),
            "yield_round_trip": (10000, 101),
            "nested_coroutines": (1000, 101),
            "closures": (1000000, 101),
            "multi_return": (1000000, 101),
            "allocations": (200000, 101),
        }
        for mode, (configured_count, seed) in modernization_groups.items():
            count = max(1, int(configured_count * scale))
            groups[mode] = measure(modernization_exe, count, seed, mode, args.warmups, args.runs)

        if args.compare_lua:
            interpreted = {}
            for mode, native in groups.items():
                fixture = "benchmark_modernization.lua" if mode in modernization_groups else "benchmark_runtime.lua"
                sample = measure(
                    ROOT / "tests" / fixture, native["count"], native["seed"], mode,
                    args.warmups, args.runs, interpreter=args.compare_lua,
                )
                # LuaX can print whole numbers in scientific notation.
                if Decimal(native["checksum"]) != Decimal(sample["checksum"]):
                    raise RuntimeError(
                        f"{mode} checksum mismatch: LuaX {native['checksum']}, Lua {sample['checksum']}"
                    )
                if native["median_seconds"]:
                    sample["luax_speedup"] = sample["median_seconds"] / native["median_seconds"]
                interpreted[mode] = sample
            results["interpreter"] = args.compare_lua
            results["interpreted_groups"] = interpreted

        results["allocation_max_rss_kb"] = measure_rss(
            modernization_exe, max(1, int(200000 * scale)), 101
        )

        ratios = []
        non_coroutine_ratios = []
        for mode, config in baseline["groups"].items():
            measured = groups.get(mode)
            if measured is not None:
                ratio = measured["median_seconds"] / config["median_seconds"]
                ratios.append(ratio)
                if mode != "yield_round_trip":
                    non_coroutine_ratios.append(ratio)
        geomean_ratio = math.exp(sum(math.log(value) for value in ratios) / len(ratios))
        non_coroutine_geomean_ratio = math.exp(
            sum(math.log(value) for value in non_coroutine_ratios) / len(non_coroutine_ratios)
        )
        results["baseline_geomean_ratio"] = geomean_ratio
        results["baseline_geomean_regression"] = geomean_ratio - 1.0
        results["non_coroutine_geomean_ratio"] = non_coroutine_geomean_ratio
        results["non_coroutine_geomean_regression"] = non_coroutine_geomean_ratio - 1.0
        results["allowed_geomean_regression"] = baseline["allowed_geomean_regression"]

        gate_ratio = non_coroutine_geomean_ratio
        gate_source = "recorded_baseline"
        if reference_groups:
            paired_ratios = [
                groups[mode]["median_seconds"] / reference_groups[mode]["median_seconds"]
                for mode in ("calls", "tables", "methods", "metatables", "mixed")
            ]
            gate_ratio = math.exp(sum(math.log(value) for value in paired_ratios) / len(paired_ratios))
            gate_source = "live_reference"
            results["live_reference_geomean_ratio"] = gate_ratio
            results["live_reference_geomean_regression"] = gate_ratio - 1.0
        results["gate_source"] = gate_source
        results["gate_geomean_ratio"] = gate_ratio
        results["gate_geomean_regression"] = gate_ratio - 1.0

        encoded = json.dumps(results, indent=2, sort_keys=True) + "\n"
        print(encoded, end="")
        if args.output:
            args.output.write_text(encoded)

        if args.check and gate_ratio - 1.0 > baseline["allowed_geomean_regression"]:
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

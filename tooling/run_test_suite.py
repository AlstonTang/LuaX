#!/usr/bin/env python3
"""Compile and run every tracked LuaX test program in isolation."""

from __future__ import annotations

import argparse
import pathlib
import subprocess
import tempfile
import time


ROOT = pathlib.Path(__file__).resolve().parents[1]
UNSUPPORTED = {
    "test_parallel.lua": "covers the deferred coroutine.create_parallel/coroutine.await compatibility extension",
}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--luax", type=pathlib.Path, default=ROOT / "build" / "luax")
    parser.add_argument("--match", action="append", help="only run tests whose filenames contain this text")
    parser.add_argument("--timeout", type=float, default=60.0)
    parser.add_argument("--include-unsupported", action="store_true")
    args = parser.parse_args()

    tests = sorted((ROOT / "tests").glob("test_*.lua"))
    if args.match:
        tests = [path for path in tests if any(fragment in path.name for fragment in args.match)]
    if not tests:
        parser.error("no tests selected")

    started = time.perf_counter()
    with tempfile.TemporaryDirectory(prefix="luax-suite-") as temp:
        root = pathlib.Path(temp)
        passed = 0
        skipped = 0
        for index, source in enumerate(tests, start=1):
            name = source.stem
            if source.name in UNSUPPORTED and not args.include_unsupported:
                skipped += 1
                print(f"SKIP {index:02d}/{len(tests):02d} {name}: {UNSUPPORTED[source.name]}", flush=True)
                continue
            build_dir = root / f"{name}-build"
            executable = root / name
            compile_result = subprocess.run(
                [str(args.luax.resolve()), str(source), "-b", str(build_dir), "-o", str(executable)],
                cwd=ROOT,
                text=True,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
            )
            if compile_result.returncode != 0:
                print(compile_result.stdout, end="")
                print(f"FAIL {name}: compilation exited {compile_result.returncode}")
                return compile_result.returncode
            try:
                test_result = subprocess.run(
                    [str(executable), "suite-argument"],
                    cwd=ROOT,
                    text=True,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    timeout=args.timeout,
                )
            except subprocess.TimeoutExpired as error:
                print(error.stdout or "", end="")
                print(f"FAIL {name}: exceeded {args.timeout:g} seconds")
                return 124
            if test_result.returncode != 0:
                print(test_result.stdout, end="")
                print(f"FAIL {name}: exited {test_result.returncode}")
                return test_result.returncode
            passed += 1
            print(f"PASS {index:02d}/{len(tests):02d} {name}", flush=True)

    print(
        f"supported suite passed: {passed} programs, {skipped} explicit unsupported skip(s) "
        f"in {time.perf_counter() - started:.2f} seconds"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

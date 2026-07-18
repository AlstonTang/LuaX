#!/usr/bin/env python3
"""Compare selected Lua 5.4 semantics with a generated LuaX executable."""

from __future__ import annotations

import argparse
import os
import pathlib
import subprocess
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[1]
SOURCE = ROOT / "tests" / "differential_lua54.lua"


def run(
    command: list[str], *, env: dict[str, str] | None = None, check: bool = True
) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        command,
        cwd=ROOT,
        env=env,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=check,
    )


def normalized(output: str) -> list[str]:
    return [" ".join(line.split()) for line in output.splitlines() if line.strip()]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--luax", type=pathlib.Path, default=ROOT / "build" / "luax")
    parser.add_argument("--lua", default="lua5.4")
    parser.add_argument("--sanitize", action="store_true")
    parser.add_argument("--alloc-stats", action="store_true")
    args = parser.parse_args()

    reference = run([args.lua, str(SOURCE)])
    with tempfile.TemporaryDirectory(prefix="luax-differential-") as temp:
        root = pathlib.Path(temp)
        build_dir = root / "build"
        executable = root / "differential"
        compile_command = [str(args.luax.resolve()), str(SOURCE), "-b", str(build_dir), "-o", str(executable), "-k"]
        if args.sanitize:
            compile_command.extend(["-O", "0", "--sanitize"])
        if args.alloc_stats:
            compile_command.append("--alloc-stats")
        run(compile_command)

        environment = os.environ.copy()
        if args.sanitize:
            environment["ASAN_OPTIONS"] = "detect_leaks=0:halt_on_error=1"
            environment["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
        candidate = run([str(executable)], env=environment, check=False)

    if candidate.returncode != 0:
        print(candidate.stdout, end="")
        print(candidate.stderr, end="")
        return candidate.returncode

    expected = normalized(reference.stdout)
    actual = normalized(candidate.stdout)
    if expected != actual:
        print("Lua 5.4 output:")
        print("\n".join(expected))
        print("LuaX output:")
        print("\n".join(actual))
        return 1
    if args.alloc_stats and "LUAX_ALLOC_STATS" not in candidate.stderr:
        print("allocation telemetry was enabled but produced no report")
        return 1
    print(f"Lua 5.4 differential: {len(expected)} cases match")
    if args.sanitize:
        print("ASan/UBSan differential executable completed without a diagnostic")
    if args.alloc_stats:
        print("LUAX_ALLOC_STATS telemetry report detected")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

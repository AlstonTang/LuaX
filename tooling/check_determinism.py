#!/usr/bin/env python3
"""Verify byte-identical LuaX self-transpilation output."""

from __future__ import annotations

import argparse
import pathlib
import subprocess
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[1]


def generate(command: list[str], build_dir: pathlib.Path, output: pathlib.Path) -> None:
    subprocess.run(
        command + ["-r", "-t", "src/luax.lua", "-b", str(build_dir), "-o", str(output)],
        cwd=ROOT,
        check=True,
        stdout=subprocess.DEVNULL,
    )


def compare(left: pathlib.Path, right: pathlib.Path) -> None:
    left_files = sorted(path.relative_to(left) for path in left.iterdir() if path.is_file())
    right_files = sorted(path.relative_to(right) for path in right.iterdir() if path.is_file())
    if left_files != right_files:
        raise RuntimeError(f"generated file sets differ: {left_files} != {right_files}")
    changed = [str(path) for path in left_files if (left / path).read_bytes() != (right / path).read_bytes()]
    if changed:
        raise RuntimeError("non-deterministic generated files: " + ", ".join(changed))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--luax", type=pathlib.Path, default=ROOT / "build" / "luax")
    parser.add_argument("--lua", default="lua5.4")
    args = parser.parse_args()

    with tempfile.TemporaryDirectory(prefix="luax-determinism-") as temp:
        root = pathlib.Path(temp)
        native_a, native_b = root / "native-a", root / "native-b"
        lua_a, lua_b = root / "lua-a", root / "lua-b"
        shared_output = root / "shared" / "luax"
        for directory in (native_a, native_b, lua_a, lua_b):
            directory.mkdir()
        generate([str(args.luax.resolve())], native_a, shared_output)
        generate([str(args.luax.resolve())], native_b, shared_output)
        generate([args.lua, "src/luax.lua"], lua_a, shared_output)
        generate([args.lua, "src/luax.lua"], lua_b, shared_output)
        compare(native_a, native_b)
        compare(lua_a, lua_b)
        compare(native_a, lua_a)
        generated_bytes = sum(
            path.stat().st_size
            for path in native_a.iterdir()
            if path.suffix in {".cpp", ".hpp"}
        )
    print(
        "deterministic generation: native/native, lua/lua, and native/lua outputs match; "
        f"generated C++/headers={generated_bytes} bytes"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

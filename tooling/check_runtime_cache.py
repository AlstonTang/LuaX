#!/usr/bin/env python3
"""Verify cached shared/static runtime artifacts and generated-build reuse."""

from __future__ import annotations

import pathlib
import subprocess
import tempfile
import time


ROOT = pathlib.Path(__file__).resolve().parents[1]
CACHE = ROOT / ".luax-cache" / "runtime-o3-stats0-san0-native0-lto0"


def compile_program(source: str, output: pathlib.Path, static: bool = False) -> float:
    command = [
        "lua5.4",
        "src/luax.lua",
        f"tests/{source}",
        "-o",
        str(output),
        "-b",
        str(output.parent / f"{output.name}-build"),
        "-k",
    ]
    if static:
        command.append("--static-runtime")
    started = time.perf_counter()
    subprocess.run(command, cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
    return time.perf_counter() - started


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="luax-runtime-cache-") as temporary:
        root = pathlib.Path(temporary)
        first = root / "first"
        second = root / "second"
        static = root / "static"

        first_seconds = compile_program("test_arg.lua", first)
        archive = CACHE / "libluax_runtime.a"
        shared = CACHE / "liblua5.4.so.0.0.0"
        if not archive.is_file() or not shared.is_file():
            raise RuntimeError("runtime cache did not produce static and shared artifacts")
        archive_mtime = archive.stat().st_mtime_ns

        second_seconds = compile_program("test_call_abi.lua", second)
        if archive.stat().st_mtime_ns != archive_mtime:
            raise RuntimeError("unchanged runtime archive was rebuilt for a second program")
        subprocess.run([str(second)], cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
        shared_dynamic = subprocess.check_output(
            ["readelf", "-d", str(second)], text=True
        )
        if "Shared library: [liblua5.4.so.0]" not in shared_dynamic:
            raise RuntimeError("shared executable does not depend on the LuaX shim")
        if "$ORIGIN" not in shared_dynamic:
            raise RuntimeError("shared executable does not have an $ORIGIN runpath")
        if not (root / "liblua5.4.so.0").is_file():
            raise RuntimeError("Lua 5.4 shim was not copied beside the executable")

        compile_program("test_call_abi.lua", static, static=True)
        subprocess.run([str(static)], cwd=ROOT, check=True, stdout=subprocess.DEVNULL)
        static_dynamic = subprocess.check_output(
            ["readelf", "-d", str(static)], text=True
        )
        if "Shared library: [liblua5.4.so.0]" not in static_dynamic:
            raise RuntimeError("static executable did not retain the C-module shim")
        static_symbols = subprocess.check_output(
            ["readelf", "--dyn-syms", "--wide", str(static)], text=True
        )
        if "lua_gettop@@LUA_5.4" not in static_symbols:
            raise RuntimeError("static executable does not export versioned C API symbols")
        generated_cmake = (second.parent / "second-build" / "CMakeLists.txt").read_text()
        if (
            "lib/lua_object.cpp" in generated_cmake
            or "lib/pool_allocator.cpp" in generated_cmake
            or "LIB_SOURCES" in generated_cmake
        ):
            raise RuntimeError("generated project still recompiles runtime sources")

    print(
        "runtime cache gate passed: "
        f"first_program_build={first_seconds:.3f}s "
        f"cached_program_build={second_seconds:.3f}s"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

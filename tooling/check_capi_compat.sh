#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "$0")/.." && pwd)
work_dir=$(mktemp -d /tmp/luax-capi-compat.XXXXXX)
trap 'rm -rf "$work_dir"' EXIT

cmake -S "$repo_root" -B "$work_dir/runtime" -DCMAKE_BUILD_TYPE=Release
cmake --build "$work_dir/runtime" -j2

gcc -std=c11 -fPIC -shared \
	-I"$repo_root/include" "$repo_root/tests/capi/fixture.c" \
	-L/usr/lib/x86_64-linux-gnu -l:liblua5.4.so.0 \
	-o "$work_dir/fixture-system.so"

gcc -std=c11 -fPIC -shared \
	-I"$repo_root/include" "$repo_root/tests/capi/fixture.c" \
	-L"$work_dir/runtime" -l:liblua5.4.so.0 \
	-o "$work_dir/fixture-luax.so"

c++ -std=c++20 -I"$repo_root/include" \
	"$repo_root/tests/test_capi_compat.cpp" \
	-L"$work_dir/runtime" -l:liblua5.4.so.0 -ldl \
	-Wl,-rpath,"$work_dir/runtime" \
	-o "$work_dir/capi-host"

LD_LIBRARY_PATH="$work_dir/runtime" \
	"$work_dir/capi-host" "$work_dir/fixture-system.so"
LD_LIBRARY_PATH="$work_dir/runtime" \
	"$work_dir/capi-host" "$work_dir/fixture-luax.so"

lua5.4 "$repo_root/src/luax.lua" "$repo_root/tests/cmodule_compat.lua" \
	-o "$work_dir/generated/test_cmodule" -b "$work_dir/generated/build" -k
"$work_dir/generated/test_cmodule" "$work_dir/fixture-system.so"
"$work_dir/generated/test_cmodule" "$work_dir/fixture-luax.so"

lua5.4 "$repo_root/src/luax.lua" "$repo_root/tests/cmodule_compat.lua" \
	-o "$work_dir/generated-static/test_cmodule" \
	-b "$work_dir/generated-static/build" -k --static-runtime
"$work_dir/generated-static/test_cmodule" "$work_dir/fixture-system.so"
"$work_dir/generated-static/test_cmodule" "$work_dir/fixture-luax.so"

readelf -d "$work_dir/runtime/liblua5.4.so.0.0.0" |
	grep -q 'Library soname: \[liblua5.4.so.0\]'
readelf --version-info "$work_dir/runtime/liblua5.4.so.0.0.0" |
	grep -q 'LUA_5.4'
readelf -d "$work_dir/generated/test_cmodule" |
	grep -q 'Library runpath: \[\$ORIGIN'
readelf --dyn-syms --wide "$work_dir/generated-static/test_cmodule" |
	grep 'lua_gettop@@LUA_5.4' >/dev/null

echo "Lua 5.4 C module compatibility gate passed"

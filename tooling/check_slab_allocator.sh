#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "$0")/.." && pwd)
work_dir=$(mktemp -d /tmp/luax-slab-allocator.XXXXXX)
trap 'rm -rf "$work_dir"' EXIT

c++ -std=c++20 -O2 -pthread -I"$repo_root/include" \
	"$repo_root/tests/test_slab_allocator.cpp" \
	"$repo_root/lib/pool_allocator.cpp" \
	-o "$work_dir/slab"
"$work_dir/slab"

c++ -std=c++20 -O1 -g -pthread \
	-fsanitize=address,undefined -fno-omit-frame-pointer \
	-I"$repo_root/include" \
	"$repo_root/tests/test_slab_allocator.cpp" \
	"$repo_root/lib/pool_allocator.cpp" \
	-o "$work_dir/slab-sanitize"
ASAN_OPTIONS=detect_leaks=0 "$work_dir/slab-sanitize"

echo "slab allocator gate passed (normal and ASan/UBSan)"

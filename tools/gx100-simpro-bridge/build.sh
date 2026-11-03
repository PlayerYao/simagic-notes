#!/usr/bin/env bash
set -euo pipefail
task_dir="$(cd -- "$(dirname -- "$0")" && pwd)"
task_zig="${ZIG:-zig}"
if [[ "$("$task_zig" version)" != "0.15.2" ]]; then
  echo "Zig 0.15.2 is required; set ZIG to an existing installation." >&2
  exit 1
fi
task_build_dir="${GXBRIDGE_BUILD_DIR:-$task_dir/build}"
mkdir -p "$task_build_dir"
export ZIG_GLOBAL_CACHE_DIR="${ZIG_GLOBAL_CACHE_DIR:-$task_build_dir/zig-global-cache}"
export ZIG_LOCAL_CACHE_DIR="${ZIG_LOCAL_CACHE_DIR:-$task_build_dir/zig-cache}"
"$task_zig" c++ -target x86_64-windows-gnu -std=c++17 -O2 -g -shared \
  -fno-exceptions -fno-rtti \
  "$task_dir/native/bridge.cpp" "$task_dir/native/calibration.cpp" \
  "$task_dir/native/forward.S" "$task_dir/native/hid.def" \
  -lbcrypt -luser32 -o "$task_build_dir/hid.dll"
printf 'Built %s\n' "$task_build_dir/hid.dll"

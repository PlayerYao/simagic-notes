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
export ZIG_LOCAL_CACHE_DIR="${ZIG_LOCAL_CACHE_DIR:-$task_build_dir/zig-cache-tests}"
# Pure tests only: no bridge.cpp, HID transport, or device commands are linked.
"$task_zig" c++ -target x86_64-windows-gnu -std=c++17 -O2 \
  "$task_dir/native/calibration_test.cpp" "$task_dir/native/calibration.cpp" \
  -o "$task_build_dir/calibration-test.exe"
"$task_zig" c++ -target x86_64-windows-gnu -std=c++17 -O2 \
  "$task_dir/native/fresh_lock_test.cpp" -o "$task_build_dir/fresh-lock-test.exe"
if [[ "${GXBRIDGE_RUN_TESTS:-1}" == "1" ]]; then
  "$task_build_dir/calibration-test.exe"
  "$task_build_dir/fresh-lock-test.exe"
fi

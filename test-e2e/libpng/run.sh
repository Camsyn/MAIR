#!/usr/bin/env bash
set -euo pipefail

case_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source_dir=$(realpath -m -- "${LIBPNG_E2E_SOURCE:-$case_dir/source}")
source_url=https://github.com/pnggroup/libpng.git
source_commit=92c853c34e41570504baa48b8a8169e53b188324

build_case() {
  local build_dir=$1
  cmake -S "$case_dir" -B "$build_dir" -G Ninja \
    -DLIBPNG_SOURCE_DIR="$source_dir" -DCMAKE_C_COMPILER="$CC" -DCMAKE_C_FLAGS="$CFLAGS"
  cmake --build "$build_dir" --target pngtest --parallel "$JOBS"
}

set_workload() {
  binary=$1/pngtest
  workload=(env -C "$1" "$binary" --strict "$source_dir/pngtest.png")
}

source "$case_dir/../run-library-case.sh"

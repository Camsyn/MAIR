#!/bin/bash
# Sourced by the libpng and libxml2 case entry points.
set -euo pipefail
unset BASH_ENV ENV

repo_dir=$(cd -- "$case_dir/../.." && pwd)
metrics=$repo_dir/test-e2e/metrics
out=$case_dir/build/metrics
export CC=${E2E_CC:-$repo_dir/build/xclang}
export LLVM_BIN=${LLVM_BIN:-/home/camsyn/kits/llvm/23/bin}
export JOBS=${JOBS:-$(nproc)} CCACHE_DISABLE=1
if [[ ! -x "$CC" || ! -x "$LLVM_BIN/clang" ]]; then
  echo 'Build xclang and set LLVM_BIN to the LLVM 23 bin directory.' >&2
  exit 1
fi

temp_root=$repo_dir/.temp/null/$(date +%Y%m%d_%H%M)
mkdir -p "$temp_root"
TMPDIR=$(mktemp -d "$temp_root/${case_dir##*/}.XXXXXXXX")
export TMPDIR

run_variant() (
  local sanitizer=$1 variant=$2 label=$1/$2
  local build_dir=$case_dir/build/$label
  local binary
  local -a workload
  export CFLAGS="-O2 -g -$sanitizer"
  if [[ $variant == mair ]]; then
    export MAIR=1 CFLAGS="$CFLAGS -mair-stats"
  else
    unset MAIR
  fi
  if [[ $sanitizer == asan ]]; then
    export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=1:halt_on_error=1}
    export ASAN_SYMBOLIZER_PATH=${ASAN_SYMBOLIZER_PATH:-$LLVM_BIN/llvm-symbolizer}
  else
    export TSAN_OPTIONS=${TSAN_OPTIONS:-halt_on_error=1}
    export TSAN_SYMBOLIZER_PATH=${TSAN_SYMBOLIZER_PATH:-$LLVM_BIN/llvm-symbolizer}
  fi
  mkdir -p "$build_dir"
  echo "== ${case_dir##*/} $label =="
  build_case "$build_dir" 2>&1 | tee -a "$build_dir/build.log"
  if [[ $variant == mair ]] && ! grep -Eq '^  functions [1-9]' "$build_dir/build.log"; then
    echo "No functions processed by MAIR in $build_dir/build.log" >&2
    exit 1
  fi
  set_workload "$build_dir"
  if ! nm "$binary" | grep -w "__${sanitizer}_init" >/dev/null; then
    echo "Missing $sanitizer runtime in $binary" >&2
    exit 1
  fi
  "${workload[@]}"
  local args=(--label "$label" --out "$out")
  "$metrics/collect-size.sh" "${args[@]}" --binary "$binary"
  "$metrics/collect-instrumentation.sh" "${args[@]}" --objects "$build_dir"
  "$metrics/collect-time.sh" "${args[@]}" -- "${workload[@]}"
  "$metrics/collect-perf.sh" "${args[@]}" -- "${workload[@]}"
)

if [[ ! -d $source_dir ]]; then
  git init -q "$TMPDIR/source"
  git -C "$TMPDIR/source" fetch --depth 1 "$source_url" "$source_commit"
  git -C "$TMPDIR/source" checkout -q --detach FETCH_HEAD
  mkdir -p "$(dirname "$source_dir")"
  mv -T "$TMPDIR/source" "$source_dir"
fi
if [[ $(git -C "$source_dir" rev-parse HEAD) != "$source_commit" ]]; then
  echo "Expected $source_commit in $source_dir" >&2
  exit 1
fi
git -C "$source_dir" diff --exit-code HEAD --
if [[ ${E2E_REBUILD:-0} == 1 && -d $case_dir/build ]]; then
  retired=$repo_dir/.temp/recyclebin/$(date +%Y%m%d_%H%M)/${TMPDIR##*/}
  mkdir -p "$retired"
  mv "$case_dir/build" "$retired/"
fi
mkdir -p "$out"
for kind in size instrumentation time perf; do
  : > "$out/$kind.tsv"
done
for sanitizer in asan tsan; do
  for variant in baseline mair; do
    run_variant "$sanitizer" "$variant"
  done
done
for kind in size instrumentation time perf; do
  "$metrics/print-$kind.sh" --out "$out"
done

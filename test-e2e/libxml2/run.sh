#!/bin/bash
set -euo pipefail

case_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
source_dir=${LIBXML2_E2E_SOURCE:-$case_dir/source}
source_url=https://gitlab.gnome.org/GNOME/libxml2.git
source_commit=962bd10d01151d29190567e2d15ccf641be55063

build_case() {
  local build_dir=$1
  cmake -S "$source_dir" -B "$build_dir" -G Ninja \
    -DCMAKE_C_COMPILER="$CC" -DCMAKE_C_FLAGS="$CFLAGS" -DCMAKE_BUILD_TYPE= \
    -DBUILD_SHARED_LIBS=OFF -DLIBXML2_WITH_PROGRAMS=ON \
    -DLIBXML2_WITH_THREADS=ON -DLIBXML2_WITH_XPATH=ON \
    -DLIBXML2_WITH_PYTHON=OFF -DLIBXML2_WITH_TESTS=OFF
  cmake --build "$build_dir" --target xmllint --parallel "$JOBS"
}

set_workload() {
  binary=$1/xmllint
  local query='/catalog[count(book)=2 and book[1]/@id="a" and book[1]/title="Salt & Pepper" and book[2]/@id="b" and sum(book/@pages)=240]/@edition[.="spring"]'
  workload=("$binary" --xpath "$query" "$case_dir/catalog.xml")
}

source "$case_dir/../run-library-case.sh"

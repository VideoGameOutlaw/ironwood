#!/bin/sh
# Builds Ironwood without CMake. Usage: ./build.sh [release|debug|asan|tsan|seqcst] [CXX]
# Output goes to build/<mode>/: ironwood-tests, ironwood-explore (with the planted bugs
# compiled in as runtime flags), ironwood-bench. Works from any directory.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
mode=${1:-release}
cxx=${2:-${CXX:-c++}}
out="$here/build/$mode"
common="-std=c++20 -Wall -Wextra -Wshadow -ffp-contract=off -I$here/include -pthread"
case "$mode" in
  release) flags="-O2" ;;
  debug) flags="-O0 -g" ;;
  asan) flags="-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer" ;;
  tsan) flags="-O1 -g -fsanitize=thread" ;;
  seqcst) flags="-O2 -DIRONWOOD_FORCE_SEQ_CST" ;;
  *) echo "unknown mode: $mode" >&2; exit 2 ;;
esac
mkdir -p "$out/obj" "$out/obj-plants"
objs=""
pobjs=""
for src in "$here"/src/*.cpp; do
  base=$(basename "$src" .cpp)
  # shellcheck disable=SC2086
  $cxx $common $flags -c "$src" -o "$out/obj/$base.o"
  # shellcheck disable=SC2086
  $cxx $common $flags -DIRONWOOD_PLANTS -c "$src" -o "$out/obj-plants/$base.o"
  objs="$objs $out/obj/$base.o"
  pobjs="$pobjs $out/obj-plants/$base.o"
done
# shellcheck disable=SC2086
$cxx $common $flags "$here"/tests/*.cpp $objs -o "$out/ironwood-tests"
# shellcheck disable=SC2086
$cxx $common $flags -DIRONWOOD_PLANTS "$here/tools/explore.cpp" $pobjs -o "$out/ironwood-explore"
# shellcheck disable=SC2086
$cxx $common $flags "$here/bench/bench.cpp" $objs -o "$out/ironwood-bench"
echo "built $mode binaries in $out"

#!/bin/sh
# Runs the schedule explorer on each planted bug with a fixed strategy and checks that it is
# caught, then checks that every scenario passes with no bug planted.
# Usage: tools/planted.sh [path/to/ironwood-explore]   (default: build/release/ironwood-explore)
# Exits non-zero if a planted bug goes unnoticed or a clean scenario fails.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
bin=${1:-$here/build/release/ironwood-explore}
missed=0
# expect pass|fail SCENARIO PLANT|- SCHEDULES|- [explorer options...]: SCHEDULES, unless "-", is
# the exact number of schedules the explorer must report (the search is deterministic).
expect() {
  want=$1 scenario=$2 plant=$3 count=$4
  shift 4
  if [ "$plant" = "-" ]; then
    set -- run "$scenario" "$@" --expect "$want"
  else
    set -- run "$scenario" --plant "$plant" "$@" --expect "$want"
  fi
  if out=$("$bin" "$@" 2>&1) && { [ "$count" = "-" ] || echo "$out" | head -n 1 | grep -q " after $count schedule"; }; then
    echo "ok      $scenario $plant: $(echo "$out" | sed -n '2p;1p' | tr '\n' ' ')"
  else
    echo "WRONG   $scenario $plant (expected $want, schedules $count)"
    echo "$out" | sed 's/^/        /'
    missed=$((missed + 1))
  fi
}
# Each planted bug, caught by depth-first search within two preemptions.
# The counts are the ones quoted in the README.
expect fail msq-ebr msq-no-help 23 --bound 2
expect fail treiber-ebr treiber-aba 7 --bound 2
expect fail set-ebr list-no-mark 507 --bound 2
expect fail treiber-hp hp-no-validate 20 --bound 2
expect fail ring ring-seq-off-by-one 1 --bound 2
# The same bugs under PCT with fixed seeds (three threads where the scenario has them).
expect fail msq-ebr msq-no-help - --mode pct --seed 1 --runs 2000 --depth 2
expect fail treiber-ebr treiber-aba - --mode pct --seed 1 --runs 2000 --depth 3
expect fail set-ebr list-no-mark - --mode pct --seed 1 --runs 2000 --depth 3
expect fail treiber-hp hp-no-validate - --mode pct --seed 1 --runs 2000 --depth 2
expect fail ring ring-seq-off-by-one - --mode pct --seed 1 --runs 2000 --depth 2
# No bug planted: everything passes, except the documented ring-strict property.
expect pass msq-ebr - 1464 --bound 2
expect pass msq-hp - 2468 --bound 2
expect pass treiber-ebr - 1925 --bound 2
expect pass treiber-hp - 1448 --bound 2
expect pass set-ebr - 1542 --bound 2
expect pass set-hp - 4106 --bound 2
expect pass map-ebr - 4372 --bound 2
expect pass ring - 240 --bound 2
expect pass msq-3 - 285 --bound 1
expect pass map-hp - 120 --bound 1
expect fail ring-strict - 4 --bound 2
if [ "$missed" -ne 0 ]; then
  echo "$missed expectation(s) not met"
  exit 1
fi
echo "all planted bugs caught, all clean scenarios pass"

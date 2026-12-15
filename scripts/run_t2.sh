#!/bin/sh
# One command for a (short-lived) multi-node machine: build, capture the environment, calibrate,
# validate first-touch, then run the full benchmark with the machine's tier tag.
set -eu
TIER=T2; SCALE=full; OUT=
while [ $# -gt 0 ]; do
  case $1 in
    --tier) TIER=$2; shift 2;;
    --scale) SCALE=$2; shift 2;;
    *) OUT=$1; shift;;
  esac
done
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=${OUT:-$ROOT/results/$(hostname)-$(date +%Y%m%d-%H%M%S)}
B=$ROOT/build-bench
mkdir -p "$OUT"
for V in native v2; do   # second build checks that results are not an AVX artifact
  FL="-march=native"; [ $V = v2 ] && FL="-march=x86-64-v2"
  cmake -S "$ROOT" -B "$B-$V" -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS="$FL" -DNUMART_BUILD_TESTS=OFF >/dev/null
  cmake --build "$B-$V" -j"$(nproc)" --target numart_bench topo_dump >/dev/null
done
sh "$ROOT/scripts/capture_env.sh" "$OUT" "$B-native/examples/topo_dump"
for V in native v2; do
  D=$OUT/$V; mkdir -p "$D"
  "$B-$V/benchmarks/numart_bench" calibrate --tier "$TIER" --out "$D"
  "$B-$V/benchmarks/numart_bench" firsttouch --tier "$TIER" --out "$D"
  "$B-$V/benchmarks/numart_bench" run --tier "$TIER" --scale "$SCALE" --out "$D"
done
echo "results in $OUT  (raw.csv is the source of truth; summary/comparisons are derived)"

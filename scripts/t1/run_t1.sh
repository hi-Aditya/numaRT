#!/bin/sh
# T1: functional validation on an EMULATED 2-node NUMA machine (QEMU TCG + stock Ubuntu kernel).
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
W=${1:-/tmp/numart-t1}; mkdir -p "$W/kernel"
KVER=${KVER:-7.0.0-44-generic}
if [ ! -e "$W/kx/boot/vmlinuz-$KVER" ]; then
  (cd "$W/kernel" && apt-get download "linux-image-$KVER")
  mkdir -p "$W/kx" && dpkg -x "$W"/kernel/linux-image-"$KVER"_*.deb "$W/kx"
fi
cmake -S "$ROOT" -B "$W/build" -DNUMART_BUILD_BENCHMARKS=ON -DNUMART_BENCH_OPENMP=OFF -DCMAKE_EXE_LINKER_FLAGS=-static >/dev/null
cmake --build "$W/build" -j"$(nproc)" >/dev/null
gcc -O2 -Wall -static -o "$W/init" "$ROOT/scripts/t1/init.c"
B=$W/build
printf '%s\n' /tests/topo_dump /tests/test_topology /tests/test_numa_memory /tests/test_runtime /tests/test_stealing /tests/test_stress \
  /tests/test_bench \
  "/tests/numart_bench calibrate --tier T1 --out /tmp/c --calib-mib 8 --reps 3" "cat /tmp/c/calibration_verdict.txt" \
  "/tests/numart_bench firsttouch --tier T1 --out /tmp/f" "cat /tmp/f/firsttouch.csv" \
  "/tests/numart_bench selftest --tier T1 --out /tmp/s" "cat /tmp/s/meta.txt" "cat /tmp/s/placement_comparisons.csv" > "$W/run.list"
python3 "$ROOT/scripts/t1/mkinitramfs.py" "$W/initrd.gz" "$W/init" "$W/run.list" \
  "$B/examples/topo_dump" "$B/tests/test_topology" "$B/tests/test_numa_memory" \
  "$B/tests/test_runtime" "$B/tests/test_stealing" "$B/tests/test_stress" "$B/tests/test_bench" "$B/benchmarks/numart_bench"
"$ROOT/scripts/t1/run_qemu.sh" "$W/kx/boot/vmlinuz-$KVER" "$W/initrd.gz" "${T1_TIMEOUT:-2400}" | tee "$W/t1.log"
grep -a -q "=== T1 GUEST END failed=0 ===" "$W/t1.log"   # exit status = verdict

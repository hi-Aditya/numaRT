# T1: emulated 2-node NUMA validation

`run_t1.sh [workdir]` builds static test binaries, boots a stock Ubuntu kernel under
`qemu-system-x86_64 -accel tcg` with 4 vCPUs / 2 NUMA nodes (cpus 0-1 and 2-3, 1 GiB each,
distance 10/20), runs the test suites from an initramfs, and exits 0 only if every suite passed.
No KVM, root-in-guest tooling or busybox is needed: `init.c` is the whole userspace and
`mkinitramfs.py` writes the cpio archive.

**What T1 proves:** correctness against the real kernel's multi-node sysfs and NUMA syscalls
(discovery, first touch, mbind, interleave, move_pages, get_mempolicy) and that the scheduler
suites still pass when the machine really has two nodes.

**What T1 does not prove:** anything about speed. TCG timing says nothing about local vs remote
latency/bandwidth. Do not quote any timing from a T1 run.

Needs: `qemu-system-x86`, `apt-get` (downloads `linux-image-$KVER`), cmake, g++ with static libs.
Reference runs: `docs/results/phase4_T1_qemu_2node_guest.log` (Phase 4, memory + scheduler suites) and `docs/results/phase5_T1_qemu_2node_guest.log` (adds the benchmark harness: tests, calibration, first-touch, selftest).

#!/bin/sh
# Boot a 2-node NUMA guest under QEMU TCG (software emulation; no KVM needed).
KERNEL=$1; INITRD=$2; T=${3:-900}
exec timeout "$T" qemu-system-x86_64 -accel tcg -machine q35 -cpu max -smp 4 -m 2G \
  -object memory-backend-ram,id=m0,size=1G -object memory-backend-ram,id=m1,size=1G \
  -numa node,nodeid=0,cpus=0-1,memdev=m0 -numa node,nodeid=1,cpus=2-3,memdev=m1 \
  -numa dist,src=0,dst=1,val=20 \
  -kernel "$KERNEL" -initrd "$INITRD" \
  -append "console=ttyS0 panic=-1 loglevel=3 transparent_hugepage=madvise" \
  -nographic -no-reboot

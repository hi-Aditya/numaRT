#!/usr/bin/env python3
"""Free page cache on one NUMA node without root: bind-allocate GB of anonymous memory on that node (the kernel
reclaims clean cache to satisfy a strict bind), report the node's free memory, then exit and release everything.
usage: free_node_cache.py NODE GB
"""
import ctypes, mmap, os, sys

node, gb = int(sys.argv[1]), float(sys.argv[2])
size = int(gb * (1 << 30)) & ~0xFFF
libc = ctypes.CDLL(None, use_errno=True)

def node_free_gb():
    for l in open(f"/sys/devices/system/node/node{node}/meminfo"):
        if "MemFree" in l:
            return int(l.split()[3]) / (1 << 20)

m = mmap.mmap(-1, size, flags=mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS)
addr = ctypes.addressof(ctypes.c_char.from_buffer(m))
mask = ctypes.c_ulong(1 << node)
MPOL_BIND, SYS_mbind = 2, 237   # x86_64
if libc.syscall(SYS_mbind, ctypes.c_void_p(addr), ctypes.c_ulong(size), MPOL_BIND, ctypes.byref(mask), 64 + 1, 0) != 0:
    sys.exit(f"mbind failed: {os.strerror(ctypes.get_errno())}")
print(f"node {node} free before: {node_free_gb():.1f} GB")
step = 1 << 30
for off in range(0, size, step):
    ctypes.memset(addr + off, 1, min(step, size - off))
print(f"node {node} free while holding {size / (1 << 30):.1f} GB: {node_free_gb():.1f} GB")
del m  # (released at exit)

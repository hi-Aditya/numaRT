#!/usr/bin/env python3
"""Build a gzip'd cpio (newc) initramfs. No cpio/busybox needed.
usage: mkinitramfs.py OUT init_binary run_list file[:guestpath] ..."""
import gzip, os, stat, sys

def hdr(ino, mode, nlink, size, name, rdev=(0, 0)):
    n = name.encode() + b"\0"
    h = "070701" + "".join("%08X" % v for v in
        (ino, mode, 0, 0, nlink, 0, size, 0, 0, rdev[0], rdev[1], len(n), 0))
    b = h.encode() + n
    return b + b"\0" * (-len(b) % 4)

class W:
    def __init__(s): s.buf = bytearray(); s.ino = 1
    def add(s, name, mode, data=b"", nlink=1, rdev=(0, 0)):
        s.buf += hdr(s.ino, mode, nlink, len(data), name, rdev); s.ino += 1
        s.buf += data + b"\0" * (-len(data) % 4)
    def done(s): s.add("TRAILER!!!", 0); return bytes(s.buf)

out, init, runlist, *files = sys.argv[1:]
w = W()
for d in ("proc", "sys", "dev", "tests", "tmp", "bin"):
    w.add(d, stat.S_IFDIR | 0o755, nlink=2)
w.add("init", stat.S_IFREG | 0o755, open(init, "rb").read())
w.add("tests/run.list", stat.S_IFREG | 0o644, open(runlist, "rb").read())
for f in files:
    src, _, dst = f.partition(":")
    dst = dst or "tests/" + os.path.basename(src)
    w.add(dst, stat.S_IFREG | 0o755, open(src, "rb").read())
open(out, "wb").write(gzip.compress(w.done(), 6))

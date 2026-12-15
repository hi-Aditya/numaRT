#!/bin/sh
# Capture everything a benchmark result depends on into DIR/env.json (stored next to the results).
set -u
DIR=${1:?usage: capture_env.sh DIR [topo_dump]}
TOPO=${2:-}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$DIR"
export NUMART_ROOT="$ROOT" NUMART_TOPO="$TOPO" NUMART_DIR="$DIR"
python3 - <<'PY'
import json, os, platform, subprocess, time

def run(cmd):
    try:
        return subprocess.run(cmd, shell=True, capture_output=True, text=True, timeout=30).stdout.strip() or None
    except Exception:
        return None

def read(p):
    try:
        return open(p).read().strip()
    except Exception:
        return None

root = os.environ["NUMART_ROOT"]
topo = os.environ.get("NUMART_TOPO") or ""
cpuinfo = read("/proc/cpuinfo") or ""
flags = next((l for l in cpuinfo.splitlines() if l.startswith("flags")), "")
nodes = {}
base = "/sys/devices/system/node"
if os.path.isdir(base):
    for n in sorted(os.listdir(base)):
        if n.startswith("node") and n[4:].isdigit():
            nodes[n] = {"cpulist": read(f"{base}/{n}/cpulist"), "distance": read(f"{base}/{n}/distance"),
                        "meminfo_total": next((l for l in (read(f"{base}/{n}/meminfo") or "").splitlines() if "MemTotal" in l), None)}
caches = {}
for i in range(8):
    d = f"/sys/devices/system/cpu/cpu0/cache/index{i}"
    if os.path.isdir(d):
        caches[f"index{i}"] = {"level": read(d + "/level"), "type": read(d + "/type"), "size": read(d + "/size")}
env = {
    "captured_unix": int(time.time()),
    "hostname": platform.node(),
    "kernel": platform.release(),
    "kernel_cmdline": read("/proc/cmdline"),
    "distro": (read("/etc/os-release") or "").replace("\n", "; "),
    "hypervisor_flag": " hypervisor" in flags + " ",
    "cpu_model": next((l.split(":", 1)[1].strip() for l in cpuinfo.splitlines() if l.startswith("model name")), None),
    "lscpu": run("lscpu"),
    "numa_nodes": nodes,
    "caches_cpu0": caches,
    "numactl_H": run("numactl -H 2>/dev/null"),
    "numa_balancing": read("/proc/sys/kernel/numa_balancing"),
    "thp_enabled": read("/sys/kernel/mm/transparent_hugepage/enabled"),
    "perf_event_paranoid": read("/proc/sys/kernel/perf_event_paranoid"),
    "cpu_governor": read("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor"),
    "cgroup": run("cat /proc/self/cgroup"),
    "cgroup_cpu_max": read("/sys/fs/cgroup/cpu.max"),
    "loadavg_at_start": read("/proc/loadavg"),
    "meminfo_head": "; ".join((read("/proc/meminfo") or "").splitlines()[:4]),
    "compiler": run("c++ --version | head -1"),
    "cmake_cxx_flags": run(f"grep -E '^CMAKE_(BUILD_TYPE|CXX_FLAGS)' {os.environ['NUMART_DIR']}/../build/CMakeCache.txt 2>/dev/null | tr '\\n' ' '"),
    "git_commit": run(f"git -C {root} rev-parse HEAD"),
    "git_dirty": bool(run(f"git -C {root} status --porcelain")),
    "topo_dump": json.loads(run(topo + " --json")) if topo and run(topo + " --json") else None,
}
json.dump(env, open(os.path.join(os.environ["NUMART_DIR"], "env.json"), "w"), indent=2)
print("wrote", os.path.join(os.environ["NUMART_DIR"], "env.json"))
PY

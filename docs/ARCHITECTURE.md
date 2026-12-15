# NumaRT — Architecture (Phase 0 proposal)

Status: **proposal, awaiting approval. No implementation exists yet.**

## 1. Question the architecture must serve

> How effectively can a topology-aware scheduler balance memory locality
> against load balancing compared with conventional thread-pool scheduling?

Every component below exists to make that question answerable by experiment.
Anything that does not is out of scope.

## 2. Audit of the development machine (measured, not assumed)

| Item | Finding | Consequence |
|---|---|---|
| CPUs | 2 vCPUs (ids 0,1), 1 socket, no SMT, Intel Xeon (family 6 model 173, Granite Rapids class), **KVM guest** (Firecracker-style microVM; `systemd-detect-virt` reports `docker`) | Too small for scaling or stealing studies. Useful for correctness only. |
| NUMA | **1 node** (`node0`, cpulist 0-1, 7.8 GiB) | **No NUMA claim can be made from this machine.** |
| Affinity | `Cpus_allowed_list: 0-1`, `Mems_allowed_list: 0`; no cgroup cpu.max/cpuset files visible | Discovery must still read the mask; cgroup limits cannot be exercised here. |
| Kernel | 6.18, `CONFIG_NUMA=y`, **`CONFIG_NUMA_EMU` not set**, `numa_balancing=0` | No `numa=fake`. Cannot fake nodes on this kernel. |
| NUMA syscalls | `mbind`, `get_mempolicy`, `move_pages` (query mode), `getcpu` all work. `mbind` to node 1 → `EINVAL` | Raw syscalls are usable and the failure path is real and testable. |
| Compilers | g++ 13.3, clang++ 18.1 (both with ASan, UBSan, TSan working); CMake 3.28, Ninja, valgrind | C++20 incl. `std::jthread` works. TSan runs. |
| libnuma | runtime `libnuma.so.1` present, **headers (`numa.h`/`numaif.h`) absent**; `libnuma-dev` installable via apt | See DESIGN §6: use raw syscalls, no link dependency. |
| oneTBB / OpenMP | `libgomp` present; `libtbb-dev`, `libomp-dev` installable | External comparison is feasible, optional CMake target. |
| Counters | `perf` binary missing; `perf_event_open` SW `cpu-migrations` **works**, HW counters **unavailable** (VM); `/proc/self/sched` exposes `nr_migrations`; `getrusage(RUSAGE_THREAD)` works; `/proc/self/numa_maps` works | Migrations, context switches and page placement are measurable without HW PMU. LLC-miss / remote-access counters are not. |
| Misc | no `/dev/kvm`, no cpufreq governor, THP = `madvise`, `std::hardware_destructive_interference_size` = 64 | QEMU-based NUMA emulation here would be TCG (slow) and functional-only. Frequency scaling cannot be controlled or observed. |
| Repo | `/home/user` was not a git repo, nothing to preserve | Project created at `/home/user/numart`, `git init` only. |

**Conclusion:** Phases 1–4 and correctness testing can be done here. Any
statement about NUMA *performance* requires a separate multi-node machine
(see ROADMAP §3 and BENCHMARK_PLAN §2). That machine is a hard dependency for
Phase 5/6 claims, not an optional extra.

## 3. Component overview

```
                 ┌────────────────────────────────────────────────────┐
                 │                    Runtime (public)                │
                 │  submit / parallel_for / wait / shutdown / stats   │
                 └───────┬──────────────────────────────┬─────────────┘
                         │                              │
              ┌──────────▼─────────┐          ┌─────────▼──────────┐
              │ Topology (immutable│          │  Stats / Diagnostics│
              │ snapshot, cached)  │          │  per-worker counters│
              └──────────┬─────────┘          └─────────▲──────────┘
                         │ placement + victim order     │
              ┌──────────▼─────────────────────────────┴──────────┐
              │ Scheduler core                                     │
              │  Worker[0..W-1]: { id, cpu, node, Deque+mutex,     │
              │                    counters, victim_order[] }      │
              │  Parking (eventcount)   Completion (pending count) │
              └────────────────────────────────────────────────────┘

   NumaBuffer (allocator)  ── independent of scheduler; used by benchmarks
                              and by users who want node-bound memory
```

Four library modules, each one header + one source file:

1. **`topology`** — `Topology discover(...)`. Pure data out. Reads sysfs and
   the affinity mask once. No threads, no scheduler knowledge.
2. **`runtime`** — workers, deques, scheduler loop, parking, completion,
   exceptions, shutdown, stats.
3. **`numa_memory`** — `NumaBuffer` RAII allocation bound to a node, page
   placement query.
4. **`stats`** — plain structs and a snapshot function (may live inside `runtime`).

Support code (not part of the library): `tests/` (tiny in-repo harness),
`benchmarks/` (workloads, baseline pool, harness), `examples/` (topology dump,
hello-parallel-for), `scripts/` (environment capture).

## 4. Data flow of one task

1. `submit(task, hint)` → pick target worker queue (hint node → a worker on that
   node; from a worker thread → its own queue; otherwise round-robin).
2. `pending++` (before the push — see DESIGN §4.3), push under that queue's mutex.
3. Wake a parked worker if any exist.
4. A worker: pop own queue (LIFO) → steal same node (FIFO from victim) → steal
   remote (nearest node first) → bounded retry → park.
5. Execute; exception captured; `pending--` (release); if it hit zero, notify
   `wait()`ers.

## 5. What the runtime deliberately does not do

No dependency graphs, futures, continuations, coroutines, nested `parallel_for`,
dynamic resizing, lock-free deques, task priorities, cancellation, or multiple
scheduler implementations. The conventional thread-pool baseline lives in
`benchmarks/` only and is ~100 lines; it is a comparison subject, not a runtime
feature.

## 6. Dependencies

Required: C++20 compiler (GCC ≥ 12 or Clang ≥ 16), CMake ≥ 3.20, Linux ≥ 4.x
headers (`<linux/mempolicy.h>`). Optional, benchmark-only: oneTBB, OpenMP.
Test framework: none (in-repo harness). `libnuma` is **not** a dependency.

# Phase 3 profile: scheduling overhead and queue-lock contention

**Tier T0.** 2 vCPUs, 1 NUMA node, KVM guest. These numbers describe scheduling
*overhead with empty tasks*. They say nothing about NUMA locality, and the
4-worker rows are oversubscribed (4 workers pinned onto 2 cpus), so they are not
scalability data. Raw output (with the environment block the tool prints) is
committed unedited:

- `docs/results/phase3_overhead_probe_T0_run1.md`
- `docs/results/phase3_overhead_probe_T0_run2.md`

Reproduce: `cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DNUMART_BUILD_TESTS=OFF &&
cmake --build build-release && ./build-release/benchmarks/overhead_probe 7 200000`
(GCC 13.3, `-O3`, 1 warmup + 7 timed repetitions per cell, median reported).

**Noise.** Run 2 / run 1 per-item cost ratios across the 28 comparable cells ranged
0.71-1.49; the largest swings (1.39-1.49) are external-submit rows with 2 or 4
workers. Only effects far outside that band are claimed below. Differences between `random` and
`topology-aware` are inside the noise, which is the expected result on one node
(the two policies see the same topology) and is **not** evidence about either.

## Findings the data supports

1. **Stealing a tiny task costs about 0.7 microseconds, and parallelism cannot repay that for empty tasks.**
   Fan-out of 200k empty tasks from one worker: 85-105 ns/item with no stealing (the
   producer runs everything itself) versus 480-1190 ns/item with stealing on, i.e.
   roughly 5-13x slower. In those runs 99.7-100% of tasks were executed via a steal.
   Real tasks will be larger (the benchmark plan's smallest grain is 64 elements), so
   this is a lower bound on useful task size, not a defect, but it must be measured at
   realistic grains in Phase 5 before any conclusion about policy.
2. **Parking dominates external-submit cost, and `spin_sweeps` is the knob.**
   2 workers, topology-aware, 200k external submits: `spin_sweeps=1` -> 1662 ns/item and
   354k parks; `2` -> 592 ns/item; `16` -> 418; `128` -> 391 ns/item with 14 parks;
   `1024` -> 377. Every submit that finds its target asleep pays a futex wake. The
   default stays at 2 for now: more spinning burns CPU that memory-bandwidth
   benchmarks need, and the right value depends on hardware this machine cannot show.
   Revisit in Phase 5 on real hardware.
3. **For fan-out, parking is not the bottleneck.** The same ablation leaves fan-out at
   165-177 ms regardless of `spin_sweeps` (parks fall from 7.9k to 6).
4. **`parallel_for` with grain=1 gets slower per item when workers are added, while queue locks are idle.**
   1 worker: 69 ns/item. 2 workers: 198-256 ns/item. In those runs the queue-lock
   contended fraction was about 0.00% (46 of 2.8M acquisitions) and there were only
   ~40 steals. So the deque mutexes are not what is being paid for here. The remaining
   shared state touched once or more per task is the global `pending` counter, the
   per-loop `remaining` counter, and the heap allocation of each `Task` (allocated by
   one thread, possibly freed by another). Which of those dominates is **not
   measured**; it needs `perf c2c` or a counter-sharding experiment on real hardware.
5. **At coarse grain the overhead disappears.** `parallel_for` grain=4096 over 10M
   items: 0.2-0.3 ns/item; 1 -> 2 workers: 2.76 ms -> 1.57 ms (1.76x on 2 vCPUs).

## What this does and does not say about the lock-free-deque question

The brief allows a lock-free deque only if profiling shows queue contention is a
significant bottleneck. Measured contended-acquisition fractions:

| situation | contended / acquisitions |
|---|---|
| `parallel_for` (both grains) | ~0.00-0.05% |
| external submit, 1 producer | 1-9% |
| fan-out with stealing | 3.5-10% |

A contended `std::mutex` acquisition blocks in the kernel and can cost microseconds
on a VM, so a 5-10% contended rate on a path with about two acquisitions per task
**could** account for a meaningful share of the ~0.7 us steal cost. The counters
therefore neither justify nor rule out a lock-free deque. They do show that in the
workloads where tasks are not trivially small (`parallel_for`) the locks are not
contended. **Decision: no lock-free deque proposal now.** The cheaper candidates
below should be tried first because each is a few lines, and none needs new
concurrency theory.

## Candidate follow-ups (not implemented; each needs your approval to be added)

- **Steal-half** (listed as [OPEN] in DESIGN.md): cuts lock acquisitions per stolen
  task; testable directly against finding 1.
- **Sharded / per-worker `pending` and per-loop counters**: the "cost accepted in v1".
  Finding 4 is the first evidence that it matters.
- **Small-task allocation** (per-worker free list or small-buffer `Task`): attacks the
  cross-thread free in findings 1 and 4.
- **Larger default `spin_sweeps`**: finding 2; hardware-dependent, decide on T2 data.

Each should be judged by Phase 5 results on a multi-core, ideally multi-node,
machine; this VM can only show that they are worth testing.

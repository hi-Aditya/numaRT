# NumaRT — Benchmark Plan (Phase 0 proposal)

Status: **harness implemented (Phase 5); no T2 result set exists** (T0 illustration only, see `RESULTS.md`). This file keeps the
Phase 0 proposal text; section 9 records what was built and where it deviates. No
benchmark number is written into any document unless a run produced it, and nothing
measured so far counts as evidence about NUMA (single-node T0 + emulated T1 only).

## 1. Hypotheses (stated before measuring)

The central question has measurable sub-claims. Each can fail.

- **H1 (overhead):** per-worker deques with pinning have lower scheduling
  overhead than a single-queue pool at small grains. *Measurable on any machine.*
- **H2 (balance):** on irregular workloads, stealing recovers most of the
  imbalance: efficiency of C/D ≫ static partitioning. *Any machine.*
- **H3 (locality):** when tasks have data affinity to a node, preferring
  same-node steals (D) reduces remote-node execution and improves time/bandwidth
  versus topology-blind stealing (C). *Needs ≥ 2 real nodes (T2).*
- **H4 (cost of strictness):** D can lose to C when load is badly imbalanced
  across nodes, because it delays crossing nodes. Whether it does, and where the
  crossover is, is the actual answer to the central question. *T2.*

A falsified hypothesis is a valid result and will be reported as such.

## 2. Configurations (one scheduler implementation, plus one baseline)

| ID | Description | How built |
|---|---|---|
| A | Sequential | plain loop, no runtime |
| B | **Conventional fixed pool**: one shared FIFO queue, one mutex + condvar, unpinned workers | `benchmarks/baseline_pool.hpp` (~100 lines, benchmark-only, not shipped) |
| B′ | Per-worker deques, **unpinned**, random stealing | `Runtime` with `pin=false, steal=Random` — free ablation |
| C | **Pinned**, per-worker deques, random (topology-blind) stealing | `Runtime` with `pin=true, steal=Random` |
| D | **Pinned, topology-aware** (same-node first, then remote by distance) | `Runtime` with `pin=true, steal=TopologyAware` |
| E | External runtime (OpenMP `parallel for schedule(dynamic)`; oneTBB `parallel_for` if installed) | optional CMake targets, never required |

B→B′ isolates per-worker queues; B′→C isolates pinning; C→D isolates the
topology-aware policy. This ladder is what lets the report attribute effects
instead of just reporting a winner.

Same worker count, same grain, same input, same placement of data across all
configurations of a given experiment.

## 3. Workloads

All workloads are deterministic given a seed, **self-verify** with a checksum
that must match configuration A (preventing dead-code elimination and silently
wrong schedulers), and report the work they did.

1. **Compute-bound.** Per-element integer/FP mixing function, fixed iteration
   count, no memory traffic beyond registers/L1.
   Sweeps: grain ∈ {64, 256, 1k, 4k, 16k, 64k} at fixed total work → overhead
   curve; plus an *empty-task throughput* microbench (tasks/s) to bound
   per-task cost. Measures overhead and strong scaling (H1).
2. **Streaming memory.** STREAM-triad-like `a[i] = b[i] + s*c[i]` over arrays each
   ≥ 4× the largest cache level reported by the machine, minimum 1 GiB per array
   (rule: the VM here reports a 504 MiB L3 — a real host-socket figure shared with
   other tenants, not capacity this guest can rely on; never size from `lscpu`
   alone — confirm by the bandwidth plateau in the calibration benchmark). Bandwidth convention
   stated explicitly (bytes counted = 3 × 8 per element, ignoring write-allocate).
   Data-placement factor (below) is the main variable.
3. **Random memory access.** Table ≫ LLC. Each task performs K independent
   random 64-bit reads using a per-task seeded PRNG.
   - 3a *partition-affine:* a task's indices fall in its home block (data has a
     home node) — the NUMA-friendly case.
   - 3b *global uniform:* indices over the whole table — expected ≈ (N−1)/N
     remote accesses regardless of scheduling; a control that D must **not**
     appear to improve (if it does, something is wrong).
   Independent reads measure throughput under memory-level parallelism. Pure
   latency is measured separately by pointer-chasing in the calibration
   benchmark.
4. **Irregular tasks.**
   - 4a `parallel_for` with heavy-tailed per-iteration cost (Pareto, shape and seed
     recorded) and a pathological case (all cost in the first 5% of the range).
   - 4b deterministic recursive spawn tree (UTS-like): node children derived from
     a hash of the parent, so total node count is schedule-independent and
     checkable. Exercises `submit`-from-task and steal chains.
   Measures load balance and steal behavior (H2, H4).

### Data placement factor (applies to 2, 3, 4a)
This is the factor that makes locality measurable at all; stealing policy only
matters if data has a home.
- **P-owner:** array partitioned into W contiguous blocks; each block bound
  with `NumaBuffer::allocate_on_node(block_node)`. Task blocks are seeded to a
  worker on the block's node.
- **P-single:** whole array on node 0 (as if initialized by one thread).
- **P-interleave:** pages round-robin across nodes (`MPOL_INTERLEAVE`-style via
  per-page binding).
- **P-firsttouch:** initialized by pinned plain threads using the same partition
  (separate microbenchmark validating the first-touch claim; scheduler is not
  used for init because steal order would make first touch nondeterministic).

Primary comparisons use P-owner (D should have its best case) and P-single
(D's worst case; most threads remote regardless of policy).

## 4. Metrics

| Metric | Source | Notes |
|---|---|---|
| Wall time per run | `steady_clock` around the region | median, min, p95, MAD over repetitions |
| Throughput | work units / time | elements/s, tasks/s, nodes/s |
| Speedup, efficiency | vs A at the same size; efficiency = speedup / workers; also vs B | |
| Bandwidth (workload 2) | bytes / time, STREAM convention | |
| Task distribution | per-worker `executed_*` counters | imbalance = max/mean tasks (and max/mean busy time with detailed stats) |
| Local / same-node / remote steals, failed steals | runtime counters | |
| **Remote-chunk fraction** | per chunk: executing worker's node vs data home node (known from block map); counted in the benchmark, one array lookup per chunk | **Direct locality metric that needs no hardware counters** — the primary H3 evidence on VMs where PMU is absent |
| Page placement | `move_pages` query on sampled pages, before and after each run | confirms data actually sits where P-owner claims, and that nothing migrated (auto-balancing) |
| CPU migrations | `/proc/self/task/<tid>/sched` `se.nr_migrations`, plus optional `perf_event_open` SW event | |
| Context switches | `getrusage(RUSAGE_THREAD)` voluntary/involuntary | |
| HW counters (LLC miss, remote DRAM) | **not planned** — unavailable on this VM; on bare-metal T2 `perf stat` may be added as supplementary evidence only | |

## 5. Methodology

- **Warmup:** ≥ 3 untimed runs per configuration (page-fault population, branch
  and cache warm, worker wake). Page-faulting the data happens in setup, not in
  the timed region.
- **Repetitions:** ≥ 15 timed runs per (workload, config, thread count, size,
  placement) cell; more if the median absolute deviation exceeds 3 % of the median.
- **Interleaving:** configurations are run in randomized round-robin order across
  repetitions, not config-by-config, so thermal/host drift is spread over all
  configs instead of biasing the last one.
- **Fresh runtime per measurement block**; the pool is created before timing.
- **Thread-count sweep:** 1, 2, 4, … up to cores per node (**within-node scaling**),
  then the full machine (**across-node scaling**). A NUMA effect should
  appear/grow specifically at the node boundary; that discontinuity is the
  strongest evidence.
- **Statistics:** report median and a bootstrap 95 % CI of the median; claims of
  difference require non-overlapping CIs *and* a ≥ 5 % effect, else reported
  as "no measurable difference". No cherry-picked best run.
- **Controls:** SMT policy fixed and stated (`OnePerCore` default); benchmark
  process pinned away from workers; no other load; `numa_balancing=0` (else
  tagged); THP mode recorded; CPU governor/turbo recorded or noted as
  unobservable; compiler `-O3 -DNDEBUG -march=native` and a second build with
  `-march=x86-64-v2` to check results are not an AVX artifact.
- **Environment capture** (`scripts/capture_env.sh` → `env.json` stored next to
  every result file): `lscpu`, `topo_dump` JSON, kernel + cmdline, distro,
  compiler + flags, git commit + dirty flag, `numa_balancing`, THP,
  `perf_event_paranoid`, cgroup limits, hypervisor flag, `/proc/meminfo` node
  split, `numactl -H` if present, load average at start.
- **Raw data:** every repetition written to CSV/JSON; summary tables are derived
  by a script from raw files. Plots (if any) are generated from the same files.
- **Honesty guards built into the harness:**
  1. If the machine has 1 NUMA node, the harness prints "overhead/scaling only"
     and **refuses to emit a C-vs-D or placement comparison table**.
  2. If calibration finds no local/remote asymmetry, the NUMA tables carry a
     banner saying so.
  3. Results are tagged with environment tier (T0/T1/T2).
  4. Checksum mismatch aborts the run.

## 6. Calibration benchmark (Benchmark 0) — proposed addition
Before trusting any T2 machine, measure a node×node matrix with pinned threads
and node-bound buffers: streaming bandwidth (all cores of source node reading
data on target node) and pointer-chase latency. This (a) validates the
environment (ROADMAP §3, criterion 2), (b) gives the expected local/remote cost
that results are interpreted against, and (c) reuses the NumaBuffer and
pinning code, so it costs ~150 lines. I treat it as part of the benchmark
harness rather than a new feature; flagging it so it isn't a surprise.

## 7. What this machine (T0) can and cannot produce

Can: correctness of every workload; checksum equality across A/B/B′/C/D;
scheduling overhead (compute-bound, empty-task throughput, 1–2 threads);
load-balancing behavior on 2 workers (weak, but the code path is exercised);
harness self-tests.
Cannot: any locality result; scaling beyond 2 threads; reliable absolute numbers
(KVM guest, shared host, no governor visibility, 2 vCPUs of unknown host mapping).
T0 numbers will be labeled "harness validation, not evidence."

## 8. Threats to validity (will be restated in RESULTS.md)
- vNUMA on shared cloud hosts may not map to physical domains.
- Random victim selection (C) can accidentally be mostly same-node on small
  machines (e.g. 2 nodes → ~50 % same-node by chance); the effect size of D
  shrinks with fewer nodes. Node count and per-node core count are reported.
- Mutex-deque and global `pending_` costs may dominate at fine grain and mask
  the policy effect; grain sweep and the empty-task microbench quantify this.
- AVX/turbo frequency effects differ per workload; recorded, not controlled.
- Streaming bandwidth saturates with few cores per node; thread-count sweep
  shows where, so "D didn't help" is not confused with "memory already saturated."
- Results apply to the tested hardware generation and kernel only.

## 9. What Phase 5 built (and how it differs from the proposal)

Code: `benchmarks/{stats,baseline_pool,exec,segarray,workloads,harness,calibrate}.hpp`,
`benchmarks/numart_bench.cpp`, `scripts/capture_env.sh`, `scripts/run_t2.sh`,
`tests/test_bench.cpp`. Commands: `numart_bench calibrate | firsttouch | run | selftest`.

- **Configurations:** A, B, Bp (B'), C, D as proposed, plus **S** (pinned, no stealing =
  static partitioning, the H2 baseline) and an optional **E** (OpenMP dynamic) that is only
  compiled when OpenMP is found (`-DNUMART_BENCH_OPENMP=OFF` to drop it). CSV spells B' as `Bp`.
  The attribution ladder in `comparisons.csv`: B->Bp, Bp->C, C->D, S->C.
- **Workloads:** compute-bound (grain sweep at the full machine, thread sweep at grain 4096),
  empty-task throughput, stream triad, random access 3a (partition-affine) and 3b (uniform
  control), irregular 4a (Pareto-like, shape 1, and the 5 %-heavy pathological case) and the
  deterministic UTS-like spawn tree 4b (optionally with ALL roots hinted to node 0, the
  cross-node-imbalance case for H4, only on >= 2 nodes). Every workload self-verifies against A.
- **Placement factor:** `owner`, `single`, `interleave` (`MPOL_INTERLEAVE`, not per-page
  binding as the proposal said) and `firsttouch` (pinned plain threads initialise). Placement is
  MEASURED with `move_pages` after initialisation; a cell whose pages are < 99 % where claimed is
  skipped, never recorded. `numart_bench firsttouch` is the standalone first-touch validation
  with a negative control.
- **Locality metric:** `remote_frac` = share of locality-defined work executed on a node other
  than the data's measured home node (needs no hardware counters). Not defined for interleave or
  for the 3b control.
- **Methodology implemented:** warmup, randomised interleaving of configurations each round,
  adaptive extra rounds while MAD > 3 % of the median, deterministic bootstrap CI of the median
  (2000 resamples), claim rule = disjoint CIs AND >= 5 % time reduction relative to the slower
  cell. Sequential reference A is timed for fewer rounds (5) and pinned to worker 0's cpu.
  Page drift is sampled before/after every run (`page_drift` column).
- **Guards (all unit-tested, see `tests/test_bench.cpp`):** checksum mismatch aborts the run (exit 3);
  stream output is poisoned before verified runs so skipped chunks cannot pass on stale data;
  on one node C->D is written as `not measured (single node)` and `placement_comparisons.csv`
  holds no rows; a multi-node machine REQUIRES `--tier` (T0 refused there, T2 refused on one
  node); comparisons carry `UNCALIBRATED` when no calibration verdict exists.
- **Calibration rule was tightened after the T1 run:** the first rule (either metric >= 1.10x)
  declared "asymmetry measured" on the EMULATED guest from 3 noisy bandwidth samples while latency
  showed 1.02x. It now requires both metrics >= 1.10x or either >= 1.5x, and the banner reports
  calibration noise. The emulated guest correctly reports no asymmetry.
- **Not built:** hardware counters (none planned), `numactl` interleave comparisons beyond
  `MPOL_INTERLEAVE`, plots. `selftest` does not include E.

### Known limitations of the harness
- **Sizing.** `--scale full` now sizes stream arrays and the random table to >= 4x the largest cache the machine
  reports (and at least 1 GiB / 2 GiB), capped at ~40 % of available memory. If memory forces it below 4x LLC,
  the run prints a warning and the rows carry `size_ok = 0`. `small`/`tiny` are far below that and warn too. A VM's
  reported LLC is the host's figure and may overstate (or understate) what the guest can use: confirm with the
  calibration bandwidth plateau.
- **Per-task allocation.** `spawn()` takes a fixed 48-byte inline `SpawnFn` (trivially copyable closures only), so
  each configuration pays exactly one heap allocation per spawned task (Runtime: its `Task`; B: its queue entry).
  An earlier version used `std::function` and charged the Runtime configurations a second allocation, which would
  have biased the B-vs-Bp comparison against the runtime. A (sequential) pays none, which is fair for a reference.
- **Sequential reference.** A now gets the same number of rounds as every other configuration unless one reference run
  times `reps` rounds beyond `a_budget_s` (default 120 s), in which case it is cut to `a_reps` (5).
- **Worker placement.** Sweeps default to `--spread compact` (fills node 0 first, so the node boundary is crossed at
  a known worker count). `--spread balanced` spreads workers across nodes at every count; the choice is in `meta.txt`.
- `pfor` leaf counts differ by configuration, so `empty` reports tasks actually executed (inherent).
- Placement variants on one node are indistinguishable, so the runner executes one placement there (inherent).
- Configuration E is not run under gcc's TSan: libgomp is uninstrumented and produces false races (inherent;
  it runs in every other build).
- Timing on VMs is noisy (shared host, no governor visibility). The harness measures that noise (MAD, adaptive
  rounds) but cannot remove it; only T2 bare-metal data can answer the central question.

### How the harness itself was validated (Phase 5)
- `tests/test_bench.cpp` (27 tests), `numart_bench selftest` (every workload x configuration x placement x
  3 worker counts incl. oversubscribed; checksums vs A), clean under ASan+UBSan and TSan on g++ and clang++.
  Configuration E is not run under gcc's TSan (libgomp is uninstrumented: false races).
- Mutation testing of the harness logic (stats, guards, executors, placement, calibration): 28 mutants,
  all killed except one equivalent mutant (H28: the volatile sink that keeps the pointer-chase loop alive is
  redundant while the cycle check exists) and one (H22: owner-node placement ignored) that only the
  2-node guest (T1) can kill, because on one node every placement is node 0.
- Bugs found by this process, all fixed: a use-after-scope in `SegArray::init` (ASan), undefined behaviour in
  the stream checksum on poisoned data (UBSan), a calibration rule that declared NUMA asymmetry on an emulated
  machine (T1), a pointer-chase check that was only "tested" by accident (mutation), and a guest-init argv limit.

## 10. Phase 6 additions

- `numart_bench summarize --out DIR` re-derives `summary.csv`, `comparisons.csv` and `placement_comparisons.csv` from
  `raw.csv` and `meta.txt` alone and reports whether each is identical to the file the run wrote. Raw values are rounded to
  their on-disk precision before any statistic is computed, which is what makes this exact. Round-trip test:
  `tables_rederived_from_raw_csv_alone_equal_the_ones_written_during_the_run`.
- Calibration noise veto: an asymmetry is certified only if the repetitions agree within 1.25x (`certify_asymmetry`).
  Found at T1: the emulated guest printed "ASYMMETRY MEASURED" (1.55x / 1.38x) alongside a 1.88x repetition spread.
  Such a result is now `INCONCLUSIVE`.

# NumaRT — Roadmap (Phase 0 proposal)

Status: **proposal, awaiting approval.** Each phase ends with the six-point
report (files, decisions, tests, benchmark observations, limitations,
remaining work) and **stops for your approval**. All work is on small focused
commits; history is never rewritten. The tree builds and passes tests at every
commit.

## 1. Environments and what each can prove

| Tier | Environment | Can prove | Cannot prove |
|---|---|---|---|
| T0 | This VM: 2 vCPU, 1 node, KVM guest | Logic correctness, sanitizers (ASan/UBSan/TSan), single-node fallback, restricted-mask handling, overhead of the scheduler, syscall failure paths | Any NUMA effect; scaling beyond 2 threads; real multi-node discovery |
| T0+ | T0 with **synthetic topologies** (fixture sysfs trees; `topology_override` with `pin=false`) | Multi-node *logic*: discovery parsing, sparse IDs, victim ordering, tiered steal accounting | That real hardware matches the fixtures; any performance claim |
| T1 | Multi-node **functional** environment (QEMU `-numa` guest, or `numa=fake` on an emulated-NUMA-capable kernel, or any real multi-node box) | Kernel-visible multi-node sysfs, `mbind` on node ≥1, `move_pages` placement results, first-touch placement across nodes, restricted `Mems_allowed` | Performance (emulated nodes share physical memory; TCG is slow) |
| T2 | **Real multi-node hardware, performance-valid** (see §3) | Everything: locality vs balance results, remote-steal costs, bandwidth ratios | — |

Rule carried into every document: **a result is only labeled with the highest
tier it was produced on.** Nothing from T0/T0+/T1 is ever reported as a NUMA
speedup.

## 2. Phases

### Phase 1 — Topology discovery  (T0, T0+)
- `include/numart/topology.hpp`, `src/topology.cpp`, fixture trees, tests,
  `examples/topo_dump` (prints and emits JSON — also used for env capture),
  CMake skeleton + test harness + sanitizer presets.
- Exit criteria: all fixtures parse correctly (2-node, sparse IDs, SMT, memory-only
  node, missing `node/`, offline CPU, narrower affinity mask, malformed files →
  defined fallback); real-system result on this VM matches `lscpu`; no
  contiguous-ID assumption anywhere (a test asserts it with ids `{0,2,4,6,64..67}`);
  ASan/UBSan/TSan clean.

### Phase 2 — Worker runtime  (T0, T0+)
- Worker lifecycle, placement, pinning + verification, per-worker deque, `submit`,
  `wait`, `shutdown`, exception policy, parking/eventcount. **Own-queue only,
  no stealing yet** (external submits round-robin; idle worker never steals)
  — this isolates lifecycle and wakeup correctness from stealing correctness.
- Exit criteria: single-worker; concurrent submitters; repeated create/destroy
  (≥10⁴ cycles); shutdown with pending tasks; submit-vs-shutdown race test;
  exception paths (std and non-std exceptions); wakeup stress with yield
  injection; affinity diagnostics correct (and failure paths exercised via an
  impossible CPU); `wait()`-from-worker throws; sanitizers clean.

### Phase 3 — Hierarchical stealing + stats  (T0, T0+)
- Victim-order builder (pure, unit-tested), `TopologyAware` and `Random` policies,
  steal classification counters, `parallel_for` recursive splitting, detailed
  stats (flag), CPU migration / context switch readers.
- Exit criteria: heavy-steal stress (all work submitted to one queue, W−1 thieves);
  no lost/duplicate execution under 8 workers on 2 CPUs; deterministic
  ordering tests across synthetic 1-, 2-, 4-node topologies; counter
  conservation (`local+same+remote == tasks executed == tasks submitted`);
  TSan clean over the stress suite. Contention profile of `pending_` and deque
  mutexes recorded; **lock-free deque stays off the table unless that profile
  justifies a proposal to you.**
- Decision point (**needs your approval, not assumed**): add
  `remote_steal_min_queue`? Default answer: only if Phase 5 results on T2
  show it is needed.

### Phase 4 — NUMA memory  (T0 + T1)
- `numa_syscalls` wrapper, `NumaBuffer`, `page_nodes`, fallback paths, first-touch
  vs `mbind` placement tests.
- Exit criteria: alloc/free pairing proven by ASan (no leaks, no mismatches);
  fallback on node out-of-range / not in `Mems_allowed` / `ENOSYS`; on T0 the
  placement tests run and trivially pass on node 0 **and print a loud
  "placement assertions skipped: 1 node"**; on **T1** the placement assertions
  run for real and pass. **Phase 4 is not marked complete until the T1 run
  exists.**
- **Status: DONE.** T0 + T1 both exist (`docs/results/phase4_T1_qemu_2node_guest.log`,
  reproduce with `scripts/t1/run_t1.sh`). T1 ran under QEMU TCG (no KVM needed).

### Phase 5 — Benchmarking  (T0 for harness correctness, T2 for results)
- Harness (warmup, repetitions, interleaved configuration order, env capture,
  raw CSV), calibration benchmark (node-to-node bandwidth/latency matrix),
  four workloads, configurations A / B / B′ / C / D (BENCHMARK_PLAN), optional
  TBB/OpenMP target.
- Exit criteria: all workloads self-verify (checksums) and agree across
  configurations; harness validated on T0 (including that it **refuses to emit a
  NUMA comparison on a 1-node machine** and tags such output "overhead
  only"); at least one complete result set from T2, committed with env capture.
- **Status: harness DONE (T0 + T1); the T2 result set is NOT done and is the only thing
  still open in this phase.** Reproduce with `scripts/run_t2.sh` on a real multi-node host.

### Phase 6 — Final validation  (T0 + T1 + T2)
- Full test suite under ASan, UBSan, TSan (both compilers where possible);
  long-soak stress (≥ 30 min cumulative, randomized seeds, logged); reproduce a
  benchmark result set from a clean checkout using the documented commands;
  write `docs/RESULTS.md` with measured numbers, uncertainty, and a
  limitations section; `docs/` question-by-question "defend it" notes for the
  ten items in the brief §9.
- **Status: DONE except T2.** Six-config sanitizer matrix green; 32-minute randomized soak PASS
  (`docs/results/phase6_soak.log`); T1 guest green; `docs/RESULTS.md` (generated by
  `scripts/gen_results.py` from committed CSVs) and `docs/DEFEND.md` written; clean-checkout reproduction
  done (see the Phase 6 report). The central question remains **unanswered**: no T2 data.

## 3. Real multi-node validation environment (a hard requirement)

You said the reduced scope still needs a real multi-node validation
environment. Agreed — here is exactly what that means and where it gates work.

**Acceptance criteria for a T2 machine** (checked by tooling, not by trust in a
spec sheet):
1. ≥ 2 NUMA nodes visible in `/sys/devices/system/node` **and** in the
   `topo_dump` output, each with ≥ 8 permitted physical cores (≥ 16 preferred
   to make stealing interesting).
2. The **calibration benchmark** (pinned threads, node-bound buffers) measures a
   remote/local ratio that is meaningfully > 1 — working threshold:
   remote bandwidth ≤ 0.8× local **or** remote dependent-load latency ≥ 1.3×
   local. If it is not, NUMA effects are too small to study on that machine and
   results must say so. (Virtualized "vNUMA" nodes that are not backed by
   distinct host memory domains fail this check, which is the point of the check.)
3. We can control or at least record: `kernel.numa_balancing` (want 0), THP mode,
   CPU frequency governor/turbo, SMT state, other load on the host.
4. Bare metal or a dedicated/`metal`-class host is strongly preferred. Shared
   cloud VMs expose vNUMA topology without guaranteeing vCPU-to-host pinning, so
   the same code can show different ratios run to run.

**Candidates** (you choose; I cannot provision anything from this sandbox):
- Any dual-socket x86 server you have access to.
- A single-socket server/workstation CPU configured for multiple nodes per socket
  (e.g. AMD NPS2/NPS4, Intel SNC) — gives real, but smaller, local/remote gaps.
- A short-lived dual-socket cloud instance, preferably bare-metal class. A few
  hours is enough for one full result set; budget for a second session for reruns.

**Interim T1 for Phase 4 (functional only):** QEMU with
`-smp 8 -numa node,cpus=0-3,nodeid=0 -numa node,cpus=4-7,nodeid=1` (KVM is
NOT required: Phase 4 used `-accel tcg`, see `scripts/t1/`), or any
kernel with `CONFIG_NUMA_EMU` and `numa=fake=2`. This validates page-placement
*correctness*. It says nothing about speed and will be labeled T1.

**Gating (what happens if no T2 machine is available):**
- Phases 1–4 proceed normally (T1 needed to close Phase 4).
- Phase 5 still produces: harness, overhead/scaling results from T0, and the
  C-vs-D comparison **explicitly marked "not measured (single node)"**.
- Phase 6 `RESULTS.md` will state that the central question is **unanswered**
  rather than answer it from synthetic data. I will not soften this.

**Decision requested:** which T2 (and T1) environment will you provide, and by
roughly when? It blocks Phase 4 closure (T1) and Phase 5 results (T2).

## 4. Order of risk
1. Parking/wakeup and shutdown races (Phase 2) — highest correctness risk.
2. Steal-path invariants (Phase 3).
3. Placement semantics that differ between kernel and assumption (Phase 4/T1).
4. Benchmark validity: access to real hardware (Phase 5/T2).

## 5. Rough size (to keep the "compact" promise)
Library target ≈ 1,200–1,800 lines of C++ (topology ≈ 350, runtime ≈ 700,
numa_memory ≈ 200, stats ≈ 100); tests larger than the library; benchmarks
≈ 800–1,000 lines including the baseline pool. If the library exceeds ~2,500
lines I will stop and report why.

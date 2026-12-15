# NumaRT — Design (Phase 0 proposal)

Status: **proposal, awaiting approval.** Items marked **[DECISION]** need your
sign-off; items marked **[OPEN]** are questions where I recommend an answer but
want your call.

## 1. Topology discovery

### Data model
```cpp
struct CpuInfo  { int id; int core;      // core = dense physical-core index (not sysfs core_id)
                  int package; int node; // node is ALWAYS a valid id in `nodes` (synthetic 0 if NUMA info unusable)
                  std::vector<int> smt_siblings; };
struct NodeInfo { int id; std::vector<int> cpus; bool has_memory; bool has_cpus;
                  std::vector<int> distance; /* from nodeN/distance, may be empty */ };
struct Topology { std::vector<CpuInfo> cpus;   // permitted CPUs only, sorted by id
                  std::vector<NodeInfo> nodes; // only nodes that matter; never empty
                  std::vector<int> allowed_mem_nodes;  // Mems_allowed
                  bool numa_info_available; };
```

### Algorithm
1. `sched_getaffinity(0)` → allowed mask (this respects `taskset`, cgroup
   cpusets, container limits). It is the *authority*; sysfs only annotates.
2. Parse `/sys/devices/system/cpu/online` (range syntax `0-3,8,10-11`) and
   intersect.
3. For each allowed CPU, read `topology/{physical_package_id,core_id,thread_siblings_list}`.
   Physical core identity is, in order of preference: the kernel's sibling list
   (key = lowest CPU in the *unrestricted* list, so a mask that drops one SMT
   thread still yields distinct cores), then `(package, core_id)` (`core_id` is
   only unique within a package), then "each CPU is its own core". A sibling
   list that excludes its own CPU is distrusted with a warning.
4. NUMA: enumerate `/sys/devices/system/node/node*` (filtered by `node/online`);
   read `cpulist`, `distance`, and `has_memory`. Map CPU→node by cpulist
   membership. **Every permitted CPU must be claimed by exactly one node.** If
   there is no `node/` directory, a node `cpulist` is missing/malformed, or a
   CPU is claimed by 0 or ≥2 nodes → collapse to one synthetic node `0`,
   `numa_info_available=false`, with a warning (we never guess a placement).
   Nodes are kept if they have a permitted CPU **or** memory; kernel distance
   rows are indexed by rank among *online* nodes, so they are re-indexed when
   nodes are dropped.
5. Memory-node restriction: parse `Mems_allowed_list` from `/proc/self/status`
   (cpuset.mems). Allocation targets outside it are rejected up front.
6. Never index arrays by CPU id; always go through the sorted `cpus` vector
   (sparse ids).
7. Cache: the snapshot is built once (function-local static for the default
   `Topology::system()`), never re-read. Changes after startup (hotplug, cgroup
   edits) are explicitly not tracked.

### Testability **[DECISION]**
`discover()` takes `(sysfs_root, proc_root, affinity)` parameters. Tests
build fake sysfs/proc trees **programmatically in a temp directory** (a
`Fixture` helper in `tests/test_topology.cpp`; chosen over hand-written
checked-in trees because variants are one line each): 2-node/4-core, sparse
CPU and node IDs, SMT pairs, memory-only node, CPU-only node, node dir missing,
offline CPU/node, mask narrower than sysfs, garbage in files. This is how multi-node *logic* is tested on this 1-node machine. It does
**not** validate that real hardware behaves like the fixtures — see ROADMAP §3.

## 2. Worker pool

- `Worker` = `{ id, cpu, node, deque+mutex, counters, victim_order, jthread }`,
  each `alignas(64)`.
- **Default worker count:** number of permitted *physical cores*
  (one CPU per core group), not logical CPUs. Config overrides it.
- **Placement config (small, explicit):**
  - `cpu_policy`: `OnePerCore` (default) | `AllHardwareThreads` | `Explicit(cpu list)`
  - `node_spread`: `Balanced` (round-robin across nodes, default) | `Compact` (fill node 0 first)
  - `pin`: bool (default true). `pin=false` exists for baseline ablations and for
    synthetic-topology tests on a machine with too few CPUs.
  - `strict_affinity`: if pinning fails → throw from the constructor (benchmarks
    use this); otherwise continue and record `pinned=false` in diagnostics
    (default).
- Worker IDs are node-major after placement, so ids 0..k-1 are node A, etc.
  Worker→(cpu,node) is fixed for the lifetime of the runtime.
- **Affinity verification:** each worker pins itself (`sched_setaffinity(0, …)`),
  then reads it back (`sched_getaffinity`) and `sched_getcpu()`. Result
  (`requested_cpu`, `observed_cpu`, `errno`) is stored and exposed in
  `diagnostics()`. The constructor blocks until every worker has reported
  (startup barrier), so diagnostics are complete when the constructor returns.
- **Partial construction:** if spawning worker k throws, the k workers already
  running are stopped and joined before the exception propagates (RAII guard).
  Tested with a fault-injection hook.
- Threads are `std::jthread` (auto-join). The destructor calls `shutdown()` first
  so stop ordering is ours, not jthread's.

## 3. Scheduler

### Queue
`struct Deque { std::mutex m; std::deque<Task> q; std::atomic<size_t> size_hint; }`
- Owner: `push_back` / `pop_back` (LIFO → cache-hot, depth-first).
- Thieves: `pop_front` (FIFO → oldest/largest work, least likely to be hot in
  the owner's cache).
- All mutation under `m`. **A thread holds at most one queue mutex at a time and
  never holds one while running a task** → no lock-order deadlock is possible.
- `size_hint` (relaxed, written under `m`) lets thieves skip empty victims
  without locking. It is a hint only; correctness never depends on it, except
  in the parking recheck (§3.3), which handles a stale hint explicitly.
- No lock-free deque. Revisit only with profiler evidence and your approval.

### Victim order (the topology-aware part)
Precomputed once per worker at startup (cached topology → static data):
```
tier 1: other workers on my node        (random rotating start, per worker PRNG)
tier 2: workers on other nodes          (nodes ordered by increasing distance;
                                         rotating start inside a node)
```
`StealPolicy` config: `TopologyAware` (tier1 then tier2) or `Random` (all other
workers shuffled, topology-blind). **These are the only two policies**; the
switch only changes how `victim_order` is built, so there is one scheduler
implementation, not two. On a single node both policies are equivalent by
construction and any measured difference is noise — stated in the benchmark
plan.

Worker loop:
```
while true:
  t = own.pop_back()                      → LOCAL
  else for v in victim_order (tier1 then tier2, skipping size_hint==0):
         t = v.pop_front()                → STEAL_SAME_NODE / STEAL_REMOTE
  else (no task) → failed sweep; after `spin_sweeps` failed sweeps → park
  run(t)
```
`spin_sweeps` is small and configurable (default 2). **No unbounded spinning**;
if benchmarks show parking latency hurts, the spin budget is the one knob and
the justification will be measured.

**[OPEN] Remote-steal threshold.** The central question is the locality-vs-balance
tradeoff, and the policy has exactly one natural tunable for it:
`remote_steal_min_queue` (steal across nodes only if the victim queue holds ≥ k
tasks; default 1 = unconditional). I propose to add this single integer in
Phase 3 *only* if it is needed to produce an interesting trade-off curve. Not
building it speculatively.

**[OPEN] Steal granularity.** Start with steal-one. Steal-half could cut remote
steal count; evaluate only if remote-steal overhead shows up in profiles.

### Parking and wakeup (the main correctness risk)

**Implemented in Phase 2 (changed from the Phase 0 proposal).** Phase 0 proposed
one global eventcount with `notify_one`. With no stealing a task can only be run
by *its* worker, so waking an arbitrary sleeper can wake the wrong thread and
leave the right one asleep. The implementation therefore uses a **per-worker
parker**: `{mutex, condvar, atomic<bool> sleeping}`.

Worker (queue empty):
1. lock `p.m`; `sleeping.store(true, seq_cst)`
2. **recheck** `dq.size_hint()` (and `should_exit()`); work present -> go run it
3. otherwise `cv.wait(lock)` in a loop (spurious wakeups just recheck); on leaving,
   `sleeping.store(false)`.

Producer (after the push, which stores `size_hint` with seq_cst):
1. `if sleeping.load(seq_cst)`: lock `p.m`, unlock, `cv.notify_one()`.

Why there is no lost wakeup: the producer does *push -> read sleeping*; the worker
does *write sleeping -> read size_hint*. With both seq_cst, at least one side sees
the other. If the producer sees `sleeping`, taking the mutex serializes it against
the worker, which holds the mutex from setting the flag until it is inside
`wait()`: so the notify cannot land in the gap. If the worker sees the task, it
never sleeps. Busy workers cost producers one relaxed-cost atomic load, no mutex.

Exit wakeups do not use the flag: `wake_all()` locks and notifies every parker
unconditionally, called by `begin_shutdown()` (if `pending == 0`) and by whichever
`finish_one()` drops `pending` to 0 while `state != Running`. Workers exit only
when `state != Running && pending == 0` (state is read first; see Shutdown).

**Phase 3 added exactly that** (see section 7b): after a push to a worker that is
awake, one parked worker is woken, preferring the target's node. Cost and benefit
are quantified in `docs/PROFILE_PHASE3.md`.

TSan note: no `atomic_thread_fence`; ordering comes from seq_cst operations and
mutexes only.

### Cost accepted in v1
`pending_` (one global atomic) is touched twice per task. This is a shared
cache line on the hot path and I expect it to matter at high worker counts and
tiny grains. Decision: **keep it simple first, measure, shard later if it
shows.** It is equally present in every scheduler variant compared (B′, C, D),
so it does not bias the comparison; it does cap absolute scalability and the
report will say so.

## 4. Task, completion, exceptions, shutdown

### 4.1 Task ownership
`Task` is a small move-only type-erased callable (C++20 has no
`std::move_only_function`): `unique_ptr<TaskBase>` with a virtual `run()`.
One heap allocation per task. Rationale: simple, correct, easy to defend;
small-buffer optimization only if the allocation shows in profiles.
`submit` accepts any `F` invocable as `void()`, moved into the task. A task
is moved out of the deque under the lock and destroyed on the thread that ran
it, exactly once. Ownership therefore transfers: caller → deque → executing
worker. A task that is never run (cannot happen under drain-shutdown) would
still be destroyed by the deque destructor, never leaked.

### 4.2 Public API
```cpp
struct Config { size_t workers = 0 /*0 = auto*/; CpuPolicy cpu_policy; std::vector<int> explicit_cpus;
                NodeSpread node_spread; bool pin = true; bool strict_affinity = false;
                bool respect_cgroup_limit = true;          // caps the DEFAULT worker count only
                std::optional<Topology> topology_override; // tests / what-if
                int test_fail_spawn_at_worker = -1;        // testing only
                /* Phase 3 adds: StealPolicy steal; unsigned spin_sweeps; bool detailed_stats; */ };
struct SubmitOptions { int preferred_node = -1; };

class Runtime {
 public:
  explicit Runtime(const Config&);
  ~Runtime();                                   // = shutdown(), never throws
  template<class F> void submit(F&& f, SubmitOptions = {});
  template<class F> void parallel_for(size_t begin, size_t end, size_t grain, F&& f); // f(size_t lo, size_t hi)
  void wait();                                  // blocks until pending==0; rethrows first stored exception
  void shutdown() noexcept;                     // drain, then join; idempotent
  Stats stats() const;  Diagnostics diagnostics() const;
};
```
- `parallel_for` body signature is **range-based** `f(lo, hi)` (not per index) so
  the call overhead is amortized and users control inner loops.
- `parallel_for` is synchronous: it returns when *its* range completes (own
  latch), and rethrows the first exception from its own tasks. `wait()` waits
  for *everything* outstanding.
- **Callers must be external threads.** `wait()` and `parallel_for` called from a
  worker thread throw `std::logic_error` (detected via thread-local worker
  pointer). Blocking a worker on other tasks is the classic fixed-pool deadlock;
  fixing it needs help-while-waiting/continuations, which are out of scope.
  `submit()` **is** allowed from inside tasks (fire-and-forget children).
- `preferred_node` hint: routes the task to the queue of a worker on that node.
  It is a hint, not a guarantee (the task can still be stolen). If the node has
  no workers, falls back silently and increments a counter.

### 4.3 Completion accounting
- `pending_` = tasks submitted but not finished (queued + running).
- Increment **before** the push; decrement (`release`) in a scope guard after the
  task body returns *or throws*. A running task's children are incremented
  before the parent decrements, so `pending_==0` really means quiescent.
- `wait()`: loop `while (pending != 0) cv.wait(lk)` under `wait_m`; the last
  finisher locks/unlocks `wait_m` before `notify_all`, so it cannot slip between
  the waiter's check and its block (mutation-tested). A task's captured state is
  destroyed **before** `pending` is decremented, so `wait()` returning implies
  every closure is already gone (callers may capture references to locals).
- `parallel_for` seeding: one contiguous range per worker; each range-task
  splits recursively in half down to `grain`, pushing the upper half to its own
  deque and continuing with the lower half. Steals therefore take large
  halves, queue traffic is O(workers·log) not O(N/grain), and contiguous blocks
  map naturally onto node-local data. The per-loop latch counts remaining
  iterations and is decremented at leaves.

### 4.4 Exception policy (documented, simple)
- A task that throws does not stop the worker or other tasks. **No cancellation.**
- The **first** exception per epoch is stored (`exception_ptr` under a mutex);
  later ones are counted and dropped.
- `wait()` / `parallel_for` rethrows the stored exception after quiescence and
  clears it.
- Exceptions from `submit` tasks that nobody ever `wait()`s on are discarded at
  shutdown and counted in stats. `shutdown()` and the destructor never throw.

### 4.5 Shutdown
**[DECISION]** One policy only: **drain.** `shutdown()` stops accepting new
external submissions, lets every already-accepted task (and any children they
submit) run to completion, then joins workers. Chosen over "discard" because it
is the only policy where "no lost tasks" has a one-line definition, and it adds
no API surface. After shutdown, external `submit` throws `std::runtime_error`.

Race that must be avoided: a submit passes an "accepting?" check, shutdown
sees `pending==0` and exits workers, then the submit pushes → lost task.
Fix (Dekker-style, seq_cst): submit does `pending++` *then* checks `state`; if
not Running (and caller is not a worker), it undoes the increment, notifies,
and throws. Shutdown sets `state=Draining` *then* waits for `pending==0`.
Either the submit's increment is visible to shutdown's wait, or the submit sees
`Draining`. Workers exit only when `state!=Running && pending==0`.

## 5. Instrumentation
Per worker (`alignas(64)`, single-writer atomics, relaxed load/store — no RMW):
`executed_local`, `executed_steal_same_node`, `executed_steal_remote`,
`failed_steals` (split by tier), `parks`, `submitted_hint_miss`.
Behind `detailed_stats` (needs `steady_clock::now()` per task, ~20–30 ns): queue
wait time (enqueue timestamp stored in `Task`), idle/parked time.
Always-available per-worker: context switches (`getrusage(RUSAGE_THREAD)`),
CPU migrations (`/proc/self/task/<tid>/sched`, `nr_migrations`), read at
snapshot time only. `Diagnostics`: topology summary, per-worker
requested/observed CPU and node, `pinned`, `errno` on failure.

Definition to avoid confusion: **"local" means popped from the worker's own
deque, not that its data was node-local.** Data locality is measured separately
in the benchmarks (BENCHMARK_PLAN §4).

## 6. NUMA memory
### Evaluation: libnuma vs raw syscalls — **[DECISION] raw syscalls**
- Needed calls: `mbind`, `get_mempolicy`, `move_pages` (query), `getcpu`.
  All four verified working here via `syscall(2)`.
- libnuma adds a link dependency and a dev package (`libnuma-dev`, not installed)
  for a thin wrapper over these same calls; its extras (`numa_alloc_onnode`,
  bitmask helpers) are ~30 lines we would own anyway.
- Constants come from `<linux/mempolicy.h>` (installed). A 60-line
  `numa_syscalls` wrapper keeps `errno` handling in one place.
- Tradeoff: we own portability across kernel ABI quirks (e.g. maxnode semantics).
  Mitigated by tests against a real kernel.

### Allocation interface
```cpp
class NumaBuffer {                      // move-only RAII; owns an mmap region
 public:
  static NumaBuffer allocate_on_node(size_t bytes, int node);   // mbind(MPOL_BIND)
  static NumaBuffer allocate(size_t bytes);                     // plain mmap
  void* data(); size_t size(); int requested_node(); bool bound() const; // false = fallback used
  ~NumaBuffer();                                                // munmap(base, mapped_len)
};
std::vector<int> page_nodes(const void* p, size_t bytes, size_t stride); // move_pages(nodes=nullptr)
```
- `mmap(MAP_PRIVATE|MAP_ANONYMOUS)`, length rounded to page size; pairing
  `mmap`/`munmap` is the only ownership contract, so mismatched free is
  impossible by construction (no `free()` path).
- `mbind(MPOL_BIND, nodemask, MPOL_MF_STRICT?)` **before first touch**. If
  `mbind` fails (`EINVAL` node absent, `EPERM`, `ENOSYS`, node not in
  `Mems_allowed`) or the system has no NUMA info → fall back to an ordinary
  mapping, `bound()==false`, reason recorded. Never silently pretend placement.
- Allocation is page-granular. Not a general allocator: no small-object
  handling, no pooling.
- **First-touch:** pages are materialized on fault; under the default policy
  the kernel allocates from the faulting thread's node. So pinning a thread
  does not place memory; the *first writer* does. `mbind` makes placement
  explicit and independent of who touches first. Both are validated: a test uses
  plain pinned `std::thread`s (not the scheduler) to first-touch and checks
  with `move_pages` query; a separate test checks `mbind`-then-touch from a
  thread on a different node. On this 1-node machine these only prove the code
  path and the query mechanism; the placement assertions are enabled for real
  only when ≥2 nodes exist (tests `skip` otherwise, loudly).
- THP: `MADV_NOHUGEPAGE` by default for placement tests (a 2 MiB page is placed
  as one unit and blurs page-granular placement). THP state recorded in the
  environment capture.
- Automatic NUMA balancing (`kernel.numa_balancing`) can migrate pages after the
  fact. Recorded in the env capture; benchmark runs require it to be 0 or the
  results are tagged.

## 7. Concurrency risk register
| # | Risk | Mitigation | Test |
|---|---|---|---|
| R1 | Lost wakeup (producer/consumer park race) | Eventcount (§3.3), seq_cst Dekker pairing | Park/unpark stress with injected yields; 1 producer + many sleepers repeated 10⁵× |
| R2 | Task lost at shutdown (submit vs shutdown race) | increment-then-check (§4.5) | N submitter threads racing `shutdown()`; every accepted task ran, every rejected one threw |
| R3 | Duplicate/lost execution | Single owner moves task out under lock | Each task increments a unique slot; assert all == 1 |
| R4 | `pending_` underflow/never reaches 0 on exception | scope-guard decrement | throw-in-task tests, `wait()` returns |
| R5 | Deadlock: `wait()`/`parallel_for` from a worker | detect & throw | explicit test |
| R6 | Lock-order deadlock | ≤1 queue mutex held; never while running task | TSan + design invariant asserted |
| R7 | Data race on stats | single-writer relaxed atomics | TSan |
| R8 | Missing happens-before submit→run→wait | queue mutex; release/acquire on pending | TSan + data-visibility test |
| R9 | False sharing of counters/deques | alignas(64) | review + microbench in Phase 3 |
| R10 | Oversubscription hides/creates races differently | tests run with workers > CPUs (8 workers on 2 CPUs) and a `NUMART_SCHED_POINT` yield-injection macro (test builds only) to widen race windows | all stress tests |
| R11 | Affinity failure (`EINVAL`/`EPERM`/cpuset) | check every syscall; strict vs lenient | restricted-mask test (`taskset`-style via fixture + real narrowed mask) |
| R12 | Constructor failure leaks threads | RAII start guard | fault-injection test |
| R13 | Exception escaping a thread (`std::terminate`) | catch-all around every task | throw test, non-`std::exception` throw |
| R14 | Spurious pass: stats say "same-node steal" but policy untested | `victim_order` builder is a pure function, unit-tested with synthetic topologies | deterministic ordering tests |

## 7a. Phase 2 implementation notes (what is actually built)
- `submit(Task)` plus a template overload for any `void()` callable; `Task` is public
  and move-only. Empty task -> `std::invalid_argument`.
- Default worker count = candidates by `cpu_policy`, capped by the cgroup CPU quota
  (`floor(quota/period)`, minimum 1) when `workers == 0`. An explicit `workers` or
  `Explicit` cpu list is never capped. Only our own cgroup's quota is read.
- `shutdown()` called from inside a task only *starts* draining (a worker cannot
  join itself); a later external `shutdown()`/destructor joins.
- `strict_affinity` checks the `sched_setaffinity` result **and** a read-back of the
  mask (exactly `{cpu}`) **and** `sched_getcpu() == cpu`.
- Construction failure (thread creation, strict affinity) stops and joins every
  started worker before throwing (tested with fault injection + `/proc` thread count).
- Test-only `NUMART_SCHED_POINT` hooks live in a separate `numart_hooks` library so
  the shipped library contains no perturbation code.
- With no stealing, external submits distribute round-robin (exactly, in a test).
  Phase 3 replaces that assertion with conservation checks.

## 7b. Phase 3 implementation notes (what is actually built)
- **One scheduler, three victim orders** (`StealPolicy`): `None` (own queue only; the
  static-partitioning baseline for H2), `Random` (one group of every other worker,
  cycled from a random start), `TopologyAware` (same-node peers, then remote nodes
  by increasing `Topology::node_distance`; equal distances share a group; unknown
  distance sorts last). `build_victim_orders` is a pure function and unit-tested,
  including a 300-topology property test.
- **Steal classification uses the real topology, not the policy**: a steal is
  "same node" iff thief and victim share a node, so `Random` and `TopologyAware`
  are compared on the same scale.
- **Worker loop**: pop own (LIFO) -> `steal_sweep` (FIFO, skips victims whose
  `size_hint` is 0 without locking) -> after `spin_sweeps` empty sweeps (with a
  `yield` between) park. Spinning is bounded by construction.
- **Wake-for-steal**: after a push, if the target worker is asleep it is notified;
  otherwise, if any worker is parked, one is woken (TopologyAware: the target's
  node first). Pure performance: liveness never depends on it because a target
  always drains its own queue. Parking rechecks every queue the worker may steal
  from (own + victims), **not** all queues: under `None` foreign work must not
  keep a worker awake (tested).
- **`parallel_for`**: contiguous block per worker (block k -> worker k*W/chunks),
  recursive halving onto the worker's own queue, own latch (`remaining`, done flag
  under a mutex so the stack-allocated state is never touched after the caller
  returns). No cancellation; first exception rethrown by `parallel_for`; never-
  submitted iterations (shutdown mid-seeding) are released from the latch.
- **Stats**: per-worker single-writer counters (relaxed load+store); steal
  same/remote, failed steals (hint said non-empty, pop found nothing), empty
  sweeps, parks, hint on/off node, queue-lock acquisitions and contended
  acquisitions; with `detailed_stats`: busy, idle, queue-wait ns; OS: CPU
  migrations and context switches since pinning (final values kept after shutdown).
- **Not built**: `remote_steal_min_queue` and steal-half (no multi-node data to
  justify them); see `docs/PROFILE_PHASE3.md` for the T0 overhead profile and the
  lock-free-deque decision (not proposed).

## 7c. Phase 4 implementation notes (what is actually built)
- `include/numart/numa_memory.hpp`, `src/numa_memory.cpp` (~270 lines). Raw syscalls
  (`mbind`, `get_mempolicy`, `move_pages` query, `getcpu`), no libnuma.
- `NumaBuffer`: move-only, owns one `mmap` region; the destructor `munmap`s and aborts
  if that fails (it can only fail on an ownership bug). Factories `allocate`,
  `allocate_on_node` (MPOL_BIND), `allocate_interleaved` (MPOL_INTERLEAVE, empty = all
  allowed nodes). Memory is never touched by allocation.
- Differences from the Phase 0 sketch: `bound()` became `placement()` (Default / Bound /
  Interleaved) + `fell_back()` + `fallback_reason()`; `AllocOptions` carries
  `fallback` (Allowed|Forbidden), `allow_huge_pages`, an injectable `topology`, and a
  test-only `test_mbind_errno` hook.
- Fallback order: validate nodes against the topology (range, known, in
  `allowed_mem_nodes`) BEFORE the syscall, then `mbind`. Any failure keeps a plain
  mapping with `placement() == Default` (never claims a placement that was not applied)
  and a reason string, or throws `runtime_error` with `Forbidden` (the mapping is
  released). A bad node in an interleave list rejects the whole request.
- `touch()` does read-modify-write of one byte per page: the write fault is what
  allocates on the caller's node (a pure read maps the shared zero page).
- `page_nodes()` samples via `move_pages(nodes=NULL)`: `>= 0` node, `-ENOENT` untouched,
  other negatives per-page errors. `memory_policy_at()` decodes `get_mempolicy(MPOL_F_ADDR)`
  and masks the `MPOL_F_*` mode flags.
- `detail::NodeMask` is exposed only so the bit layout and the kernel's `maxnode = bits+1`
  convention are unit-tested for node ids >= 64 that no test machine has.
- **Verified semantics (from tests on a real kernel)**: untouched pages report `-ENOENT`;
  first touch lands on the toucher's node; MPOL_BIND wins over the toucher's node;
  MPOL_INTERLEAVE spreads pages with max-min <= 1; mbind to a node the kernel lacks
  fails with `EINVAL`.
- **Known gaps**: no hugepage-aware placement, no page migration API (`move_pages` is
  query-only), MPOL_BIND on a full node can OOM (documented, not guarded), only
  `kernel.numa_balancing` recording is deferred to the Phase 5 environment capture.

## 8. Known limits of this design (stated up front)
- Mutex deques will cap scalability at very small grains; accepted per the brief.
- `pending_` global atomic (see §3).
- Single parking lot, not per-node.
- No nested parallelism; callers must be external threads.
- Topology is a startup snapshot.
- On a single-node machine, policies D and C are identical by construction.

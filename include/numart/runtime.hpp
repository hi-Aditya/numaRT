// numart::Runtime — fixed pool of CPU-pinned workers with per-worker queues.
// Scheduling hierarchy of every worker (docs/DESIGN.md section 3):
// 1. pop its own queue (LIFO),
// 2. steal (FIFO) from workers on its own NUMA node,
// 3. steal from workers on other nodes, nearest node first,
// 4. after Config::spin_sweeps empty sweeps, park until woken.
// StealPolicy selects the victim order (None / Random / TopologyAware); there is one
// scheduler implementation, the policy only changes how victim lists are built.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "numart/detail/steal.hpp"
#include "numart/detail/task_queue.hpp"
#include "numart/topology.hpp"

namespace numart {

enum class CpuPolicy {
  OnePerCore,          // one worker candidate per physical core (default; avoids SMT)
  AllHardwareThreads,  // every permitted logical CPU is a candidate
  Explicit,            // Config::explicit_cpus
};

enum class NodeSpread {
  Balanced,  // when using fewer workers than candidates, round-robin across NUMA nodes
  Compact,   // fill the lowest-numbered node first
};

enum class StealPolicy {
  None,           // workers run only their own queue (static partitioning; ablation baseline)
  Random,         // topology-blind: scan all other workers from a random start
  TopologyAware,  // same-node workers first, then other nodes by increasing distance
};

struct Config {
  size_t workers = 0;  // 0 = automatic (see plan_placement)
  CpuPolicy cpu_policy = CpuPolicy::OnePerCore;
  std::vector<int> explicit_cpus;  // used with CpuPolicy::Explicit
  NodeSpread node_spread = NodeSpread::Balanced;
  bool pin = true;                // pin each worker to its CPU
  bool strict_affinity = false;   // true: constructor throws if any pin fails or does not verify
  bool respect_cgroup_limit = true;  // cap the *default* worker count by the cgroup CPU quota
  StealPolicy steal = StealPolicy::TopologyAware;
  unsigned spin_sweeps = 2;       // empty sweeps (with a yield between) before parking; min 1
  bool detailed_stats = false;    // adds 2 clock reads per task: queue wait, busy and idle time
  std::uint64_t seed = 0x9E3779B97F4A7C15ull;  // per-worker victim-start PRNG seed
  std::optional<Topology> topology_override;  // tests / what-if; default = Topology::system()
  int test_fail_spawn_at_worker = -1;         // TESTING ONLY: simulate thread-creation failure
};

struct SubmitOptions {
  int preferred_node = -1;  // hint: queue the task on a worker of this NUMA node
};

struct WorkerPlacement {
  int worker = -1;
  int cpu = -1;
  int node = -1;
};

// Pure function (no threads, no syscalls): decides worker -> (cpu, node).
// * candidates come from cpu_policy; workers == 0 means "one per candidate",
// capped (OnePerCore/AllHardwareThreads only) by the cgroup quota, minimum 1.
// * if workers < candidates, node_spread picks which; if workers > candidates
// the CPUs are reused round-robin (oversubscription; allowed, reported).
// * worker ids are node-major: workers on the lowest node come first.
// Throws std::invalid_argument for unusable input (non-permitted explicit cpu,
// duplicates, empty explicit list, absurd worker count).
std::vector<WorkerPlacement> plan_placement(const Topology& topo, const Config& cfg);

struct WorkerDiag {
  int id = -1;
  int cpu = -1;   // assigned
  int node = -1;
  bool pin_requested = false;
  bool pinned = false;      // pin succeeded AND read-back mask == {cpu} AND sched_getcpu()==cpu
  int observed_cpu = -1;    // sched_getcpu() right after pinning
  int pin_errno = 0;        // errno of sched_setaffinity; -1 = call succeeded but read-back mismatched
};

// Pure function: per-worker victim lists for `policy` (see detail/steal.hpp).
// Remote nodes are ordered by Topology::node_distance (unknown = farthest), nodes at
// equal distance share one group. Never lists the worker itself; every other worker
// appears exactly once (None: no workers).
std::vector<VictimOrder> build_victim_orders(const std::vector<WorkerPlacement>& plan,
                                             const Topology& topo, StealPolicy policy);

struct Diagnostics {
  std::vector<WorkerDiag> workers;
  Topology topology;          // the topology the placement was computed from
  bool oversubscribed = false;  // more workers than candidate CPUs
  StealPolicy steal = StealPolicy::TopologyAware;
  std::vector<VictimOrder> victim_orders;  // per worker
  std::string to_text() const;
};

struct WorkerStats {
  // Where executed tasks came from. "same node" / "remote" are judged by the actual
  // topology of thief and victim, whatever the policy, so Random and TopologyAware
  // are compared on the same scale. "Local" means popped from the worker's OWN
  // queue; it says nothing about where the task's data lives.
  std::uint64_t executed_local = 0;
  std::uint64_t executed_steal_same_node = 0;
  std::uint64_t executed_steal_remote = 0;
  // Victim looked non-empty (size_hint) but the pop found nothing: a lost race.
  std::uint64_t failed_steal_same_node = 0;
  std::uint64_t failed_steal_remote = 0;
  std::uint64_t empty_sweeps = 0;  // full scans (own queue + all victims) that found no work
  std::uint64_t parks = 0;         // times the worker went to sleep
  // Tasks submitted with SubmitOptions::preferred_node, by where they actually ran.
  std::uint64_t hinted_on_node = 0;
  std::uint64_t hinted_off_node = 0;
  // Acquisitions of THIS worker's queue lock (by anyone) and how many had to wait.
  std::uint64_t queue_lock_acquisitions = 0;
  std::uint64_t queue_lock_contended = 0;
  // Only with Config::detailed_stats (else 0).
  std::uint64_t busy_ns = 0;        // time inside tasks
  std::uint64_t idle_ns = 0;        // time parked
  std::uint64_t queue_wait_ns = 0;  // sum over executed tasks of (start - enqueue)
  // From the OS, counted since the worker finished pinning itself; -1 = unavailable
  // (e.g. kernel without sched debug info). Final values are kept after shutdown.
  std::int64_t cpu_migrations = -1;
  std::int64_t voluntary_ctx_switches = -1;
  std::int64_t involuntary_ctx_switches = -1;

  std::uint64_t executed() const { return executed_local + executed_steal_same_node + executed_steal_remote; }
};

struct Stats {
  std::vector<WorkerStats> workers;
  std::uint64_t hint_misses = 0;         // preferred_node had no workers
  std::uint64_t exceptions_dropped = 0;  // task exceptions after the first (per wait epoch)
  std::uint64_t executed_total() const {
    std::uint64_t n = 0;
    for (const auto& w : workers) n += w.executed();
    return n;
  }
  std::uint64_t steals_same_node() const {
    std::uint64_t n = 0;
    for (const auto& w : workers) n += w.executed_steal_same_node;
    return n;
  }
  std::uint64_t steals_remote() const {
    std::uint64_t n = 0;
    for (const auto& w : workers) n += w.executed_steal_remote;
    return n;
  }
};

class Runtime {
 public:
  // Throws std::invalid_argument (bad config), std::runtime_error (strict
  // affinity failure), std::system_error (thread creation). On any throw every
  // already-started worker has been stopped and joined.
  explicit Runtime(const Config& cfg = {});
  ~Runtime();
  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;

  // Throws std::runtime_error if called from outside a task after shutdown began.
  void submit(Task task, SubmitOptions opts = {});
  template <class F>
    requires(!std::is_same_v<std::decay_t<F>, Task> && std::is_invocable_v<std::decay_t<F>&>)
  void submit(F&& f, SubmitOptions opts = {}) {
    submit(Task(std::forward<F>(f)), opts);
  }

  // Runs f(lo, hi) over disjoint subranges that together cover [begin, end), each of
  // at most `grain` iterations (grain 0 is treated as 1), and returns when ALL of
  // them have finished. Called from an external thread only (a worker would
  // deadlock: std::logic_error). The range is cut into one contiguous block per
  // worker (node-major worker ids, so blocks follow nodes) and each block is split
  // recursively in halves onto its worker's own queue, so steals take large
  // pieces. `f` is invoked concurrently and must be thread-safe; it is only
  // referenced, never copied. Exceptions: no cancellation, every subrange still
  template <class F>
  void parallel_for(size_t begin, size_t end, size_t grain, F&& f) {
    using Fn = std::remove_reference_t<F>;
    parallel_for_impl(
        begin, end, grain,
        [](void* c, size_t lo, size_t hi) { (*static_cast<Fn*>(c))(lo, hi); },
        const_cast<void*>(static_cast<const volatile void*>(std::addressof(f))));
  }

  void wait();
  void shutdown() noexcept;

  size_t worker_count() const noexcept;
  const std::vector<WorkerPlacement>& placement() const noexcept;
  Stats stats() const;
  Diagnostics diagnostics() const;

  // Id of the calling worker thread (of any Runtime), or -1 if not a worker.
  static int current_worker_id() noexcept;

 private:
  void parallel_for_impl(size_t begin, size_t end, size_t grain,
                         void (*invoke)(void*, size_t, size_t), void* ctx);
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace numart

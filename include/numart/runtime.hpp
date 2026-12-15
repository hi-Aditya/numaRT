// numart::Runtime — fixed pool of CPU-pinned workers with per-worker queues.
// Phase 2 scope: lifecycle, placement, pinning + verification, submit, wait,
// shutdown, exception policy. Workers run ONLY their own queue (no stealing
// yet; that is Phase 3), so a task waits for its target worker.
// Semantics (details and rationale in docs/DESIGN.md section 4):
// * submit() may be called from any thread, including from inside tasks.
// * wait() blocks until every task submitted so far (and children they submit)
// has finished, then rethrows the FIRST exception any task threw (and clears
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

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

struct Config {
  size_t workers = 0;  // 0 = automatic (see plan_placement)
  CpuPolicy cpu_policy = CpuPolicy::OnePerCore;
  std::vector<int> explicit_cpus;  // used with CpuPolicy::Explicit
  NodeSpread node_spread = NodeSpread::Balanced;
  bool pin = true;                // pin each worker to its CPU
  bool strict_affinity = false;   // true: constructor throws if any pin fails or does not verify
  bool respect_cgroup_limit = true;  // cap the *default* worker count by the cgroup CPU quota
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

struct Diagnostics {
  std::vector<WorkerDiag> workers;
  Topology topology;          // the topology the placement was computed from
  bool oversubscribed = false;  // more workers than candidate CPUs
  std::string to_text() const;
};

struct WorkerStats {
  std::uint64_t executed_local = 0;  // tasks popped from this worker's own queue
  std::uint64_t parks = 0;           // times the worker went to sleep
};

struct Stats {
  std::vector<WorkerStats> workers;
  std::uint64_t hint_misses = 0;         // preferred_node had no workers
  std::uint64_t exceptions_dropped = 0;  // task exceptions after the first (per wait epoch)
  std::uint64_t executed_total() const {
    std::uint64_t n = 0;
    for (const auto& w : workers) n += w.executed_local;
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

  void wait();
  void shutdown() noexcept;

  size_t worker_count() const noexcept;
  const std::vector<WorkerPlacement>& placement() const noexcept;
  Stats stats() const;
  Diagnostics diagnostics() const;

  // Id of the calling worker thread (of any Runtime), or -1 if not a worker.
  static int current_worker_id() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace numart

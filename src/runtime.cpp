#include "numart/runtime.hpp"

#include <sched.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>

#include "numart/detail/sched_point.hpp"

namespace numart {

namespace {
thread_local const void* tls_impl = nullptr;  // Runtime::Impl this thread works for
thread_local int tls_worker_id = -1;
}  // namespace

// ------------------------------------------------------------ placement

std::vector<WorkerPlacement> plan_placement(const Topology& topo, const Config& cfg) {
  constexpr size_t kMaxWorkers = 4096;
  if (cfg.workers > kMaxWorkers) throw std::invalid_argument("Config::workers is absurdly large");
  if (topo.cpus.empty()) throw std::invalid_argument("topology has no cpus");

  std::vector<int> cand;
  switch (cfg.cpu_policy) {
    case CpuPolicy::OnePerCore: {
      std::set<int> seen;
      for (const auto& c : topo.cpus)
        if (seen.insert(c.core).second) cand.push_back(c.id);
      break;
    }
    case CpuPolicy::AllHardwareThreads:
      for (const auto& c : topo.cpus) cand.push_back(c.id);
      break;
    case CpuPolicy::Explicit: {
      if (cfg.explicit_cpus.empty()) throw std::invalid_argument("CpuPolicy::Explicit with no cpus");
      std::set<int> seen;
      for (int id : cfg.explicit_cpus) {
        if (!topo.cpu(id)) throw std::invalid_argument("explicit cpu " + std::to_string(id) + " is not permitted");
        if (!seen.insert(id).second) throw std::invalid_argument("explicit cpu " + std::to_string(id) + " listed twice");
        cand.push_back(id);
      }
      break;
    }
  }

  size_t n = cfg.workers;
  if (n == 0) {
    n = cand.size();
    if (cfg.cpu_policy != CpuPolicy::Explicit && cfg.respect_cgroup_limit && topo.cgroup_cpu_limit > 0)
      n = std::min(n, std::max<size_t>(1, static_cast<size_t>(topo.cgroup_cpu_limit)));
  }

  std::map<int, std::vector<int>> by_node;
  for (int id : cand) by_node[topo.cpu(id)->node].push_back(id);

  const size_t take = std::min(n, cand.size());
  std::vector<int> selected;
  if (cfg.node_spread == NodeSpread::Compact) {
    for (auto& [node, v] : by_node) {
      (void)node;
      for (int id : v) {
        if (selected.size() == take) break;
        selected.push_back(id);
      }
    }
  } else {
    std::vector<size_t> next(by_node.size(), 0);
    while (selected.size() < take) {
      size_t g = 0;
      for (auto& [node, v] : by_node) {
        (void)node;
        if (selected.size() < take && next[g] < v.size()) selected.push_back(v[next[g]++]);
        ++g;
      }
    }
  }
  for (size_t i = take; i < n; ++i) selected.push_back(selected[i % take]);  // oversubscription

  std::vector<WorkerPlacement> out;
  out.reserve(n);
  for (int id : selected) out.push_back({-1, id, topo.cpu(id)->node});
  std::stable_sort(out.begin(), out.end(),
                   [](const WorkerPlacement& a, const WorkerPlacement& b) { return a.node < b.node; });
  for (size_t i = 0; i < out.size(); ++i) out[i].worker = static_cast<int>(i);
  return out;
}

std::string Diagnostics::to_text() const {
  std::ostringstream o;
  o << workers.size() << " workers" << (oversubscribed ? " (OVERSUBSCRIBED)" : "") << "\n";
  for (const auto& w : workers) {
    o << "  worker " << w.id << ": cpu " << w.cpu << " node " << w.node;
    if (!w.pin_requested) o << " (not pinned by request)";
    else if (w.pinned) o << " pinned, observed cpu " << w.observed_cpu;
    else o << " PIN FAILED errno=" << w.pin_errno << " observed cpu " << w.observed_cpu;
    o << "\n";
  }
  return o.str();
}

// ------------------------------------------------------------ Impl

struct Runtime::Impl {
  enum State : int { kRunning = 0, kDraining = 1, kStopped = 2 };

  // Per-worker sleep state. `sleeping` is the Dekker flag that lets producers skip
  // the mutex when the worker is busy. See park() and submit().
  struct Parker {
    std::mutex m;
    std::condition_variable cv;
    std::atomic<bool> sleeping{false};
  };

  struct Worker {
    int id = -1, cpu = -1, node = -1;
    TaskDeque dq;
    // Single-writer (the worker itself), read by stats(): relaxed load+store, no RMW.
    alignas(64) std::atomic<std::uint64_t> executed_local{0};
    std::atomic<std::uint64_t> parks{0};
    Parker parker;
    WorkerDiag diag;
    std::jthread thread;
  };

  Config cfg;
  Topology topo;
  std::vector<WorkerPlacement> plan;
  bool oversubscribed = false;
  std::vector<std::unique_ptr<Worker>> workers;
  std::map<int, std::vector<int>> node_workers;  // node id -> worker ids

  std::atomic<int> state{kRunning};
  std::atomic<std::int64_t> pending{0};
  std::atomic<size_t> rr{0};
  std::atomic<std::uint64_t> hint_misses{0};
  std::atomic<std::uint64_t> dropped{0};

  std::mutex wait_m;
  std::condition_variable wait_cv;

  std::mutex err_m;
  std::exception_ptr first_error;

  std::mutex ready_m;
  std::condition_variable ready_cv;
  size_t ready = 0;

  std::mutex shutdown_m;
  bool joined = false;

  explicit Impl(const Config& c);
  ~Impl() { shutdown(); }

  // ---- completion --------------------------------------------------------
  void finish_one() {
    if (pending.fetch_sub(1, std::memory_order_seq_cst) == 1) {
      NUMART_SCHED_POINT("finish.after_dec_to_zero");
      { std::lock_guard<std::mutex> g(wait_m); }
      wait_cv.notify_all();
      if (state.load(std::memory_order_seq_cst) != kRunning) wake_all();
    }
  }

  // Workers may only exit when state != Running AND pending == 0. State is read
  // BEFORE pending: with seq_cst this guarantees a worker that sees Draining and
  bool should_exit() const {
    return state.load(std::memory_order_seq_cst) != kRunning &&
           pending.load(std::memory_order_seq_cst) == 0;
  }

  void wake_all() {
    for (auto& w : workers) {
      { std::lock_guard<std::mutex> g(w->parker.m); }
      w->parker.cv.notify_all();
    }
  }

  void record_error(std::exception_ptr e) noexcept {
    try {
      std::lock_guard<std::mutex> g(err_m);
      if (!first_error) first_error = std::move(e);
      else dropped.fetch_add(1, std::memory_order_relaxed);
    } catch (...) {
      dropped.fetch_add(1, std::memory_order_relaxed);
    }
  }

  // ---- submit ------------------------------------------------------------
  size_t choose_target(const SubmitOptions& o, bool from_worker) {
    if (o.preferred_node >= 0) {
      auto it = node_workers.find(o.preferred_node);
      if (it != node_workers.end() && !it->second.empty())
        return static_cast<size_t>(it->second[rr.fetch_add(1, std::memory_order_relaxed) % it->second.size()]);
      hint_misses.fetch_add(1, std::memory_order_relaxed);
    }
    if (from_worker) return static_cast<size_t>(tls_worker_id);
    return rr.fetch_add(1, std::memory_order_relaxed) % workers.size();
  }

  void submit(Task t, const SubmitOptions& o) {
    if (!t) throw std::invalid_argument("numart::Runtime::submit: empty task");
    const bool from_worker = (tls_impl == this);

    // Dekker pairing with begin_shutdown(): we increment pending, THEN read state;
    // shutdown stores state, THEN reads pending. Under seq_cst at least one side
    pending.fetch_add(1, std::memory_order_seq_cst);
    NUMART_SCHED_POINT("submit.after_pending_inc");
    if (!from_worker && state.load(std::memory_order_seq_cst) != kRunning) {
      finish_one();
      throw std::runtime_error("numart::Runtime::submit: runtime is shutting down");
    }

    Worker& w = *workers[choose_target(o, from_worker)];
    try {
      w.dq.push_back(std::move(t));
    } catch (...) {
      finish_one();  // keep pending exact if allocation failed
      throw;
    }
    NUMART_SCHED_POINT("submit.after_push");

    // Dekker pairing with park(): push stored size_hint (seq_cst) THEN we read
    // sleeping; the worker stores sleeping THEN reads size_hint. At least one
    if (w.parker.sleeping.load(std::memory_order_seq_cst)) {
      { std::lock_guard<std::mutex> g(w.parker.m); }
      w.parker.cv.notify_one();
    }
  }

  void wait() {
    if (tls_impl == this)
      throw std::logic_error("numart::Runtime::wait called from one of its own worker threads (would deadlock)");
    {
      // Explicit loop (instead of wait(lk, pred)) so the check->block window is
      // visible to the stress hooks. The last finisher takes wait_m before
      std::unique_lock<std::mutex> lk(wait_m);
      while (pending.load(std::memory_order_seq_cst) != 0) {
        NUMART_SCHED_POINT("wait.between_check_and_block");
        wait_cv.wait(lk);
      }
    }
    std::exception_ptr e;
    {
      std::lock_guard<std::mutex> g(err_m);
      e = std::exchange(first_error, nullptr);
    }
    if (e) std::rethrow_exception(e);
  }

  // ---- worker ------------------------------------------------------------
  static int pin_self(Worker& w, bool do_pin) {
    WorkerDiag& d = w.diag;
    d.id = w.id;
    d.cpu = w.cpu;
    d.node = w.node;
    d.pin_requested = do_pin;
    d.pinned = false;
    d.pin_errno = 0;
    d.observed_cpu = -1;
    if (!do_pin) {
      d.observed_cpu = sched_getcpu();
      return 0;
    }
    const int n = std::max(1024, (w.cpu + 64) & ~63);
    cpu_set_t* set = CPU_ALLOC(static_cast<size_t>(n));
    if (!set) { d.pin_errno = ENOMEM; return ENOMEM; }
    const size_t size = CPU_ALLOC_SIZE(static_cast<size_t>(n));
    CPU_ZERO_S(size, set);
    CPU_SET_S(static_cast<size_t>(w.cpu), size, set);
    if (sched_setaffinity(0, size, set) != 0) {
      d.pin_errno = errno;
      d.observed_cpu = sched_getcpu();
      CPU_FREE(set);
      return d.pin_errno;
    }
    CPU_ZERO_S(size, set);
    if (sched_getaffinity(0, size, set) != 0) {
      d.pin_errno = errno;
    } else {
      const bool mask_ok = CPU_COUNT_S(size, set) == 1 && CPU_ISSET_S(static_cast<size_t>(w.cpu), size, set);
      d.observed_cpu = sched_getcpu();
      d.pinned = mask_ok && d.observed_cpu == w.cpu;
      if (!d.pinned) d.pin_errno = -1;
    }
    CPU_FREE(set);
    return d.pinned ? 0 : (d.pin_errno ? d.pin_errno : -1);
  }

  void run_task(Worker& w, Task& t) {
    struct Finisher {
      Impl& i;
      ~Finisher() { i.finish_one(); }
    } fin{*this};
    try {
      t();
    } catch (...) {
      record_error(std::current_exception());
    }
    t.reset();
    w.executed_local.store(w.executed_local.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
  }

  // Returns false when the worker should exit.
  bool park(Worker& w) {
    Parker& p = w.parker;
    std::unique_lock<std::mutex> lk(p.m);
    p.sleeping.store(true, std::memory_order_seq_cst);
    NUMART_SCHED_POINT("park.after_sleeping_store");
    bool exit = false, counted = false;
    while (w.dq.size_hint() == 0) {  // recheck AFTER publishing intent to sleep
      if (should_exit()) { exit = true; break; }
      if (!counted) { counted = true; w.parks.store(w.parks.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); }
      p.cv.wait(lk);
    }
    p.sleeping.store(false, std::memory_order_seq_cst);
    return !exit;
  }

  void worker_main(Worker& w) {
    tls_impl = this;
    tls_worker_id = w.id;
    pin_self(w, cfg.pin);
    {
      std::lock_guard<std::mutex> g(ready_m);
      ++ready;
    }
    ready_cv.notify_all();
    for (;;) {
      Task t = w.dq.pop_back();
      if (t) { run_task(w, t); continue; }
      if (!park(w)) break;
    }
    tls_impl = nullptr;
    tls_worker_id = -1;
  }

  // ---- shutdown ----------------------------------------------------------
  void begin_shutdown() {
    int expected = kRunning;
    state.compare_exchange_strong(expected, kDraining, std::memory_order_seq_cst);
    NUMART_SCHED_POINT("shutdown.after_state_store");
    if (pending.load(std::memory_order_seq_cst) == 0) wake_all();
    // else: whoever drops pending to 0 sees state != Running and wakes everyone.
  }

  void shutdown() noexcept {
    if (tls_impl == this) {
      begin_shutdown();
      return;
    }
    std::lock_guard<std::mutex> g(shutdown_m);
    if (joined) return;
    begin_shutdown();
    for (auto& w : workers)
      if (w->thread.joinable()) w->thread.join();
    state.store(kStopped, std::memory_order_seq_cst);
    joined = true;
  }
};

Runtime::Impl::Impl(const Config& c) : cfg(c) {
  topo = c.topology_override ? *c.topology_override : Topology::system();
  plan = plan_placement(topo, cfg);

  // Oversubscribed = more workers than distinct candidate cpus.
  {
    std::set<int> distinct;
    for (const auto& p : plan) distinct.insert(p.cpu);
    oversubscribed = distinct.size() < plan.size();
  }

  for (const auto& p : plan) {
    auto w = std::make_unique<Worker>();
    w->id = p.worker;
    w->cpu = p.cpu;
    w->node = p.node;
    node_workers[p.node].push_back(p.worker);
    workers.push_back(std::move(w));
  }

  auto abort_startup = [this] {
    begin_shutdown();
    for (auto& w : workers)
      if (w->thread.joinable()) w->thread.join();
  };

  try {
    for (size_t i = 0; i < workers.size(); ++i) {
      if (cfg.test_fail_spawn_at_worker == static_cast<int>(i))
        throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again),
                                "injected thread creation failure");
      Worker* w = workers[i].get();
      w->thread = std::jthread([this, w] { worker_main(*w); });
    }
    std::unique_lock<std::mutex> lk(ready_m);
    ready_cv.wait(lk, [&] { return ready == workers.size(); });
  } catch (...) {
    abort_startup();
    throw;
  }

  if (cfg.pin && cfg.strict_affinity) {
    std::string bad;
    for (const auto& w : workers)
      if (!w->diag.pinned)
        bad += " worker " + std::to_string(w->id) + " cpu " + std::to_string(w->cpu) +
               " errno=" + std::to_string(w->diag.pin_errno) + ";";
    if (!bad.empty()) {
      abort_startup();
      throw std::runtime_error("numart::Runtime: strict_affinity and pinning failed:" + bad);
    }
  }
}

// ------------------------------------------------------------ Runtime

Runtime::Runtime(const Config& cfg) : impl_(std::make_unique<Impl>(cfg)) {}
Runtime::~Runtime() {
  if (impl_) impl_->shutdown();
}

void Runtime::submit(Task task, SubmitOptions opts) { impl_->submit(std::move(task), opts); }
void Runtime::wait() { impl_->wait(); }
void Runtime::shutdown() noexcept { impl_->shutdown(); }
size_t Runtime::worker_count() const noexcept { return impl_->workers.size(); }
const std::vector<WorkerPlacement>& Runtime::placement() const noexcept { return impl_->plan; }
int Runtime::current_worker_id() noexcept { return tls_worker_id; }

Stats Runtime::stats() const {
  Stats s;
  for (const auto& w : impl_->workers)
    s.workers.push_back({w->executed_local.load(std::memory_order_relaxed), w->parks.load(std::memory_order_relaxed)});
  s.hint_misses = impl_->hint_misses.load(std::memory_order_relaxed);
  s.exceptions_dropped = impl_->dropped.load(std::memory_order_relaxed);
  return s;
}

Diagnostics Runtime::diagnostics() const {
  Diagnostics d;
  d.topology = impl_->topo;
  d.oversubscribed = impl_->oversubscribed;
  for (const auto& w : impl_->workers) d.workers.push_back(w->diag);
  return d;
}

}  // namespace numart

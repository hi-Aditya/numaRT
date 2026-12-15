#include "numart/runtime.hpp"

#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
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

inline std::int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Single-writer counter update: relaxed load + store, no atomic RMW on the hot path.
inline void bump(std::atomic<std::uint64_t>& a, std::uint64_t n = 1) {
  a.store(a.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
}

inline std::uint64_t splitmix64(std::uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

// Per-thread OS counters from /proc/self/task/<tid>/{sched,status}. -1 = unavailable.
struct OsCounters {
  std::int64_t migrations = -1, vcsw = -1, ivcsw = -1;
};

std::optional<std::int64_t> proc_value(const std::string& path, std::string_view key) {
  std::ifstream f(path);
  if (!f) return std::nullopt;
  std::string line;
  while (std::getline(f, line)) {
    if (line.size() <= key.size() || line.compare(0, key.size(), key) != 0) continue;
    const char c = line[key.size()];
    if (c != ' ' && c != '\t' && c != ':') continue;  // a longer key sharing our prefix
    const size_t colon = line.find(':', key.size());
    if (colon == std::string::npos) continue;
    const char* start = line.c_str() + colon + 1;
    char* end = nullptr;
    const long long v = std::strtoll(start, &end, 10);
    if (end == start) return std::nullopt;
    return static_cast<std::int64_t>(v);
  }
  return std::nullopt;
}

OsCounters read_os_counters(int tid) {
  OsCounters o;
  if (tid <= 0) return o;
  const std::string base = "/proc/self/task/" + std::to_string(tid);
  o.migrations = proc_value(base + "/sched", "se.nr_migrations").value_or(-1);
  o.vcsw = proc_value(base + "/status", "voluntary_ctxt_switches").value_or(-1);
  o.ivcsw = proc_value(base + "/status", "nonvoluntary_ctxt_switches").value_or(-1);
  return o;
}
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

std::vector<VictimOrder> build_victim_orders(const std::vector<WorkerPlacement>& plan, const Topology& topo,
                                             StealPolicy policy) {
  std::vector<VictimOrder> out(plan.size());
  if (policy == StealPolicy::None) return out;
  for (size_t i = 0; i < plan.size(); ++i) {
    VictimOrder& vo = out[i];
    const int my_node = plan[i].node;
    if (policy == StealPolicy::Random) {
      std::vector<int> all;
      for (size_t j = 0; j < plan.size(); ++j)
        if (j != i) all.push_back(static_cast<int>(j));
      if (!all.empty()) vo.groups.push_back(std::move(all));
      continue;
    }
    // TopologyAware: same-node peers first, then remote nodes by increasing distance.
    std::vector<int> same;
    std::map<int, std::vector<int>> by_node;
    for (size_t j = 0; j < plan.size(); ++j) {
      if (j == i) continue;
      (plan[j].node == my_node ? same : by_node[plan[j].node]).push_back(static_cast<int>(j));
    }
    if (!same.empty()) vo.groups.push_back(std::move(same));
    std::vector<std::pair<int, int>> ranked;
    for (const auto& [node, ws] : by_node) {
      (void)ws;
      const int d = topo.node_distance(my_node, node);
      ranked.emplace_back(d < 0 ? INT_MAX : d, node);
    }
    std::sort(ranked.begin(), ranked.end());
    int last_d = -2;
    bool have_remote_group = false;
    for (const auto& [d, node] : ranked) {
      const auto& ws = by_node[node];
      if (have_remote_group && d == last_d) {
        auto& g = vo.groups.back();
        g.insert(g.end(), ws.begin(), ws.end());
      } else {
        vo.groups.push_back(ws);
        have_remote_group = true;
        last_d = d;
      }
    }
  }
  return out;
}

std::string Diagnostics::to_text() const {
  std::ostringstream o;
  o << workers.size() << " workers" << (oversubscribed ? " (OVERSUBSCRIBED)" : "") << ", steal policy: "
    << (steal == StealPolicy::None ? "none" : steal == StealPolicy::Random ? "random" : "topology-aware") << "\n";
  for (const auto& w : workers) {
    o << "  worker " << w.id << ": cpu " << w.cpu << " node " << w.node;
    if (!w.pin_requested) o << " (not pinned by request)";
    else if (w.pinned) o << " pinned, observed cpu " << w.observed_cpu;
    else o << " PIN FAILED errno=" << w.pin_errno << " observed cpu " << w.observed_cpu;
    if (static_cast<size_t>(w.id) < victim_orders.size()) {
      o << "; steals from";
      for (const auto& g : victim_orders[static_cast<size_t>(w.id)].groups) {
        o << " [";
        for (size_t k = 0; k < g.size(); ++k) o << (k ? "," : "") << g[k];
        o << "]";
      }
    }
    o << "\n";
  }
  return o.str();
}

// ------------------------------------------------------------ Impl

struct Runtime::Impl {
  enum State : int { kRunning = 0, kDraining = 1, kStopped = 2 };
  enum class Kind { Local, SameNode, Remote };

  // Per-worker sleep state. `sleeping` is the Dekker flag that lets producers skip
  // the mutex when the worker is busy. See park() and enqueue().
  struct Parker {
    std::mutex m;
    std::condition_variable cv;
    std::atomic<bool> sleeping{false};
  };

  // All single-writer (the owning worker): relaxed load+store via bump(), no RMW.
  struct Counters {
    std::atomic<std::uint64_t> local{0}, same{0}, remote{0};
    std::atomic<std::uint64_t> failed_same{0}, failed_remote{0}, empty_sweeps{0}, parks{0};
    std::atomic<std::uint64_t> hint_on{0}, hint_off{0};
    std::atomic<std::uint64_t> busy_ns{0}, idle_ns{0}, queue_wait_ns{0};
  };

  struct Worker {
    int id = -1, cpu = -1, node = -1;
    TaskDeque dq;
    alignas(64) Counters c;
    Parker parker;
    VictimOrder order;       // read-only after construction
    std::uint64_t rng = 1;   // owner thread only
    WorkerDiag diag;
    std::atomic<int> tid{0};
    OsCounters os_base;      // written before the ready barrier
    OsCounters os_final;
    std::atomic<bool> os_final_valid{false};
    std::jthread thread;
  };

  // State of one parallel_for call. Lives on the caller's stack: the caller does not
  // return until `done`, and the last finisher touches it only under `m`.
  struct Loop {
    void (*invoke)(void*, size_t, size_t) = nullptr;
    void* ctx = nullptr;
    size_t grain = 1;
    std::atomic<size_t> remaining{0};  // iterations not yet finished
    std::mutex m;
    std::condition_variable cv;
    bool done = false;
    std::exception_ptr err;  // first exception, guarded by m

    void finish(size_t n) {
      if (remaining.fetch_sub(n, std::memory_order_acq_rel) == n) {
        std::lock_guard<std::mutex> g(m);
        done = true;
        cv.notify_all();
      }
    }
  };

  Config cfg;
  Topology topo;
  std::vector<WorkerPlacement> plan;
  std::vector<VictimOrder> orders;
  bool oversubscribed = false;
  std::vector<std::unique_ptr<Worker>> workers;
  std::map<int, std::vector<int>> node_workers;  // node id -> worker ids
  std::vector<const std::vector<int>*> peers;

  std::atomic<int> state{kRunning};
  std::atomic<std::int64_t> pending{0};
  std::atomic<int> idle_count{0};
  std::atomic<size_t> rr{0};
  std::atomic<size_t> wake_rr{0};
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

  static void notify(Worker& w) {
    { std::lock_guard<std::mutex> g(w.parker.m); }
    w.parker.cv.notify_one();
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
    const size_t target = choose_target(o, from_worker);
    t.set_hint_node(o.preferred_node);
    enqueue(std::move(t), target, from_worker);
  }

  // Wake ONE parked worker (other than `target`) so it can steal. Pure performance:
  void wake_one_idle(size_t target) {
    auto try_wake = [&](size_t i) {
      if (i == target || !workers[i]->parker.sleeping.load(std::memory_order_seq_cst)) return false;
      notify(*workers[i]);
      return true;
    };
    if (cfg.steal == StealPolicy::TopologyAware) {
      for (int i : *peers[target]) if (try_wake(static_cast<size_t>(i))) return;  // same node first
      for (size_t i = 0; i < workers.size(); ++i)
        if (workers[i]->node != workers[target]->node && try_wake(i)) return;
    } else {
      const size_t start = wake_rr.fetch_add(1, std::memory_order_relaxed);
      for (size_t k = 0; k < workers.size(); ++k) if (try_wake((start + k) % workers.size())) return;
    }
  }

  void enqueue(Task t, size_t target, bool from_worker) {
    // Dekker pairing with begin_shutdown(): we increment pending, THEN read state;
    // shutdown stores state, THEN reads pending. Under seq_cst at least one side
    pending.fetch_add(1, std::memory_order_seq_cst);
    NUMART_SCHED_POINT("submit.after_pending_inc");
    if (!from_worker && state.load(std::memory_order_seq_cst) != kRunning) {
      finish_one();
      throw std::runtime_error("numart::Runtime::submit: runtime is shutting down");
    }

    if (cfg.detailed_stats) t.set_enqueue_ns(now_ns());
    Worker& w = *workers[target];
    try {
      w.dq.push_back(std::move(t));
    } catch (...) {
      finish_one();  // keep pending exact if allocation failed
      throw;
    }
    NUMART_SCHED_POINT("submit.after_push");

    // Dekker pairing with park(): push stored size_hint (seq_cst) THEN we read
    // sleeping / idle_count; the worker stores sleeping THEN reads size_hint. At
    if (w.parker.sleeping.load(std::memory_order_seq_cst)) {
      notify(w);
      return;
    }
    // Target is awake (busy or about to look at its queue). If anyone is parked they
    // might steal this task, so wake one - preferring the target's own node.
    if (cfg.steal != StealPolicy::None && idle_count.load(std::memory_order_seq_cst) > 0)
      wake_one_idle(target);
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

  // ---- parallel_for ------------------------------------------------------
  // Executed inside a worker task. Splits [lo,hi) in halves, pushing the upper half
  void run_range(Loop* L, size_t lo, size_t hi) {
    while (hi - lo > L->grain) {
      const size_t mid = lo + (hi - lo) / 2;
      try {
        submit(Task([this, L, mid, hi] { run_range(L, mid, hi); }), SubmitOptions{});
      } catch (...) {
        break;
      }
      hi = mid;
    }
    try {
      L->invoke(L->ctx, lo, hi);
    } catch (...) {
      std::lock_guard<std::mutex> g(L->m);
      if (!L->err) L->err = std::current_exception();
    }
    L->finish(hi - lo);
  }

  void parallel_for(size_t b, size_t e, size_t grain, void (*invoke)(void*, size_t, size_t), void* ctx) {
    if (tls_impl == this)
      throw std::logic_error("numart::Runtime::parallel_for called from one of its own worker threads (would deadlock)");
    if (e <= b) return;
    const size_t n = e - b;
    const size_t g = std::max<size_t>(1, grain);
    const size_t W = workers.size();
    const size_t chunks = std::min(W, n / g + (n % g != 0 ? 1 : 0));

    Loop L;
    L.invoke = invoke;
    L.ctx = ctx;
    L.grain = g;
    L.remaining.store(n, std::memory_order_relaxed);

    // Contiguous blocks, sizes differ by at most one; block k goes to worker k*W/chunks
    // (node-major ids: low blocks land on low nodes, and a few blocks spread across all).
    const size_t base = n / chunks, extra = n % chunks;
    std::exception_ptr submit_err;
    size_t unsubmitted = 0, lo = b;
    for (size_t k = 0; k < chunks; ++k) {
      const size_t len = base + (k < extra ? 1 : 0), hi = lo + len;
      if (!submit_err) {
        try {
          enqueue(Task([this, &L, lo, hi] { run_range(&L, lo, hi); }), (k * W) / chunks, false);
        } catch (...) {
          submit_err = std::current_exception();  // shutting down, or out of memory
        }
      }
      if (submit_err) unsubmitted += len;
      lo = hi;
    }
    if (unsubmitted) L.finish(unsubmitted);
    {
      std::unique_lock<std::mutex> lk(L.m);
      L.cv.wait(lk, [&] { return L.done; });
    }
    if (submit_err) std::rethrow_exception(submit_err);
    if (L.err) std::rethrow_exception(L.err);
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

  void run_task(Worker& w, Task& t, Kind kind) {
    struct Finisher {
      Impl& i;
      ~Finisher() { i.finish_one(); }
    } fin{*this};

    bump(kind == Kind::Local ? w.c.local : kind == Kind::SameNode ? w.c.same : w.c.remote);
    if (t.hint_node() >= 0) bump(t.hint_node() == w.node ? w.c.hint_on : w.c.hint_off);
    std::int64_t t0 = 0;
    if (cfg.detailed_stats) {
      t0 = now_ns();
      if (const std::int64_t enq = t.enqueue_ns(); enq != 0 && t0 > enq)
        bump(w.c.queue_wait_ns, static_cast<std::uint64_t>(t0 - enq));
    }
    try {
      t();
    } catch (...) {
      record_error(std::current_exception());
    }
    t.reset();
    if (cfg.detailed_stats) bump(w.c.busy_ns, static_cast<std::uint64_t>(now_ns() - t0));
  }

  // Looks for work in the other workers' queues, in policy order.
  Task steal(Worker& w, Kind& kind) {
    if (w.order.groups.empty()) return Task();
    NUMART_SCHED_POINT("steal.before_sweep");
    int victim = -1;
    Task t = steal_sweep(
        w.order, [this](int v) -> TaskDeque& { return workers[static_cast<size_t>(v)]->dq; }, w.rng, victim,
        [&](int v) {
          bump(workers[static_cast<size_t>(v)]->node == w.node ? w.c.failed_same : w.c.failed_remote);
        });
    if (t) kind = workers[static_cast<size_t>(victim)]->node == w.node ? Kind::SameNode : Kind::Remote;
    return t;
  }

  // True if this worker could make progress: its own queue, or a queue it may steal from.
  bool has_stealable_work(const Worker& w) const {
    if (w.dq.size_hint() != 0) return true;
    for (const auto& g : w.order.groups)
      for (int v : g)
        if (workers[static_cast<size_t>(v)]->dq.size_hint() != 0) return true;
    return false;
  }

  // Returns false when the worker should exit.
  bool park(Worker& w) {
    Parker& p = w.parker;
    std::unique_lock<std::mutex> lk(p.m);
    p.sleeping.store(true, std::memory_order_seq_cst);
    idle_count.fetch_add(1, std::memory_order_seq_cst);
    NUMART_SCHED_POINT("park.after_sleeping_store");
    bool exit = false, counted = false;
    std::int64_t t0 = 0;
    while (!has_stealable_work(w)) {  // recheck AFTER publishing intent to sleep
      if (should_exit()) { exit = true; break; }
      if (!counted) {
        counted = true;
        bump(w.c.parks);
        if (cfg.detailed_stats) t0 = now_ns();
      }
      p.cv.wait(lk);
    }
    idle_count.fetch_sub(1, std::memory_order_seq_cst);
    p.sleeping.store(false, std::memory_order_seq_cst);
    if (counted && cfg.detailed_stats) bump(w.c.idle_ns, static_cast<std::uint64_t>(now_ns() - t0));
    return !exit;
  }

  void worker_main(Worker& w) {
    tls_impl = this;
    tls_worker_id = w.id;
    pin_self(w, cfg.pin);
    const int tid = static_cast<int>(::syscall(SYS_gettid));
    w.tid.store(tid, std::memory_order_relaxed);
    w.os_base = read_os_counters(tid);
    {
      std::lock_guard<std::mutex> g(ready_m);
      ++ready;
    }
    ready_cv.notify_all();

    const unsigned spin = std::max(1u, cfg.spin_sweeps);
    unsigned empty_in_a_row = 0;
    for (;;) {
      Kind kind = Kind::Local;
      Task t = w.dq.pop_back();
      if (!t) t = steal(w, kind);
      if (t) {
        empty_in_a_row = 0;
        run_task(w, t, kind);
        continue;
      }
      bump(w.c.empty_sweeps);
      if (++empty_in_a_row < spin) {
        std::this_thread::yield();
        continue;
      }
      empty_in_a_row = 0;
      if (!park(w)) break;
    }
    w.os_final = read_os_counters(tid);
    w.os_final_valid.store(true, std::memory_order_release);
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
  orders = build_victim_orders(plan, topo, cfg.steal);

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
    w->order = orders[static_cast<size_t>(p.worker)];
    w->rng = splitmix64(cfg.seed + 0x9E3779B97F4A7C15ull * static_cast<std::uint64_t>(p.worker + 1)) | 1;
    node_workers[p.node].push_back(p.worker);
    workers.push_back(std::move(w));
  }
  for (const auto& p : plan) peers.push_back(&node_workers[p.node]);  // std::map nodes are address-stable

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
void Runtime::parallel_for_impl(size_t b, size_t e, size_t grain, void (*invoke)(void*, size_t, size_t), void* ctx) {
  impl_->parallel_for(b, e, grain, invoke, ctx);
}
void Runtime::wait() { impl_->wait(); }
void Runtime::shutdown() noexcept { impl_->shutdown(); }
size_t Runtime::worker_count() const noexcept { return impl_->workers.size(); }
const std::vector<WorkerPlacement>& Runtime::placement() const noexcept { return impl_->plan; }
int Runtime::current_worker_id() noexcept { return tls_worker_id; }

Stats Runtime::stats() const {
  Stats s;
  for (const auto& wp : impl_->workers) {
    const Impl::Worker& w = *wp;
    WorkerStats ws;
    ws.executed_local = w.c.local.load(std::memory_order_relaxed);
    ws.executed_steal_same_node = w.c.same.load(std::memory_order_relaxed);
    ws.executed_steal_remote = w.c.remote.load(std::memory_order_relaxed);
    ws.failed_steal_same_node = w.c.failed_same.load(std::memory_order_relaxed);
    ws.failed_steal_remote = w.c.failed_remote.load(std::memory_order_relaxed);
    ws.empty_sweeps = w.c.empty_sweeps.load(std::memory_order_relaxed);
    ws.parks = w.c.parks.load(std::memory_order_relaxed);
    ws.hinted_on_node = w.c.hint_on.load(std::memory_order_relaxed);
    ws.hinted_off_node = w.c.hint_off.load(std::memory_order_relaxed);
    const TaskDeque::LockStats ls = w.dq.lock_stats();
    ws.queue_lock_acquisitions = ls.acquisitions;
    ws.queue_lock_contended = ls.contended;
    ws.busy_ns = w.c.busy_ns.load(std::memory_order_relaxed);
    ws.idle_ns = w.c.idle_ns.load(std::memory_order_relaxed);
    ws.queue_wait_ns = w.c.queue_wait_ns.load(std::memory_order_relaxed);
    const OsCounters cur = w.os_final_valid.load(std::memory_order_acquire)
                               ? w.os_final
                               : read_os_counters(w.tid.load(std::memory_order_relaxed));
    auto diff = [](std::int64_t now, std::int64_t base) { return (now >= 0 && base >= 0) ? now - base : -1; };
    ws.cpu_migrations = diff(cur.migrations, w.os_base.migrations);
    ws.voluntary_ctx_switches = diff(cur.vcsw, w.os_base.vcsw);
    ws.involuntary_ctx_switches = diff(cur.ivcsw, w.os_base.ivcsw);
    s.workers.push_back(ws);
  }
  s.hint_misses = impl_->hint_misses.load(std::memory_order_relaxed);
  s.exceptions_dropped = impl_->dropped.load(std::memory_order_relaxed);
  return s;
}

Diagnostics Runtime::diagnostics() const {
  Diagnostics d;
  d.topology = impl_->topo;
  d.oversubscribed = impl_->oversubscribed;
  d.steal = impl_->cfg.steal;
  d.victim_orders = impl_->orders;
  for (const auto& w : impl_->workers) d.workers.push_back(w->diag);
  return d;
}

}  // namespace numart

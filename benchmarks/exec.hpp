// Executors: the configurations compared by the benchmarks, behind one interface so every
// workload runs unchanged on all of them (docs/BENCHMARK_PLAN.md section 2).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <cstddef>
#include <new>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

#include "baseline_pool.hpp"
#include "numart/runtime.hpp"

namespace nb {

enum class Cfg { A, B, Bp, C, D, S, E };

inline const char* name(Cfg c) {
  switch (c) {
    case Cfg::A: return "A";
    case Cfg::B: return "B";
    case Cfg::Bp: return "Bp";
    case Cfg::C: return "C";
    case Cfg::D: return "D";
    case Cfg::S: return "S";
    case Cfg::E: return "E";
  }
  return "?";
}

inline std::optional<Cfg> parse_cfg(const std::string& s) {
  for (Cfg c : {Cfg::A, Cfg::B, Cfg::Bp, Cfg::C, Cfg::D, Cfg::S, Cfg::E}) {
    if (s == name(c)) return c;
  }
  return std::nullopt;
}

#ifdef _OPENMP
inline constexpr bool kHaveOpenMP = true;
#else
inline constexpr bool kHaveOpenMP = false;
#endif

// Non-owning callable for a range body f(lo, hi); invoked concurrently, must be thread-safe.
struct RangeFn {
  void* ctx;
  void (*fn)(void*, size_t, size_t);
  void operator()(size_t lo, size_t hi) const { fn(ctx, lo, hi); }
};
template <class F>
RangeFn range_ref(F& f) {
  return {&f, [](void* c, size_t lo, size_t hi) { (*static_cast<F*>(c))(lo, hi); }};
}

// Fixed-size inline callable for spawn(): no heap allocation of its own, so every configuration pays
// exactly the allocation its own queue needs (Runtime: one Task; B: one std::function target) instead of
class SpawnFn {
 public:
  static constexpr size_t kCapacity = 48;
  SpawnFn() = default;
  template <class F>
    requires(std::is_trivially_copyable_v<F> && sizeof(F) <= kCapacity && alignof(F) <= alignof(std::max_align_t) &&
             std::is_invocable_v<F&>)
  SpawnFn(F f) : call_([](void* p) { (*static_cast<F*>(p))(); }) {  // NOLINT: implicit on purpose (lambda -> SpawnFn)
    ::new (static_cast<void*>(buf_)) F(f);
  }
  void operator()() { call_(buf_); }
  explicit operator bool() const { return call_ != nullptr; }

 private:
  alignas(std::max_align_t) unsigned char buf_[kCapacity] = {};
  void (*call_)(void*) = nullptr;
};

// Scheduler counters. Only the Runtime-based configurations have them (valid == false otherwise).
struct Counters {
  bool valid = false;
  std::uint64_t executed = 0, local = 0, steal_same = 0, steal_remote = 0, failed = 0, parks = 0;
  std::vector<std::uint64_t> per_worker;  // executed tasks per worker
};
inline Counters operator-(const Counters& a, const Counters& b) {
  Counters d = a;
  if (!a.valid || !b.valid) { d.valid = false; return d; }
  d.executed -= b.executed;
  d.local -= b.local;
  d.steal_same -= b.steal_same;
  d.steal_remote -= b.steal_remote;
  d.failed -= b.failed;
  d.parks -= b.parks;
  for (size_t i = 0; i < d.per_worker.size() && i < b.per_worker.size(); ++i) d.per_worker[i] -= b.per_worker[i];
  return d;
}
// max / mean of per-worker executed tasks: 1.0 = perfectly even. NaN if unavailable.
inline double imbalance(const Counters& c) {
  if (!c.valid || c.per_worker.empty() || c.executed == 0) return std::nan("");
  const double mean = static_cast<double>(c.executed) / static_cast<double>(c.per_worker.size());
  const double mx = static_cast<double>(*std::max_element(c.per_worker.begin(), c.per_worker.end()));
  return mx / mean;
}

struct ExecOptions {
  numart::NodeSpread spread = numart::NodeSpread::Compact;
  numart::CpuPolicy cpu_policy = numart::CpuPolicy::OnePerCore;
  const numart::Topology* topology = nullptr;  // nullptr = real machine
};

class Exec {
 public:
  virtual ~Exec() = default;
  virtual Cfg cfg() const = 0;
  virtual size_t workers() const = 0;
  virtual bool supports_spawn() const { return true; }
  // Runs f over [b, e) in pieces of at most `grain` elements; returns when all are done.
  virtual void pfor(size_t b, size_t e, size_t grain, RangeFn f) = 0;
  // Fire-and-forget task, may be called from inside a task. node_hint < 0 = none (ignored by
  // configurations without per-node queues). Completion is awaited with wait().
  virtual void spawn(SpawnFn t, int node_hint) = 0;
  virtual void wait() = 0;
  virtual Counters counters() const { return {}; }
};

namespace detail {

class SeqExec final : public Exec {
 public:
  Cfg cfg() const override { return Cfg::A; }
  size_t workers() const override { return 1; }
  void pfor(size_t b, size_t e, size_t grain, RangeFn f) override {
    const size_t g = std::max<size_t>(1, grain);
    for (size_t lo = b; lo < e; lo += g) f(lo, std::min(e, lo + g));
  }
  void spawn(SpawnFn t, int) override { stack_.push_back(t); }
  void wait() override {
    while (!stack_.empty()) {
      SpawnFn t = stack_.back();
      stack_.pop_back();
      t();
    }
  }

 private:
  std::vector<SpawnFn> stack_;
};

class PoolExec final : public Exec {
 public:
  explicit PoolExec(size_t w) : pool_(w) {}
  Cfg cfg() const override { return Cfg::B; }
  size_t workers() const override { return pool_.workers(); }
  void pfor(size_t b, size_t e, size_t grain, RangeFn f) override {
    const size_t g = std::max<size_t>(1, grain);
    for (size_t lo = b; lo < e; lo += g) {
      const size_t hi = std::min(e, lo + g);
      pool_.submit([f, lo, hi] { f(lo, hi); });
    }
    pool_.wait();
  }
  void spawn(SpawnFn t, int) override { pool_.submit([t]() mutable { t(); }); }
  void wait() override { pool_.wait(); }

 private:
  BaselinePool pool_;
};

class RtExec final : public Exec {
 public:
  RtExec(Cfg c, size_t w, const ExecOptions& o) : cfg_(c), rt_(make_config(c, w, o)) {}
  Cfg cfg() const override { return cfg_; }
  size_t workers() const override { return rt_.worker_count(); }
  void pfor(size_t b, size_t e, size_t grain, RangeFn f) override {
    rt_.parallel_for(b, e, grain, [f](size_t lo, size_t hi) { f(lo, hi); });
  }
  void spawn(SpawnFn t, int node_hint) override {
    rt_.submit([t]() mutable { t(); }, numart::SubmitOptions{node_hint});
  }
  void wait() override { rt_.wait(); }
  Counters counters() const override {
    const numart::Stats s = rt_.stats();
    Counters c;
    c.valid = true;
    for (const auto& w : s.workers) {
      c.executed += w.executed();
      c.local += w.executed_local;
      c.steal_same += w.executed_steal_same_node;
      c.steal_remote += w.executed_steal_remote;
      c.failed += w.failed_steal_same_node + w.failed_steal_remote;
      c.parks += w.parks;
      c.per_worker.push_back(w.executed());
    }
    return c;
  }
  numart::Runtime& runtime() { return rt_; }

 private:
  static numart::Config make_config(Cfg c, size_t w, const ExecOptions& o) {
    numart::Config k;
    k.workers = w;
    k.node_spread = o.spread;
    k.cpu_policy = o.cpu_policy;
    if (o.topology) k.topology_override = *o.topology;
    k.pin = c != Cfg::Bp;
    k.steal = c == Cfg::D ? numart::StealPolicy::TopologyAware
              : c == Cfg::S ? numart::StealPolicy::None
                            : numart::StealPolicy::Random;
    return k;
  }
  Cfg cfg_;
  numart::Runtime rt_;
};

#ifdef _OPENMP
class OmpExec final : public Exec {
 public:
  explicit OmpExec(size_t w) : w_(w) {}
  Cfg cfg() const override { return Cfg::E; }
  size_t workers() const override { return w_; }
  bool supports_spawn() const override { return false; }
  void pfor(size_t b, size_t e, size_t grain, RangeFn f) override {
    const size_t g = std::max<size_t>(1, grain);
    const long chunks = static_cast<long>((e - b + g - 1) / g);
#pragma omp parallel for schedule(dynamic, 1) num_threads(static_cast<int>(w_))
    for (long i = 0; i < chunks; ++i) {
      const size_t lo = b + static_cast<size_t>(i) * g;
      f(lo, std::min(e, lo + g));
    }
  }
  void spawn(SpawnFn, int) override { throw std::logic_error("OpenMP configuration has no spawn()"); }
  void wait() override {}

 private:
  size_t w_;
};
#endif

}  // namespace detail

// workers: parallelism of the configuration (ignored by A).
inline std::unique_ptr<Exec> make_exec(Cfg c, size_t workers, const ExecOptions& o = {}) {
  switch (c) {
    case Cfg::A: return std::make_unique<detail::SeqExec>();
    case Cfg::B: return std::make_unique<detail::PoolExec>(workers);
    case Cfg::Bp:
    case Cfg::C:
    case Cfg::D:
    case Cfg::S: return std::make_unique<detail::RtExec>(c, workers, o);
    case Cfg::E:
#ifdef _OPENMP
      return std::make_unique<detail::OmpExec>(workers);
#else
      throw std::invalid_argument("configuration E requires building with OpenMP");
#endif
  }
  throw std::invalid_argument("unknown configuration");
}

}  // namespace nb

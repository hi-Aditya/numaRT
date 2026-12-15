// Benchmark workloads (docs/BENCHMARK_PLAN.md section 3). Every workload
// * is deterministic given its parameters (no hidden randomness),
#pragma once

#include <sched.h>
#include <unistd.h>

#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "exec.hpp"
#include "segarray.hpp"

namespace nb {

inline std::uint64_t mix(std::uint64_t x) {  // splitmix64 finalizer
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

// Per-cpu padded accumulators: results and locality tallies without a shared hot cache line.
class Tally {
 public:
  explicit Tally(const numart::Topology& topo) {
    int hi = static_cast<int>(::sysconf(_SC_NPROCESSORS_CONF));
    for (const auto& c : topo.cpus) hi = std::max(hi, c.id + 1);
    slots_ = std::vector<Slot>(static_cast<size_t>(std::max(hi, 1)));
    cpu_node_.assign(slots_.size(), -1);
    for (const auto& c : topo.cpus) cpu_node_[static_cast<size_t>(c.id)] = static_cast<std::int16_t>(c.node);
  }
  void reset() {
    for (auto& s : slots_) {
      s.sum = 0; s.chunks = 0; s.elems = 0; s.known = 0; s.remote = 0;
    }
  }
  // One finished piece of work: `sum` joins the checksum, `elems` units were done, the data's
  // home node was `home` (< 0 = no meaningful home).
  void done(std::uint64_t sum, size_t elems, int home) {
    const int cpu = sched_getcpu();
    const size_t i = (cpu >= 0 && static_cast<size_t>(cpu) < slots_.size()) ? static_cast<size_t>(cpu) : 0;
    Slot& s = slots_[i];
    s.sum.fetch_add(sum, std::memory_order_relaxed);
    s.chunks.fetch_add(1, std::memory_order_relaxed);
    s.elems.fetch_add(elems, std::memory_order_relaxed);
    const int node = cpu_node_[i];
    if (home >= 0 && node >= 0) {
      s.known.fetch_add(elems, std::memory_order_relaxed);
      if (home != node) s.remote.fetch_add(elems, std::memory_order_relaxed);
    }
  }
  std::uint64_t sum() const { return total(&Slot::sum); }
  std::uint64_t chunks() const { return total(&Slot::chunks); }
  std::uint64_t elems() const { return total(&Slot::elems); }
  // Share of locality-defined work executed away from the data's node; NaN if none was defined.
  double remote_fraction() const {
    const double k = static_cast<double>(total(&Slot::known));
    return k > 0 ? static_cast<double>(total(&Slot::remote)) / k : std::nan("");
  }

 private:
  struct alignas(64) Slot {
    std::atomic<std::uint64_t> sum{0}, chunks{0}, elems{0}, known{0}, remote{0};
    Slot() = default;
    Slot(const Slot&) : Slot() {}
  };
  std::uint64_t total(std::atomic<std::uint64_t> Slot::*m) const {
    std::uint64_t t = 0;
    for (const auto& s : slots_) t += (s.*m).load(std::memory_order_relaxed);
    return t;
  }
  std::vector<Slot> slots_;
  std::vector<std::int16_t> cpu_node_;
};

struct Workload {
  explicit Workload(const numart::Topology& topo) : tally(topo) {}
  virtual ~Workload() = default;
  std::string name;
  std::string params;
  const char* unit = "units/s";
  Tally tally;
  double placement_ok = std::nan("");

  virtual double units() const = 0;  // work done by the last run
  virtual bool expensive_check() const { return false; }
  virtual void prepare(bool deep) { (void)deep; tally.reset(); }
  virtual void run(Exec& ex) = 0;
  virtual std::uint64_t checksum() { return tally.sum(); }
  virtual std::vector<int> sample_pages() const { return {}; }  // for before/after drift checks
  virtual bool locality_defined() const { return false; }
};

namespace detail {
inline std::string kv(const char* k, std::uint64_t v) { return std::string(k) + "=" + std::to_string(v); }
inline std::string join(std::initializer_list<std::string> parts) {
  std::string s;
  for (const auto& p : parts) { if (!s.empty()) s += ";"; s += p; }
  return s;
}
}  // namespace detail

// ---- 1. compute-bound (no memory traffic): overhead and strong scaling --------------------------
class ComputeWork final : public Workload {
 public:
  ComputeWork(const numart::Topology& t, size_t n, size_t grain, unsigned rounds)
      : Workload(t), n_(n), grain_(grain), rounds_(rounds) {
    name = "compute";
    unit = "elem/s";
    params = detail::join({detail::kv("n", n), detail::kv("grain", grain), detail::kv("rounds", rounds)});
  }
  double units() const override { return static_cast<double>(n_); }
  void run(Exec& ex) override {
    auto body = [this](size_t lo, size_t hi) {
      std::uint64_t s = 0;
      for (size_t i = lo; i < hi; ++i) {
        std::uint64_t x = i;
        for (unsigned r = 0; r < rounds_; ++r) x = mix(x);
        s += x;
      }
      tally.done(s, hi - lo, -1);
    };
    ex.pfor(0, n_, grain_, range_ref(body));
  }

 private:
  size_t n_, grain_;
  unsigned rounds_;
};

// ---- 1b. empty tasks: bounds the per-task cost (tasks/s) -------------------------------------------
class EmptyWork final : public Workload {
 public:
  EmptyWork(const numart::Topology& t, size_t n, size_t grain) : Workload(t), n_(n), grain_(grain) {
    name = "empty";
    unit = "task/s";
    params = detail::join({detail::kv("n", n), detail::kv("grain", grain)});
  }
  // Leaf count depends on how the configuration splits ranges, so count what actually ran.
  double units() const override { return static_cast<double>(tally.chunks()); }
  void run(Exec& ex) override {
    auto body = [this](size_t lo, size_t hi) { tally.done(hi - lo, hi - lo, -1); };
    ex.pfor(0, n_, grain_, range_ref(body));
  }
  std::uint64_t checksum() override { return tally.sum(); }  // == n when every element was covered once

 private:
  size_t n_, grain_;
};

// ---- 2. streaming memory: a[i] = b[i] + s*c[i] --------------------------------------------------
class StreamWork final : public Workload {
 public:
  StreamWork(const numart::Topology& t, const WorkerMap& wm, size_t n, size_t grain, Placement p)
      : Workload(t), n_(n), grain_(grain), a_(n, p, wm), b_(n, p, wm), c_(n, p, wm) {
    name = "stream";
    unit = "B/s";
    params = detail::join({detail::kv("n", n), detail::kv("grain", grain), std::string("placement=") + nb::name(p)});
    a_.init([](size_t) { return 0.0; });
    b_.init([](size_t i) { return static_cast<double>(i & 1023); });
    c_.init([](size_t i) { return static_cast<double>((i >> 3) & 255); });
    placement_ok = std::min({a_.placement_ok_fraction(), b_.placement_ok_fraction(), c_.placement_ok_fraction()});
  }
  double units() const override { return 24.0 * static_cast<double>(n_); }  // 3 x 8 B per element (STREAM convention)
  bool expensive_check() const override { return true; }
  bool locality_defined() const override { return a_.locality_defined(); }
  void prepare(bool deep) override {
    tally.reset();
    if (deep) {
      a_.each(0, n_, [](double* p, size_t, size_t len) { for (size_t j = 0; j < len; ++j) p[j] = -1.0; });
    }
  }
  void run(Exec& ex) override {
    auto body = [this](size_t lo, size_t hi) {
      a_.each(lo, hi, [this](double* pa, size_t first, size_t len) {
        const size_t k = first / a_.seg_len(), off = first - k * a_.seg_len();
        const double* pb = b_.seg(k) + off;
        const double* pc = c_.seg(k) + off;
        for (size_t j = 0; j < len; ++j) pa[j] = pb[j] + 3.0 * pc[j];
        tally.done(0, len, a_.home_node(first));
      });
    };
    ex.pfor(0, n_, grain_, range_ref(body));
  }
  std::uint64_t checksum() override {
    std::uint64_t s = 0;
    for (size_t k = 0; k < a_.segments(); ++k) {
      const size_t base = k * a_.seg_len(), cnt = std::min(a_.seg_len(), n_ - base);
      const double* p = a_.seg(k);
      for (size_t j = 0; j < cnt; ++j) {
        // Total over ANY contents (poison -1.0, NaN, garbage from a broken scheduler): casting those to an
        // unsigned type is undefined, so anything that is not a valid in-range non-negative integer maps to a fixed marker.
        const double v = p[j];
        const std::uint64_t u = (v >= 0.0 && v < 9.0e15) ? static_cast<std::uint64_t>(v) : 0xDEADBEEFull;
        s += u * ((base + j) % 7 + 1);
      }
    }
    return s;
  }
  std::vector<int> sample_pages() const override { return a_.sample_nodes(); }

 private:
  size_t n_, grain_;
  SegArray<double> a_, b_, c_;
};

// ---- 3. random access: 3a partition-affine (NUMA-friendly) / 3b global uniform (control) ---------
class RandomWork final : public Workload {
 public:
  RandomWork(const numart::Topology& t, const WorkerMap& wm, size_t table_n, size_t tasks, unsigned reads,
             size_t grain, bool affine, Placement p)
      : Workload(t), tn_(table_n), tasks_(tasks), reads_(reads), grain_(grain), affine_(affine), table_(table_n, p, wm) {
    if (tasks == 0 || tasks > table_n) throw std::invalid_argument("RandomWork: need 1 <= tasks <= table size");
    region_ = table_n / tasks;
    name = affine ? "random_affine" : "random_uniform";
    unit = "read/s";
    params = detail::join({detail::kv("table", table_n), detail::kv("tasks", tasks), detail::kv("reads", reads),
                           detail::kv("grain", grain), std::string("placement=") + nb::name(p)});
    table_.init([](size_t i) { return mix(i ^ 0xabcdefull); });
    placement_ok = table_.placement_ok_fraction();
  }
  double units() const override { return static_cast<double>(tasks_) * reads_; }
  // 3b's remote fraction is not defined per task (reads go everywhere): the CONTROL is time, not this.
  bool locality_defined() const override { return affine_ && table_.locality_defined(); }
  void run(Exec& ex) override {
    auto body = [this](size_t lo, size_t hi) {
      for (size_t t = lo; t < hi; ++t) {
        std::uint64_t x = mix(0x1234567ull + t), sum = 0;
        if (affine_) {
          const size_t start = t * region_;
          const size_t k0 = start / table_.seg_len();
          if ((start + region_ - 1) / table_.seg_len() == k0) {  // region inside one segment
            const std::uint64_t* base = table_.seg(k0) + (start - k0 * table_.seg_len());
            for (unsigned r = 0; r < reads_; ++r) { x = mix(x); sum += base[x % region_]; }
          } else {
            for (unsigned r = 0; r < reads_; ++r) { x = mix(x); sum += table_.at(start + x % region_); }
          }
          tally.done(sum, reads_, table_.home_node(start));
        } else {
          for (unsigned r = 0; r < reads_; ++r) { x = mix(x); sum += table_.at(x % tn_); }
          tally.done(sum, reads_, -1);
        }
      }
    };
    ex.pfor(0, tasks_, grain_, range_ref(body));
  }
  std::vector<int> sample_pages() const override { return table_.sample_nodes(); }

 private:
  size_t tn_, tasks_;
  unsigned reads_;
  size_t grain_;
  bool affine_;
  size_t region_ = 1;
  SegArray<std::uint64_t> table_;
};

// ---- 4a. irregular iterations: heavy-tailed or pathological cost -----------------------------
enum class CostKind { Pareto, Pathological };

class IrregularWork final : public Workload {
 public:
  // Pareto-like: cost(i) = base << k with P(k >= j) = 2^(-shape*j), k <= cap (shape 1 ~ alpha 1).
  IrregularWork(const numart::Topology& t, size_t n, size_t grain, CostKind kind, unsigned shape, unsigned cap,
                unsigned base, unsigned heavy)
      : Workload(t), n_(n), grain_(grain), kind_(kind), shape_(std::max(1u, shape)), cap_(cap), base_(base), heavy_(heavy) {
    name = kind == CostKind::Pareto ? "irregular_pareto" : "irregular_pathological";
    unit = "cost/s";
    params = detail::join({detail::kv("n", n), detail::kv("grain", grain), detail::kv("base", base),
                           kind == CostKind::Pareto ? detail::kv("shape", shape_) + ";" + detail::kv("cap", cap)
                                                    : detail::kv("heavy", heavy)});
    for (size_t i = 0; i < n; ++i) total_ += cost(i);
  }
  std::uint64_t cost(size_t i) const {
    if (kind_ == CostKind::Pathological) return i < n_ / 20 ? std::uint64_t{base_} * heavy_ : base_;
    std::uint64_t h = mix(i ^ 0x7777ull);
    unsigned k = 0;
    const std::uint64_t m = (std::uint64_t{1} << shape_) - 1;
    while (k < cap_ && (h & m) == 0) { ++k; h >>= shape_; }
    return std::uint64_t{base_} << k;
  }
  double units() const override { return static_cast<double>(total_); }
  void run(Exec& ex) override {
    auto body = [this](size_t lo, size_t hi) {
      std::uint64_t s = 0;
      for (size_t i = lo; i < hi; ++i) {
        std::uint64_t x = i;
        for (std::uint64_t r = cost(i); r > 0; --r) x = mix(x);
        s += x;
      }
      tally.done(s, hi - lo, -1);
    };
    ex.pfor(0, n_, grain_, range_ref(body));
  }

 private:
  size_t n_, grain_;
  CostKind kind_;
  unsigned shape_, cap_, base_, heavy_;
  std::uint64_t total_ = 0;
};

// ---- 4b. deterministic recursive spawn tree (UTS-like) ---------------------------------------
// A node with hash h has `kids` children with probability q (decided by h alone), so the whole
struct TreeParams {
  size_t roots = 2000;
  unsigned kids = 4;
  std::uint32_t q_ppm = 249000;
  unsigned work = 64;            // mix rounds per node
  unsigned max_depth = 100000;
  int seed_node = -1;
  std::uint64_t seed = 42;
};

class TreeWork final : public Workload {
 public:
  TreeWork(const numart::Topology& t, const TreeParams& p) : Workload(t), p_(p) {
    name = "tree";
    unit = "node/s";
    params = detail::join({detail::kv("roots", p.roots), detail::kv("kids", p.kids), detail::kv("q_ppm", p.q_ppm),
                           detail::kv("work", p.work), detail::kv("seed_node", static_cast<std::uint64_t>(p.seed_node < 0 ? 0 : p.seed_node + 1))});
  }
  double units() const override { return static_cast<double>(tally.chunks()); }  // nodes visited
  void run(Exec& ex) override {
    for (size_t c = 0; c < p_.roots; ++c) {
      const std::uint64_t h = mix(p_.seed + c + 1);
      ex.spawn([this, &ex, h] { node(ex, h, 1); }, p_.seed_node);
    }
    ex.wait();
  }
  std::uint64_t checksum() override { return tally.sum() * 31 + tally.chunks(); }

 private:
  void node(Exec& ex, std::uint64_t h, unsigned depth) {
    std::uint64_t x = h;
    for (unsigned r = 0; r < p_.work; ++r) x = mix(x);
    tally.done(x, 1, -1);
    if (depth < p_.max_depth && mix(h ^ 0x5bd1e995ull) % 1000000 < p_.q_ppm) {
      for (unsigned j = 0; j < p_.kids; ++j) {
        const std::uint64_t child = mix(h * 0x9E3779B97F4A7C15ull + j + 1);
        ex.spawn([this, &ex, child, depth] { node(ex, child, depth + 1); }, -1);
      }
    }
  }
  TreeParams p_;
};

}  // namespace nb

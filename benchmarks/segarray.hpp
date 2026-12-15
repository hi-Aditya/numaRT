// SegArray<T>: a logical array stored as equal-size page-aligned segments, each its own
// NumaBuffer, so the DATA PLACEMENT factor of the benchmarks (plan section 3) is explicit:
#pragma once

#include <sched.h>

#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "numart/numa_memory.hpp"
#include "numart/runtime.hpp"

namespace nb {

enum class Placement { Owner, Single, Interleave, FirstTouch };

inline const char* name(Placement p) {
  switch (p) {
    case Placement::Owner: return "owner";
    case Placement::Single: return "single";
    case Placement::Interleave: return "interleave";
    case Placement::FirstTouch: return "firsttouch";
  }
  return "?";
}
inline bool parse_placement(const std::string& s, Placement& out) {
  for (Placement p : {Placement::Owner, Placement::Single, Placement::Interleave, Placement::FirstTouch}) {
    if (s == name(p)) { out = p; return true; }
  }
  return false;
}

// Where the W workers of a configuration sit (identical for every configuration in a cell).
struct WorkerMap {
  std::vector<int> node;  // node of worker k
  std::vector<int> cpu;
  std::vector<int> mem_nodes;
  size_t workers() const { return node.size(); }
};

inline WorkerMap make_worker_map(const numart::Topology& topo, size_t workers, numart::NodeSpread spread,
                                 numart::CpuPolicy cpu_policy = numart::CpuPolicy::OnePerCore) {
  numart::Config c;
  c.workers = workers;
  c.node_spread = spread;
  c.cpu_policy = cpu_policy;
  WorkerMap m;
  for (const auto& wp : numart::plan_placement(topo, c)) {
    m.node.push_back(wp.node);
    m.cpu.push_back(wp.cpu);
  }
  for (const auto& n : topo.nodes) {
    if (!n.cpus.empty() && topo.mem_node_allowed(n.id)) m.mem_nodes.push_back(n.id);
  }
  if (m.mem_nodes.empty()) m.mem_nodes = topo.allowed_mem_nodes;
  return m;
}

template <class T>
class SegArray {
 public:
  SegArray(size_t n, Placement p, const WorkerMap& wm) : n_(n), placement_(p), wm_(wm) {
    if (n == 0) throw std::invalid_argument("SegArray: empty");
    const size_t epp = numart::page_size() / sizeof(T);  // elements per page
    size_t nseg = 1;
    if (p == Placement::Owner || p == Placement::FirstTouch) nseg = std::max<size_t>(1, std::min(wm.workers(), n / epp));
    seg_len_ = (n + nseg - 1) / nseg;
    seg_len_ = (seg_len_ + epp - 1) / epp * epp;
    nseg = (n + seg_len_ - 1) / seg_len_;
    numart::AllocOptions opt;
    opt.fallback = numart::Fallback::Forbidden;
    for (size_t k = 0; k < nseg; ++k) {
      const size_t cnt = std::min(seg_len_, n - k * seg_len_);
      const size_t bytes = cnt * sizeof(T);
      const size_t owner_worker = k * wm.workers() / nseg;
      switch (p) {
        case Placement::Owner:
          bufs_.push_back(numart::NumaBuffer::allocate_on_node(bytes, wm.node[owner_worker], opt));
          want_.push_back(wm.node[owner_worker]);
          break;
        case Placement::Single:
          bufs_.push_back(numart::NumaBuffer::allocate_on_node(bytes, wm.mem_nodes.front(), opt));
          want_.push_back(wm.mem_nodes.front());
          break;
        case Placement::Interleave:
          bufs_.push_back(numart::NumaBuffer::allocate_interleaved(bytes, wm.mem_nodes, opt));
          want_.push_back(-1);
          break;
        case Placement::FirstTouch:
          bufs_.push_back(numart::NumaBuffer::allocate(bytes, opt));
          want_.push_back(wm.node[owner_worker]);
          break;
      }
    }
  }

  size_t size() const { return n_; }
  size_t seg_len() const { return seg_len_; }
  size_t segments() const { return bufs_.size(); }
  Placement placement() const { return placement_; }
  T* seg(size_t k) { return static_cast<T*>(bufs_[k].data()); }
  const T* seg(size_t k) const { return static_cast<const T*>(bufs_[k].data()); }
  T& at(size_t i) { return seg(i / seg_len_)[i % seg_len_]; }
  const T& at(size_t i) const { return seg(i / seg_len_)[i % seg_len_]; }

  // f(T* p, size_t first_index, size_t count) for each segment piece overlapping [lo, hi).
  template <class F>
  void each(size_t lo, size_t hi, F&& f) {
    while (lo < hi) {
      const size_t k = lo / seg_len_, off = lo - k * seg_len_;
      const size_t len = std::min(hi - lo, seg_len_ - off);
      f(seg(k) + off, lo, len);
      lo += len;
    }
  }

  // Writes value(i) to every element, which materialises every page. Initialisation threads
  // are plain std::threads (never the scheduler under test). FirstTouch pins one thread per segment
  template <class V>
  void init(V&& value) {
    std::vector<std::thread> ts;
    std::vector<int> pin_failed(bufs_.size(), 0);
    // Declared here, not inside the else-branch: the threads read it and are joined after the branch.
    const size_t nt = std::max<size_t>(1, std::min<size_t>(8, std::thread::hardware_concurrency()));
    if (placement_ == Placement::FirstTouch) {
      for (size_t k = 0; k < bufs_.size(); ++k) {
        ts.emplace_back([&, k] {
          cpu_set_t s;
          CPU_ZERO(&s);
          CPU_SET(wm_.cpu[k * wm_.workers() / bufs_.size()], &s);
          if (sched_setaffinity(0, sizeof(s), &s) != 0) { pin_failed[k] = 1; return; }
          const size_t lo = k * seg_len_, hi = std::min(n_, lo + seg_len_);
          for (size_t i = lo; i < hi; ++i) seg(k)[i - lo] = value(i);
        });
      }
    } else {
      for (size_t t = 0; t < nt; ++t) {
        ts.emplace_back([&, t] {
          each(n_ * t / nt, n_ * (t + 1) / nt, [&](T* p, size_t first, size_t len) {
            for (size_t j = 0; j < len; ++j) p[j] = value(first + j);
          });
        });
      }
    }
    for (auto& t : ts) t.join();
    for (int f : pin_failed) {
      if (f) throw std::runtime_error("SegArray: could not pin an init thread for FirstTouch placement");
    }
    measure();
  }

  // Measured node of the page holding element i (-1 = unknown / not defined for this placement).
  int home_node(size_t i) const {
    if (placement_ == Placement::Interleave) return -1;  // alternates page by page: no single home
    const size_t k = i / seg_len_, off = (i % seg_len_) * sizeof(T);
    const size_t page = off / numart::page_size();
    return page < page_node_[k].size() ? page_node_[k][page] : -1;
  }
  bool locality_defined() const { return placement_ != Placement::Interleave; }

  // Fraction of pages on the node the placement intends (Interleave: 1 if max-min <= 1 per segment... of the used nodes).
  double placement_ok_fraction() const {
    size_t ok = 0, total = 0;
    if (placement_ == Placement::Interleave) {
      std::vector<size_t> per(64, 0);
      for (const auto& v : page_node_) for (int nd : v) { if (nd >= 0 && nd < 64) ++per[static_cast<size_t>(nd)]; ++total; }
      size_t lo = SIZE_MAX, hi = 0;
      for (int nd : wm_.mem_nodes) { lo = std::min(lo, per[static_cast<size_t>(nd)]); hi = std::max(hi, per[static_cast<size_t>(nd)]); }
      return (hi - lo <= 1) ? 1.0 : 1.0 - static_cast<double>(hi - lo) / static_cast<double>(std::max<size_t>(1, total));
    }
    for (size_t k = 0; k < page_node_.size(); ++k) {
      for (int nd : page_node_[k]) { ok += nd == want_[k]; ++total; }
    }
    return total ? static_cast<double>(ok) / static_cast<double>(total) : 0.0;
  }

  // Sampled node of up to `max_samples` pages (move_pages query), for before/after drift checks.
  std::vector<int> sample_nodes(size_t max_samples = 2048) const {
    size_t pages = 0;
    for (const auto& b : bufs_) pages += (b.mapped_size() / numart::page_size());
    const size_t stride = std::max<size_t>(1, pages / max_samples);
    std::vector<int> out;
    for (const auto& b : bufs_) {
      auto v = numart::page_nodes(b.data(), b.size(), stride * numart::page_size());
      out.insert(out.end(), v.begin(), v.end());
    }
    return out;
  }
  static double drift(const std::vector<int>& a, const std::vector<int>& b) {
    if (a.size() != b.size() || a.empty()) return 1.0;
    size_t diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff += a[i] != b[i];
    return static_cast<double>(diff) / static_cast<double>(a.size());
  }

 private:
  void measure() {
    page_node_.clear();
    for (const auto& b : bufs_) {
      const auto v = numart::page_nodes(b.data(), b.size(), 0);
      page_node_.emplace_back(v.begin(), v.end());
    }
  }

  size_t n_, seg_len_ = 0;
  Placement placement_;
  WorkerMap wm_;
  std::vector<numart::NumaBuffer> bufs_;
  std::vector<int> want_;
  std::vector<std::vector<int>> page_node_;    // measured, after init
};

}  // namespace nb

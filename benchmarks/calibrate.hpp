// Benchmark 0: calibration. Measures a node x node matrix with pinned threads and node-bound
// buffers: streaming read bandwidth (every core of the source node reads a buffer that lives on the
#pragma once

#include <sched.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <ostream>
#include <sstream>
#include <thread>
#include <vector>

#include "numart/numa_memory.hpp"
#include "segarray.hpp"
#include "stats.hpp"

namespace nb {

// Is the measured local/remote gap real? bw_ratio = local/remote bandwidth, lat_ratio = remote/local
// latency. One noisy metric must not certify a NUMA machine (an emulated 2-node guest shows ~1.1x
inline bool classify_asymmetry(double bw_ratio, double lat_ratio) {
  const bool bw = !std::isnan(bw_ratio), lat = !std::isnan(lat_ratio);
  if (bw && lat && bw_ratio >= 1.10 && lat_ratio >= 1.10) return true;
  return (bw && bw_ratio >= 1.5) || (lat && lat_ratio >= 1.5);
}

// Noise veto: a calibration whose repetitions disagree by more than this (max/min) cannot certify anything.
constexpr double kMaxCalibSpread = 1.25;
inline bool certify_asymmetry(double bw_ratio, double lat_ratio, double spread) {
  return classify_asymmetry(bw_ratio, lat_ratio) && spread <= kMaxCalibSpread;
}

struct CalibResult {
  std::vector<int> nodes;                    // nodes with cpus and allocatable memory
  std::vector<std::vector<double>> bw_gbs;
  std::vector<std::vector<double>> lat_ns;   // ns per dependent load, median
  bool single_node = true;
  bool asymmetric = false;
  double max_spread = 1.0;
  double bw_ratio = std::nan(""), lat_ratio = std::nan("");
  std::string banner;
};

namespace detail {

inline volatile std::uint64_t chase_escape = 0;

inline bool pin_this_thread(int cpu) {
  cpu_set_t s;
  CPU_ZERO(&s);
  CPU_SET(cpu, &s);
  return sched_setaffinity(0, sizeof s, &s) == 0;
}

// One cpu per physical core of `node` (SMT siblings excluded), at most `cap` of them.
inline std::vector<int> node_core_cpus(const numart::Topology& t, int node, size_t cap) {
  std::vector<int> v;
  std::vector<int> seen_cores;
  for (const auto& c : t.cpus) {
    if (c.node != node) continue;
    if (std::find(seen_cores.begin(), seen_cores.end(), c.core) != seen_cores.end()) continue;
    seen_cores.push_back(c.core);
    v.push_back(c.id);
    if (v.size() >= cap) break;
  }
  return v;
}

inline double measure_bw_gbs(const std::vector<int>& cpus, const numart::NumaBuffer& buf, size_t n) {
  const std::uint64_t* p = static_cast<const std::uint64_t*>(buf.data());
  const size_t T = cpus.size();
  std::atomic<size_t> ready{0};
  std::atomic<bool> go{false};
  std::vector<double> secs(T, 0.0);
  std::vector<std::uint64_t> sums(T, 0);
  std::vector<int> pinned(T, 1);
  std::vector<std::thread> th;
  for (size_t t = 0; t < T; ++t) {
    th.emplace_back([&, t] {
      if (!pin_this_thread(cpus[t])) pinned[t] = 0;
      const size_t lo = n * t / T, hi = n * (t + 1) / T;
      ready.fetch_add(1);
      while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
      const auto t0 = std::chrono::steady_clock::now();
      std::uint64_t s = 0;
      for (size_t i = lo; i < hi; ++i) s += p[i];
      secs[t] = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
      sums[t] = s;
    });
  }
  while (ready.load() < T) std::this_thread::yield();
  go.store(true, std::memory_order_release);
  for (auto& t : th) t.join();
  for (int ok : pinned) if (!ok) throw std::runtime_error("calibration: could not pin a measurement thread");
  std::uint64_t total = 0;
  for (auto s : sums) total += s;
  const std::uint64_t expect = static_cast<std::uint64_t>(n) * (n - 1) / 2;  // buffer holds 0..n-1
  if (total != expect) throw std::runtime_error("calibration: bandwidth checksum mismatch");
  const double slowest = *std::max_element(secs.begin(), secs.end());
  return static_cast<double>(n * 8) / slowest / 1e9;
}

// `tamper` (tests only) may corrupt the chase table after it is built, to prove the cycle check fires.
inline double measure_latency_ns(int cpu, numart::NumaBuffer& buf, size_t lines, std::uint64_t seed,
                                 void (*tamper)(std::uint64_t*, size_t) = nullptr) {
  auto* a = static_cast<std::uint64_t*>(buf.data());
  // Sattolo's algorithm: a uniformly random permutation that is ONE cycle over all lines, so the
  // chase visits every line before returning (checked below).
  std::vector<std::uint32_t> perm(lines);
  for (size_t i = 0; i < lines; ++i) perm[i] = static_cast<std::uint32_t>(i);
  SplitMix rng{seed};
  for (size_t i = lines - 1; i > 0; --i) std::swap(perm[i], perm[rng.next() % i]);
  for (size_t i = 0; i < lines; ++i) a[perm[i] * 8] = perm[(i + 1) % lines] * 8ull;  // 8 u64 = one 64 B line
  if (tamper) tamper(a, lines);
  double ns = 0;
  bool ok = true, pinned = true;
  std::thread t([&] {
    if (!pin_this_thread(cpu)) { pinned = false; return; }
    std::uint64_t p = perm[0] * 8ull;
    const std::uint64_t start = p;
    const auto t0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < lines; ++i) p = a[p];
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    chase_escape = p;
    ns = s * 1e9 / static_cast<double>(lines);
    ok = p == start;
  });
  t.join();
  if (!pinned) throw std::runtime_error("calibration: could not pin the latency thread");
  if (!ok) throw std::runtime_error("calibration: pointer-chase did not close its cycle (permutation bug)");
  return ns;
}

}  // namespace detail

inline CalibResult calibrate(const numart::Topology& topo, size_t mib, int reps, const std::string& tier,
                             std::ostream* csv) {
  CalibResult r;
  for (const auto& n : topo.nodes) {
    if (!n.cpus.empty() && topo.mem_node_allowed(n.id)) r.nodes.push_back(n.id);
  }
  if (r.nodes.empty()) throw std::runtime_error("calibration: no node with cpus and allocatable memory");
  const size_t N = r.nodes.size();
  r.single_node = N < 2;
  r.bw_gbs.assign(N, std::vector<double>(N, std::nan("")));
  r.lat_ns = r.bw_gbs;
  const size_t bytes = std::max<size_t>(mib, 1) << 20;
  const size_t n = bytes / 8;
  const size_t lines = std::min<size_t>(bytes, size_t{512} << 20) / 64;
  numart::AllocOptions opt;
  opt.fallback = numart::Fallback::Forbidden;
  if (csv) *csv << "tier,kind,src_node,dst_node,threads,median,min,max,unit,reps\n";
  for (size_t d = 0; d < N; ++d) {
    numart::NumaBuffer bw_buf = numart::NumaBuffer::allocate_on_node(bytes, r.nodes[d], opt);
    auto* p = static_cast<std::uint64_t*>(bw_buf.data());
    for (size_t i = 0; i < n; ++i) p[i] = i;
    numart::NumaBuffer lat_buf = numart::NumaBuffer::allocate_on_node(lines * 64, r.nodes[d], opt);
    for (size_t s = 0; s < N; ++s) {
      const auto cpus = detail::node_core_cpus(topo, r.nodes[s], 1024);
      std::vector<double> bw, lat;
      (void)detail::measure_bw_gbs(cpus, bw_buf, n);  // warmup
      for (int i = 0; i < reps; ++i) bw.push_back(detail::measure_bw_gbs(cpus, bw_buf, n));
      for (int i = 0; i < reps; ++i) lat.push_back(detail::measure_latency_ns(cpus.front(), lat_buf, lines, 7 + static_cast<std::uint64_t>(i)));
      const Summary sb = summarize(bw, 200), sl = summarize(lat, 200);
      if (sb.min > 0) r.max_spread = std::max(r.max_spread, sb.max / sb.min);
      if (sl.min > 0) r.max_spread = std::max(r.max_spread, sl.max / sl.min);
      r.bw_gbs[s][d] = sb.median;
      r.lat_ns[s][d] = sl.median;
      if (csv) {
        *csv << tier << ",bandwidth," << r.nodes[s] << ',' << r.nodes[d] << ',' << cpus.size() << ',' << sb.median << ','
             << sb.min << ',' << sb.max << ",GB/s," << reps << '\n';
        *csv << tier << ",latency," << r.nodes[s] << ',' << r.nodes[d] << ",1," << sl.median << ',' << sl.min << ','
             << sl.max << ",ns/hop," << reps << '\n';
      }
    }
  }
  std::ostringstream b;
  b << std::fixed << std::setprecision(2);
  if (r.single_node) {
    b << "SINGLE NODE: no local/remote distinction exists; calibration is a 1x1 matrix (local bandwidth "
      << r.bw_gbs[0][0] << " GB/s, latency " << r.lat_ns[0][0] << " ns)";
  } else {
    double lb = 0, rb = 0, ll = 0, rl = 0;
    size_t nl = 0, nr = 0;
    for (size_t s = 0; s < N; ++s) {
      for (size_t d = 0; d < N; ++d) {
        if (s == d) { lb += r.bw_gbs[s][d]; ll += r.lat_ns[s][d]; ++nl; }
        else { rb += r.bw_gbs[s][d]; rl += r.lat_ns[s][d]; ++nr; }
      }
    }
    r.bw_ratio = (lb / nl) / (rb / nr);
    r.lat_ratio = (rl / nr) / (ll / nl);
    r.asymmetric = certify_asymmetry(r.bw_ratio, r.lat_ratio, r.max_spread);
    if (!r.asymmetric && classify_asymmetry(r.bw_ratio, r.lat_ratio)) {
      b << "INCONCLUSIVE LOCAL/REMOTE ASYMMETRY (bandwidth ratio " << r.bw_ratio << "x, latency ratio " << r.lat_ratio
        << "x) but repetitions disagree by up to " << r.max_spread << "x (limit " << kMaxCalibSpread
        << "x): not certified; repeat on an idle machine";
    } else if (r.asymmetric) {
      b << "ASYMMETRY MEASURED: local/remote bandwidth " << r.bw_ratio << "x, remote/local latency " << r.lat_ratio << "x";
    } else {
      b << "NO LOCAL/REMOTE ASYMMETRY MEASURED (bandwidth ratio " << r.bw_ratio << "x, latency ratio " << r.lat_ratio
        << "x; needs both >= 1.10x or either >= 1.5x): NUMA effects are not expected to be measurable on this "
           "machine; read every C-vs-D and placement result with that in mind";
    }
    if (r.max_spread > kMaxCalibSpread) b << " [calibration noisy: worst repetition spread " << r.max_spread << "x]";
  }
  r.banner = b.str();
  return r;
}

struct FirstTouchResult {
  double on_intended = 0;
  double control_on_node0 = 0;
  size_t pages = 0;
  bool multi_node = false;
};

inline FirstTouchResult firsttouch_check(const numart::Topology& topo, size_t workers, size_t mib) {
  FirstTouchResult out;
  const WorkerMap wm = make_worker_map(topo, workers, numart::NodeSpread::Compact);
  const size_t n = (std::max<size_t>(mib, 1) << 20) / 8;
  SegArray<std::uint64_t> a(n, Placement::FirstTouch, wm);
  a.init([](size_t i) { return i; });
  out.on_intended = a.placement_ok_fraction();
  out.pages = (n * 8) / numart::page_size();
  out.multi_node = wm.mem_nodes.size() > 1;
  // Control: one thread on the first worker's node touches everything -> all pages on that node.
  numart::NumaBuffer c = numart::NumaBuffer::allocate(n * 8);
  std::thread t([&] {
    detail::pin_this_thread(wm.cpu[0]);
    c.touch();
  });
  t.join();
  const auto s = c.placement_summary();
  out.control_on_node0 = s.sampled() ? static_cast<double>(s.on_node(wm.node[0])) / static_cast<double>(s.sampled()) : 0.0;
  return out;
}

}  // namespace nb

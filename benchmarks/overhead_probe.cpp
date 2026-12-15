// overhead_probe: scheduler overhead and queue-lock contention (Phase 3 profile).
#include <sys/utsname.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#include "numart/runtime.hpp"

using namespace numart;
using Clock = std::chrono::steady_clock;

namespace {
struct Totals {
  std::uint64_t executed = 0, local = 0, same = 0, remote = 0, failed = 0, parks = 0, empty = 0, acq = 0, cont = 0;
};
Totals totals(const Stats& s) {
  Totals t;
  for (const auto& w : s.workers) {
    t.executed += w.executed();
    t.local += w.executed_local;
    t.same += w.executed_steal_same_node;
    t.remote += w.executed_steal_remote;
    t.failed += w.failed_steal_same_node + w.failed_steal_remote;
    t.parks += w.parks;
    t.empty += w.empty_sweeps;
    t.acq += w.queue_lock_acquisitions;
    t.cont += w.queue_lock_contended;
  }
  return t;
}
Totals diff(const Totals& a, const Totals& b) {
  return {a.executed - b.executed, a.local - b.local, a.same - b.same, a.remote - b.remote, a.failed - b.failed,
          a.parks - b.parks, a.empty - b.empty, a.acq - b.acq, a.cont - b.cont};
}
double median(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}
std::string cpu_flag_hypervisor() {
  std::ifstream f("/proc/cpuinfo");
  std::string line;
  while (std::getline(f, line))
    if (line.rfind("flags", 0) == 0) return line.find(" hypervisor") != std::string::npos ? "yes (virtual machine)" : "no";
  return "unknown";
}
std::string read_first_line(const char* path) {
  std::ifstream f(path);
  std::string s;
  std::getline(f, s);
  return s.empty() ? "unavailable" : s;
}

enum class Load { ExternalSubmit, FanOut, ParallelForGrain1, ParallelForCoarse };
const char* load_name(Load l) {
  switch (l) {
    case Load::ExternalSubmit: return "external-submit (1 producer thread)";
    case Load::FanOut: return "fan-out (1 worker spawns all tasks)";
    case Load::ParallelForGrain1: return "parallel_for grain=1";
    case Load::ParallelForCoarse: return "parallel_for grain=4096";
  }
  return "";
}

// Runs one measured repetition; returns seconds and the number of "work items" completed.
double run_once(Runtime& rt, Load l, size_t n) {
  std::atomic<std::uint64_t> sink{0};
  const auto t0 = Clock::now();
  switch (l) {
    case Load::ExternalSubmit:
      for (size_t i = 0; i < n; ++i) rt.submit([&sink] { sink.fetch_add(1, std::memory_order_relaxed); });
      rt.wait();
      break;
    case Load::FanOut:
      rt.submit([&] {
        for (size_t i = 0; i < n; ++i) rt.submit([&sink] { sink.fetch_add(1, std::memory_order_relaxed); });
      });
      rt.wait();
      break;
    case Load::ParallelForGrain1:
    case Load::ParallelForCoarse:
      rt.parallel_for(0, n, l == Load::ParallelForGrain1 ? 1 : 4096, [&sink](size_t lo, size_t hi) {
        std::uint64_t s = 0;
        for (size_t i = lo; i < hi; ++i) s += i;
        sink.fetch_add(s, std::memory_order_relaxed);
      });
      break;
  }
  const double dt = std::chrono::duration<double>(Clock::now() - t0).count();
  if (sink.load() == 0) std::abort();  // keep the work observable
  return dt;
}
}  // namespace

int main(int argc, char** argv) {
  const int reps = argc > 1 ? std::max(3, std::atoi(argv[1])) : 7;
  const size_t n = argc > 2 ? static_cast<size_t>(std::atol(argv[2])) : 200000;
  utsname u{};
  uname(&u);
  const Topology& topo = Topology::system();
  std::printf("# overhead_probe\n\n");
  std::printf("- kernel: %s %s\n- compiler: %s, build type: %s\n- hypervisor: %s\n", u.sysname, u.release,
              NUMART_COMPILER_ID, NUMART_BUILD_TYPE, cpu_flag_hypervisor().c_str());
  std::printf("- permitted cpus: %zu, physical cores: %zu, NUMA nodes: %zu (numa info %s)\n", topo.cpus.size(),
              topo.physical_core_count(), topo.nodes.size(), topo.numa_info_available ? "available" : "synthetic");
  std::printf("- kernel.numa_balancing: %s, THP: %s\n", read_first_line("/proc/sys/kernel/numa_balancing").c_str(),
              read_first_line("/sys/kernel/mm/transparent_hugepage/enabled").c_str());
  std::printf("- tasks per repetition: %zu, repetitions: %d (1 warmup, not counted), statistic: median\n", n, reps);
  std::printf("- scope: scheduling overhead with EMPTY tasks only. Single NUMA node: no locality conclusion possible.\n\n");

  const StealPolicy pols[] = {StealPolicy::None, StealPolicy::Random, StealPolicy::TopologyAware};
  const char* pol_name[] = {"none", "random", "topology-aware"};
  const size_t worker_counts[] = {1, 2, 4};
  for (Load l : {Load::ExternalSubmit, Load::FanOut, Load::ParallelForGrain1, Load::ParallelForCoarse}) {
    const size_t items = (l == Load::ParallelForCoarse) ? n * 50 : n;
    std::printf("## %s, %zu items\n\n", load_name(l), items);
    std::printf("| workers | policy | median ms | Mitems/s | ns/item | steals(same/remote) | failed steals | parks | empty sweeps | queue-lock contended / acquisitions |\n");
    std::printf("|---|---|---|---|---|---|---|---|---|---|\n");
    for (size_t w : worker_counts)
      for (int pi = 0; pi < 3; ++pi) {
        if (w == 1 && pi != 0) continue;  // one worker has nobody to steal from
        Config c;
        c.workers = w;
        c.steal = pols[pi];
        Runtime rt(c);
        (void)run_once(rt, l, items);  // warmup
        std::vector<double> times;
        Totals before = totals(rt.stats());
        for (int r = 0; r < reps; ++r) times.push_back(run_once(rt, l, items));
        Totals d = diff(totals(rt.stats()), before);
        const double m = median(times);
        std::printf("| %zu%s | %s | %.2f | %.2f | %.1f | %llu/%llu | %llu | %llu | %llu | %.2f%% (%llu / %llu) |\n", w,
                    rt.diagnostics().oversubscribed ? " (oversub)" : "", pol_name[pi], m * 1e3,
                    static_cast<double>(items) / m / 1e6, m / static_cast<double>(items) * 1e9,
                    static_cast<unsigned long long>(d.same), static_cast<unsigned long long>(d.remote),
                    static_cast<unsigned long long>(d.failed), static_cast<unsigned long long>(d.parks),
                    static_cast<unsigned long long>(d.empty), d.acq ? 100.0 * static_cast<double>(d.cont) / static_cast<double>(d.acq) : 0.0,
                    static_cast<unsigned long long>(d.cont), static_cast<unsigned long long>(d.acq));
      }
    std::printf("\n");
  }

  // Ablation: how much of the per-item cost is the park/wake machinery?
  std::printf("## spin_sweeps ablation (2 workers, topology-aware)\n\n");
  std::printf("| workload | spin_sweeps | median ms | ns/item | parks | steals | queue-lock contended |\n|---|---|---|---|---|---|---|\n");
  for (Load l : {Load::ExternalSubmit, Load::FanOut})
    for (unsigned spin : {1u, 2u, 16u, 128u, 1024u}) {
      Config c;
      c.workers = 2;
      c.steal = StealPolicy::TopologyAware;
      c.spin_sweeps = spin;
      Runtime rt(c);
      (void)run_once(rt, l, n);
      std::vector<double> times;
      Totals before = totals(rt.stats());
      for (int r = 0; r < reps; ++r) times.push_back(run_once(rt, l, n));
      Totals d = diff(totals(rt.stats()), before);
      const double m = median(times);
      std::printf("| %s | %u | %.2f | %.1f | %llu | %llu | %.2f%% |\n", load_name(l), spin, m * 1e3,
                  m / static_cast<double>(n) * 1e9, static_cast<unsigned long long>(d.parks),
                  static_cast<unsigned long long>(d.same + d.remote),
                  d.acq ? 100.0 * static_cast<double>(d.cont) / static_cast<double>(d.acq) : 0.0);
    }
  return 0;
}

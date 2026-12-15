// Runtime tests (Phase 2: own-queue workers, no stealing yet).
#include <sched.h>
#include <sys/resource.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <fstream>
#include <memory>
#include <thread>

#include "numart/runtime.hpp"
#include "test_harness.hpp"

using namespace numart;
using namespace std::chrono_literals;
using Ints = std::vector<int>;

namespace {

using CoreGroups = std::vector<std::vector<int>>;

// Build a Topology by hand. nodes[n] = core groups of node n (node ids 0..N-1).
Topology synth(const std::vector<CoreGroups>& nodes) {
  Topology t;
  int core = 0;
  for (size_t n = 0; n < nodes.size(); ++n) {
    NodeInfo ni;
    ni.id = static_cast<int>(n);
    for (const auto& grp : nodes[n]) {
      for (int id : grp) {
        CpuInfo c;
        c.id = id;
        c.core = core;
        c.package = static_cast<int>(n);
        c.node = static_cast<int>(n);
        c.smt_siblings = grp;
        t.cpus.push_back(c);
        ni.cpus.push_back(id);
      }
      ++core;
    }
    std::sort(ni.cpus.begin(), ni.cpus.end());
    t.nodes.push_back(std::move(ni));
    t.allowed_mem_nodes.push_back(static_cast<int>(n));
  }
  std::sort(t.cpus.begin(), t.cpus.end(), [](const CpuInfo& a, const CpuInfo& b) { return a.id < b.id; });
  t.numa_info_available = nodes.size() > 1;
  return t;
}

CoreGroups cores(int first, int k) {
  CoreGroups g;
  for (int i = 0; i < k; ++i) g.push_back({first + i});
  return g;
}

Ints cpus_of(const std::vector<WorkerPlacement>& p) {
  Ints v;
  for (const auto& w : p) v.push_back(w.cpu);
  return v;
}
Ints nodes_of(const std::vector<WorkerPlacement>& p) {
  Ints v;
  for (const auto& w : p) v.push_back(w.node);
  return v;
}

Config cfgN(size_t n) {
  Config c;
  c.workers = n;
  return c;
}

int thread_count() {
  std::ifstream f("/proc/self/status");
  std::string line;
  while (std::getline(f, line))
    if (line.rfind("Threads:", 0) == 0) return std::atoi(line.c_str() + 8);
  return -1;
}
bool threads_settle_to(int n) {
  for (int i = 0; i < 400; ++i) {
    if (thread_count() <= n) return true;
    std::this_thread::sleep_for(5ms);
  }
  return false;
}

struct Tracker {
  static inline std::atomic<int> live{0};
  Tracker() { ++live; }
  Tracker(const Tracker&) { ++live; }
  Tracker(Tracker&&) noexcept { ++live; }
  Tracker& operator=(const Tracker&) = default;
  Tracker& operator=(Tracker&&) noexcept = default;
  ~Tracker() { --live; }
};

struct SlowDtor {
  static inline std::atomic<int> live{0};
  SlowDtor() { ++live; }
  SlowDtor(const SlowDtor&) { ++live; }
  SlowDtor(SlowDtor&&) noexcept { ++live; }
  SlowDtor& operator=(const SlowDtor&) = default;
  SlowDtor& operator=(SlowDtor&&) noexcept = default;
  ~SlowDtor() { std::this_thread::sleep_for(2ms); --live; }
};

}  // namespace

// ------------------------------------------------------------ plan_placement

TEST(plan_default_uses_every_core_node_major) {
  Topology t = synth({cores(0, 4), cores(4, 4)});
  auto p = plan_placement(t, Config{});
  REQUIRE(p.size() == 8);
  for (size_t i = 0; i < 8; ++i) {
    CHECK_EQ(p[i].worker, static_cast<int>(i));
    CHECK_EQ(p[i].cpu, static_cast<int>(i));
    CHECK_EQ(p[i].node, static_cast<int>(i / 4));
  }
}

TEST(plan_balanced_vs_compact) {
  Topology t = synth({cores(0, 4), cores(4, 4)});
  Config c = cfgN(4);
  auto bal = plan_placement(t, c);
  CHECK_EQ(cpus_of(bal), (Ints{0, 1, 4, 5}));
  CHECK_EQ(nodes_of(bal), (Ints{0, 0, 1, 1}));
  c.node_spread = NodeSpread::Compact;
  auto cmp = plan_placement(t, c);
  CHECK_EQ(cpus_of(cmp), (Ints{0, 1, 2, 3}));
  CHECK_EQ(nodes_of(cmp), (Ints{0, 0, 0, 0}));
  c.workers = 3;
  c.node_spread = NodeSpread::Balanced;
  auto odd = plan_placement(t, c);
  CHECK_EQ(cpus_of(odd), (Ints{0, 1, 4}));  // node-major order, round-robin pick
  CHECK_EQ(nodes_of(odd), (Ints{0, 0, 1}));
}

TEST(plan_balanced_with_unequal_nodes) {
  Topology t = synth({cores(0, 1), cores(10, 4)});
  auto p = plan_placement(t, cfgN(3));
  CHECK_EQ(cpus_of(p), (Ints{0, 10, 11}));
  CHECK_EQ(nodes_of(p), (Ints{0, 1, 1}));
}

TEST(plan_smt_one_per_core_vs_all_threads) {
  Topology t = synth({CoreGroups{{0, 4}, {1, 5}}, CoreGroups{{2, 6}, {3, 7}}});
  auto one = plan_placement(t, Config{});
  CHECK_EQ(cpus_of(one), (Ints{0, 1, 2, 3}));  // lowest logical cpu of each core
  Config c;
  c.cpu_policy = CpuPolicy::AllHardwareThreads;
  auto all = plan_placement(t, c);
  CHECK_EQ(all.size(), static_cast<size_t>(8));
  CHECK_EQ(nodes_of(all), (Ints{0, 0, 0, 0, 1, 1, 1, 1}));
}

TEST(plan_sparse_cpu_ids) {
  Topology t = synth({CoreGroups{{0}, {2}, {4}, {6}}, CoreGroups{{64}, {65}, {66}, {67}}});
  auto p = plan_placement(t, Config{});
  CHECK_EQ(cpus_of(p), (Ints{0, 2, 4, 6, 64, 65, 66, 67}));
}

TEST(plan_oversubscription_reuses_cpus) {
  Topology t = synth({cores(0, 2)});
  auto p = plan_placement(t, cfgN(6));
  REQUIRE(p.size() == 6);
  const Ints used = cpus_of(p);
  CHECK_EQ(std::count(used.begin(), used.end(), 0), 3);
  for (size_t i = 0; i < 6; ++i) CHECK_EQ(p[i].worker, static_cast<int>(i));
}

TEST(plan_cgroup_limit_caps_only_the_default) {
  Topology t = synth({cores(0, 8)});
  t.cgroup_cpu_limit = 2.5;
  CHECK_EQ(plan_placement(t, Config{}).size(), static_cast<size_t>(2));
  t.cgroup_cpu_limit = 0.3;
  CHECK_EQ(plan_placement(t, Config{}).size(), static_cast<size_t>(1));  // never zero workers
  t.cgroup_cpu_limit = 2.5;
  CHECK_EQ(plan_placement(t, cfgN(4)).size(), static_cast<size_t>(4));   // explicit count wins
  Config c;
  c.respect_cgroup_limit = false;
  CHECK_EQ(plan_placement(t, c).size(), static_cast<size_t>(8));
  Config e;
  e.cpu_policy = CpuPolicy::Explicit;
  e.explicit_cpus = {0, 1, 2};
  CHECK_EQ(plan_placement(t, e).size(), static_cast<size_t>(3));         // explicit list wins
}

TEST(plan_explicit_cpus_validated) {
  Topology t = synth({cores(0, 4)});
  Config c;
  c.cpu_policy = CpuPolicy::Explicit;
  CHECK_THROWS(plan_placement(t, c), std::invalid_argument);   // empty
  c.explicit_cpus = {0, 9};
  CHECK_THROWS(plan_placement(t, c), std::invalid_argument);   // not permitted
  c.explicit_cpus = {1, 1};
  CHECK_THROWS(plan_placement(t, c), std::invalid_argument);   // duplicate
  c.explicit_cpus = {3, 1};
  auto p = plan_placement(t, c);
  Ints got = cpus_of(p);
  std::sort(got.begin(), got.end());
  CHECK_EQ(got, (Ints{1, 3}));
  CHECK_THROWS(plan_placement(t, cfgN(100000)), std::invalid_argument);
}

// ------------------------------------------------------------ queue + task

TEST(deque_push_pop_semantics) {
  TaskDeque d;
  CHECK_EQ(d.size_hint(), static_cast<size_t>(0));
  CHECK(!d.pop_back());
  CHECK(!d.pop_front());
  Ints out;
  for (int i = 0; i < 5; ++i) d.push_back(Task([&out, i] { out.push_back(i); }));
  CHECK_EQ(d.size_hint(), static_cast<size_t>(5));
  for (int which : {0, 1, 1, 0, 0}) {  // 0 = owner (back), 1 = thief (front)
    Task t = which ? d.pop_front() : d.pop_back();
    REQUIRE(static_cast<bool>(t));
    t();
  }
  CHECK_EQ(out, (Ints{4, 0, 1, 3, 2}));  // LIFO for owner, FIFO for thief
  CHECK_EQ(d.size_hint(), static_cast<size_t>(0));
  CHECK(!d.pop_back());
}

TEST(deque_owner_and_thieves_see_each_item_exactly_once) {
  constexpr int N = 40000;
  TaskDeque d;
  std::vector<std::atomic<int>> seen(N);
  std::atomic<bool> done{false};
  std::vector<std::thread> thieves;
  for (int k = 0; k < 3; ++k)
    thieves.emplace_back([&] {
      for (;;) {
        Task t = d.pop_front();
        if (t) t();
        else if (done.load() && d.size_hint() == 0) break;
        else std::this_thread::yield();
      }
    });
  for (int i = 0; i < N; ++i) {
    d.push_back(Task([&seen, i] { seen[static_cast<size_t>(i)].fetch_add(1); }));
    if (i % 7 == 0) if (Task t = d.pop_back()) t();
  }
  done.store(true);
  while (Task t = d.pop_back()) t();
  for (auto& th : thieves) th.join();
  int bad = 0;
  for (auto& s : seen) if (s.load() != 1) ++bad;
  CHECK_EQ(bad, 0);
}

TEST(task_is_move_only_and_unrun_tasks_are_destroyed) {
  Tracker::live = 0;
  {
    TaskDeque d;
    for (int i = 0; i < 10; ++i) d.push_back(Task([tr = Tracker{}] {}));
    CHECK_EQ(Tracker::live.load(), 10);
  }
  CHECK_EQ(Tracker::live.load(), 0);

  Runtime rt(cfgN(2));
  int out = 0;
  auto p = std::make_unique<int>(41);
  rt.submit([p = std::move(p), &out] { out = *p + 1; });  // move-only callable
  rt.wait();
  CHECK_EQ(out, 42);
}

TEST(task_state_is_destroyed_before_wait_returns_even_if_destruction_is_slow) {
  // A slow destructor makes "destroyed after completion was published" deterministic:
  SlowDtor::live = 0;
  Runtime rt(cfgN(3));
  for (int round = 0; round < 5; ++round) {
    for (int i = 0; i < 12; ++i) rt.submit([s = SlowDtor{}] {});
    rt.wait();
    CHECK_EQ(SlowDtor::live.load(), 0);
  }
}

TEST(task_state_is_destroyed_before_wait_returns) {
  Tracker::live = 0;
  std::atomic<int> ran{0};
  {
    Runtime rt(cfgN(3));
    for (int i = 0; i < 1000; ++i) rt.submit([tr = Tracker{}, &ran] { ran.fetch_add(1); });
    rt.wait();
    CHECK_EQ(ran.load(), 1000);
    CHECK_EQ(Tracker::live.load(), 0);
  }
}

// ------------------------------------------------------------ runtime core

TEST(runs_every_task_for_various_worker_counts) {
  for (size_t n : {1u, 2u, 4u, 8u}) {  // 8 on 2 cpus = oversubscribed
    Runtime rt(cfgN(n));
    CHECK_EQ(rt.worker_count(), n);
    std::atomic<int> c{0};
    for (int i = 0; i < 1000; ++i) rt.submit([&c] { c.fetch_add(1); });
    rt.wait();
    CHECK_EQ(c.load(), 1000);
    CHECK_EQ(rt.stats().executed_total(), static_cast<std::uint64_t>(1000));
  }
}

TEST(wait_with_nothing_submitted_returns) {
  Runtime rt(cfgN(2));
  rt.wait();
  rt.wait();
  CHECK_EQ(Runtime::current_worker_id(), -1);
}

TEST(concurrent_submitters_each_task_exactly_once) {
  constexpr int kThreads = 8, kPer = 5000;
  std::vector<std::atomic<int>> slot(kThreads * kPer);
  Runtime rt(cfgN(4));
  std::vector<std::thread> subs;
  for (int t = 0; t < kThreads; ++t)
    subs.emplace_back([&, t] {
      for (int i = 0; i < kPer; ++i)
        rt.submit([&slot, id = static_cast<size_t>(t * kPer + i)] { slot[id].fetch_add(1); });
    });
  for (auto& s : subs) s.join();
  rt.wait();
  int bad = 0;
  for (auto& s : slot) if (s.load() != 1) ++bad;
  CHECK_EQ(bad, 0);
  CHECK_EQ(rt.stats().executed_total(), static_cast<std::uint64_t>(kThreads * kPer));
}

TEST(large_task_volume) {
  constexpr int N = 100000;
  Runtime rt(cfgN(4));
  std::atomic<int> c{0};
  for (int i = 0; i < N; ++i) rt.submit([&c] { c.fetch_add(1, std::memory_order_relaxed); });
  rt.wait();
  CHECK_EQ(c.load(), N);
}

TEST(external_submits_round_robin_when_there_is_no_stealing) {
  // Phase-2-specific: with no stealing, distribution is exactly round-robin.
  Runtime rt(cfgN(4));
  for (int i = 0; i < 400; ++i) rt.submit([] {});
  rt.wait();
  Stats s = rt.stats();
  for (const auto& w : s.workers) CHECK_EQ(w.executed_local, static_cast<std::uint64_t>(100));
}

TEST(tasks_can_submit_children_and_wait_covers_them) {
  Runtime rt(cfgN(3));
  std::atomic<int> n{0};
  rt.submit([&] {
    n.fetch_add(1);
    for (int i = 0; i < 200; ++i) rt.submit([&] { n.fetch_add(1); });
  });
  rt.wait();
  CHECK_EQ(n.load(), 201);

  struct Rec {
    static void go(Runtime& r, std::atomic<int>& cnt, int depth) {
      cnt.fetch_add(1);
      if (depth == 0) return;
      for (int k = 0; k < 2; ++k) r.submit([&r, &cnt, depth] { go(r, cnt, depth - 1); });
    }
  };
  std::atomic<int> tree{0};
  rt.submit([&] { Rec::go(rt, tree, 10); });
  rt.wait();
  CHECK_EQ(tree.load(), 2047);
}

TEST(wait_from_a_worker_throws_instead_of_deadlocking) {
  Runtime rt(cfgN(2));
  std::atomic<int> got{0};
  rt.submit([&] {
    try { rt.wait(); } catch (const std::logic_error&) { got.store(1); }
  });
  rt.wait();
  CHECK_EQ(got.load(), 1);
}

TEST(submit_empty_task_throws) {
  Runtime rt(cfgN(1));
  CHECK_THROWS(rt.submit(Task()), std::invalid_argument);
  rt.wait();
}

// ------------------------------------------------------------ exceptions

TEST(first_exception_wins_rest_are_counted_and_all_tasks_run) {
  Runtime rt(cfgN(3));
  std::atomic<int> ran{0};
  for (int i = 0; i < 10; ++i) rt.submit([&ran] { ran.fetch_add(1); throw std::runtime_error("boom"); });
  CHECK_THROWS(rt.wait(), std::runtime_error);
  CHECK_EQ(ran.load(), 10);
  CHECK_EQ(rt.stats().exceptions_dropped, static_cast<std::uint64_t>(9));
  rt.wait();
}

TEST(non_std_exceptions_are_captured_and_workers_survive) {
  Runtime rt(cfgN(2));
  rt.submit([] { throw 42; });
  int caught = 0;
  try { rt.wait(); } catch (int v) { caught = v; }
  CHECK_EQ(caught, 42);
  std::atomic<int> c{0};
  for (int i = 0; i < 100; ++i) rt.submit([&c] { c.fetch_add(1); });
  rt.wait();
  CHECK_EQ(c.load(), 100);
}

TEST(unwaited_exceptions_do_not_escape_shutdown_or_destructor) {
  Runtime rt(cfgN(2));
  for (int i = 0; i < 20; ++i) rt.submit([] { throw std::runtime_error("nobody waits"); });
  rt.shutdown();  // noexcept; drains; discards
  CHECK_EQ(rt.stats().executed_total(), static_cast<std::uint64_t>(20));
}

// ------------------------------------------------------------ shutdown

TEST(submit_after_shutdown_throws_and_shutdown_is_idempotent) {
  Runtime rt(cfgN(2));
  rt.shutdown();
  rt.shutdown();
  CHECK_THROWS(rt.submit([] {}), std::runtime_error);
  rt.wait();  // nothing pending: returns
}

TEST(shutdown_drains_pending_tasks) {
  std::atomic<int> c{0};
  Runtime rt(cfgN(2));
  for (int i = 0; i < 300; ++i)
    rt.submit([&c] { std::this_thread::sleep_for(100us); c.fetch_add(1); });
  rt.shutdown();
  CHECK_EQ(c.load(), 300);
}

TEST(destructor_drains_pending_tasks) {
  std::atomic<int> c{0};
  {
    Runtime rt(cfgN(3));
    for (int i = 0; i < 300; ++i) rt.submit([&c] { std::this_thread::sleep_for(50us); c.fetch_add(1); });
  }
  CHECK_EQ(c.load(), 300);
}

TEST(children_submitted_during_drain_still_run) {
  std::atomic<int> c{0};
  Runtime rt(cfgN(2));
  rt.submit([&] {
    std::this_thread::sleep_for(30ms);  // shutdown() will already be draining
    for (int i = 0; i < 50; ++i) rt.submit([&c] { c.fetch_add(1); });
  });
  rt.shutdown();
  CHECK_EQ(c.load(), 50);
}

TEST(shutdown_from_inside_a_task_only_starts_draining) {
  Runtime rt(cfgN(2));
  std::atomic<int> after{0};
  rt.submit([&] {
    rt.shutdown();  // must not self-join / deadlock
    after.store(1);
  });
  rt.wait();
  CHECK_EQ(after.load(), 1);
  CHECK_THROWS(rt.submit([] {}), std::runtime_error);
}

TEST(repeated_create_and_destroy) {
  std::atomic<long> submitted{0}, ran{0};
  for (int i = 0; i < 300; ++i) {
    Runtime rt(cfgN(4));
    if (i % 3 != 0) {
      for (int k = 0; k < 20; ++k) { rt.submit([&ran] { ran.fetch_add(1); }); submitted.fetch_add(1); }
      if (i % 3 == 1) rt.wait();
    }
  }
  CHECK_EQ(ran.load(), submitted.load());
}

// ------------------------------------------------------------ construction failure / affinity

TEST(failed_construction_leaves_no_threads_behind) {
  const int base = thread_count();
  for (int fail_at : {0, 2, 3}) {
    Config c = cfgN(4);
    c.test_fail_spawn_at_worker = fail_at;
    CHECK_THROWS(Runtime(c), std::system_error);
    CHECK(threads_settle_to(base));
  }
  CHECK_THROWS(Runtime(cfgN(100000)), std::invalid_argument);
}

TEST(strict_affinity_failure_throws_and_cleans_up) {
  const int real = Topology::system().cpus[0].id;
  Config c = cfgN(2);
  c.topology_override = synth({CoreGroups{{real}, {99}}});  // cpu 99 does not exist -> EINVAL
  c.strict_affinity = true;
  const int base = thread_count();
  CHECK_THROWS(Runtime(c), std::runtime_error);
  CHECK(threads_settle_to(base));
}

TEST(lenient_affinity_failure_is_reported_in_diagnostics_and_work_still_runs) {
  const int real = Topology::system().cpus[0].id;
  Config c = cfgN(2);
  c.topology_override = synth({CoreGroups{{real}, {99}}});
  Runtime rt(c);
  Diagnostics d = rt.diagnostics();
  REQUIRE(d.workers.size() == 2);
  CHECK(d.workers[0].pinned);
  CHECK(!d.workers[1].pinned);
  CHECK_EQ(d.workers[1].pin_errno, EINVAL);
  CHECK(d.to_text().find("PIN FAILED") != std::string::npos);
  std::atomic<int> c2{0};
  for (int i = 0; i < 100; ++i) rt.submit([&c2] { c2.fetch_add(1); });
  rt.wait();
  CHECK_EQ(c2.load(), 100);
}

TEST(pinning_is_verified_and_tasks_run_on_their_assigned_cpu) {
  Runtime rt(cfgN(4));
  Diagnostics d = rt.diagnostics();
  CHECK(d.oversubscribed);
  for (const auto& w : d.workers) {
    CHECK(w.pin_requested);
    CHECK(w.pinned);
    CHECK_EQ(w.observed_cpu, w.cpu);
    CHECK_EQ(w.pin_errno, 0);
  }
  const auto plan = rt.placement();
  std::atomic<int> wrong{0}, ran{0};
  for (int i = 0; i < 400; ++i)
    rt.submit([&] {
      const int id = Runtime::current_worker_id();
      if (id < 0 || sched_getcpu() != plan[static_cast<size_t>(id)].cpu) wrong.fetch_add(1);
      ran.fetch_add(1);
    });
  rt.wait();
  CHECK_EQ(ran.load(), 400);
  CHECK_EQ(wrong.load(), 0);
}

TEST(pin_false_is_reported_as_not_requested) {
  Config c = cfgN(2);
  c.pin = false;
  Runtime rt(c);
  for (const auto& w : rt.diagnostics().workers) {
    CHECK(!w.pin_requested);
    CHECK(!w.pinned);
  }
}

TEST(default_config_matches_plan_and_diagnostics_render) {
  Runtime rt;
  CHECK_EQ(rt.worker_count(), plan_placement(Topology::system(), Config{}).size());
  CHECK(!rt.diagnostics().to_text().empty());
  std::cerr << rt.diagnostics().to_text();
}

// ------------------------------------------------------------ NUMA hints (synthetic topology)

TEST(preferred_node_routes_to_that_nodes_workers) {
  Config c = cfgN(4);
  c.pin = false;  // synthetic cpus do not exist here
  c.topology_override = synth({cores(0, 2), cores(2, 2)});
  Runtime rt(c);
  CHECK_EQ(nodes_of(rt.placement()), (Ints{0, 0, 1, 1}));

  std::vector<std::atomic<int>> per(4);
  for (int i = 0; i < 400; ++i)
    rt.submit([&per] { per[static_cast<size_t>(Runtime::current_worker_id())].fetch_add(1); },
              SubmitOptions{.preferred_node = 1});
  rt.wait();
  CHECK_EQ(per[0].load() + per[1].load(), 0);  // no stealing in Phase 2: strict
  CHECK_EQ(per[2].load() + per[3].load(), 400);

  // Hint from inside a worker, to the other node.
  std::atomic<int> child_worker{-1};
  rt.submit(
      [&] {
        rt.submit([&] { child_worker.store(Runtime::current_worker_id()); }, SubmitOptions{.preferred_node = 0});
      },
      SubmitOptions{.preferred_node = 1});
  rt.wait();
  CHECK(child_worker.load() == 0 || child_worker.load() == 1);

  // Unknown node: still runs, counted as a hint miss.
  std::atomic<int> ran{0};
  for (int i = 0; i < 10; ++i) rt.submit([&ran] { ran.fetch_add(1); }, SubmitOptions{.preferred_node = 7});
  rt.wait();
  CHECK_EQ(ran.load(), 10);
  CHECK_EQ(rt.stats().hint_misses, static_cast<std::uint64_t>(10));
}

// ------------------------------------------------------------ no busy-spinning

TEST(idle_workers_sleep_instead_of_spinning) {
  auto cpu_seconds = [] {
    rusage r{};
    getrusage(RUSAGE_SELF, &r);
    return static_cast<double>(r.ru_utime.tv_sec + r.ru_stime.tv_sec) +
           static_cast<double>(r.ru_utime.tv_usec + r.ru_stime.tv_usec) * 1e-6;
  };
  Runtime rt(cfgN(4));
  rt.submit([] {});
  rt.wait();
  std::this_thread::sleep_for(50ms);  // let everyone park
  const double before = cpu_seconds();
  std::this_thread::sleep_for(500ms);
  const double used = cpu_seconds() - before;
  // 4 spinning workers would burn ~2 cpu-seconds in 0.5 s; parked workers ~0.
  CHECK(used < 0.05);
  Stats s = rt.stats();
  std::uint64_t parks = 0;
  for (const auto& w : s.workers) parks += w.parks;
  CHECK(parks >= 4);
}

int main(int argc, char** argv) { return numart_test::run(argc, argv); }

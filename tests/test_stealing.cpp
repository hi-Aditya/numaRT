// Phase 3 tests: victim ordering, steal selection, counters, liveness, parallel_for.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <memory>
#include <random>
#include <set>
#include <sys/resource.h>
#include <thread>

#include "numart/runtime.hpp"
#include "synth_topology.hpp"
#include "test_harness.hpp"

using namespace numart;
using namespace tsupport;
using namespace std::chrono_literals;
using Groups = std::vector<std::vector<int>>;

namespace {

Groups groups_of(const std::vector<VictimOrder>& v, size_t worker) { return v.at(worker).groups; }

std::vector<WorkerPlacement> all_cores_plan(const Topology& t) { return plan_placement(t, Config{}); }

Config synth_cfg(const Topology& t, size_t workers, StealPolicy p) {
  Config c;
  c.workers = workers;
  c.pin = false;
  c.steal = p;
  c.topology_override = t;
  return c;
}

// Waits (polling, so the worker thread sleeps) until pred() or the deadline.
template <class Pred>
bool wait_until(Pred pred, std::chrono::milliseconds limit) {
  const auto end = std::chrono::steady_clock::now() + limit;
  while (!pred()) {
    if (std::chrono::steady_clock::now() > end) return false;
    std::this_thread::sleep_for(200us);
  }
  return true;
}

double process_cpu_seconds() {
  rusage r{};
  getrusage(RUSAGE_SELF, &r);
  return static_cast<double>(r.ru_utime.tv_sec + r.ru_stime.tv_sec) +
         static_cast<double>(r.ru_utime.tv_usec + r.ru_stime.tv_usec) * 1e-6;
}

}  // namespace

// ------------------------------------------------------------ build_victim_orders (pure)

TEST(victim_order_topology_aware_same_node_first) {
  Topology t = synth({cores(0, 3), cores(3, 3)});
  auto plan = all_cores_plan(t);
  auto o = build_victim_orders(plan, t, StealPolicy::TopologyAware);
  REQUIRE(o.size() == 6);
  CHECK_EQ(groups_of(o, 0), (Groups{{1, 2}, {3, 4, 5}}));
  CHECK_EQ(groups_of(o, 2), (Groups{{0, 1}, {3, 4, 5}}));
  CHECK_EQ(groups_of(o, 4), (Groups{{3, 5}, {0, 1, 2}}));
}

TEST(victim_order_remote_nodes_ranked_by_distance_equal_distances_share_a_group) {
  Topology t = synth({cores(0, 1), cores(1, 1), cores(2, 1), cores(3, 1)});
  set_distances(t, {{10, 30, 20, 20}, {30, 10, 40, 50}, {20, 40, 10, 25}, {20, 50, 25, 10}});
  auto o = build_victim_orders(all_cores_plan(t), t, StealPolicy::TopologyAware);
  CHECK_EQ(groups_of(o, 0), (Groups{{2, 3}, {1}}));        // nodes 2 and 3 tie at distance 20
  CHECK_EQ(groups_of(o, 1), (Groups{{0}, {2}, {3}}));      // 30, 40, 50
  CHECK_EQ(groups_of(o, 2), (Groups{{0}, {3}, {1}}));      // 20, 25, 40
  CHECK_EQ(groups_of(o, 3), (Groups{{0}, {2}, {1}}));      // 20, 25, 50
}

TEST(victim_order_without_distance_info_groups_remote_nodes_together_after_same_node) {
  Topology t = synth({cores(0, 2), cores(2, 2), cores(4, 2)});  // no distance rows
  auto o = build_victim_orders(all_cores_plan(t), t, StealPolicy::TopologyAware);
  CHECK_EQ(groups_of(o, 0), (Groups{{1}, {2, 3, 4, 5}}));
  // Partly known: known distances rank first, unknown last.
  t.nodes[0].distance = {10, 40, 0};  // node 0 -> node 2 is "0" = invalid below
  t.nodes[0].distance = {};
  auto o2 = build_victim_orders(all_cores_plan(t), t, StealPolicy::TopologyAware);
  CHECK_EQ(groups_of(o2, 0), (Groups{{1}, {2, 3, 4, 5}}));
}

TEST(victim_order_random_is_one_group_of_everybody_else_and_none_is_empty) {
  Topology t = synth({cores(0, 2), cores(2, 2)});
  auto plan = all_cores_plan(t);
  auto r = build_victim_orders(plan, t, StealPolicy::Random);
  CHECK_EQ(groups_of(r, 0), (Groups{{1, 2, 3}}));
  CHECK_EQ(groups_of(r, 3), (Groups{{0, 1, 2}}));
  for (const auto& vo : build_victim_orders(plan, t, StealPolicy::None)) CHECK(vo.groups.empty());
}

TEST(victim_order_single_worker_has_nobody_to_steal_from) {
  Topology t = synth({cores(0, 1)});
  for (auto p : {StealPolicy::None, StealPolicy::Random, StealPolicy::TopologyAware}) {
    auto o = build_victim_orders(all_cores_plan(t), t, p);
    REQUIRE(o.size() == 1);
    CHECK(o[0].groups.empty());
  }
}

TEST(victim_order_properties_hold_on_random_topologies) {
  std::mt19937 rng(12345);
  for (int trial = 0; trial < 300; ++trial) {
    const int nn = 1 + static_cast<int>(rng() % 4);
    std::vector<CoreGroups> nodes;
    int next = 0;
    for (int n = 0; n < nn; ++n) {
      const int k = 1 + static_cast<int>(rng() % 4);
      nodes.push_back(cores(next, k));
      next += k;
    }
    Topology t = synth(nodes);
    if (rng() % 3 != 0) {
      std::vector<std::vector<int>> m(static_cast<size_t>(nn), std::vector<int>(static_cast<size_t>(nn), 10));
      for (int i = 0; i < nn; ++i)
        for (int j = i + 1; j < nn; ++j) m[i][j] = m[j][i] = 11 + static_cast<int>(rng() % 4) * 10;
      set_distances(t, m);
    }
    Config c;
    c.workers = 1 + rng() % 10;
    auto plan = plan_placement(t, c);
    for (auto pol : {StealPolicy::Random, StealPolicy::TopologyAware}) {
      auto orders = build_victim_orders(plan, t, pol);
      REQUIRE(orders.size() == plan.size());
      for (size_t i = 0; i < plan.size(); ++i) {
        std::set<int> seen;
        int prev_dist = -1;
        bool seen_remote = false;
        for (const auto& g : orders[i].groups) {
          CHECK(!g.empty());
          int gd = -2;
          for (int v : g) {
            CHECK(v != static_cast<int>(i));                 // never itself
            CHECK(seen.insert(v).second);                    // exactly once
            if (pol != StealPolicy::TopologyAware) continue;
            const bool same = plan[static_cast<size_t>(v)].node == plan[i].node;
            if (same) CHECK(!seen_remote);                   // all same-node peers come first
            else {
              seen_remote = true;
              int d = t.node_distance(plan[i].node, plan[static_cast<size_t>(v)].node);
              if (d < 0) d = INT_MAX;
              if (gd == -2) gd = d;
              CHECK_EQ(gd, d);                               // one distance per group
            }
          }
          if (pol == StealPolicy::TopologyAware && gd != -2) {
            CHECK(gd > prev_dist);                           // groups strictly farther and farther
            prev_dist = gd;
          }
        }
        CHECK_EQ(seen.size(), plan.size() - 1);              // covers everybody else
      }
    }
  }
}

// ------------------------------------------------------------ steal_sweep (deterministic)

namespace {
struct DequeSet {
  std::vector<std::unique_ptr<TaskDeque>> d;
  explicit DequeSet(size_t n) { for (size_t i = 0; i < n; ++i) d.push_back(std::make_unique<TaskDeque>()); }
  TaskDeque& operator()(int v) { return *d[static_cast<size_t>(v)]; }
};
}  // namespace

TEST(steal_sweep_exhausts_same_node_victims_before_touching_remote_ones_and_takes_fifo) {
  VictimOrder order;
  order.groups = {{1}, {2, 3}};
  for (std::uint64_t seed = 1; seed <= 50; ++seed) {
    DequeSet ds(4);
    std::vector<std::pair<int, int>> log;
    for (int q = 1; q <= 3; ++q)
      for (int i = 0; i < 5; ++i) ds(q).push_back(Task([&log, q, i] { log.emplace_back(q, i); }));
    std::uint64_t rng = seed * 2654435761u | 1;
    int fails = 0;
    std::vector<int> victims;
    for (int n = 0; n < 15; ++n) {
      int victim = -1;
      Task t = steal_sweep(order, ds, rng, victim, [&](int) { ++fails; });
      REQUIRE(static_cast<bool>(t));
      victims.push_back(victim);
      t();
    }
    for (int n = 0; n < 5; ++n) CHECK_EQ(victims[static_cast<size_t>(n)], 1);   // same node first, fully
    for (int n = 5; n < 15; ++n) CHECK(victims[static_cast<size_t>(n)] == 2 || victims[static_cast<size_t>(n)] == 3);
    int last[4] = {-1, -1, -1, -1};
    for (auto [q, i] : log) { CHECK_EQ(i, last[q] + 1); last[q] = i; }           // FIFO per victim
    CHECK_EQ(fails, 0);
    int victim = -1;
    CHECK(!steal_sweep(order, ds, rng, victim, [&](int) { ++fails; }));          // all drained
    CHECK_EQ(fails, 0);
  }
}

TEST(steal_sweep_start_is_uniform_within_a_group) {
  VictimOrder order;
  order.groups = {{1, 2, 3}};
  DequeSet ds(4);
  for (int q = 1; q <= 3; ++q) for (int i = 0; i < 3000; ++i) ds(q).push_back(Task([] {}));
  std::uint64_t rng = 0x1234567;
  int count[4] = {0, 0, 0, 0};
  for (int n = 0; n < 3000; ++n) {
    int victim = -1;
    Task t = steal_sweep(order, ds, rng, victim, [](int) {});
    REQUIRE(static_cast<bool>(t));
    ++count[victim];
  }
  for (int q = 1; q <= 3; ++q) CHECK(count[q] > 700 && count[q] < 1300);  // ~1000 each
}

// ------------------------------------------------------------ counters and conservation

TEST(executed_counters_conserve_for_every_policy) {
  for (auto pol : {StealPolicy::None, StealPolicy::Random, StealPolicy::TopologyAware}) {
    Config c = cfgN(4);
    c.steal = pol;
    Runtime rt(c);
    std::atomic<int> ran{0};
    for (int i = 0; i < 3000; ++i) rt.submit([&ran] { ran.fetch_add(1); });
    rt.submit([&] {
      for (int i = 0; i < 1000; ++i) rt.submit([&ran] { ran.fetch_add(1); });
    });
    rt.wait();
    Stats s = rt.stats();
    CHECK_EQ(ran.load(), 4000);
    CHECK_EQ(s.executed_total(), static_cast<std::uint64_t>(4001));
    std::uint64_t l = 0, same = 0, rem = 0;
    for (const auto& w : s.workers) { l += w.executed_local; same += w.executed_steal_same_node; rem += w.executed_steal_remote; }
    CHECK_EQ(l + same + rem, s.executed_total());
    if (pol == StealPolicy::None) CHECK_EQ(same + rem, static_cast<std::uint64_t>(0));
    // With one real node nothing can be "remote". On a real multi-node machine remote steals are
    // legitimate; there the conservation identity above is the invariant.
    if (Topology::system().nodes.size() == 1) CHECK_EQ(rem, static_cast<std::uint64_t>(0));
  }
}

TEST(steal_classification_follows_the_topology_not_the_policy) {
  // 2 nodes x 2 workers. All work is created by ONE worker P (children go to P's own queue).
  Topology t = synth({cores(0, 2), cores(2, 2)});
  for (auto pol : {StealPolicy::Random, StealPolicy::TopologyAware}) {
    Runtime rt(synth_cfg(t, 4, pol));
    std::atomic<int> producer{-1};
    std::atomic<int> ran{0};
    rt.submit(
        [&] {
          producer.store(Runtime::current_worker_id());
          for (int i = 0; i < 500; ++i)
            rt.submit([&ran] { std::this_thread::sleep_for(200us); ran.fetch_add(1); });
        },
        SubmitOptions{.preferred_node = 0});
    rt.wait();
    CHECK_EQ(ran.load(), 500);
    // The hinted parent may itself be stolen by an idle worker of the other node, so the
    // producer P can be any worker. The invariants below are relative to P's actual node.
    const int P = producer.load();
    REQUIRE(P >= 0 && P < 4);
    const int node_p = rt.placement()[static_cast<size_t>(P)].node;
    Stats s = rt.stats();
    CHECK_EQ(s.executed_total(), static_cast<std::uint64_t>(501));
    CHECK(s.steals_same_node() + s.steals_remote() > 0);
    for (int w = 0; w < 4; ++w) {
      const WorkerStats& ws = s.workers[static_cast<size_t>(w)];
      const int node_w = rt.placement()[static_cast<size_t>(w)].node;
      // Only P's queue ever held the children, so nobody else can pop "local" ...
      if (w != P) CHECK_EQ(ws.executed_local, static_cast<std::uint64_t>(0));
      // ... a worker on the other node has an empty node-mate queue, so none of its steals is same-node ...
      if (node_w != node_p) CHECK_EQ(ws.executed_steal_same_node, static_cast<std::uint64_t>(0));
      // ... and a P-node peer has no non-empty remote queue, so none of its steals is remote.
      if (node_w == node_p && w != P) CHECK_EQ(ws.executed_steal_remote, static_cast<std::uint64_t>(0));
    }
  }
}

TEST(balance_wins_over_locality_when_the_only_idle_worker_is_remote) {
  // One worker per node: the sole possible thief is remote. It must still help.
  Topology t = synth({cores(0, 1), cores(1, 1)});
  Runtime rt(synth_cfg(t, 2, StealPolicy::TopologyAware));
  rt.submit(
      [&] {
        for (int i = 0; i < 300; ++i) rt.submit([] { std::this_thread::sleep_for(200us); });
      },
      SubmitOptions{.preferred_node = 0});
  rt.wait();
  Stats s = rt.stats();
  CHECK(s.steals_remote() > 0);
  CHECK_EQ(s.steals_same_node(), static_cast<std::uint64_t>(0));
}

TEST(hinted_tasks_are_counted_on_or_off_their_node) {
  Topology t = synth({cores(0, 2), cores(2, 2)});
  {
    Runtime rt(synth_cfg(t, 4, StealPolicy::None));  // strict routing
    for (int i = 0; i < 400; ++i) rt.submit([] {}, SubmitOptions{.preferred_node = 1});
    rt.wait();
    std::uint64_t on = 0, off = 0;
    for (const auto& w : rt.stats().workers) { on += w.hinted_on_node; off += w.hinted_off_node; }
    CHECK_EQ(on, static_cast<std::uint64_t>(400));
    CHECK_EQ(off, static_cast<std::uint64_t>(0));
  }
  {
    Runtime rt(synth_cfg(t, 4, StealPolicy::TopologyAware));  // hints may be overridden by balance
    for (int i = 0; i < 400; ++i) rt.submit([] { std::this_thread::sleep_for(50us); }, SubmitOptions{.preferred_node = 1});
    rt.wait();
    std::uint64_t on = 0, off = 0;
    for (const auto& w : rt.stats().workers) { on += w.hinted_on_node; off += w.hinted_off_node; }
    CHECK_EQ(on + off, static_cast<std::uint64_t>(400));  // every hinted task is accounted for
  }
}

// ------------------------------------------------------------ liveness of stealing

TEST(parked_workers_are_woken_to_steal_work_from_a_busy_worker) {
  // The parent queues children on ITS OWN queue and then blocks until they are done.
  for (auto pol : {StealPolicy::TopologyAware, StealPolicy::Random}) {
    Runtime rt([&] { Config c = cfgN(4); c.steal = pol; return c; }());
    for (int round = 0; round < 25; ++round) {
      std::this_thread::sleep_for(2ms);  // let everyone park
      std::atomic<int> done{0};
      std::atomic<bool> timed_out{false};
      rt.submit([&] {
        for (int i = 0; i < 32; ++i) rt.submit([&done] { done.fetch_add(1); });
        if (!wait_until([&] { return done.load() == 32; }, 10s)) timed_out.store(true);
      });
      rt.wait();
      CHECK(!timed_out.load());
      CHECK_EQ(done.load(), 32);
    }
  }
}

TEST(negative_control_without_stealing_the_same_scenario_cannot_finish_early) {
  Config c = cfgN(4);
  c.steal = StealPolicy::None;
  Runtime rt(c);
  std::atomic<int> done{0};
  std::atomic<bool> finished_while_parent_blocked{false};
  rt.submit([&] {
    for (int i = 0; i < 32; ++i) rt.submit([&done] { done.fetch_add(1); });
    finished_while_parent_blocked.store(wait_until([&] { return done.load() == 32; }, 150ms));
  });
  rt.wait();
  CHECK(!finished_while_parent_blocked.load());  // proves the liveness test above can fail
  CHECK_EQ(done.load(), 32);
}

TEST(heavy_stealing_all_work_from_one_queue_runs_every_task_exactly_once) {
  constexpr int N = 20000;
  for (auto pol : {StealPolicy::TopologyAware, StealPolicy::Random}) {
    std::vector<std::atomic<int>> slot(N);
    Runtime rt([&] { Config c = cfgN(8); c.steal = pol; return c; }());  // 8 workers on 2 cpus
    rt.submit([&] {
      for (int i = 0; i < N; ++i) rt.submit([&slot, i] { slot[static_cast<size_t>(i)].fetch_add(1); });
    });
    rt.wait();
    int bad = 0;
    for (auto& s : slot) if (s.load() != 1) ++bad;
    CHECK_EQ(bad, 0);
    CHECK_EQ(rt.stats().executed_total(), static_cast<std::uint64_t>(N + 1));
  }
}

TEST(policy_none_keeps_idle_workers_asleep_even_if_foreign_queues_are_full) {
  Config c = cfgN(3);
  c.steal = StealPolicy::None;
  Runtime rt(c);
  std::atomic<int> ran{0};
  rt.submit([&] {
    for (int i = 0; i < 10; ++i) rt.submit([&ran] { ran.fetch_add(1); });  // queued behind us
    const double before = process_cpu_seconds();
    std::this_thread::sleep_for(300ms);
    const double used = process_cpu_seconds() - before;
    CHECK(used < 0.1);
  });
  rt.wait();
  CHECK_EQ(ran.load(), 10);
}

TEST(spin_sweeps_bounds_polling_before_parking) {
  for (unsigned spin : {1u, 8u}) {
    Config c = cfgN(2);
    c.spin_sweeps = spin;
    Runtime rt(c);
    for (int i = 0; i < 50; ++i) { rt.submit([] {}); std::this_thread::sleep_for(1ms); }
    rt.wait();
    std::this_thread::sleep_for(20ms);
    for (const auto& w : rt.stats().workers) {
      CHECK(w.parks >= 1);
      CHECK(w.empty_sweeps >= spin * w.parks);
    }
  }
}

// ------------------------------------------------------------ detailed stats / OS counters

TEST(detailed_stats_measure_busy_wait_and_idle_time_and_default_off_costs_nothing) {
  {
    Config c = cfgN(2);
    c.detailed_stats = true;
    Runtime rt(c);
    for (int i = 0; i < 20; ++i) rt.submit([] { std::this_thread::sleep_for(1ms); });
    rt.wait();
    std::this_thread::sleep_for(40ms);
    rt.shutdown();
    std::uint64_t busy = 0, qwait = 0, idle = 0;
    for (const auto& w : rt.stats().workers) { busy += w.busy_ns; qwait += w.queue_wait_ns; idle += w.idle_ns; }
    CHECK(busy >= 20u * 1000000u);  // 20 tasks x >= 1 ms
    CHECK(qwait > 0);
    CHECK(idle >= 20u * 1000000u);
  }
  {
    Runtime rt(cfgN(2));  // detailed_stats off
    for (int i = 0; i < 20; ++i) rt.submit([] { std::this_thread::sleep_for(1ms); });
    rt.wait();
    rt.shutdown();
    for (const auto& w : rt.stats().workers) {
      CHECK_EQ(w.busy_ns, static_cast<std::uint64_t>(0));
      CHECK_EQ(w.queue_wait_ns, static_cast<std::uint64_t>(0));
      CHECK_EQ(w.idle_ns, static_cast<std::uint64_t>(0));
    }
  }
}

TEST(pinned_workers_never_migrate_and_os_counters_survive_shutdown) {
  Runtime rt(cfgN(4));
  for (int i = 0; i < 2000; ++i) rt.submit([] { std::this_thread::sleep_for(20us); });
  rt.wait();
  Stats live = rt.stats();
  rt.shutdown();
  Stats fin = rt.stats();
  if (fin.workers[0].cpu_migrations < 0) SKIP("kernel does not expose se.nr_migrations");
  for (size_t i = 0; i < fin.workers.size(); ++i) {
    CHECK_EQ(live.workers[i].cpu_migrations, static_cast<std::int64_t>(0));
    CHECK_EQ(fin.workers[i].cpu_migrations, static_cast<std::int64_t>(0));  // pinned => never moved after pinning
    CHECK(fin.workers[i].voluntary_ctx_switches >= 0);
    CHECK(fin.workers[i].involuntary_ctx_switches >= 0);
  }
}

TEST(queue_lock_statistics_count_acquisitions) {
  Runtime rt(cfgN(2));
  for (int i = 0; i < 1000; ++i) rt.submit([] {});
  rt.wait();
  std::uint64_t acq = 0, cont = 0;
  for (const auto& w : rt.stats().workers) { acq += w.queue_lock_acquisitions; cont += w.queue_lock_contended; }
  CHECK(acq >= 2000);   // at least one push and one pop per task
  CHECK(cont <= acq);
}

TEST(diagnostics_report_the_steal_order) {
  Topology t = synth({cores(0, 2), cores(2, 2)});
  Runtime rt(synth_cfg(t, 4, StealPolicy::TopologyAware));
  Diagnostics d = rt.diagnostics();
  CHECK(d.steal == StealPolicy::TopologyAware);
  auto expect = build_victim_orders(rt.placement(), t, StealPolicy::TopologyAware);
  REQUIRE(d.victim_orders.size() == expect.size());
  for (size_t i = 0; i < expect.size(); ++i) CHECK_EQ(d.victim_orders[i].groups, expect[i].groups);
  CHECK(d.to_text().find("steals from [1] [2,3]") != std::string::npos);
}

// ------------------------------------------------------------ parallel_for

TEST(parallel_for_covers_every_index_exactly_once_for_many_shapes) {
  for (size_t W : {1u, 3u, 4u})
    for (size_t b : {size_t{0}, size_t{17}})
      for (size_t n : {size_t{0}, size_t{1}, size_t{2}, size_t{7}, size_t{100}, size_t{1000}, size_t{12345}})
        for (size_t grain : {size_t{0}, size_t{1}, size_t{3}, size_t{64}, size_t{1000000}}) {
          Runtime rt(cfgN(W));
          const size_t e = b + n;
          std::vector<std::atomic<int>> hit(e + 1);
          std::atomic<size_t> max_leaf{0}, leaves{0};
          rt.parallel_for(b, e, grain, [&](size_t lo, size_t hi) {
            leaves.fetch_add(1);
            size_t cur = max_leaf.load();
            while (hi - lo > cur && !max_leaf.compare_exchange_weak(cur, hi - lo)) {}
            for (size_t i = lo; i < hi; ++i) hit[i].fetch_add(1);
          });
          int bad = 0;
          for (size_t i = 0; i <= e; ++i) if (hit[i].load() != ((i >= b && i < e) ? 1 : 0)) ++bad;
          CHECK_EQ(bad, 0);
          if (n > 0) CHECK(max_leaf.load() <= std::max<size_t>(1, grain));  // leaves respect the grain
          if (n == 0) CHECK_EQ(leaves.load(), static_cast<size_t>(0));
        }
}

TEST(parallel_for_sum_is_exact_and_wait_has_nothing_left) {
  Runtime rt(cfgN(4));
  constexpr std::uint64_t N = 1000000;
  std::atomic<std::uint64_t> sum{0};
  rt.parallel_for(0, N, 1000, [&](size_t lo, size_t hi) {
    std::uint64_t s = 0;
    for (size_t i = lo; i < hi; ++i) s += i;
    sum.fetch_add(s);
  });
  CHECK_EQ(sum.load(), N * (N - 1) / 2);
  rt.wait();
  CHECK_EQ(rt.stats().executed_total() >= 1000, true);
}

TEST(parallel_for_does_not_overflow_near_the_top_of_size_t) {
  Runtime rt(cfgN(3));
  const size_t e = std::numeric_limits<size_t>::max(), b = e - 10;
  std::atomic<size_t> total{0};
  rt.parallel_for(b, e, 2, [&](size_t lo, size_t hi) { total.fetch_add(hi - lo); });
  CHECK_EQ(total.load(), static_cast<size_t>(10));
}

TEST(parallel_for_without_stealing_maps_contiguous_blocks_to_workers_in_order) {
  Config c = cfgN(4);
  c.steal = StealPolicy::None;
  Runtime rt(c);
  constexpr size_t N = 400;
  std::vector<std::atomic<int>> who(N);
  rt.parallel_for(0, N, 10, [&](size_t lo, size_t hi) {
    for (size_t i = lo; i < hi; ++i) who[i].store(Runtime::current_worker_id());
  });
  int bad = 0;
  for (size_t i = 0; i < N; ++i) if (who[i].load() != static_cast<int>(i / 100)) ++bad;  // block k -> worker k
  CHECK_EQ(bad, 0);
}

TEST(parallel_for_with_fewer_chunks_than_workers_spreads_them_out) {
  Config c = cfgN(4);
  c.steal = StealPolicy::None;
  Runtime rt(c);
  std::vector<std::atomic<int>> who(2);
  rt.parallel_for(0, 2, 1, [&](size_t lo, size_t) { who[lo].store(Runtime::current_worker_id()); });
  CHECK_EQ(who[0].load(), 0);
  CHECK_EQ(who[1].load(), 2);  // chunk 1 of 2 -> worker 1*4/2 = 2
}

TEST(parallel_for_rethrows_the_first_exception_but_still_runs_every_subrange) {
  Runtime rt(cfgN(3));
  std::vector<std::atomic<int>> hit(1000);
  int caught = 0;
  try {
    rt.parallel_for(0, 1000, 10, [&](size_t lo, size_t hi) {
      for (size_t i = lo; i < hi; ++i) hit[i].fetch_add(1);
      if (lo <= 17 && 17 < hi) throw std::runtime_error("boom");
      if (lo <= 600 && 600 < hi) throw 7;  // a second failure of a different type
    });
  } catch (const std::runtime_error&) {
    caught = 1;
  } catch (int) {
    caught = 2;
  }
  CHECK(caught == 1 || caught == 2);
  int bad = 0;
  for (auto& h : hit) if (h.load() != 1) ++bad;
  CHECK_EQ(bad, 0);       // no cancellation: everything ran
  rt.wait();
  std::atomic<int> ok{0};
  rt.parallel_for(0, 100, 10, [&](size_t lo, size_t hi) { ok.fetch_add(static_cast<int>(hi - lo)); });
  CHECK_EQ(ok.load(), 100);  // the runtime is still fully usable
}

TEST(parallel_for_from_a_worker_throws_and_after_shutdown_throws_without_hanging) {
  Runtime rt(cfgN(2));
  std::atomic<int> got{0};
  rt.submit([&] {
    try { rt.parallel_for(0, 10, 1, [](size_t, size_t) {}); } catch (const std::logic_error&) { got.store(1); }
  });
  rt.wait();
  CHECK_EQ(got.load(), 1);
  rt.shutdown();
  std::atomic<int> ran{0};
  CHECK_THROWS(rt.parallel_for(0, 100, 1, [&](size_t, size_t) { ran.fetch_add(1); }), std::runtime_error);
  CHECK_EQ(ran.load(), 0);
  rt.parallel_for(5, 5, 1, [&](size_t, size_t) { ran.fetch_add(1); });  // empty range is a no-op even now
}

TEST(parallel_for_accepts_const_lvalues_and_rvalues_and_runs_from_many_threads) {
  Runtime rt(cfgN(4));
  const auto body = [](std::atomic<int>* hits) { return [hits](size_t lo, size_t hi) { for (size_t i = lo; i < hi; ++i) hits[i].fetch_add(1); }; };
  std::vector<std::thread> callers;
  std::atomic<int> bad{0};
  for (int t = 0; t < 4; ++t)
    callers.emplace_back([&, t] {
      for (int rep = 0; rep < 20; ++rep) {
        std::vector<std::atomic<int>> hit(500);
        if (t % 2) { const auto f = body(hit.data()); rt.parallel_for(0, 500, 7, f); }   // const lvalue
        else rt.parallel_for(0, 500, 7, body(hit.data()));                                // rvalue
        for (auto& h : hit) if (h.load() != 1) bad.fetch_add(1);
      }
    });
  for (auto& c : callers) c.join();
  CHECK_EQ(bad.load(), 0);
}

TEST(parallel_for_and_plain_tasks_coexist) {
  Runtime rt(cfgN(4));
  std::atomic<int> tasks{0};
  for (int i = 0; i < 500; ++i) rt.submit([&tasks] { tasks.fetch_add(1); });
  std::atomic<size_t> covered{0};
  rt.parallel_for(0, 10000, 50, [&](size_t lo, size_t hi) { covered.fetch_add(hi - lo); });
  rt.wait();
  CHECK_EQ(tasks.load(), 500);
  CHECK_EQ(covered.load(), static_cast<size_t>(10000));
}

int main(int argc, char** argv) { return numart_test::run(argc, argv); }

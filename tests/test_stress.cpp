// Race-window stress tests. Linked against the library built with
// NUMART_SCHED_POINTS: each seed perturbs scheduling at the protocol's critical
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <random>
#include <thread>

#include "numart/detail/sched_point.hpp"
#include "numart/runtime.hpp"
#include "synth_topology.hpp"
#include "test_harness.hpp"

using namespace numart;
using namespace tsupport;
using namespace std::chrono_literals;

namespace {
int env_int(const char* name, int def) {
  const char* e = std::getenv(name);
  return e ? std::max(1, std::atoi(e)) : def;
}
const int kSeeds = env_int("NUMART_STRESS_SEEDS", 6);
const int kScale = env_int("NUMART_STRESS_SCALE", 1);
// Seeds run are kSeedBase+1 .. kSeedBase+kSeeds; the soak script randomises the base and logs it, so any
// failure is reproducible with NUMART_STRESS_SEED_BASE=<base> NUMART_STRESS_SEEDS=<n>.
const int kSeedBase = [] { const char* e = std::getenv("NUMART_STRESS_SEED_BASE"); return e ? std::max(0, std::atoi(e)) : 0; }();

template <class Pred>
bool wait_until(Pred pred, std::chrono::milliseconds limit) {  // polls, so the caller's thread sleeps
  const auto end = std::chrono::steady_clock::now() + limit;
  while (!pred()) {
    if (std::chrono::steady_clock::now() > end) return false;
    std::this_thread::sleep_for(std::chrono::microseconds(150));
  }
  return true;
}

struct SeedScope {
  explicit SeedScope(int s) { detail::set_sched_point_seed(static_cast<std::uint64_t>(s) * 7919u + 1); }
  ~SeedScope() { detail::set_sched_point_seed(0); }
};
}  // namespace

TEST(wakeup_one_task_at_a_time_never_hangs) {
  for (int seed = kSeedBase + 1; seed <= kSeedBase + kSeeds; ++seed) {
    SeedScope ss(seed);
    std::mt19937 rng(static_cast<unsigned>(seed));
    std::atomic<int> ran{0};
    Runtime rt(cfgN(4));  // oversubscribed on 2 cpus
    const int iters = 300 * kScale;
    for (int i = 0; i < iters; ++i) {  // workers park between iterations
      rt.submit([&ran] { ran.fetch_add(1); });
      if (rng() % 4 == 0) std::this_thread::sleep_for(std::chrono::microseconds(rng() % 300));
      rt.wait();
    }
    CHECK_EQ(ran.load(), iters);
    for (int i = 0; i < iters; ++i) {
      rt.submit([&ran] { ran.fetch_add(1); });
      std::this_thread::sleep_for(std::chrono::microseconds(rng() % 200));
    }
    rt.wait();
    CHECK_EQ(ran.load(), 2 * iters);
  }
}

TEST(submit_racing_shutdown_loses_no_accepted_task) {
  for (int seed = kSeedBase + 1; seed <= kSeedBase + kSeeds; ++seed) {
    SeedScope ss(seed);
    std::mt19937 rng(static_cast<unsigned>(seed));
    for (int it = 0; it < 60 * kScale; ++it) {
      std::atomic<long> accepted{0}, ran{0}, rejected{0};  // outlive rt
      std::atomic<bool> go{false};
      Runtime rt(cfgN(3));
      std::vector<std::thread> subs;
      for (int k = 0; k < 4; ++k)
        subs.emplace_back([&] {
          while (!go.load()) std::this_thread::yield();
          for (;;) {
            try {
              rt.submit([&ran] { ran.fetch_add(1); });
              accepted.fetch_add(1);
            } catch (const std::runtime_error&) {
              rejected.fetch_add(1);
              break;
            }
          }
        });
      go.store(true);
      std::this_thread::sleep_for(std::chrono::microseconds(rng() % 400));
      rt.shutdown();
      for (auto& s : subs) s.join();
      CHECK_EQ(ran.load(), accepted.load());
      CHECK_EQ(rejected.load(), 4L);
    }
  }
}

TEST(recursive_fanout_during_perturbed_scheduling) {
  struct Rec {
    static void go(Runtime& r, std::atomic<int>& n, int depth) {
      n.fetch_add(1);
      if (depth == 0) return;
      for (int k = 0; k < 2; ++k) r.submit([&r, &n, depth] { go(r, n, depth - 1); });
    }
  };
  for (int seed = kSeedBase + 1; seed <= kSeedBase + kSeeds; ++seed) {
    SeedScope ss(seed);
    Runtime rt(cfgN(4));
    std::atomic<int> n{0};
    rt.submit([&] { Rec::go(rt, n, 10); });
    rt.wait();
    CHECK_EQ(n.load(), 2047);
  }
}

TEST(concurrent_waiters_and_submitters) {
  for (int seed = kSeedBase + 1; seed <= kSeedBase + kSeeds; ++seed) {
    SeedScope ss(seed);
    std::atomic<long> ran{0};
    Runtime rt(cfgN(3));
    std::vector<std::thread> ts;
    for (int t = 0; t < 4; ++t)
      ts.emplace_back([&] {
        for (int i = 0; i < 100 * kScale; ++i) {
          for (int k = 0; k < 10; ++k) rt.submit([&ran] { ran.fetch_add(1); });
          rt.wait();
        }
      });
    for (auto& t : ts) t.join();
    rt.wait();
    CHECK_EQ(ran.load(), 4L * 100 * kScale * 10);
  }
}

TEST(exception_accounting_is_conserved) {
  for (int seed = kSeedBase + 1; seed <= kSeedBase + kSeeds; ++seed) {
    SeedScope ss(seed);
    Runtime rt(cfgN(3));
    std::atomic<long> thrown{0};
    long caught = 0;
    const int rounds = 100 * kScale;
    for (int r = 0; r < rounds; ++r) {
      for (int i = 0; i < 20; ++i)
        rt.submit([&thrown, i] {
          if (i % 3 == 0) { thrown.fetch_add(1); throw std::runtime_error("x"); }
        });
      try { rt.wait(); } catch (const std::runtime_error&) { ++caught; }
    }
    CHECK_EQ(caught, static_cast<long>(rounds));
    CHECK_EQ(static_cast<long>(rt.stats().exceptions_dropped) + caught, thrown.load());
  }
}

TEST(lifecycle_with_pending_tasks_under_perturbation) {
  for (int seed = kSeedBase + 1; seed <= kSeedBase + kSeeds; ++seed) {
    SeedScope ss(seed);
    std::atomic<long> submitted{0}, ran{0};
    for (int i = 0; i < 80 * kScale; ++i) {
      Runtime rt(cfgN(3));
      for (int k = 0; k < 30; ++k) { rt.submit([&ran] { ran.fetch_add(1); }); submitted.fetch_add(1); }
    }  // destroyed immediately with work pending
    CHECK_EQ(ran.load(), submitted.load());
  }
}

// ------------------------------------------------------------ Phase 3: stealing

TEST(steal_heavy_all_work_on_one_queue_exactly_once_under_perturbation) {
  for (auto pol : {StealPolicy::TopologyAware, StealPolicy::Random}) {
    for (int seed = kSeedBase + 1; seed <= kSeedBase + kSeeds; ++seed) {
      SeedScope ss(seed);
      constexpr int N = 4000;
      std::vector<std::atomic<int>> slot(N);
      Config c = cfgN(8);  // 8 workers on 2 cpus
      c.steal = pol;
      Runtime rt(c);
      rt.submit([&] {
        for (int i = 0; i < N; ++i) rt.submit([&slot, i] { slot[static_cast<size_t>(i)].fetch_add(1); });
      });
      rt.wait();
      int bad = 0;
      for (auto& x : slot) if (x.load() != 1) ++bad;
      CHECK_EQ(bad, 0);
      Stats st = rt.stats();
      CHECK_EQ(st.executed_total(), static_cast<std::uint64_t>(N + 1));
    }
  }
}

TEST(parked_thieves_are_always_woken_for_work_stuck_behind_a_busy_worker) {
  for (auto pol : {StealPolicy::TopologyAware, StealPolicy::Random}) {
    for (int seed = kSeedBase + 1; seed <= kSeedBase + kSeeds; ++seed) {
      SeedScope ss(seed);
      std::mt19937 rng(static_cast<unsigned>(seed));
      Config c = cfgN(4);
      c.steal = pol;
      Runtime rt(c);
      for (int round = 0; round < 25 * kScale; ++round) {
        if (rng() % 2) std::this_thread::sleep_for(std::chrono::microseconds(rng() % 1500));  // let some park
        std::atomic<int> done{0};
        std::atomic<bool> stuck{false};
        rt.submit([&] {
          for (int i = 0; i < 16; ++i) rt.submit([&done] { done.fetch_add(1); });
          if (!wait_until([&] { return done.load() == 16; }, std::chrono::seconds(10))) stuck.store(true);
        });
        rt.wait();
        CHECK(!stuck.load());
      }
    }
  }
}

TEST(mixed_hints_and_stealing_lose_nothing_and_account_every_hint) {
  Topology topo = synth({cores(0, 2), cores(2, 2)});
  for (int seed = kSeedBase + 1; seed <= kSeedBase + kSeeds; ++seed) {
    SeedScope ss(seed);
    Config c = cfgN(4);
    c.pin = false;
    c.topology_override = topo;
    Runtime rt(c);
    std::atomic<long> submitted{0}, ran{0}, hinted{0};
    std::vector<std::thread> producers;
    for (int t = 0; t < 3; ++t)
      producers.emplace_back([&, t] {
        std::mt19937 rng(static_cast<unsigned>(seed * 31 + t));
        auto hint = [&rng] { static const int h[] = {-1, 0, 1, 7}; return h[rng() % 4]; };
        for (int i = 0; i < 800 * kScale; ++i) {
          const int h = hint();
          submitted.fetch_add(1);
          if (h >= 0) hinted.fetch_add(1);
          rt.submit(
              [&, child_hint = hint(), spawn = (rng() % 8 == 0)] {
                ran.fetch_add(1);
                if (spawn) {
                  submitted.fetch_add(1);
                  if (child_hint >= 0) hinted.fetch_add(1);
                  rt.submit([&ran] { ran.fetch_add(1); }, SubmitOptions{.preferred_node = child_hint});
                }
              },
              SubmitOptions{.preferred_node = h});
        }
      });
    for (auto& p : producers) p.join();
    rt.wait();
    CHECK_EQ(ran.load(), submitted.load());
    Stats st = rt.stats();
    CHECK_EQ(st.executed_total(), static_cast<std::uint64_t>(submitted.load()));
    std::uint64_t on = 0, off = 0;
    for (const auto& w : st.workers) { on += w.hinted_on_node; off += w.hinted_off_node; }
    CHECK_EQ(on + off, static_cast<std::uint64_t>(hinted.load()));
  }
}

TEST(parallel_for_exactly_once_under_perturbation_with_random_shapes) {
  for (auto pol : {StealPolicy::TopologyAware, StealPolicy::Random, StealPolicy::None}) {
    for (int seed = kSeedBase + 1; seed <= kSeedBase + kSeeds; ++seed) {
      SeedScope ss(seed);
      std::mt19937 rng(static_cast<unsigned>(seed));
      Config c = cfgN(4);
      c.steal = pol;
      Runtime rt(c);
      for (int rep = 0; rep < 30 * kScale; ++rep) {
        const size_t b = rng() % 50, n = rng() % 2000, grain = rng() % 100;
        std::vector<std::atomic<int>> hit(b + n + 1);
        rt.parallel_for(b, b + n, grain, [&](size_t lo, size_t hi) {
          for (size_t i = lo; i < hi; ++i) hit[i].fetch_add(1);
        });
        int bad = 0;
        for (size_t i = 0; i < hit.size(); ++i) if (hit[i].load() != ((i >= b && i < b + n) ? 1 : 0)) ++bad;
        CHECK_EQ(bad, 0);
      }
    }
  }
}

TEST(parallel_for_racing_shutdown_never_returns_with_work_still_running) {
  // If parallel_for returned (or threw) while a chunk still ran, the stack-allocated loop state
  // and the body's captures would be used after free; ASan/TSan would flag it. Also: no hang.
  for (int seed = kSeedBase + 1; seed <= kSeedBase + kSeeds; ++seed) {
    SeedScope ss(seed);
    std::mt19937 rng(static_cast<unsigned>(seed));
    for (int it = 0; it < 40 * kScale; ++it) {
      Runtime rt(cfgN(3));
      std::atomic<long> complete{0}, interrupted{0};
      std::thread caller([&] {
        for (;;) {
          std::vector<std::atomic<int>> hit(300);
          try {
            rt.parallel_for(0, 300, 7, [&](size_t lo, size_t hi) { for (size_t i = lo; i < hi; ++i) hit[i].fetch_add(1); });
            int bad = 0;
            for (auto& h : hit) if (h.load() != 1) ++bad;
            if (bad) std::abort();
            complete.fetch_add(1);
          } catch (const std::runtime_error&) {
            for (auto& h : hit) if (h.load() > 1) std::abort();  // partial is fine, duplicates are not
            interrupted.fetch_add(1);
            return;
          }
        }
      });
      std::this_thread::sleep_for(std::chrono::microseconds(rng() % 600));
      rt.shutdown();
      caller.join();
      CHECK_EQ(interrupted.load(), 1L);
    }
  }
}

int main(int argc, char** argv) { return numart_test::run(argc, argv); }

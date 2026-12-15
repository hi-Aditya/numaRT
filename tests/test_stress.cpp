// Race-window stress tests. Linked against the library built with
// NUMART_SCHED_POINTS: each seed perturbs scheduling at the protocol's critical
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <random>
#include <thread>

#include "numart/detail/sched_point.hpp"
#include "numart/runtime.hpp"
#include "test_harness.hpp"

using namespace numart;
using namespace std::chrono_literals;

namespace {
int env_int(const char* name, int def) {
  const char* e = std::getenv(name);
  return e ? std::max(1, std::atoi(e)) : def;
}
const int kSeeds = env_int("NUMART_STRESS_SEEDS", 6);
const int kScale = env_int("NUMART_STRESS_SCALE", 1);

Config cfgN(size_t n) {
  Config c;
  c.workers = n;
  return c;
}

struct SeedScope {
  explicit SeedScope(int s) { detail::set_sched_point_seed(static_cast<std::uint64_t>(s) * 7919u + 1); }
  ~SeedScope() { detail::set_sched_point_seed(0); }
};
}  // namespace

TEST(wakeup_one_task_at_a_time_never_hangs) {
  for (int seed = 1; seed <= kSeeds; ++seed) {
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
  for (int seed = 1; seed <= kSeeds; ++seed) {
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
  for (int seed = 1; seed <= kSeeds; ++seed) {
    SeedScope ss(seed);
    Runtime rt(cfgN(4));
    std::atomic<int> n{0};
    rt.submit([&] { Rec::go(rt, n, 10); });
    rt.wait();
    CHECK_EQ(n.load(), 2047);
  }
}

TEST(concurrent_waiters_and_submitters) {
  for (int seed = 1; seed <= kSeeds; ++seed) {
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
  for (int seed = 1; seed <= kSeeds; ++seed) {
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
  for (int seed = 1; seed <= kSeeds; ++seed) {
    SeedScope ss(seed);
    std::atomic<long> submitted{0}, ran{0};
    for (int i = 0; i < 80 * kScale; ++i) {
      Runtime rt(cfgN(3));
      for (int k = 0; k < 30; ++k) { rt.submit([&ran] { ran.fetch_add(1); }); submitted.fetch_add(1); }
    }  // destroyed immediately with work pending
    CHECK_EQ(ran.load(), submitted.load());
  }
}

int main(int argc, char** argv) { return numart_test::run(argc, argv); }

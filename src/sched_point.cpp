#ifdef NUMART_SCHED_POINTS
#include <atomic>
#include <chrono>
#include <functional>
#include <thread>

#include "numart/detail/sched_point.hpp"

namespace numart::detail {
namespace {
std::atomic<std::uint64_t> g_seed{0};
}

void set_sched_point_seed(std::uint64_t seed) { g_seed.store(seed, std::memory_order_relaxed); }

void sched_point(const char*) noexcept {
  const std::uint64_t seed = g_seed.load(std::memory_order_relaxed);
  if (seed == 0) return;
  thread_local std::uint64_t seen = 0, state = 0;
  if (seen != seed) {
    seen = seed;
    state = (seed ^ (std::hash<std::thread::id>{}(std::this_thread::get_id()) * 0x9E3779B97F4A7C15ull)) | 1;
  }
  state ^= state << 13;  // xorshift64
  state ^= state >> 7;
  state ^= state << 17;
  const std::uint64_t r = state % 64;
  if (r < 8) std::this_thread::yield();
  else if (r == 63) std::this_thread::sleep_for(std::chrono::microseconds(20 + state % 80));
}
}  // namespace numart::detail
#endif

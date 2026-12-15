// Stealing primitives, kept free of threads so the policy can be unit-tested
// deterministically (docs/DESIGN.md section 3, risk R14).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "numart/detail/task_queue.hpp"

namespace numart {

struct VictimOrder {
  std::vector<std::vector<int>> groups;
};

inline std::uint64_t xorshift64(std::uint64_t& s) noexcept {  // s must be non-zero
  s ^= s << 13;
  s ^= s >> 7;
  s ^= s << 17;
  return s;
}

// One steal sweep. dq_at(v) -> TaskDeque&; on_fail(v) is called when a victim's
// size_hint said "non-empty" but the pop found nothing (a lost race). Victims whose
template <class DequeAt, class OnFail>
Task steal_sweep(const VictimOrder& order, DequeAt&& dq_at, std::uint64_t& rng, int& victim_out,
                 OnFail&& on_fail) {
  for (const auto& g : order.groups) {
    const std::size_t n = g.size();
    if (n == 0) continue;
    const std::size_t start = (n == 1) ? 0 : static_cast<std::size_t>(xorshift64(rng) % n);
    for (std::size_t k = 0; k < n; ++k) {
      const int v = g[(start + k) % n];
      TaskDeque& d = dq_at(v);
      if (d.size_hint() == 0) continue;
      Task t = d.pop_front();
      if (t) {
        victim_out = v;
        return t;
      }
      on_fail(v);
    }
  }
  return Task();
}

}  // namespace numart

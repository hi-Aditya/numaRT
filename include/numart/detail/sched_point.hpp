// Test-only schedule perturbation. In the normal library NUMART_SCHED_POINT is
// a no-op that compiles to nothing. In the `numart_hooks` library (linked by the
#pragma once

#include <cstdint>

namespace numart::detail {
#ifdef NUMART_SCHED_POINTS
void sched_point(const char* where) noexcept;
void set_sched_point_seed(std::uint64_t seed);  // 0 disables perturbation
#else
inline void set_sched_point_seed(std::uint64_t) {}
#endif
}  // namespace numart::detail

#ifdef NUMART_SCHED_POINTS
#define NUMART_SCHED_POINT(where) ::numart::detail::sched_point(where)
#else
#define NUMART_SCHED_POINT(where) ((void)0)
#endif

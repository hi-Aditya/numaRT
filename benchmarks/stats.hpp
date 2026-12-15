// Benchmark statistics. Deterministic (seeded bootstrap) so a summary can be re-derived
// from raw data bit-for-bit.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace nb {

struct Summary {
  size_t n = 0;
  double median = 0, mad = 0, p95 = 0, min = 0, max = 0, ci_lo = 0, ci_hi = 0;
  double mad_frac() const { return median != 0 ? mad / median : 0; }
};

inline double quantile_sorted(const std::vector<double>& s, double q) {  // linear interpolation (type 7)
  if (s.empty()) return std::nan("");
  const double pos = q * static_cast<double>(s.size() - 1);
  const size_t lo = static_cast<size_t>(std::floor(pos));
  const size_t hi = std::min(lo + 1, s.size() - 1);
  return s[lo] + (s[hi] - s[lo]) * (pos - static_cast<double>(lo));
}

inline double median_of(std::vector<double> v) {
  std::sort(v.begin(), v.end());
  return quantile_sorted(v, 0.5);
}

struct SplitMix {
  std::uint64_t s;
  std::uint64_t next() {
    std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
};

inline Summary summarize(const std::vector<double>& x, int resamples = 2000, std::uint64_t seed = 12345) {
  Summary s;
  s.n = x.size();
  if (x.empty()) return s;
  std::vector<double> v = x;
  std::sort(v.begin(), v.end());
  s.median = quantile_sorted(v, 0.5);
  s.p95 = quantile_sorted(v, 0.95);
  s.min = v.front();
  s.max = v.back();
  std::vector<double> dev;
  dev.reserve(v.size());
  for (double d : v) dev.push_back(std::fabs(d - s.median));
  s.mad = median_of(dev);
  if (v.size() < 2) { s.ci_lo = s.ci_hi = s.median; return s; }
  SplitMix rng{seed};
  std::vector<double> meds, tmp(v.size());
  meds.reserve(static_cast<size_t>(resamples));
  for (int r = 0; r < resamples; ++r) {
    for (auto& t : tmp) t = v[rng.next() % v.size()];
    std::sort(tmp.begin(), tmp.end());
    meds.push_back(quantile_sorted(tmp, 0.5));
  }
  std::sort(meds.begin(), meds.end());
  s.ci_lo = quantile_sorted(meds, 0.025);
  s.ci_hi = quantile_sorted(meds, 0.975);
  return s;
}

enum class Outcome { NoMeasurableDifference, AFaster, BFaster };

inline constexpr double kMinEffect = 0.05;

// Times: lower is better.
inline Outcome compare_times(const Summary& a, const Summary& b, double min_effect = kMinEffect) {
  if (a.n == 0 || b.n == 0) return Outcome::NoMeasurableDifference;
  const bool disjoint = a.ci_hi < b.ci_lo || b.ci_hi < a.ci_lo;
  const double slow = std::max(a.median, b.median);
  const double effect = slow > 0 ? std::fabs(a.median - b.median) / slow : 0.0;
  if (!disjoint || effect < min_effect) return Outcome::NoMeasurableDifference;
  return a.median < b.median ? Outcome::AFaster : Outcome::BFaster;
}

inline const char* to_string(Outcome o) {
  switch (o) {
    case Outcome::AFaster: return "A faster";
    case Outcome::BFaster: return "B faster";
    default: return "no measurable difference";
  }
}

}  // namespace nb

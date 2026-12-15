// Measurement harness: runs one CELL (workload x params x workers x placement) on every
// configuration, interleaved in randomised order, verifies every result against configuration A,
#pragma once

#include <sched.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <istream>
#include <iomanip>
#include <map>
#include <memory>
#include <ostream>
#include <sstream>
#include <string>
#include <vector>

#include "stats.hpp"
#include "workloads.hpp"

namespace nb {

struct ChecksumMismatch : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct CellInfo {
  std::string tier = "T0";
  size_t workers = 1;
  std::string placement = "n/a";
  size_t nnodes = 1;          // nodes that have cpus
  double size_ok = std::nan("");
  int a_cpu = -1;
  bool calibrated = false;
  std::string calib_note;
};

struct RunOptions {
  int warmup = 3;
  int reps = 15;
  int a_reps = 5;
  double a_budget_s = 120;
  int max_extra_rounds = 15;
  double mad_threshold = 0.03;
  std::uint64_t seed = 1;
};

struct Row {
  std::string tier, workload, params, placement, unit;
  Cfg cfg = Cfg::A;
  size_t workers = 0;
  int round = 0;
  bool warmup = false, checked = false, ok = true;
  double time_s = 0, units = 0, throughput = 0, imbalance = std::nan(""), remote_frac = std::nan(""),
         drift = std::nan(""), placement_ok = std::nan(""), size_ok = std::nan("");
  Counters d;
};

inline std::string num(double v) {
  if (std::isnan(v)) return "";
  char b[48];
  std::snprintf(b, sizeof b, "%.9g", v);
  return b;
}

// Values are rounded to the precision written to raw.csv BEFORE any statistic is computed, so tables derived
// later from raw.csv alone are byte-identical to the ones written during the run.
inline double q9(double v) {
  if (std::isnan(v)) return v;
  char b[48];
  std::snprintf(b, sizeof b, "%.9g", v);
  return std::strtod(b, nullptr);
}

inline std::string raw_header() {
  return "tier,workload,params,cfg,workers,placement,round,warmup,time_s,units,throughput,unit,checksum_checked,"
         "checksum_ok,executed,local,steal_same,steal_remote,failed_steals,parks,imbalance,remote_frac,"
         "page_drift,placement_ok,size_ok";
}

inline std::string raw_line(const Row& r) {
  std::ostringstream o;
  o << r.tier << ',' << r.workload << ',' << r.params << ',' << name(r.cfg) << ',' << r.workers << ',' << r.placement
    << ',' << r.round << ',' << (r.warmup ? 1 : 0) << ',' << num(r.time_s) << ',' << num(r.units) << ','
    << num(r.throughput) << ',' << r.unit << ',' << (r.checked ? 1 : 0) << ',' << (r.ok ? 1 : 0) << ',';
  if (r.d.valid) {
    o << r.d.executed << ',' << r.d.local << ',' << r.d.steal_same << ',' << r.d.steal_remote << ',' << r.d.failed
      << ',' << r.d.parks;
  } else {
    o << ",,,,,";
  }
  o << ',' << num(r.imbalance) << ',' << num(r.remote_frac) << ',' << num(r.drift) << ',' << num(r.placement_ok) << ','
    << num(r.size_ok);
  return o.str();
}

// Timed results of one cell, kept for summaries/comparisons.
struct CellData {
  std::string tier, workload, params, placement;
  size_t workers = 0, nnodes = 1;
  double units = 0;
  bool calibrated = false;
  std::string calib_note;
  std::map<Cfg, std::vector<double>> times, remote_frac, steal_remote, imbalance;
};

namespace detail {
struct ScopedPin {
  cpu_set_t old{};
  bool active = false;
  explicit ScopedPin(int cpu) {
    if (cpu < 0) return;
    if (sched_getaffinity(0, sizeof old, &old) != 0) return;
    cpu_set_t s;
    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    active = sched_setaffinity(0, sizeof s, &s) == 0;
  }
  ~ScopedPin() { if (active) sched_setaffinity(0, sizeof old, &old); }
};
inline double now_s() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
inline double median_or_nan(const std::vector<double>& v) {
  std::vector<double> c;
  for (double x : v) if (!std::isnan(x)) c.push_back(x);
  return c.empty() ? std::nan("") : median_of(c);
}
}  // namespace detail

// Runs the cell. `execs` must contain configuration A (the reference). Rows go to `raw` as they are
// produced (flushed), so a crash or abort keeps everything measured so far.
inline CellData run_cell(Workload& w, std::vector<std::unique_ptr<Exec>>& execs, const CellInfo& ci,
                         const RunOptions& opt, std::ostream* raw) {
  Exec* ref_exec = nullptr;
  for (auto& e : execs) if (e->cfg() == Cfg::A) ref_exec = e.get();
  if (!ref_exec) throw std::invalid_argument("run_cell: configuration A (reference) is required");

  CellData cd;
  cd.tier = ci.tier; cd.workload = w.name; cd.params = w.params; cd.placement = ci.placement;
  cd.workers = ci.workers; cd.nnodes = ci.nnodes; cd.calibrated = ci.calibrated; cd.calib_note = ci.calib_note;

  auto emit = [&](const Row& r) { if (raw) { *raw << raw_line(r) << '\n'; raw->flush(); } };
  auto one_run = [&](Exec& ex, std::uint64_t ref, bool deep, bool have_ref, int round, bool warm,
                     std::uint64_t* got) -> Row {
    Row r;
    r.tier = ci.tier; r.workload = w.name; r.params = w.params; r.placement = ci.placement; r.unit = w.unit;
    r.cfg = ex.cfg(); r.workers = ex.workers(); r.round = round; r.warmup = warm;
    r.placement_ok = w.placement_ok; r.size_ok = ci.size_ok;
    w.prepare(deep);
    const auto pages_before = w.sample_pages();
    const Counters c0 = ex.counters();
    double t0, t1;
    {
      detail::ScopedPin pin(ex.cfg() == Cfg::A ? ci.a_cpu : -1);
      t0 = detail::now_s();
      w.run(ex);
      t1 = detail::now_s();
    }
    r.d = ex.counters() - c0;
    r.time_s = q9(t1 - t0);
    r.units = q9(w.units());
    r.throughput = r.time_s > 0 ? q9(r.units / r.time_s) : std::nan("");
    r.imbalance = q9(imbalance(r.d));
    r.remote_frac = q9(w.locality_defined() ? w.tally.remote_fraction() : std::nan(""));
    if (!pages_before.empty()) {
      const auto after = w.sample_pages();
      r.drift = after.size() == pages_before.size() && !after.empty()
                    ? [&] { size_t d = 0; for (size_t i = 0; i < after.size(); ++i) d += after[i] != pages_before[i];
                            return static_cast<double>(d) / static_cast<double>(after.size()); }()
                    : 1.0;
    }
    if (!w.expensive_check() || deep) {
      const std::uint64_t cs = w.checksum();
      if (got) *got = cs;
      r.checked = true;
      r.ok = !have_ref || cs == ref;
    }
    return r;
  };
  auto fail = [&](const Row& r) {
    emit(r);
    std::ostringstream m;
    m << "CHECKSUM MISMATCH: " << w.name << " [" << w.params << "] cfg=" << name(r.cfg) << " workers=" << r.workers
      << " placement=" << ci.placement << " round=" << r.round << " -- result differs from the sequential reference; "
      << "this run is invalid and has been abandoned";
    throw ChecksumMismatch(m.str());
  };

  // Reference result from A (deep: poisoned input, full verification).
  std::uint64_t ref = 0;
  int a_rounds = opt.reps;
  {
    Row r = one_run(*ref_exec, 0, true, false, -1, true, &ref);
    emit(r);
    // The sequential reference is the slowest configuration; only cut its repetitions when they would
    // blow the time budget. Otherwise it gets as many as everyone else (a tighter denominator for speedups).
    if (r.time_s * opt.reps > opt.a_budget_s) a_rounds = std::min(opt.reps, opt.a_reps);
  }

  // Warmup: page-fault populate, branch/cache warm, worker wake. Untimed but verified.
  for (auto& e : execs) {
    for (int i = 0; i < opt.warmup; ++i) {
      Row r = one_run(*e, ref, i == 0, true, i, true, nullptr);
      emit(r);
      if (!r.ok) fail(r);
    }
  }

  // Timed rounds: configurations interleaved in a fresh random order each round so drift in the
  // host is spread across them instead of biasing whichever ran last.
  SplitMix rng{opt.seed ^ std::hash<std::string>{}(w.name + w.params + ci.placement + std::to_string(ci.workers))};
  auto do_round = [&](int rnd) {
    std::vector<size_t> order(execs.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    for (size_t i = order.size(); i > 1; --i) std::swap(order[i - 1], order[rng.next() % i]);
    for (size_t idx : order) {
      Exec& e = *execs[idx];
      if (e.cfg() == Cfg::A && rnd >= a_rounds) continue;
      const bool deep = rnd == 0 || rnd == opt.reps - 1;
      Row r = one_run(e, ref, deep, true, rnd, false, nullptr);
      emit(r);
      if (!r.ok) fail(r);
      cd.units = r.units;
      cd.times[e.cfg()].push_back(r.time_s);
      cd.remote_frac[e.cfg()].push_back(r.remote_frac);
      cd.steal_remote[e.cfg()].push_back(r.d.valid ? static_cast<double>(r.d.steal_remote) : std::nan(""));
      cd.imbalance[e.cfg()].push_back(r.imbalance);
    }
  };
  // Adaptive repetitions: when a configuration's MAD exceeds the threshold after the nominal
  // number of rounds, add blocks of 5 rounds (bounded by max_extra_rounds).
  int target = opt.reps;
  for (int rnd = 0;; ++rnd) {
    if (rnd >= target) {
      bool noisy = false;
      for (auto& [c, t] : cd.times) {
        if (c != Cfg::A && summarize(t, 200).mad_frac() > opt.mad_threshold) noisy = true;
      }
      if (!noisy || target >= opt.reps + opt.max_extra_rounds) break;
      target += 5;
    }
    do_round(rnd);
  }
  return cd;
}

// ---- re-deriving cells from raw.csv ----------------------------------------------------------------

// Rebuilds the per-cell timed data from raw.csv text alone (warmup and reference rows are skipped).
inline std::vector<CellData> cells_from_raw(std::istream& in, size_t nnodes, bool calibrated, const std::string& note) {
  auto split = [](const std::string& l) {
    std::vector<std::string> f;
    std::string cur;
    for (char c : l) { if (c == ',') { f.push_back(cur); cur.clear(); } else cur += c; }
    f.push_back(cur);
    return f;
  };
  auto dbl = [](const std::string& x) { return x.empty() ? std::nan("") : std::strtod(x.c_str(), nullptr); };
  std::string line;
  if (!std::getline(in, line) || line != raw_header()) throw std::runtime_error("raw.csv: unexpected header");
  const size_t cols = split(raw_header()).size();
  // run_cell always starts a cell with one untimed reference row of A (round -1), so that row delimits cells.
  std::vector<CellData> cells;
  bool workers_set = false;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    const auto f = split(line);
    if (f.size() != cols) throw std::runtime_error("raw.csv: wrong column count");
    const auto cfg = parse_cfg(f[3]);
    if (!cfg) throw std::runtime_error("raw.csv: unknown configuration " + f[3]);
    if (f[7] == "1" && f[6] == "-1") {
      CellData c;
      c.tier = f[0]; c.workload = f[1]; c.params = f[2]; c.workers = std::stoul(f[4]); c.placement = f[5];
      c.nnodes = nnodes; c.calibrated = calibrated; c.calib_note = note;
      cells.push_back(std::move(c));
      workers_set = false;
      continue;
    }
    if (cells.empty()) throw std::runtime_error("raw.csv: row before the first cell");
    CellData& c = cells.back();
    if (*cfg != Cfg::A && !workers_set) { c.workers = std::stoul(f[4]); workers_set = true; }
    if (f[7] == "1") continue;  // warmup
    c.units = dbl(f[9]);
    c.times[*cfg].push_back(dbl(f[8]));
    c.remote_frac[*cfg].push_back(dbl(f[21]));
    c.steal_remote[*cfg].push_back(dbl(f[17]));
    c.imbalance[*cfg].push_back(dbl(f[20]));
  }
  return cells;
}

// ---- derived tables -------------------------------------------------------------------------------

inline std::string summary_header() {
  return "tier,workload,params,placement,workers,cfg,n,median_s,ci95_lo_s,ci95_hi_s,mad_pct,p95_s,min_s,"
         "median_throughput,unit_per_s_basis_units,speedup_vs_A,efficiency_vs_A,speedup_vs_B,median_remote_frac,"
         "median_steal_remote,median_imbalance";
}

inline void write_summary(std::ostream& o, const CellData& c) {
  std::map<Cfg, Summary> s;
  for (auto& [cfg, t] : c.times) s[cfg] = summarize(t);
  const bool haveA = s.count(Cfg::A), haveB = s.count(Cfg::B);
  for (auto& [cfg, sm] : s) {
    const double sA = haveA && sm.median > 0 ? s[Cfg::A].median / sm.median : std::nan("");
    const double sB = haveB && sm.median > 0 ? s[Cfg::B].median / sm.median : std::nan("");
    const double w = cfg == Cfg::A ? 1.0 : static_cast<double>(c.workers);
    o << c.tier << ',' << c.workload << ',' << c.params << ',' << c.placement << ',' << c.workers << ',' << name(cfg)
      << ',' << sm.n << ',' << num(sm.median) << ',' << num(sm.ci_lo) << ',' << num(sm.ci_hi) << ','
      << num(100.0 * sm.mad_frac()) << ',' << num(sm.p95) << ',' << num(sm.min) << ','
      << num(sm.median > 0 ? c.units / sm.median : std::nan("")) << ',' << num(c.units) << ',' << num(sA) << ','
      << num(std::isnan(sA) ? sA : sA / w) << ',' << num(sB) << ',' << num(detail::median_or_nan(c.remote_frac.at(cfg)))
      << ',' << num(detail::median_or_nan(c.steal_remote.at(cfg))) << ','
      << num(detail::median_or_nan(c.imbalance.at(cfg))) << '\n';
  }
}

struct Pair { Cfg x, y; const char* what; };
// The attribution ladder: each step changes ONE thing (plan section 2).
inline const std::vector<Pair>& ladder() {
  static const std::vector<Pair> p = {
      {Cfg::B, Cfg::Bp, "per-worker deques + stealing (B->Bp)"},
      {Cfg::Bp, Cfg::C, "pinning (Bp->C)"},
      {Cfg::C, Cfg::D, "topology-aware stealing (C->D)"},
      {Cfg::S, Cfg::C, "stealing vs static partitioning (S->C)"},
  };
  return p;
}

inline std::string comparison_header() {
  return "tier,workload,params,placement,workers,step,x,y,median_x_s,median_y_s,time_reduction_pct,verdict,note";
}

// Verdict text for step x -> y ("y faster" = y took less time).
inline std::string verdict_for(const Pair& p, const CellData& c, double* reduction_pct) {
  *reduction_pct = std::nan("");
  // GUARD: the topology question cannot be answered on one NUMA node.
  if (p.x == Cfg::C && p.y == Cfg::D && c.nnodes < 2) return "not measured (single node)";
  auto ix = c.times.find(p.x), iy = c.times.find(p.y);
  if (ix == c.times.end() || iy == c.times.end()) return "not run";
  const Summary a = summarize(ix->second), b = summarize(iy->second);
  const double slow = std::max(a.median, b.median);
  *reduction_pct = slow > 0 ? 100.0 * (a.median - b.median) / slow : std::nan("");  // + : y faster
  switch (compare_times(a, b)) {
    case Outcome::AFaster: return "x faster";
    case Outcome::BFaster: return "y faster";
    default: return "no measurable difference";
  }
}

inline void write_comparisons(std::ostream& o, const CellData& c) {
  for (const Pair& p : ladder()) {
    double red = 0;
    const std::string v = verdict_for(p, c, &red);
    std::string note;
    if (p.x == Cfg::C && p.y == Cfg::D && c.nnodes >= 2) {
      if (!c.calibrated) note = "UNCALIBRATED: no calibration verdict for this machine";
      else note = c.calib_note;
    }
    auto med = [&](Cfg k) {
      auto it = c.times.find(k);
      return it == c.times.end() ? std::nan("") : summarize(it->second).median;
    };
    const bool blank = v == "not measured (single node)" || v == "not run";
    o << c.tier << ',' << c.workload << ',' << c.params << ',' << c.placement << ',' << c.workers << ',' << p.what << ','
      << name(p.x) << ',' << name(p.y) << ',' << (blank ? "" : num(med(p.x))) << ',' << (blank ? "" : num(med(p.y)))
      << ',' << (blank ? "" : num(red)) << ',' << v << ',' << note << '\n';
  }
}

}  // namespace nb

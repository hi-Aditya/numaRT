// Tests for the benchmark HARNESS (not for performance). A wrong statistic, a scheduler that
// silently skips work, or a table that claims a NUMA result on one node would corrupt every
#include <atomic>
#include <cmath>
#include <sstream>

#include "calibrate.hpp"
#include "harness.hpp"
#include "synth_topology.hpp"
#include "test_harness.hpp"

using namespace nb;

namespace {

const numart::Topology& topo() { return numart::Topology::system(); }
WorkerMap wmap(size_t w) { return make_worker_map(topo(), w, numart::NodeSpread::Compact); }

// A deliberately broken scheduler: silently drops the last chunk of every parallel_for.
class DroppingExec final : public Exec {
 public:
  Cfg cfg() const override { return Cfg::C; }
  size_t workers() const override { return 1; }
  void pfor(size_t b, size_t e, size_t grain, RangeFn f) override {
    const size_t g = std::max<size_t>(1, grain);
    size_t last = b;
    for (size_t lo = b; lo < e; lo += g) last = lo;
    for (size_t lo = b; lo < e; lo += g) {
      if (lo == last && e - b > g) continue;  // lost work
      f(lo, std::min(e, lo + g));
    }
  }
  void spawn(SpawnFn t, int) override { q_.push_back(t); }
  void wait() override {
    bool dropped = false;
    while (!q_.empty()) {
      SpawnFn t = q_.back();
      q_.pop_back();
      if (!dropped && q_.size() == 1) { dropped = true; continue; }  // lost task
      t();
    }
  }

 private:
  std::vector<SpawnFn> q_;
};

std::vector<std::unique_ptr<Exec>> execs_of(std::initializer_list<Cfg> cs, size_t w) {
  std::vector<std::unique_ptr<Exec>> v;
  for (Cfg c : cs) v.push_back(make_exec(c, w));
  return v;
}

RunOptions quick() {
  RunOptions o;
  o.warmup = 1; o.reps = 3; o.a_reps = 2; o.max_extra_rounds = 0;
  return o;
}

Summary S(std::vector<double> v) { return summarize(v); }

}  // namespace

// ---------------------------------------------------------------- statistics

TEST(median_mad_p95_on_known_data) {
  const Summary s = S({1, 2, 3, 4, 100});
  CHECK_EQ(s.median, 3.0);
  CHECK_EQ(s.mad, 1.0);  // |x-3| = 2,1,0,1,97 -> median 1
  CHECK_EQ(s.min, 1.0);
  CHECK_EQ(s.max, 100.0);
  CHECK(std::fabs(s.p95 - 80.8) < 1e-9);  // type-7: 4 + 0.8*(100-4)... index 3.8
  const Summary e = S({5, 5, 5, 5});
  CHECK_EQ(e.mad, 0.0);
  CHECK_EQ(e.ci_lo, 5.0);
  CHECK_EQ(e.ci_hi, 5.0);
  const Summary one = S({7});
  CHECK(one.ci_lo == 7 && one.ci_hi == 7 && one.n == 1);
  CHECK_EQ(S({}).n, size_t{0});
  CHECK_EQ(median_of({4, 1, 3, 2}), 2.5);
}

TEST(bootstrap_ci_brackets_the_median_and_is_deterministic) {
  std::vector<double> x;
  SplitMix r{99};
  for (int i = 0; i < 40; ++i) x.push_back(10.0 + static_cast<double>(r.next() % 1000) / 1000.0);
  const Summary a = summarize(x), b = summarize(x);
  CHECK(a.ci_lo <= a.median && a.median <= a.ci_hi);
  CHECK(a.ci_lo == b.ci_lo && a.ci_hi == b.ci_hi);  // seeded: re-derivable from raw data
  CHECK(a.ci_hi - a.ci_lo < 0.5);                   // n=40 on a range of width 1
  // Tighter data -> tighter interval.
  std::vector<double> y;
  for (int i = 0; i < 40; ++i) y.push_back(10.0 + static_cast<double>(r.next() % 100) / 10000.0);
  const Summary c = summarize(y);
  CHECK(c.ci_hi - c.ci_lo < a.ci_hi - a.ci_lo);
}

TEST(claim_rule_needs_disjoint_cis_and_five_percent) {
  auto flat = [](double v) { return summarize(std::vector<double>(10, v)); };  // zero-variance: CIs are points
  // 4.9% time reduction: CIs disjoint but effect below the bar.
  CHECK(compare_times(flat(95.1), flat(100.0)) == Outcome::NoMeasurableDifference);
  // 5.1%: both conditions hold.
  CHECK(compare_times(flat(94.9), flat(100.0)) == Outcome::AFaster);
  CHECK(compare_times(flat(100.0), flat(94.9)) == Outcome::BFaster);
  // A 20% shift hidden in noise: overlapping CIs -> no claim.
  std::vector<double> a, b;
  SplitMix r{5};
  for (int i = 0; i < 15; ++i) {
    a.push_back(80.0 + static_cast<double>(r.next() % 4000) / 100.0);   // 80..120
    b.push_back(100.0 + static_cast<double>(r.next() % 4000) / 100.0);  // 100..140
  }
  const Summary sa = summarize(a), sb = summarize(b);
  CHECK(!(sa.ci_hi < sb.ci_lo));  // the data really do overlap
  CHECK(compare_times(sa, sb) == Outcome::NoMeasurableDifference);
  CHECK(compare_times(S({}), flat(1.0)) == Outcome::NoMeasurableDifference);
}

// ---------------------------------------------------------------- baseline pool and executors

TEST(baseline_pool_runs_every_task_once_including_children) {
  BaselinePool p(3);
  std::atomic<int> n{0};
  for (int i = 0; i < 500; ++i) {
    p.submit([&] { n.fetch_add(1); p.submit([&] { n.fetch_add(1); }); });
  }
  p.wait();
  CHECK_EQ(n.load(), 1000);
  p.wait();  // idempotent
  BaselinePool q(1);
  std::atomic<int> m{0};
  for (int i = 0; i < 100; ++i) q.submit([&] { m.fetch_add(1); });
  // destructor must drain, not drop
  q.wait();
  CHECK_EQ(m.load(), 100);
}

TEST(every_configuration_covers_the_range_exactly_once) {
  std::vector<Cfg> all = {Cfg::A, Cfg::B, Cfg::Bp, Cfg::C, Cfg::D, Cfg::S};
#if !defined(__SANITIZE_THREAD__)
  // libgomp is not TSan-instrumented, so TSan cannot see OpenMP's own barriers and reports false races;
  // configuration E is therefore exercised in every build except gcc's TSan one.
  if (kHaveOpenMP) all.push_back(Cfg::E);
#endif
  for (Cfg c : all) {
    for (size_t W : {size_t{1}, size_t{3}, size_t{8}}) {
      auto ex = make_exec(c, W);
      const size_t n = 10007;
      std::vector<std::atomic<int>> hit(n);
      auto body = [&](size_t lo, size_t hi) {
        for (size_t i = lo; i < hi; ++i) hit[i].fetch_add(1);
      };
      ex->pfor(0, n, 37, range_ref(body));
      size_t bad = 0;
      for (auto& h : hit) bad += h.load() != 1;
      if (bad) NUMART_FAIL_("cfg " << name(c) << " W=" << W << ": " << bad << " elements not covered exactly once");
    }
  }
}

TEST(runtime_configs_have_the_intended_pinning_and_steal_policy) {
  numart::Topology t = tsupport::synth({tsupport::cores(0, 2), tsupport::cores(2, 2)});
  ExecOptions o;
  o.topology = &t;
  for (auto [c, pin, pol] : {std::tuple{Cfg::Bp, false, numart::StealPolicy::Random}, {Cfg::C, true, numart::StealPolicy::Random},
                             {Cfg::D, true, numart::StealPolicy::TopologyAware}, {Cfg::S, true, numart::StealPolicy::None}}) {
    auto e = make_exec(c, 4, o);
    auto* rt = dynamic_cast<detail::RtExec*>(e.get());
    REQUIRE(rt != nullptr);
    const auto d = rt->runtime().diagnostics();
    CHECK(d.steal == pol);
    for (const auto& w : d.workers) CHECK_EQ(w.pin_requested, pin);
  }
}

TEST(counters_delta_and_imbalance) {
  Counters a, b;
  a.valid = b.valid = true;
  a.executed = 100; b.executed = 40;
  a.per_worker = {60, 40}; b.per_worker = {20, 20};
  const Counters d = a - b;
  CHECK_EQ(d.executed, std::uint64_t{60});
  CHECK_EQ(d.per_worker[0], std::uint64_t{40});
  CHECK(std::fabs(imbalance(d) - (40.0 / 30.0)) < 1e-12);
  CHECK(std::isnan(imbalance(Counters{})));
  Counters inv;
  CHECK(!(a - inv).valid);
}

// ---------------------------------------------------------------- workloads: deterministic and self-checking

TEST(workload_checksums_agree_across_all_configurations) {
  const auto wm = wmap(2);
  std::vector<std::unique_ptr<Workload>> ws;
  ws.emplace_back(new ComputeWork(topo(), 1 << 14, 64, 3));
  ws.emplace_back(new EmptyWork(topo(), 3000, 1));
  ws.emplace_back(new StreamWork(topo(), wm, 1 << 15, 1024, Placement::Owner));
  ws.emplace_back(new RandomWork(topo(), wm, 1 << 14, 256, 8, 4, true, Placement::Single));
  ws.emplace_back(new RandomWork(topo(), wm, 1 << 14, 256, 8, 4, false, Placement::Interleave));
  ws.emplace_back(new IrregularWork(topo(), 2000, 8, CostKind::Pareto, 1, 8, 2, 0));
  ws.emplace_back(new IrregularWork(topo(), 2000, 8, CostKind::Pathological, 1, 0, 2, 100));
  TreeParams tp;
  tp.roots = 40;
  ws.emplace_back(new TreeWork(topo(), tp));
  for (auto& w : ws) {
    auto ref = make_exec(Cfg::A, 1);
    w->prepare(true);
    w->run(*ref);
    const std::uint64_t want = w->checksum();
    const double units = w->units();
    CHECK(want != 0);
    for (Cfg c : {Cfg::B, Cfg::Bp, Cfg::C, Cfg::D, Cfg::S}) {
      auto ex = make_exec(c, 4);  // oversubscribed on a 2-cpu box
      w->prepare(true);
      w->run(*ex);
      if (w->checksum() != want) NUMART_FAIL_(w->name << " cfg " << name(c) << ": checksum differs from sequential");
      if (w->name != "empty" && w->name != "tree" && w->units() != units) NUMART_FAIL_(w->name << ": units changed");
    }
  }
}

TEST(tree_size_is_schedule_independent_and_nontrivial) {
  TreeParams p;
  p.roots = 200;
  TreeWork w(topo(), p);
  std::uint64_t nodes = 0;
  for (Cfg c : {Cfg::A, Cfg::C, Cfg::B}) {
    auto ex = make_exec(c, 3);
    w.prepare(false);
    w.run(*ex);
    if (nodes == 0) nodes = w.tally.chunks();
    CHECK_EQ(w.tally.chunks(), nodes);
  }
  CHECK(nodes > 200);
  // Different seed -> different tree (the checksum depends on the structure, not a constant).
  TreeParams q = p;
  q.seed = 43;
  TreeWork w2(topo(), q);
  auto a = make_exec(Cfg::A, 1);
  w2.prepare(false);
  w2.run(*a);
  CHECK(w2.checksum() != 0 && (w2.tally.chunks() != nodes || w2.checksum() != w.checksum()));
}

TEST(irregular_costs_have_the_documented_shape) {
  IrregularWork path(topo(), 10000, 8, CostKind::Pathological, 1, 0, 1, 400);
  std::uint64_t head = 0, total = 0;
  for (size_t i = 0; i < 10000; ++i) { total += path.cost(i); if (i < 500) head += path.cost(i); }
  CHECK(static_cast<double>(head) / static_cast<double>(total) > 0.9);  // ~95% of the cost in the first 5%
  IrregularWork par(topo(), 100000, 8, CostKind::Pareto, 1, 10, 1, 0);
  std::uint64_t mx = 0, ge2 = 0;
  for (size_t i = 0; i < 100000; ++i) { const auto c = par.cost(i); mx = std::max(mx, c); ge2 += c >= 2; }
  CHECK(mx >= 256);                              // a heavy tail exists
  CHECK(ge2 > 40000 && ge2 < 60000);             // P(k>=1) = 1/2
  CHECK_EQ(par.cost(1234), par.cost(1234));      // deterministic per index
}

// ---------------------------------------------------------------- arrays, placement, locality tally

TEST(segarray_covers_every_element_and_reports_measured_placement) {
  // One worker per core, so on a multi-node machine the workers (hence segments) span the nodes.
  const auto wm = wmap(std::max<size_t>(2, topo().physical_core_count()));
  for (Placement p : {Placement::Owner, Placement::Single, Placement::Interleave, Placement::FirstTouch}) {
    SegArray<std::uint64_t> a(100003, p, wm);  // not a multiple of anything
    a.init([](size_t i) { return i * 3 + 1; });
    size_t bad = 0;
    for (size_t i = 0; i < a.size(); ++i) bad += a.at(i) != i * 3 + 1;
    CHECK_EQ(bad, size_t{0});
    // each() partitions an arbitrary range exactly.
    size_t covered = 0, expect_first = 777;
    a.each(777, 90001, [&](std::uint64_t* ptr, size_t first, size_t len) {
      CHECK_EQ(first, expect_first);
      CHECK_EQ(*ptr, first * 3 + 1);
      expect_first += len;
      covered += len;
    });
    CHECK_EQ(covered, size_t{90001 - 777});
    CHECK(a.placement_ok_fraction() >= 0.99);
    CHECK_EQ(a.locality_defined(), p != Placement::Interleave);
    const auto s0 = a.sample_nodes(), s1 = a.sample_nodes();
    CHECK(SegArray<std::uint64_t>::drift(s0, s1) == 0.0);
  }
  CHECK_THROWS((SegArray<double>(0, Placement::Single, wm)), std::invalid_argument);
}

TEST(tally_counts_remote_only_when_home_differs_from_the_executing_node) {
  // Fake topology: the cpu we pin to is on node 1.
  const int cpu = topo().cpus.front().id;
  numart::Topology t = tsupport::synth({tsupport::cores(100, 1), tsupport::cores(cpu, 1)});
  Tally tl(t);
  cpu_set_t s;
  CPU_ZERO(&s);
  CPU_SET(cpu, &s);
  if (sched_setaffinity(0, sizeof s, &s) != 0) SKIP("cannot pin the test thread");
  tl.done(5, 10, 0);
  tl.done(7, 30, 1);   // data on node 1 -> local
  tl.done(1, 60, -1);
  CHECK_EQ(tl.sum(), std::uint64_t{13});
  CHECK_EQ(tl.chunks(), std::uint64_t{3});
  CHECK_EQ(tl.elems(), std::uint64_t{100});
  CHECK(std::fabs(tl.remote_fraction() - 10.0 / 40.0) < 1e-12);
  tl.reset();
  CHECK(std::isnan(tl.remote_fraction()));
  CHECK_EQ(tl.sum(), std::uint64_t{0});
}

// ---------------------------------------------------------------- the runner and its guards

TEST(a_scheduler_that_drops_work_is_caught_and_the_run_abandoned) {
  ComputeWork w(topo(), 1 << 12, 64, 2);
  std::vector<std::unique_ptr<Exec>> ex = execs_of({Cfg::A}, 1);
  ex.push_back(std::make_unique<DroppingExec>());
  std::ostringstream raw;
  bool caught = false;
  try {
    run_cell(w, ex, CellInfo{}, quick(), &raw);
  } catch (const ChecksumMismatch& e) {
    caught = std::string(e.what()).find("CHECKSUM MISMATCH") != std::string::npos;
  }
  CHECK(caught);
  CHECK(raw.str().find(",0,") != std::string::npos);  // the failing row was still written
}

TEST(poisoned_output_catches_a_scheduler_that_skips_stream_chunks) {
  const auto wm = wmap(1);
  StreamWork w(topo(), wm, 1 << 14, 1024, Placement::Single);
  std::vector<std::unique_ptr<Exec>> ex = execs_of({Cfg::A}, 1);
  ex.push_back(std::make_unique<DroppingExec>());
  bool caught = false;
  try {
    run_cell(w, ex, CellInfo{}, quick(), nullptr);
  } catch (const ChecksumMismatch&) {
    caught = true;
  }
  CHECK(caught);
}

TEST(spawn_workloads_catch_lost_tasks_too) {
  TreeParams p;
  p.roots = 30;
  TreeWork w(topo(), p);
  std::vector<std::unique_ptr<Exec>> ex = execs_of({Cfg::A}, 1);
  ex.push_back(std::make_unique<DroppingExec>());
  bool caught = false;
  try {
    run_cell(w, ex, CellInfo{}, quick(), nullptr);
  } catch (const ChecksumMismatch&) {
    caught = true;
  }
  CHECK(caught);
}

TEST(reference_configuration_is_mandatory) {
  ComputeWork w(topo(), 1 << 10, 64, 1);
  auto ex = execs_of({Cfg::C}, 1);
  CHECK_THROWS(run_cell(w, ex, CellInfo{}, quick(), nullptr), std::invalid_argument);
}

TEST(run_cell_produces_the_expected_rows_and_summaries) {
  ComputeWork w(topo(), 1 << 14, 256, 2);
  auto ex = execs_of({Cfg::A, Cfg::B, Cfg::C, Cfg::D}, 2);
  std::ostringstream raw, sum, cmp;
  CellInfo ci;
  ci.workers = 2;
  const CellData cd = run_cell(w, ex, ci, quick(), &raw);
  CHECK_EQ(cd.times.at(Cfg::A).size(), size_t{3});
  CHECK_EQ(cd.times.at(Cfg::D).size(), size_t{3});  // reps
  CHECK_EQ(cd.times.count(Cfg::S), size_t{0});
  // rows: 1 reference + warmup(1) per cfg (4) + timed 4*3
  size_t lines = 0;
  for (char ch : raw.str()) lines += ch == '\n';
  CHECK_EQ(lines, size_t{1 + 4 + 12});
  write_summary(sum, cd);
  write_comparisons(cmp, cd);
  CHECK(sum.str().find(",D,3,") != std::string::npos);
  size_t rows = 0;
  for (char ch : cmp.str()) rows += ch == '\n';
  CHECK_EQ(rows, ladder().size());
}

TEST(slow_reference_gets_fewer_rounds_only_when_over_budget) {
  ComputeWork w(topo(), 1 << 14, 256, 2);
  RunOptions o = quick();
  o.reps = 4;
  o.a_reps = 2;
  {
    auto ex = execs_of({Cfg::A, Cfg::C}, 2);
    o.a_budget_s = 1e9;  // never over budget
    CHECK_EQ(run_cell(w, ex, CellInfo{}, o, nullptr).times.at(Cfg::A).size(), size_t{4});
  }
  {
    auto ex = execs_of({Cfg::A, Cfg::C}, 2);
    o.a_budget_s = 0.0;  // always over budget
    const CellData cd = run_cell(w, ex, CellInfo{}, o, nullptr);
    CHECK_EQ(cd.times.at(Cfg::A).size(), size_t{2});
    CHECK_EQ(cd.times.at(Cfg::C).size(), size_t{4});
  }
}

TEST(spawnfn_is_allocation_free_and_copyable) {
  int hits = 0;
  std::uint64_t big[4] = {1, 2, 3, 4};
  auto f = [&hits, big] { hits += static_cast<int>(big[3]); };  // 40 bytes of captures
  static_assert(sizeof(f) <= SpawnFn::kCapacity);
  SpawnFn a(f), b = a;
  CHECK(static_cast<bool>(a) && !static_cast<bool>(SpawnFn{}));
  a();
  b();
  CHECK_EQ(hits, 8);
}

TEST(single_node_never_yields_a_topology_comparison) {
  ComputeWork w(topo(), 1 << 14, 256, 2);
  auto ex = execs_of({Cfg::A, Cfg::C, Cfg::D}, 2);
  CellInfo ci;
  ci.workers = 2;
  ci.nnodes = 1;
  CellData cd = run_cell(w, ex, ci, quick(), nullptr);
  double red = 0;
  CHECK_EQ(verdict_for(Pair{Cfg::C, Cfg::D, ""}, cd, &red), std::string("not measured (single node)"));
  CHECK(std::isnan(red));
  std::ostringstream cmp;
  write_comparisons(cmp, cd);
  CHECK(cmp.str().find("not measured (single node)") != std::string::npos);
  // The same data on a 2-node machine IS compared (the verdict is then whatever the numbers say).
  cd.nnodes = 2;
  const std::string v = verdict_for(Pair{Cfg::C, Cfg::D, ""}, cd, &red);
  CHECK(v != "not measured (single node)");
  CHECK(!std::isnan(red));
  std::ostringstream cmp2;
  write_comparisons(cmp2, cd);
  CHECK(cmp2.str().find("UNCALIBRATED") != std::string::npos);
}

TEST(verdict_follows_the_claim_rule) {
  CellData cd;
  cd.nnodes = 2;
  cd.times[Cfg::C] = std::vector<double>(10, 100.0);
  cd.times[Cfg::D] = std::vector<double>(10, 94.0);
  double red = 0;
  CHECK_EQ(verdict_for(Pair{Cfg::C, Cfg::D, ""}, cd, &red), std::string("y faster"));
  CHECK(std::fabs(red - 6.0) < 1e-9);
  cd.times[Cfg::D] = std::vector<double>(10, 97.0);
  CHECK_EQ(verdict_for(Pair{Cfg::C, Cfg::D, ""}, cd, &red), std::string("no measurable difference"));
  cd.times.erase(Cfg::D);
  CHECK_EQ(verdict_for(Pair{Cfg::C, Cfg::D, ""}, cd, &red), std::string("not run"));
}

TEST(summary_arithmetic_speedup_efficiency_throughput) {
  CellData cd;
  cd.tier = "T0"; cd.workload = "w"; cd.params = "p=1"; cd.placement = "n/a"; cd.workers = 4; cd.units = 1000;
  cd.times[Cfg::A] = std::vector<double>(5, 8.0);
  cd.times[Cfg::B] = std::vector<double>(5, 4.0);
  cd.times[Cfg::C] = std::vector<double>(5, 2.0);
  for (Cfg c : {Cfg::A, Cfg::B, Cfg::C}) { cd.remote_frac[c] = {std::nan("")}; cd.steal_remote[c] = {std::nan("")}; cd.imbalance[c] = {std::nan("")}; }
  std::ostringstream o;
  write_summary(o, cd);
  std::istringstream in(o.str());
  std::string line;
  std::map<std::string, std::vector<std::string>> rows;
  while (std::getline(in, line)) {
    std::vector<std::string> f;
    std::stringstream ss(line);
    std::string x;
    while (std::getline(ss, x, ',')) f.push_back(x);
    rows[f[5]] = f;  // column 5 = cfg
  }
  auto col = [&](const char* cfg, size_t i) { return std::stod(rows.at(cfg).at(i)); };
  // columns: 7 median_s, 13 median_throughput, 15 speedup_vs_A, 16 efficiency_vs_A, 17 speedup_vs_B
  CHECK_EQ(col("C", 7), 2.0);
  CHECK_EQ(col("C", 13), 500.0);          // units / median
  CHECK_EQ(col("C", 15), 4.0);            // 8 / 2
  CHECK_EQ(col("C", 16), 1.0);            // 4 / 4 workers
  CHECK_EQ(col("B", 16), 0.5);            // 2 / 4 workers
  CHECK_EQ(col("C", 17), 2.0);            // 4 / 2
  CHECK_EQ(col("A", 15), 1.0);
  CHECK_EQ(col("A", 16), 1.0);
}

TEST(csv_rendering_handles_nan_and_missing_counters) {
  Row r;
  r.tier = "T0"; r.workload = "w"; r.params = "a=1"; r.placement = "n/a"; r.unit = "u";
  r.time_s = 0.5; r.units = 10; r.throughput = 20;
  const std::string l = raw_line(r);
  CHECK(l.find("nan") == std::string::npos);
  size_t commas = 0, hcommas = 0;
  for (char c : l) commas += c == ',';
  for (char c : raw_header()) hcommas += c == ',';
  CHECK_EQ(commas, hcommas);  // always the same number of columns
  r.d.valid = true;
  r.d.executed = 5;
  size_t c2 = 0;
  for (char c : raw_line(r)) c2 += c == ',';
  CHECK_EQ(c2, hcommas);
  CHECK_EQ(num(std::nan("")), std::string());
}

// ---------------------------------------------------------------- calibration and first touch

TEST(calibration_runs_checks_itself_and_labels_a_single_node) {
  std::ostringstream csv;
  const CalibResult r = calibrate(topo(), 4, 2, "T0", &csv);
  REQUIRE(!r.nodes.empty());
  for (size_t s = 0; s < r.nodes.size(); ++s)
    for (size_t d = 0; d < r.nodes.size(); ++d) {
      CHECK(r.bw_gbs[s][d] > 0.01);
      CHECK(r.lat_ns[s][d] > 0.1 && r.lat_ns[s][d] < 100000);
    }
  CHECK(csv.str().find("bandwidth") != std::string::npos && csv.str().find("latency") != std::string::npos);
  if (r.single_node) {
    CHECK(r.banner.find("SINGLE NODE") != std::string::npos);
    CHECK(!r.asymmetric);
  } else {
    CHECK(r.banner.find("ASYMMETRY") != std::string::npos);
  }
}

TEST(calibration_detects_corrupted_data_and_broken_chase_inputs) {
  numart::NumaBuffer b = numart::NumaBuffer::allocate(1 << 20);
  auto* p = static_cast<std::uint64_t*>(b.data());
  const size_t n = (1 << 20) / 8;
  for (size_t i = 0; i < n; ++i) p[i] = i;
  const std::vector<int> cpus = {topo().cpus.front().id};
  CHECK(detail::measure_bw_gbs(cpus, b, n) > 0);  // intact data passes
  p[n / 2] += 1;                                   // one corrupted word
  CHECK_THROWS(detail::measure_bw_gbs(cpus, b, n), std::runtime_error);
}

TEST(pointer_chase_verifies_that_it_walked_one_full_cycle) {
  const size_t lines = 4096;
  numart::NumaBuffer b = numart::NumaBuffer::allocate(lines * 64);
  const int cpu = topo().cpus.front().id;
  const double ns = detail::measure_latency_ns(cpu, b, lines, 5);
  CHECK(ns > 0.1 && ns < 100000);
  // Replace the single cycle with 3-cycles (line 4095 joins line 0). 4096 hops from any start end on a
  // different line than they began (4096 mod 3 = 1; from line 4095: 4095 hops = 0 mod 3, ends on line 0).
  CHECK_THROWS(detail::measure_latency_ns(cpu, b, lines, 5, [](std::uint64_t* a, size_t n) {
    for (size_t i = 0; i + 1 < n; ++i) a[i * 8] = ((i / 3) * 3 + (i % 3 + 1) % 3) * 8;
    a[(n - 1) * 8] = 0;
  }), std::runtime_error);
}

TEST(tables_rederived_from_raw_csv_alone_equal_the_ones_written_during_the_run) {
  std::ostringstream raw, sum1, cmp1;
  raw << raw_header() << '\n';
  sum1 << summary_header() << '\n';
  cmp1 << comparison_header() << '\n';
  for (unsigned workers : {1u, 2u}) {
    ComputeWork w(topo(), 1 << 12, 64, 2);
    auto ex = execs_of({Cfg::A, Cfg::B, Cfg::D}, workers);
    CellInfo ci;
    ci.workers = workers;
    CellData cd = run_cell(w, ex, ci, quick(), &raw);
    write_summary(sum1, cd);
    write_comparisons(cmp1, cd);
  }
  std::istringstream in(raw.str());
  const auto cells = cells_from_raw(in, 1, false, "");
  CHECK_EQ(cells.size(), size_t{2});
  std::ostringstream sum2, cmp2;
  sum2 << summary_header() << '\n';
  cmp2 << comparison_header() << '\n';
  for (const auto& c : cells) { write_summary(sum2, c); write_comparisons(cmp2, c); }
  CHECK(sum1.str() == sum2.str());
  CHECK(cmp1.str() == cmp2.str());
  std::istringstream bad("not,a,header\n");
  bool threw = false;
  try { cells_from_raw(bad, 1, false, ""); } catch (const std::runtime_error&) { threw = true; }
  CHECK(threw);
}

TEST(adaptive_rounds_extend_for_noisy_cells_and_stay_bounded) {
  struct Noisy final : Workload {
    explicit Noisy(const numart::Topology& t) : Workload(t) { name = "noisy"; params = "x=1"; }
    double units() const override { return 1; }
    void run(Exec&) override { std::this_thread::sleep_for(std::chrono::milliseconds(1 + mix(static_cast<std::uint64_t>(n_++) * 7919) % 6)); tally.done(7, 1, -1); }
    int n_ = 0;
  };
  for (int extra : {0, 10}) {
    Noisy w(topo());
    auto ex = execs_of({Cfg::A, Cfg::B}, 1);
    RunOptions o = quick();
    o.max_extra_rounds = extra;
    const CellData cd = run_cell(w, ex, CellInfo{}, o, nullptr);
    // nominal 3 rounds; durations are pseudo-random 1..6 ms so the MAD far exceeds 3 %: blocks of 5 are added up to the cap
    CHECK_EQ(cd.times.at(Cfg::B).size(), static_cast<size_t>(extra == 0 ? 3 : 13));
  }
}

TEST(asymmetry_needs_agreement_or_a_large_effect) {
  CHECK(certify_asymmetry(1.8, 1.7, 1.05));
  CHECK(certify_asymmetry(1.8, 1.7, kMaxCalibSpread));        // boundary, inclusive
  CHECK(!certify_asymmetry(1.55, 1.38, 1.88));
  CHECK(!certify_asymmetry(1.8, 1.7, kMaxCalibSpread + 0.01));
  CHECK(!certify_asymmetry(1.0, 1.0, 1.0));
  CHECK(classify_asymmetry(1.8, 1.7));    // real NUMA: both metrics agree
  CHECK(classify_asymmetry(1.10, 1.10));  // boundary, inclusive
  CHECK(!classify_asymmetry(1.14, 1.02));
  CHECK(!classify_asymmetry(1.02, 1.14));
  CHECK(!classify_asymmetry(1.09, 1.4));
  CHECK(classify_asymmetry(1.6, 1.0));    // a large effect in one metric is enough
  CHECK(classify_asymmetry(1.0, 1.5));
  CHECK(!classify_asymmetry(std::nan(""), std::nan("")));
  CHECK(!classify_asymmetry(std::nan(""), 1.2));
  CHECK(classify_asymmetry(std::nan(""), 2.0));
}

TEST(firsttouch_check_places_on_the_initialising_nodes_with_a_control) {
  const auto r = firsttouch_check(topo(), 2, 8);
  CHECK(r.on_intended >= 0.99);
  CHECK(r.control_on_node0 >= 0.99);
  CHECK(r.pages > 0);
}

int main(int argc, char** argv) { return numart_test::run(argc, argv); }

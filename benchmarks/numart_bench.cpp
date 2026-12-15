// numart_bench: the benchmark driver.
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <sstream>

#include "calibrate.hpp"
#include "harness.hpp"

using namespace nb;

namespace {

struct Opts {
  std::string cmd, out = "numart_results", tier, scale = "small";
  std::vector<std::string> workloads = {"compute", "empty", "stream", "random", "irregular", "tree"};
  std::vector<Cfg> cfgs = {Cfg::A, Cfg::B, Cfg::Bp, Cfg::C, Cfg::D, Cfg::S};
  std::vector<Placement> placements;
  std::vector<size_t> threads;
  int reps = -1, warmup = -1;
  size_t calib_mib = 0, stream_mib = 0, table_mib = 0;
  std::uint64_t seed = 1;
  bool force_placements = false;
  numart::NodeSpread spread = numart::NodeSpread::Compact;
};

std::vector<std::string> split(const std::string& s) {
  std::vector<std::string> v;
  std::stringstream ss(s);
  std::string t;
  while (std::getline(ss, t, ',')) if (!t.empty()) v.push_back(t);
  return v;
}

[[noreturn]] void die(const std::string& m, int code = 2) {
  std::cerr << "numart_bench: " << m << "\n";
  std::exit(code);
}

Opts parse(int argc, char** argv) {
  Opts o;
  if (argc < 2) die("usage: numart_bench <calibrate|firsttouch|run|selftest> [options]");
  o.cmd = argv[1];
  for (int i = 2; i < argc; ++i) {
    const std::string a = argv[i];
    auto val = [&]() -> std::string { if (i + 1 >= argc) die("missing value for " + a); return argv[++i]; };
    if (a == "--out") o.out = val();
    else if (a == "--tier") o.tier = val();
    else if (a == "--scale") o.scale = val();
    else if (a == "--reps") o.reps = std::stoi(val());
    else if (a == "--warmup") o.warmup = std::stoi(val());
    else if (a == "--seed") o.seed = std::stoull(val());
    else if (a == "--calib-mib") o.calib_mib = std::stoul(val());
    else if (a == "--stream-mib") o.stream_mib = std::stoul(val());
    else if (a == "--table-mib") o.table_mib = std::stoul(val());
    else if (a == "--force-placements") o.force_placements = true;
    else if (a == "--spread") {
      const std::string v = val();
      if (v == "compact") o.spread = numart::NodeSpread::Compact;
      else if (v == "balanced") o.spread = numart::NodeSpread::Balanced;
      else die("--spread must be compact|balanced");
    }
    else if (a == "--workloads") o.workloads = split(val());
    else if (a == "--threads") { o.threads.clear(); for (auto& s : split(val())) o.threads.push_back(std::stoul(s)); }
    else if (a == "--configs") {
      o.cfgs.clear();
      for (auto& s : split(val())) { auto c = parse_cfg(s); if (!c) die("unknown configuration " + s); o.cfgs.push_back(*c); }
    } else if (a == "--placements") {
      o.placements.clear();
      for (auto& s : split(val())) { Placement p; if (!parse_placement(s, p)) die("unknown placement " + s); o.placements.push_back(p); }
    } else die("unknown option " + a);
  }
  if (o.scale != "tiny" && o.scale != "small" && o.scale != "full") die("--scale must be tiny|small|full");
  return o;
}

struct Sizes {
  size_t compute_n, rounds, empty_n, stream_n, table_n, tasks, reads, irr_n, irr_base, tree_roots, calib_mib;
  std::vector<size_t> grains;
};

size_t llc_bytes() {
  size_t best = 0;
  for (int i = 0; i < 8; ++i) {
    std::ifstream f("/sys/devices/system/cpu/cpu0/cache/index" + std::to_string(i) + "/size");
    std::string s;
    if (!(f >> s) || s.empty()) continue;
    size_t v = std::stoul(s);
    const char u = s.back();
    if (u == 'K') v <<= 10; else if (u == 'M') v <<= 20; else if (u == 'G') v <<= 30;
    best = std::max(best, v);
  }
  return best;
}

size_t mem_available_bytes() {
  std::ifstream f("/proc/meminfo");
  std::string k, unit;
  size_t v;
  while (f >> k >> v >> unit) if (k == "MemAvailable:") return v << 10;
  return 0;
}

Sizes sizes_for(const Opts& o) {
  Sizes s{};
  if (o.scale == "tiny") {
    s = {1u << 16, 4, 1u << 12, 1u << 16, 1u << 16, 1u << 10, 8, 1u << 12, 2, 64, 8, {64, 4096}};
  } else if (o.scale == "small") {
    s = {1u << 22, 16, 1u << 18, 1u << 24, 1u << 24, 1u << 18, 32, 1u << 20, 4, 4000, 64, {64, 256, 1024, 4096, 16384, 65536}};
  } else {
    s = {size_t{1} << 26, 16, 1u << 22, size_t{1} << 27, size_t{1} << 28, 1u << 20, 64, size_t{1} << 22, 8, 20000, 256,
         {64, 256, 1024, 4096, 16384, 65536}};
  }
  if (o.scale == "full") {
    // Evidence-grade sizing: every array/table >= 4x the largest cache the machine reports (and >= the
    // defaults above), but never more than ~40 % of available memory in total. If memory forces it below
    const size_t llc = llc_bytes(), avail = mem_available_bytes();
    auto fit = [&](size_t want_bytes, size_t arrays) {
      size_t bytes = std::max(want_bytes, 4 * llc);
      if (avail) bytes = std::min(bytes, static_cast<size_t>(0.4 * static_cast<double>(avail)) / arrays);
      return bytes / 8 / 4096 * 4096;  // whole pages of 8-byte elements
    };
    s.stream_n = fit(8 * s.stream_n, 3);
    s.table_n = fit(8 * s.table_n, 1);
  }
  if (o.stream_mib) s.stream_n = (o.stream_mib << 20) / 8;
  if (o.table_mib) s.table_n = (o.table_mib << 20) / 8;
  if (o.calib_mib) s.calib_mib = o.calib_mib;
  return s;
}

std::string slurp1(const char* path) {
  std::ifstream f(path);
  std::string s;
  std::getline(f, s);
  return s;
}

size_t nodes_with_cpus(const numart::Topology& t) {
  size_t n = 0;
  for (const auto& nd : t.nodes) n += !nd.cpus.empty();
  return n;
}

// Resolve and enforce the tier tag (honesty guard 3).
std::string resolve_tier(const Opts& o, size_t nnodes) {
  if (nnodes < 2) {
    if (o.tier.empty() || o.tier == "T0") return "T0";
    die("tier " + o.tier + " was requested but this machine has a single NUMA node (only T0 is possible)");
  }
  if (o.cmd == "selftest" && o.tier.empty()) return "T1";  // functional check only, never a result
  if (o.tier.empty()) die("this machine has " + std::to_string(nnodes) + " NUMA nodes: pass --tier T1 (emulated/VM, functional only) or T2 (real hardware)");
  if (o.tier == "T0") die("tier T0 means single node, but this machine has " + std::to_string(nnodes) + " nodes");
  if (o.tier != "T1" && o.tier != "T2") die("--tier must be T0, T1 or T2");
  return o.tier;
}

void mkdirs(const std::string& d) {
  std::string cur;
  for (size_t i = 0; i <= d.size(); ++i) {
    if (i == d.size() || d[i] == '/') {
      cur = d.substr(0, i);
      if (!cur.empty()) ::mkdir(cur.c_str(), 0755);
    }
  }
}

std::vector<size_t> default_sweep(const numart::Topology& topo) {
  numart::Config c;
  c.workers = 0;
  c.respect_cgroup_limit = false;
  const auto plan = numart::plan_placement(topo, c);
  const size_t total = plan.size();
  std::map<int, size_t> per_node;
  for (const auto& w : plan) ++per_node[w.node];
  size_t cpn = 1;
  for (auto& [n, k] : per_node) cpn = std::max(cpn, k);
  std::set<size_t> s;
  for (size_t w = 1; w <= cpn; w *= 2) s.insert(w);
  s.insert(cpn);
  for (size_t w = 2 * cpn; w < total; w += cpn) s.insert(w);  // crossing the node boundary
  s.insert(total);
  return {s.begin(), s.end()};
}

struct CellSpec {
  std::string workload;
  size_t workers;
  Placement placement = Placement::Single;
  bool uses_placement = false;
  double size_bytes = 0;
  std::function<std::unique_ptr<Workload>(const numart::Topology&, const WorkerMap&)> make;
};

std::vector<CellSpec> plan_cells(const Opts& o, const Sizes& z, const std::vector<size_t>& sweep,
                                 const std::vector<Placement>& placements, size_t nnodes) {
  std::vector<CellSpec> cells;
  auto want = [&](const char* n) { return std::find(o.workloads.begin(), o.workloads.end(), n) != o.workloads.end(); };
  const size_t total = sweep.back();
  for (size_t W : sweep) {
    if (want("compute")) {
      for (size_t g : z.grains) {
        // grain sweep at the full machine; thread sweep at one mid grain (overhead curve vs strong scaling)
        if (W != total && g != 4096) continue;
        cells.push_back({"compute", W, Placement::Single, false, 0, [=](const numart::Topology& t, const WorkerMap&) {
          return std::unique_ptr<Workload>(new ComputeWork(t, z.compute_n, g, static_cast<unsigned>(z.rounds)));
        }});
      }
    }
    if (want("empty")) {
      cells.push_back({"empty", W, Placement::Single, false, 0, [=](const numart::Topology& t, const WorkerMap&) {
        return std::unique_ptr<Workload>(new EmptyWork(t, z.empty_n, 1));
      }});
    }
    for (Placement p : placements) {
      if (want("stream")) {
        cells.push_back({"stream", W, p, true, 8.0 * static_cast<double>(z.stream_n), [=](const numart::Topology& t, const WorkerMap& wm) {
          return std::unique_ptr<Workload>(new StreamWork(t, wm, z.stream_n, 1u << 16, p));
        }});
      }
      if (want("random")) {
        for (bool affine : {true, false}) {
          cells.push_back({affine ? "random_affine" : "random_uniform", W, p, true, 8.0 * static_cast<double>(z.table_n),
                           [=](const numart::Topology& t, const WorkerMap& wm) {
            return std::unique_ptr<Workload>(new RandomWork(t, wm, z.table_n, z.tasks, static_cast<unsigned>(z.reads), 16, affine, p));
          }});
        }
      }
    }
    if (want("irregular")) {
      cells.push_back({"irregular_pareto", W, Placement::Single, false, 0, [=](const numart::Topology& t, const WorkerMap&) {
        return std::unique_ptr<Workload>(new IrregularWork(t, z.irr_n, 16, CostKind::Pareto, 1, 10, static_cast<unsigned>(z.irr_base), 0));
      }});
      cells.push_back({"irregular_pathological", W, Placement::Single, false, 0, [=](const numart::Topology& t, const WorkerMap&) {
        return std::unique_ptr<Workload>(new IrregularWork(t, z.irr_n, 16, CostKind::Pathological, 1, 0, static_cast<unsigned>(z.irr_base), 400));
      }});
    }
    if (want("tree")) {
      for (int seed_node : (nnodes >= 2 ? std::vector<int>{-1, 0} : std::vector<int>{-1})) {
        cells.push_back({"tree", W, Placement::Single, false, 0, [=](const numart::Topology& t, const WorkerMap&) {
          TreeParams p;
          p.roots = z.tree_roots;
          p.seed_node = seed_node;
          return std::unique_ptr<Workload>(new TreeWork(t, p));
        }});
      }
    }
  }
  return cells;
}

std::string strip_placement(std::string p) {
  const auto k = p.find(";placement=");
  return k == std::string::npos ? p : p.substr(0, k);
}

// Placement comparisons across cells (owner vs single vs interleave), only on >= 2 nodes.
void write_placement_comparisons(std::ostream& o, const std::vector<CellData>& cells, size_t nnodes) {
  o << "tier,workload,params,workers,cfg,x_placement,y_placement,median_x_s,median_y_s,time_reduction_pct,verdict\n";
  if (nnodes < 2) {
    o << "# NOT MEASURED: placement comparisons need >= 2 NUMA nodes; this machine has one\n";
    return;
  }
  std::map<std::string, std::map<std::string, const CellData*>> g;  // group key -> placement -> cell
  for (const auto& c : cells) {
    if (c.placement == "n/a") continue;
    g[c.workload + "|" + strip_placement(c.params) + "|" + std::to_string(c.workers)][c.placement] = &c;
  }
  const std::pair<const char*, const char*> pairs[] = {{"owner", "single"}, {"owner", "interleave"}, {"interleave", "single"}};
  for (auto& [key, by] : g) {
    for (auto [px, py] : pairs) {
      if (!by.count(px) || !by.count(py)) continue;
      const CellData &x = *by[px], &y = *by[py];
      for (auto& [cfg, tx] : x.times) {
        auto it = y.times.find(cfg);
        if (it == y.times.end()) continue;
        const Summary a = summarize(tx), b = summarize(it->second);
        const double slow = std::max(a.median, b.median);
        const double red = slow > 0 ? 100.0 * (a.median - b.median) / slow : std::nan("");
        const std::string v = compare_times(a, b) == Outcome::AFaster ? "x faster"
                              : compare_times(a, b) == Outcome::BFaster ? "y faster" : "no measurable difference";
        o << x.tier << ',' << x.workload << ',' << strip_placement(x.params) << ',' << x.workers << ',' << name(cfg) << ','
          << px << ',' << py << ',' << num(a.median) << ',' << num(b.median) << ',' << num(red) << ',' << v << '\n';
      }
    }
  }
}

void write_meta(const std::string& dir, const Opts& o, const std::string& tier, const numart::Topology& topo,
                size_t nnodes, const Sizes& z, const std::string& calib_banner, const std::vector<std::string>& notes) {
  std::ofstream m(dir + "/meta.txt");
  utsname u{};
  uname(&u);
  m << "tier: " << tier << "\n";
  if (nnodes < 2) m << "BANNER: OVERHEAD/SCALING ONLY (single NUMA node): no locality or placement conclusion is possible\n";
  if (tier == "T1") m << "BANNER: T1 = emulated/virtual multi-node: functional validation only, timings carry NO locality evidence\n";
  m << "calibration: " << (calib_banner.empty() ? "NOT AVAILABLE" : calib_banner) << "\n";
  m << "host: " << u.nodename << "\nkernel: " << u.release << "\n";
  m << "cpus_permitted: " << topo.cpus.size() << "\nnuma_nodes_with_cpus: " << nnodes << "\n";
  m << "numa_balancing: " << slurp1("/proc/sys/kernel/numa_balancing") << "\n";
  m << "thp: " << slurp1("/sys/kernel/mm/transparent_hugepage/enabled") << "\n";
  m << "llc_bytes_reported: " << llc_bytes() << " (not trusted alone on VMs)\n";
  m << "scale: " << o.scale << "\nseed: " << o.seed << "\n";
  m << "stream_array_bytes: " << 8 * z.stream_n << "\nrandom_table_bytes: " << 8 * z.table_n << "\n";
  m << "worker_spread: " << (o.spread == numart::NodeSpread::Compact ? "compact" : "balanced") << "\n";
  m << "openmp_compiled: " << (kHaveOpenMP ? "yes" : "no") << "\n";
  const std::string nb = slurp1("/proc/sys/kernel/numa_balancing");
  if (nnodes >= 2 && nb != "0") m << "WARNING: kernel.numa_balancing=" << nb << " (pages may migrate: results must be tagged)\n";
  for (const auto& n : notes) m << n << "\n";
  time_t t = time(nullptr);
  m << "started: " << std::ctime(&t);
}

std::string read_first_line(const std::string& path) {
  std::ifstream f(path);
  std::string s;
  std::getline(f, s);
  return s;
}

int cmd_calibrate(const Opts& o) {
  const auto& topo = numart::Topology::system();
  const size_t nn = nodes_with_cpus(topo);
  const std::string tier = resolve_tier(o, nn);
  const Sizes z = sizes_for(o);
  mkdirs(o.out);
  std::ofstream csv(o.out + "/calibration.csv");
  const CalibResult r = calibrate(topo, z.calib_mib, o.reps > 0 ? o.reps : 5, tier, &csv);
  std::ofstream v(o.out + "/calibration_verdict.txt");
  v << r.banner << "\n";
  std::cout << r.banner << "\n";
  for (size_t s = 0; s < r.nodes.size(); ++s) {
    for (size_t d = 0; d < r.nodes.size(); ++d) {
      std::printf("  cpus on node %d -> memory on node %d: %8.2f GB/s  %8.1f ns/hop\n", r.nodes[s], r.nodes[d], r.bw_gbs[s][d], r.lat_ns[s][d]);
    }
  }
  return 0;
}

std::string slurp_file(const std::string& path, bool* ok = nullptr) {
  std::ifstream f(path, std::ios::binary);
  if (ok) *ok = static_cast<bool>(f);
  std::ostringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

// Re-derives summary / comparisons / placement_comparisons from raw.csv + meta.txt ONLY and compares them
// byte for byte with the files the run wrote. Exit 0 = identical (the tables are a pure function of the raw data).
int cmd_summarize(const Opts& o) {
  bool ok = false;
  const std::string meta = slurp_file(o.out + "/meta.txt", &ok);
  if (!ok) die("no meta.txt in " + o.out);
  size_t nnodes = 1;
  std::string calib;
  std::istringstream ms(meta);
  for (std::string l; std::getline(ms, l);) {
    if (l.rfind("numa_nodes_with_cpus: ", 0) == 0) nnodes = std::stoul(l.substr(22));
    if (l.rfind("calibration: ", 0) == 0) calib = l.substr(13);
  }
  const bool calibrated = !calib.empty() && calib != "NOT AVAILABLE";
  std::ifstream raw(o.out + "/raw.csv");
  if (!raw) die("no raw.csv in " + o.out);
  const auto cells = cells_from_raw(raw, nnodes, calibrated, calibrated ? calib : "");
  mkdirs(o.out + "/derived");
  std::ostringstream sum, cmp, pc;
  sum << summary_header() << '\n';
  cmp << comparison_header() << '\n';
  for (const auto& c : cells) { write_summary(sum, c); write_comparisons(cmp, c); }
  write_placement_comparisons(pc, cells, nnodes);
  const std::pair<const char*, std::string> outs[] = {{"summary.csv", sum.str()}, {"comparisons.csv", cmp.str()}, {"placement_comparisons.csv", pc.str()}};
  int rc = 0;
  for (const auto& [name, text] : outs) {
    std::ofstream(o.out + "/derived/" + name, std::ios::binary) << text;
    bool had = false;
    const std::string orig = slurp_file(o.out + "/" + name, &had);
    const bool same = had && orig == text;
    std::cout << name << ": " << (same ? "IDENTICAL to the run's file" : had ? "DIFFERS from the run's file" : "(no original to compare)") << "\n";
    if (had && !same) rc = 4;
  }
  return rc;
}

int cmd_firsttouch(const Opts& o) {
  const auto& topo = numart::Topology::system();
  const size_t nn = nodes_with_cpus(topo);
  const std::string tier = resolve_tier(o, nn);
  numart::Config c;
  const size_t W = numart::plan_placement(topo, c).size();
  const FirstTouchResult r = firsttouch_check(topo, W, o.calib_mib ? o.calib_mib : 64);
  mkdirs(o.out);
  std::ofstream f(o.out + "/firsttouch.csv");
  f << "tier,workers,pages,on_intended_node,control_on_first_node,multi_node\n"
    << tier << ',' << W << ',' << r.pages << ',' << r.on_intended << ',' << r.control_on_node0 << ',' << (r.multi_node ? 1 : 0) << '\n';
  std::cout << "first-touch: " << 100 * r.on_intended << "% of pages on the initialising thread's node; control "
            << 100 * r.control_on_node0 << "% on the first node" << (r.multi_node ? "" : " (single node: trivially 100%)") << "\n";
  return r.on_intended >= 0.99 ? 0 : 3;
}

int cmd_run(Opts o, bool selftest) {
  const auto& topo = numart::Topology::system();
  const size_t nn = nodes_with_cpus(topo);
  const std::string tier = resolve_tier(o, nn);
  const Sizes z = sizes_for(o);
  RunOptions ro;
  ro.seed = o.seed;
  ro.reps = o.reps > 0 ? o.reps : (o.scale == "tiny" ? 3 : 15);
  ro.warmup = o.warmup >= 0 ? o.warmup : (o.scale == "tiny" ? 1 : 3);
  if (selftest) { ro.a_reps = 2; ro.max_extra_rounds = 0; }
  if (!selftest && o.scale == "tiny") ro.a_reps = 2;

  std::vector<Placement> placements = o.placements;
  std::vector<std::string> notes;
  if (placements.empty()) {
    placements = nn >= 2 ? std::vector<Placement>{Placement::Owner, Placement::Single, Placement::Interleave}
                         : std::vector<Placement>{Placement::Single};
    if (selftest) placements = {Placement::Owner, Placement::Single, Placement::Interleave, Placement::FirstTouch};
  }
  if (nn < 2 && !o.force_placements && !selftest && placements.size() > 1) {
    notes.push_back("NOTE: single node: placement variants are indistinguishable; running one placement only");
    placements = {Placement::Single};
  }
  std::vector<size_t> sweep = o.threads.empty() ? default_sweep(topo) : o.threads;
  if (selftest && o.threads.empty()) {
    const size_t total = default_sweep(topo).back();
    sweep = {1, std::max<size_t>(2, total), total + 2};  // includes an oversubscribed worker count
    std::sort(sweep.begin(), sweep.end());
    sweep.erase(std::unique(sweep.begin(), sweep.end()), sweep.end());
  }
  std::vector<Cfg> cfgs = o.cfgs;
  if (std::find(cfgs.begin(), cfgs.end(), Cfg::A) == cfgs.end()) cfgs.insert(cfgs.begin(), Cfg::A);
  if (std::find(cfgs.begin(), cfgs.end(), Cfg::E) != cfgs.end() && !kHaveOpenMP) die("configuration E requested but built without OpenMP");

  mkdirs(o.out);
  std::string banner;
  bool calibrated = false;
  const std::string cv = read_first_line(o.out + "/calibration_verdict.txt");
  if (!cv.empty()) { banner = cv; calibrated = true; }
  write_meta(o.out, o, tier, topo, nn, z, banner, notes);
  if (nn < 2) std::cout << "OVERHEAD/SCALING ONLY: single NUMA node: no C-vs-D or placement comparison will be produced\n";
  if (nn >= 2 && !calibrated) std::cout << "WARNING: no calibration verdict in " << o.out << ": run `numart_bench calibrate` first; comparisons will be flagged UNCALIBRATED\n";

  std::ofstream raw(o.out + "/raw.csv"), sum(o.out + "/summary.csv"), cmp(o.out + "/comparisons.csv");
  raw << raw_header() << '\n';
  sum << summary_header() << '\n';
  cmp << comparison_header() << '\n';

  const auto cells = plan_cells(o, z, sweep, placements, nn);
  const size_t llc = llc_bytes();
  ExecOptions eo;
  eo.spread = o.spread;
  if (llc > 0 && (z.stream_n * 8 < 4 * llc || z.table_n * 8 < 4 * llc) && std::find(o.workloads.begin(), o.workloads.end(), "stream") != o.workloads.end()) {
    std::cout << "WARNING: memory-bound data (" << (z.stream_n * 8 >> 10) << " KiB/array stream, " << (z.table_n * 8 >> 10)
              << " KiB table) is below 4x the reported LLC (" << (llc >> 20) << " MiB): bandwidth/latency results may be cache results (size_ok=0 in the data)."
              << (o.scale == "full" ? " (capped by available memory)" : " Use --scale full for evidence-grade sizes.") << std::endl;
  }
  std::vector<CellData> done;
  int idx = 0;
  for (const auto& spec : cells) {
    ++idx;
    const WorkerMap wm = make_worker_map(topo, spec.workers, o.spread);
    std::unique_ptr<Workload> w;
    std::vector<std::unique_ptr<Exec>> execs;
    CellInfo ci;
    ci.tier = tier; ci.workers = spec.workers; ci.nnodes = nn; ci.calibrated = calibrated; ci.calib_note = banner;
    ci.placement = spec.uses_placement ? name(spec.placement) : "n/a";
    ci.a_cpu = wm.cpu.empty() ? -1 : wm.cpu[0];
    if (spec.size_bytes > 0 && llc > 0) ci.size_ok = spec.size_bytes >= 4.0 * static_cast<double>(llc) ? 1.0 : 0.0;
    try {
      w = spec.make(topo, wm);
      if (spec.uses_placement && !std::isnan(w->placement_ok) && w->placement_ok < 0.99) {
        std::cerr << "numart_bench: cell " << spec.workload << " placement=" << ci.placement << ": only "
                  << 100 * w->placement_ok << "% of pages are where the placement says: skipping (a silently unplaced result would be a lie)\n";
        continue;
      }
      for (Cfg c : cfgs) execs.push_back(make_exec(c, spec.workers, eo));
      std::cout << "[" << idx << "/" << cells.size() << "] " << w->name << " " << w->params << " W=" << spec.workers
                << " placement=" << ci.placement << std::endl;
      CellData cd = run_cell(*w, execs, ci, ro, &raw);
      write_summary(sum, cd);
      write_comparisons(cmp, cd);
      sum.flush(); cmp.flush();
      done.push_back(std::move(cd));
    } catch (const ChecksumMismatch& e) {
      std::cerr << "numart_bench: " << e.what() << "\n";
      return 3;
    }
  }
  std::ofstream pc(o.out + "/placement_comparisons.csv");
  write_placement_comparisons(pc, done, nn);
  std::cout << "wrote " << o.out << "/{raw,summary,comparisons,placement_comparisons}.csv and meta.txt\n";
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    Opts o = parse(argc, argv);
    if (o.cmd == "calibrate") return cmd_calibrate(o);
    if (o.cmd == "firsttouch") return cmd_firsttouch(o);
    if (o.cmd == "summarize") return cmd_summarize(o);
    if (o.cmd == "run") return cmd_run(o, false);
    if (o.cmd == "selftest") {
      o.scale = "tiny";
      if (o.out == "numart_results") o.out = "numart_selftest";
      return cmd_run(o, true);
    }
    die("unknown command " + o.cmd);
  } catch (const std::exception& e) {
    std::cerr << "numart_bench: error: " << e.what() << "\n";
    return 1;
  }
}

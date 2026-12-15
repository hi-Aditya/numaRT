// Topology discovery tests.
#include <sched.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <set>

#include "numart/topology.hpp"
#include "test_harness.hpp"

using namespace numart;
namespace fs = std::filesystem;
using Ints = std::vector<int>;

namespace {

std::string ints_to_list(const Ints& v) {
  std::string s;
  for (size_t i = 0; i < v.size(); ++i) { if (i) s += ","; s += std::to_string(v[i]); }
  return s;
}

struct Fixture {
  fs::path root;
  Ints node_ids;
  Ints mem_ids;
  std::optional<std::string> node_online_override;
  std::optional<std::string> has_memory_override;

  Fixture() {
    static std::atomic<int> n{0};
    root = fs::temp_directory_path() /
           ("numart_fx_" + std::to_string(getpid()) + "_" + std::to_string(n++));
    fs::create_directories(root);
  }
  ~Fixture() { std::error_code ec; fs::remove_all(root, ec); }
  Fixture(const Fixture&) = delete;
  Fixture& operator=(const Fixture&) = delete;

  void write(const std::string& rel, const std::string& content) {
    fs::path p = root / rel;
    fs::create_directories(p.parent_path());
    std::ofstream(p) << content;
  }
  std::string cpu_rel(int id) const { return "sys/devices/system/cpu/cpu" + std::to_string(id); }
  std::string node_rel(int id) const { return "sys/devices/system/node/node" + std::to_string(id); }

  void online(const std::string& list) { write("sys/devices/system/cpu/online", list + "\n"); }

  // package / core_id / siblings as the kernel would present them.
  void cpu(int id, int pkg, int core, const std::string& siblings) {
    write(cpu_rel(id) + "/topology/physical_package_id", std::to_string(pkg) + "\n");
    write(cpu_rel(id) + "/topology/core_id", std::to_string(core) + "\n");
    write(cpu_rel(id) + "/topology/thread_siblings_list", siblings + "\n");
  }
  void node(int id, const std::string& cpulist, const std::string& distance, bool mem = true) {
    node_ids.push_back(id);
    if (mem) mem_ids.push_back(id);
    write(node_rel(id) + "/cpulist", cpulist + "\n");
    write(node_rel(id) + "/distance", distance + "\n");
    write(node_rel(id) + "/meminfo",
          "Node " + std::to_string(id) + " MemTotal: " + (mem ? "1048576" : "0") + " kB\n");
  }
  void mems_allowed(const std::string& list) {
    write("proc/self/status", "Name:\tfixture\nMems_allowed_list:\t" + list + "\nCpus_allowed_list:\t0\n");
  }

  DiscoverOptions opts(const Ints& affinity) {
    if (!node_ids.empty()) {
      write("sys/devices/system/node/online",
            node_online_override.value_or(ints_to_list(node_ids)) + "\n");
      write("sys/devices/system/node/has_memory",
            has_memory_override.value_or(ints_to_list(mem_ids)) + "\n");
    }
    DiscoverOptions o;
    o.sysfs_root = root / "sys";
    o.proc_root = root / "proc";
    o.affinity = affinity;
    return o;
  }
};

// Structural invariants every returned Topology must satisfy.
void check_invariants(const Topology& t) {
  REQUIRE(!t.cpus.empty());
  REQUIRE(!t.nodes.empty());
  for (size_t i = 1; i < t.cpus.size(); ++i) CHECK(t.cpus[i - 1].id < t.cpus[i].id);
  for (size_t i = 1; i < t.nodes.size(); ++i) CHECK(t.nodes[i - 1].id < t.nodes[i].id);

  std::set<int> cores;
  for (const auto& c : t.cpus) {
    cores.insert(c.core);
    CHECK(t.node(c.node) != nullptr);
    CHECK(std::is_sorted(c.smt_siblings.begin(), c.smt_siblings.end()));
    CHECK(std::binary_search(c.smt_siblings.begin(), c.smt_siblings.end(), c.id));
    for (int s : c.smt_siblings) {  // symmetric, same core
      const CpuInfo* o = t.cpu(s);
      REQUIRE(o != nullptr);
      CHECK_EQ(o->core, c.core);
    }
    const NodeInfo* n = t.node(c.node);
    if (n) CHECK(std::binary_search(n->cpus.begin(), n->cpus.end(), c.id));
  }
  CHECK_EQ(cores.size(), t.physical_core_count());
  CHECK_EQ(*cores.begin(), 0);
  CHECK_EQ(*cores.rbegin(), static_cast<int>(cores.size()) - 1);  // dense

  size_t listed = 0;
  for (const auto& n : t.nodes) {
    listed += n.cpus.size();
    for (int c : n.cpus) CHECK(t.cpu(c) != nullptr);
    if (!n.distance.empty()) CHECK_EQ(n.distance.size(), t.nodes.size());
  }
  CHECK_EQ(listed, t.cpus.size());  // each cpu in exactly one node
  CHECK(std::is_sorted(t.allowed_mem_nodes.begin(), t.allowed_mem_nodes.end()));
  for (int n : t.allowed_mem_nodes) CHECK(t.node(n) != nullptr);
}

// By value on purpose: CHECK_EQ binds references, and `*parse_cpulist(..)` would
// dangle into a destroyed temporary optional.
Ints cl(std::string_view s) {
  auto r = parse_cpulist(s);
  if (!r) { NUMART_FAIL_("parse_cpulist unexpectedly rejected: " << s); return {}; }
  return *r;
}

bool has_warning(const Topology& t, const std::string& needle) {
  for (const auto& w : t.warnings)
    if (w.find(needle) != std::string::npos) return true;
  return false;
}

// Reference machine: 2 nodes, 4 cpus, no SMT.
void build_two_node(Fixture& f) {
  f.online("0-3");
  for (int i = 0; i < 4; ++i) f.cpu(i, i / 2, i % 2, std::to_string(i));
  f.node(0, "0-1", "10 21");
  f.node(1, "2-3", "21 10");
  f.mems_allowed("0-1");
}

}  // namespace

// ------------------------------------------------------------ parse_cpulist

TEST(parse_cpulist_valid) {
  CHECK_EQ(cl("0-3,8,10-11"), (Ints{0, 1, 2, 3, 8, 10, 11}));
  CHECK_EQ(cl("5\n"), (Ints{5}));
  CHECK_EQ(cl("  3 , 1-2 \n"), (Ints{1, 2, 3}));
  CHECK_EQ(cl("1-3,2-5"), (Ints{1, 2, 3, 4, 5}));  // overlap merged
  CHECK_EQ(cl("1,1,1"), (Ints{1}));                 // duplicates removed
  CHECK_EQ(cl("1-2,3-4"), (Ints{1, 2, 3, 4}));      // adjacent merged
  CHECK(parse_cpulist("")->empty());                            // memory-only node cpulist
  CHECK(parse_cpulist("\n")->empty());
  CHECK_EQ(cl("64-67,0,2"), (Ints{0, 2, 64, 65, 66, 67}));
}

TEST(parse_cpulist_invalid) {
  for (const char* bad : {"a", "1,,2", "1,", ",1", "3-1", "1-", "-1", "1--2", "0x3", "1 2", "1-2-3",
                          "99999999999", "0-99999999999", "0-2000000", "-", "1.5", "1;2"})
    CHECK(!parse_cpulist(bad).has_value());
}

TEST(parse_cpulist_many_overlapping_ranges_is_cheap) {
  // 100k tokens each spanning ~1M ids would be 1e11 steps if expanded naively.
  std::string s;
  for (int i = 0; i < 100000; ++i) { if (i) s += ","; s += "0-1000000"; }
  auto r = parse_cpulist(s);
  REQUIRE(r.has_value());
  CHECK_EQ(r->size(), static_cast<size_t>(1000001));
}

// ------------------------------------------------------------ fixtures

TEST(two_node_basic) {
  Fixture f;
  build_two_node(f);
  Topology t = discover(f.opts({0, 1, 2, 3}));
  check_invariants(t);
  CHECK(t.numa_info_available);
  CHECK_EQ(t.cpus.size(), static_cast<size_t>(4));
  CHECK_EQ(t.nodes.size(), static_cast<size_t>(2));
  CHECK_EQ(t.nodes[0].cpus, (Ints{0, 1}));
  CHECK_EQ(t.nodes[1].cpus, (Ints{2, 3}));
  CHECK_EQ(t.cpu(2)->node, 1);
  CHECK_EQ(t.cpu(1)->node, 0);
  CHECK_EQ(t.physical_core_count(), static_cast<size_t>(4));
  CHECK_EQ(t.node_distance(0, 0), 10);
  CHECK_EQ(t.node_distance(0, 1), 21);
  CHECK_EQ(t.node_distance(1, 0), 21);
  CHECK_EQ(t.node_distance(0, 7), -1);
  CHECK_EQ(t.allowed_mem_nodes, (Ints{0, 1}));
  CHECK(t.mem_node_allowed(1));
  CHECK(!t.mem_node_allowed(2));
  CHECK(t.warnings.empty());
}

TEST(smt_pairs_typical_intel_numbering) {
  // 8 logical cpus, 4 cores; thread siblings are (i, i+4). Two nodes of 2 cores.
  Fixture f;
  f.online("0-7");
  for (int i = 0; i < 8; ++i) {
    int c = i % 4;
    f.cpu(i, 0, c, std::to_string(c) + "," + std::to_string(c + 4));
  }
  f.node(0, "0-1,4-5", "10 20");
  f.node(1, "2-3,6-7", "20 10");
  f.mems_allowed("0-1");
  Topology t = discover(f.opts({0, 1, 2, 3, 4, 5, 6, 7}));
  check_invariants(t);
  CHECK_EQ(t.physical_core_count(), static_cast<size_t>(4));
  CHECK_EQ(t.cpu(0)->smt_siblings, (Ints{0, 4}));
  CHECK_EQ(t.cpu(4)->smt_siblings, (Ints{0, 4}));
  CHECK_EQ(t.cpu(0)->core, t.cpu(4)->core);
  CHECK(t.cpu(0)->core != t.cpu(1)->core);
  CHECK_EQ(t.nodes[0].cpus, (Ints{0, 1, 4, 5}));
  CHECK(t.warnings.empty());
}

TEST(smt_siblings_restricted_to_permitted_cpus) {
  // Mask drops one thread of each pair: siblings must list only permitted cpus,
  // and the remaining cpus are still distinct cores.
  Fixture f;
  f.online("0-7");
  for (int i = 0; i < 8; ++i) {
    int c = i % 4;
    f.cpu(i, 0, c, std::to_string(c) + "," + std::to_string(c + 4));
  }
  f.node(0, "0-7", "10");
  f.mems_allowed("0");
  Topology t = discover(f.opts({0, 1, 2, 3}));
  check_invariants(t);
  CHECK_EQ(t.physical_core_count(), static_cast<size_t>(4));
  CHECK_EQ(t.cpu(0)->smt_siblings, (Ints{0}));
}

TEST(sparse_cpu_and_node_ids) {
  // cpus {0,2,4,6,64..67}; nodes {0,2}; distance rows indexed by online-node rank.
  Fixture f;
  const Ints cpus{0, 2, 4, 6, 64, 65, 66, 67};
  f.online("0,2,4,6,64-67");
  for (int c : cpus) f.cpu(c, c >= 64 ? 1 : 0, c, std::to_string(c));
  f.node(0, "0,2,4,6", "10 32");
  f.node(2, "64-67", "32 10");
  f.mems_allowed("0,2");
  Topology t = discover(f.opts(cpus));
  check_invariants(t);
  REQUIRE(t.nodes.size() == 2);
  CHECK_EQ(t.nodes[0].id, 0);
  CHECK_EQ(t.nodes[1].id, 2);
  CHECK_EQ(t.cpu(66)->node, 2);
  CHECK(t.cpu(1) == nullptr);   // never assume contiguity
  CHECK(t.cpu(3) == nullptr);
  CHECK(t.node(1) == nullptr);
  CHECK_EQ(t.node_distance(0, 2), 32);
  CHECK_EQ(t.node_distance(2, 2), 10);
  CHECK_EQ(t.physical_core_count(), static_cast<size_t>(8));
  CHECK_EQ(t.allowed_mem_nodes, (Ints{0, 2}));
  CHECK(t.warnings.empty());
}

TEST(memory_only_node_is_kept_but_has_no_cpus) {
  Fixture f;
  f.online("0-1");
  f.cpu(0, 0, 0, "0");
  f.cpu(1, 0, 1, "1");
  f.node(0, "0-1", "10 40");
  f.node(1, "", "40 10");  // e.g. CXL / HBM-only node
  f.mems_allowed("0-1");
  Topology t = discover(f.opts({0, 1}));
  check_invariants(t);
  CHECK(t.numa_info_available);
  REQUIRE(t.nodes.size() == 2);
  CHECK(t.nodes[1].cpus.empty());
  CHECK(t.nodes[1].has_memory);
  CHECK_EQ(t.allowed_mem_nodes, (Ints{0, 1}));
}

TEST(cpu_only_node_has_no_allocatable_memory) {
  Fixture f;
  f.online("0-1");
  f.cpu(0, 0, 0, "0");
  f.cpu(1, 0, 1, "1");
  f.node(0, "0", "10 20");
  f.node(1, "1", "20 10", /*mem=*/false);
  f.mems_allowed("0-1");
  Topology t = discover(f.opts({0, 1}));
  check_invariants(t);
  REQUIRE(t.nodes.size() == 2);
  CHECK(!t.nodes[1].has_memory);
  CHECK_EQ(t.allowed_mem_nodes, (Ints{0}));
}

TEST(no_node_directory_gives_single_synthetic_node) {
  Fixture f;
  f.online("0-3");
  for (int i = 0; i < 4; ++i) f.cpu(i, 0, i, std::to_string(i));
  Topology t = discover(f.opts({0, 1, 2, 3}));
  check_invariants(t);
  CHECK(!t.numa_info_available);
  REQUIRE(t.nodes.size() == 1);
  CHECK_EQ(t.nodes[0].id, 0);
  CHECK_EQ(t.nodes[0].cpus, (Ints{0, 1, 2, 3}));
  CHECK_EQ(t.allowed_mem_nodes, (Ints{0}));
}

TEST(entirely_missing_sysfs_still_works_from_affinity) {
  Fixture f;  // empty tree
  DiscoverOptions o;
  o.sysfs_root = f.root / "sys";
  o.proc_root = f.root / "proc";
  o.affinity = Ints{3, 5};
  Topology t = discover(o);
  check_invariants(t);
  CHECK(!t.numa_info_available);
  CHECK_EQ(t.cpus.size(), static_cast<size_t>(2));
  CHECK_EQ(t.physical_core_count(), static_cast<size_t>(2));  // each cpu its own core
  CHECK_EQ(t.cpu(3)->package, -1);
}

TEST(single_real_node_is_numa_info_available) {
  Fixture f;
  f.online("0-1");
  f.cpu(0, 0, 0, "0");
  f.cpu(1, 0, 1, "1");
  f.node(0, "0-1", "10");
  f.mems_allowed("0");
  Topology t = discover(f.opts({0, 1}));
  check_invariants(t);
  CHECK(t.numa_info_available);
  CHECK_EQ(t.nodes.size(), static_cast<size_t>(1));
  CHECK_EQ(t.node_distance(0, 0), 10);
}

TEST(offline_cpu_in_mask_is_dropped) {
  Fixture f;
  build_two_node(f);
  f.online("0-2");  // cpu3 offline
  Topology t = discover(f.opts({0, 1, 2, 3}));
  check_invariants(t);
  CHECK_EQ(t.cpus.size(), static_cast<size_t>(3));
  CHECK(t.cpu(3) == nullptr);
  CHECK(has_warning(t, "cpu3"));
}

TEST(affinity_mask_narrower_than_sysfs) {
  Fixture f;
  build_two_node(f);
  Topology t = discover(f.opts({1, 2}));
  check_invariants(t);
  CHECK_EQ(t.cpus.size(), static_cast<size_t>(2));
  CHECK_EQ(t.nodes[0].cpus, (Ints{1}));
  CHECK_EQ(t.nodes[1].cpus, (Ints{2}));
  CHECK_EQ(t.node_distance(0, 1), 21);  // distances survive restriction
}

TEST(affinity_restricted_to_one_node_keeps_other_node_for_memory) {
  Fixture f;
  build_two_node(f);
  Topology t = discover(f.opts({0, 1}));  // like `taskset -c 0,1`
  check_invariants(t);
  REQUIRE(t.nodes.size() == 2);
  CHECK(t.nodes[1].cpus.empty());   // node 1 has memory but no permitted cpu
  CHECK(t.nodes[1].has_memory);
  CHECK_EQ(t.node_distance(0, 1), 21);
}

TEST(distance_rows_remapped_when_node_dropped) {
  // Node 1 has neither permitted cpus nor memory -> dropped. Remaining distance
  // rows must be re-indexed by the *original* node rank (0,1,2), not by position.
  Fixture f;
  f.online("0-1");
  f.cpu(0, 0, 0, "0");
  f.cpu(1, 0, 1, "1");
  f.node(0, "0", "10 20 30");
  f.node(1, "", "20 10 99", /*mem=*/false);
  f.node(2, "1", "30 99 10");
  f.mems_allowed("0,2");
  Topology t = discover(f.opts({0, 1}));
  check_invariants(t);
  REQUIRE(t.nodes.size() == 2);
  CHECK_EQ(t.nodes[0].id, 0);
  CHECK_EQ(t.nodes[1].id, 2);
  CHECK_EQ(t.node_distance(0, 2), 30);
  CHECK_EQ(t.node_distance(2, 0), 30);
  CHECK_EQ(t.node_distance(2, 2), 10);
}

TEST(offline_node_ignored) {
  Fixture f;
  build_two_node(f);
  f.node_online_override = "0";
  Topology t = discover(f.opts({0, 1}));
  check_invariants(t);
  CHECK_EQ(t.nodes.size(), static_cast<size_t>(1));
}

TEST(mems_allowed_restricts_allocation_nodes) {
  Fixture f;
  build_two_node(f);
  f.mems_allowed("1");
  Topology t = discover(f.opts({0, 1, 2, 3}));
  check_invariants(t);
  CHECK_EQ(t.allowed_mem_nodes, (Ints{1}));
  CHECK(!t.mem_node_allowed(0));
  CHECK(t.mem_node_allowed(1));
  CHECK_EQ(t.nodes.size(), static_cast<size_t>(2));  // still visible, just not allocatable
}

TEST(missing_proc_status_assumes_all_memory_nodes_with_warning) {
  Fixture f;
  build_two_node(f);
  fs::remove_all(f.root / "proc");
  Topology t = discover(f.opts({0, 1, 2, 3}));
  check_invariants(t);
  CHECK_EQ(t.allowed_mem_nodes, (Ints{0, 1}));
  CHECK(has_warning(t, "Mems_allowed_list"));
}

TEST(malformed_cpu_topology_files_degrade_per_cpu) {
  Fixture f;
  build_two_node(f);
  f.write(f.cpu_rel(1) + "/topology/core_id", "garbage\n");
  f.write(f.cpu_rel(1) + "/topology/thread_siblings_list", "7-2\n");
  f.write(f.cpu_rel(2) + "/topology/physical_package_id", "\n");
  Topology t = discover(f.opts({0, 1, 2, 3}));
  check_invariants(t);
  CHECK_EQ(t.cpus.size(), static_cast<size_t>(4));
  CHECK_EQ(t.physical_core_count(), static_cast<size_t>(4));  // bad cpus become own cores
  CHECK(!t.warnings.empty());
}

TEST(sibling_list_excluding_self_is_distrusted) {
  Fixture f;
  build_two_node(f);
  f.write(f.cpu_rel(0) + "/topology/thread_siblings_list", "1\n");  // lies: excludes cpu0
  Topology t = discover(f.opts({0, 1, 2, 3}));
  check_invariants(t);
  CHECK(has_warning(t, "cpu0"));
}

TEST(malformed_node_cpulist_collapses_to_synthetic_node) {
  Fixture f;
  build_two_node(f);
  f.write(f.node_rel(1) + "/cpulist", "2-x\n");
  Topology t = discover(f.opts({0, 1, 2, 3}));
  check_invariants(t);
  CHECK(!t.numa_info_available);
  CHECK_EQ(t.nodes.size(), static_cast<size_t>(1));
  CHECK_EQ(t.nodes[0].cpus, (Ints{0, 1, 2, 3}));
  CHECK(!t.warnings.empty());
}

TEST(cpu_claimed_by_no_node_collapses) {
  Fixture f;
  build_two_node(f);
  f.write(f.node_rel(1) + "/cpulist", "2\n");  // cpu3 now unowned
  Topology t = discover(f.opts({0, 1, 2, 3}));
  check_invariants(t);
  CHECK(!t.numa_info_available);
  CHECK(has_warning(t, "cpu3"));
}

TEST(cpu_claimed_by_two_nodes_collapses) {
  Fixture f;
  build_two_node(f);
  f.write(f.node_rel(1) + "/cpulist", "1-3\n");  // cpu1 now claimed twice
  Topology t = discover(f.opts({0, 1, 2, 3}));
  check_invariants(t);
  CHECK(!t.numa_info_available);
  CHECK(has_warning(t, "cpu1"));
}

TEST(malformed_distance_row_is_dropped_not_fatal) {
  Fixture f;
  build_two_node(f);
  f.write(f.node_rel(0) + "/distance", "10 oops\n");
  Topology t = discover(f.opts({0, 1, 2, 3}));
  check_invariants(t);
  CHECK(t.numa_info_available);
  CHECK(t.nodes[0].distance.empty());
  CHECK_EQ(t.node_distance(0, 1), -1);
  CHECK_EQ(t.node_distance(1, 0), 21);  // other rows unaffected
  CHECK(!t.warnings.empty());
}

TEST(malformed_online_file_is_ignored_with_warning) {
  Fixture f;
  build_two_node(f);
  f.online("zzz");
  Topology t = discover(f.opts({0, 1, 2, 3}));
  check_invariants(t);
  CHECK_EQ(t.cpus.size(), static_cast<size_t>(4));
  CHECK(!t.warnings.empty());
}

TEST(bad_explicit_affinity_throws) {
  Fixture f;
  build_two_node(f);
  CHECK_THROWS(discover(f.opts({})), std::invalid_argument);
  CHECK_THROWS(discover(f.opts({-1, 0})), std::invalid_argument);
}

TEST(affinity_with_no_online_cpu_throws) {
  Fixture f;
  build_two_node(f);
  f.online("0-1");
  CHECK_THROWS(discover(f.opts({2, 3})), std::runtime_error);
}

TEST(unsorted_duplicate_affinity_is_normalized) {
  Fixture f;
  build_two_node(f);
  Topology t = discover(f.opts({3, 1, 1, 0, 3}));
  check_invariants(t);
  CHECK_EQ(t.cpus.size(), static_cast<size_t>(3));
  CHECK_EQ(t.cpus[0].id, 0);
  CHECK_EQ(t.cpus[2].id, 3);
}

TEST(json_and_text_render_without_crashing_and_escape_warnings) {
  Fixture f;
  build_two_node(f);
  f.write(f.node_rel(0) + "/distance", "10 oops\n");
  Topology t = discover(f.opts({0, 1, 2, 3}));
  t.warnings.push_back("quote\" back\\slash\nnewline\ttab");
  const std::string j = t.to_json();
  CHECK(j.front() == '{' && j.back() == '}');
  CHECK(j.find("\\\"") != std::string::npos);
  CHECK(j.find("\\n") != std::string::npos);
  CHECK(j.find('\n') == std::string::npos);  // no raw newline inside the JSON
  CHECK(!t.to_text().empty());
}

// ------------------------------------------------------------ cgroup limit

TEST(cgroup_v2_cpu_max) {
  Fixture f;
  build_two_node(f);
  f.write("sys/fs/cgroup/cpu.max", "250000 100000\n");
  CHECK(discover(f.opts({0, 1, 2, 3})).cgroup_cpu_limit == 2.5);
  f.write("sys/fs/cgroup/cpu.max", "max 100000\n");
  CHECK(discover(f.opts({0, 1, 2, 3})).cgroup_cpu_limit == 0.0);
}

TEST(cgroup_v1_cfs_quota) {
  Fixture f;
  build_two_node(f);
  f.write("sys/fs/cgroup/cpu/cpu.cfs_quota_us", "300000\n");
  f.write("sys/fs/cgroup/cpu/cpu.cfs_period_us", "100000\n");
  CHECK(discover(f.opts({0, 1, 2, 3})).cgroup_cpu_limit == 3.0);
  f.write("sys/fs/cgroup/cpu/cpu.cfs_quota_us", "-1\n");
  CHECK(discover(f.opts({0, 1, 2, 3})).cgroup_cpu_limit == 0.0);
}

TEST(cgroup_limit_absent_or_malformed_is_no_limit) {
  Fixture f;
  build_two_node(f);
  CHECK(discover(f.opts({0, 1, 2, 3})).cgroup_cpu_limit == 0.0);
  for (const char* bad : {"garbage", "100000", "0 100000", "50000 0", "x y"}) {
    f.write("sys/fs/cgroup/cpu.max", std::string(bad) + "\n");
    Topology t = discover(f.opts({0, 1, 2, 3}));
    CHECK(t.cgroup_cpu_limit == 0.0);
    CHECK(!t.warnings.empty());
  }
}

// ------------------------------------------------------------ real system

TEST(real_system_is_consistent) {
  Topology t = discover();
  check_invariants(t);
  // Must agree exactly with the kernel's affinity mask for this thread.
  cpu_set_t set;
  CPU_ZERO(&set);
  REQUIRE(sched_getaffinity(0, sizeof set, &set) == 0);
  CHECK_EQ(t.cpus.size(), static_cast<size_t>(CPU_COUNT(&set)));
  for (const auto& c : t.cpus) CHECK(CPU_ISSET(c.id, &set));
  CHECK(!t.allowed_mem_nodes.empty());
  std::cerr << t.to_text();
}

TEST(real_system_respects_narrowed_affinity) {
  // Narrow THIS thread's mask to one cpu (sched_setaffinity(0) is per-thread on Linux),
  // rediscover, restore. Exercises the real container/taskset restriction path.
  cpu_set_t orig;
  CPU_ZERO(&orig);
  REQUIRE(sched_getaffinity(0, sizeof orig, &orig) == 0);
  int first = -1;
  for (int i = 0; i < CPU_SETSIZE; ++i) if (CPU_ISSET(i, &orig)) { first = i; break; }
  REQUIRE(first >= 0);

  struct Restore {
    cpu_set_t saved;
    ~Restore() { sched_setaffinity(0, sizeof saved, &saved); }
  } restore{orig};

  cpu_set_t one;
  CPU_ZERO(&one);
  CPU_SET(first, &one);
  REQUIRE(sched_setaffinity(0, sizeof one, &one) == 0);

  Topology t = discover();
  check_invariants(t);
  REQUIRE(t.cpus.size() == 1);
  CHECK_EQ(t.cpus[0].id, first);
  CHECK_EQ(t.physical_core_count(), static_cast<size_t>(1));
}

TEST(real_sysfs_with_nonexistent_roots_does_not_throw) {
  DiscoverOptions o;
  o.sysfs_root = "/nonexistent/numart/sys";
  o.proc_root = "/nonexistent/numart/proc";
  Topology t = discover(o);  // affinity from the real syscall
  check_invariants(t);
  CHECK(!t.numa_info_available);
}

TEST(system_snapshot_is_cached) {
  const Topology& a = Topology::system();
  const Topology& b = Topology::system();
  CHECK(&a == &b);
  check_invariants(a);
}

TEST(multi_node_placement_assertions_require_real_multi_node_hardware) {
  if (Topology::system().nodes.size() < 2)
    SKIP("real-hardware multi-node discovery NOT verified: this machine has 1 NUMA node "
         "(fixture tests cover the parsing logic only; see docs/ROADMAP.md T1/T2)");
  const Topology& t = Topology::system();
  CHECK(t.numa_info_available);
  check_invariants(t);
}

int main(int argc, char** argv) { return numart_test::run(argc, argv); }

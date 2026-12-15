// Topology discovery: permitted CPUs, physical cores, NUMA nodes.
// Authority rules (see docs/DESIGN.md section 1):
// * sched_getaffinity() decides WHICH cpus we may use (it honours taskset and
// cgroup cpusets). sysfs only annotates those cpus.
// * CPU ids and node ids are never assumed to be contiguous.
// * If NUMA information is absent or self-inconsistent we collapse to ONE
// synthetic node 0 and say so (numa_info_available == false + a warning)
// rather than guess a placement.
#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace numart {

struct CpuInfo {
  int id = -1;
  int core = -1;     // dense physical-core index in [0, physical_core_count())
  int package = -1;  // physical_package_id; -1 if unknown
  int node = 0;      // NUMA node id; always a member of Topology::nodes
  std::vector<int> smt_siblings;  // permitted cpus on the same core, sorted, includes id
};

struct NodeInfo {
  int id = -1;
  std::vector<int> cpus;  // permitted cpus on this node; empty for memory-only nodes
  bool has_memory = true;
  // Kernel distance row, aligned with Topology::nodes order (nodes[j]).
  // Empty if unavailable.
  std::vector<int> distance;
};

struct Topology {
  std::vector<CpuInfo> cpus;   // permitted cpus only, sorted by id, never empty
  std::vector<NodeInfo> nodes; // sorted by id, never empty
  std::vector<int> allowed_mem_nodes;  // nodes we may allocate from (Mems_allowed ∩ has_memory)
  bool numa_info_available = false;    // false => single synthetic node 0
  // CPU bandwidth quota of OUR cgroup in cpus (quota/period), 0 = none/unknown.
  // Only the cgroup this process sits in is read; limits on ancestors are not.
  double cgroup_cpu_limit = 0.0;
  std::vector<std::string> warnings;   // anything unexpected, for diagnostics

  const CpuInfo* cpu(int id) const;    // nullptr if not a permitted cpu
  const NodeInfo* node(int id) const;  // nullptr if unknown node
  size_t physical_core_count() const;
  bool mem_node_allowed(int node_id) const;
  // Kernel distance between two nodes, or -1 if unknown.
  int node_distance(int from, int to) const;

  std::string to_json() const;
  std::string to_text() const;

  // Cached snapshot of this process's view of the system. Built once; never
  // re-read (hotplug and cgroup edits after the first call are not tracked).
  static const Topology& system();
};

struct DiscoverOptions {
  std::filesystem::path sysfs_root = "/sys";
  std::filesystem::path proc_root = "/proc";
  // If set, used instead of sched_getaffinity (tests, explicit restriction).
  std::optional<std::vector<int>> affinity;
};

// Throws std::invalid_argument for an explicitly empty/negative affinity list
// and std::runtime_error if no usable CPU can be determined at all.
Topology discover(const DiscoverOptions& opt = {});

// Parses the kernel cpulist syntax ("0-3,8,10-11"). Empty/whitespace -> empty
// list. Returns nullopt on any malformed input. Result is sorted and unique.
std::optional<std::vector<int>> parse_cpulist(std::string_view s);

}  // namespace numart

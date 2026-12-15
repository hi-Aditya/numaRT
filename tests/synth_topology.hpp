// Hand-built topologies for tests. Real discovery is covered in test_topology.cpp;
// these let scheduler logic be exercised against 2-, 4-node, SMT and sparse shapes
#pragma once

#include <algorithm>
#include <vector>

#include "numart/runtime.hpp"

namespace tsupport {

using CoreGroups = std::vector<std::vector<int>>;

// nodes[n] = core groups of node n (node ids 0..N-1).
inline numart::Topology synth(const std::vector<CoreGroups>& nodes) {
  using namespace numart;
  Topology t;
  int core = 0;
  for (size_t n = 0; n < nodes.size(); ++n) {
    NodeInfo ni;
    ni.id = static_cast<int>(n);
    for (const auto& grp : nodes[n]) {
      for (int id : grp) {
        CpuInfo c;
        c.id = id;
        c.core = core;
        c.package = static_cast<int>(n);
        c.node = static_cast<int>(n);
        c.smt_siblings = grp;
        t.cpus.push_back(c);
        ni.cpus.push_back(id);
      }
      ++core;
    }
    std::sort(ni.cpus.begin(), ni.cpus.end());
    t.nodes.push_back(std::move(ni));
    t.allowed_mem_nodes.push_back(static_cast<int>(n));
  }
  std::sort(t.cpus.begin(), t.cpus.end(), [](const CpuInfo& a, const CpuInfo& b) { return a.id < b.id; });
  t.numa_info_available = nodes.size() > 1;
  return t;
}

inline CoreGroups cores(int first, int k) {
  CoreGroups g;
  for (int i = 0; i < k; ++i) g.push_back({first + i});
  return g;
}

// Kernel-style distance matrix: m[i][j] for node i -> node j.
inline void set_distances(numart::Topology& t, const std::vector<std::vector<int>>& m) {
  for (size_t i = 0; i < t.nodes.size(); ++i) t.nodes[i].distance = m[i];
}

inline numart::Config cfgN(size_t n) {
  numart::Config c;
  c.workers = n;
  return c;
}

}  // namespace tsupport

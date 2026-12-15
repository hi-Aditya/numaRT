#include "numart/topology.hpp"

#include <sched.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace numart {
namespace fs = std::filesystem;

namespace {

constexpr long kMaxId = 1 << 20;  // sanity bound on cpu / node ids

std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r'))
    s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r'))
    s.remove_suffix(1);
  return s;
}

std::optional<long> parse_long(std::string_view s, bool allow_negative) {
  s = trim(s);
  if (s.empty()) return std::nullopt;
  long v = 0;
  auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
  if (ec != std::errc() || p != s.data() + s.size()) return std::nullopt;
  if (v < 0 && !allow_negative) return std::nullopt;
  return v;
}

// Reads a small file. nullopt if it cannot be opened or is absurdly large.
std::optional<std::string> read_file(const fs::path& p) {
  std::ifstream f(p, std::ios::binary);
  if (!f) return std::nullopt;
  std::string s;
  char buf[4096];
  while (f.read(buf, sizeof buf) || f.gcount() > 0) {
    s.append(buf, static_cast<size_t>(f.gcount()));
    if (s.size() > (1u << 20)) return std::nullopt;
  }
  return s;
}

// Integer file: missing -> nullopt silently; present but malformed -> warning.
std::optional<int> read_int(const fs::path& p, bool allow_negative, std::vector<std::string>& warn) {
  auto txt = read_file(p);
  if (!txt) return std::nullopt;
  auto v = parse_long(*txt, allow_negative);
  if (!v || *v > kMaxId) {
    warn.push_back(p.string() + ": malformed integer");
    return std::nullopt;
  }
  return static_cast<int>(*v);
}

// cpulist file: missing -> nullopt silently; present but malformed -> warning.
std::optional<std::vector<int>> read_list(const fs::path& p, std::vector<std::string>& warn) {
  auto txt = read_file(p);
  if (!txt) return std::nullopt;
  auto v = parse_cpulist(*txt);
  if (!v) warn.push_back(p.string() + ": malformed cpulist");
  return v;
}

bool contains(const std::vector<int>& sorted, int v) {
  return std::binary_search(sorted.begin(), sorted.end(), v);
}

// sched_getaffinity with a dynamically sized set (works beyond 1024 cpus).
std::optional<std::vector<int>> query_affinity(std::string& err) {
  for (int n = 1024; n <= (1 << 20); n *= 2) {
    cpu_set_t* set = CPU_ALLOC(static_cast<size_t>(n));
    if (!set) { err = "CPU_ALLOC failed"; return std::nullopt; }
    const size_t size = CPU_ALLOC_SIZE(static_cast<size_t>(n));
    CPU_ZERO_S(size, set);
    if (sched_getaffinity(0, size, set) == 0) {
      std::vector<int> out;
      for (int i = 0; i < n; ++i)
        if (CPU_ISSET_S(static_cast<size_t>(i), size, set)) out.push_back(i);
      CPU_FREE(set);
      return out;
    }
    const int e = errno;
    CPU_FREE(set);
    if (e != EINVAL) { err = std::strerror(e); return std::nullopt; }
    // EINVAL: mask larger than our buffer; retry bigger.
  }
  err = "affinity mask larger than supported";
  return std::nullopt;
}

struct RawNode {
  int id = -1;
  std::vector<int> cpus;
  std::vector<int> dist;
  bool has_mem = true;
};

// "Node 0 MemTotal:  8216304 kB" -> true if MemTotal > 0.
std::optional<bool> meminfo_has_memory(const fs::path& p) {
  auto txt = read_file(p);
  if (!txt) return std::nullopt;
  std::istringstream in(*txt);
  std::string line;
  while (std::getline(in, line)) {
    auto pos = line.find("MemTotal:");
    if (pos == std::string::npos) continue;
    std::istringstream rest(line.substr(pos + 9));
    long kb = -1;
    rest >> kb;
    if (rest.fail()) return std::nullopt;
    return kb > 0;
  }
  return std::nullopt;
}

// cgroup v2: "<quota|max> <period>" in cpu.max; v1: cfs_quota_us (-1 = none) + cfs_period_us.
double read_cgroup_cpu_limit(const fs::path& sysfs_root, std::vector<std::string>& warn) {
  auto from_pair = [&](const std::string& what, std::string_view quota, std::string_view period) -> double {
    quota = trim(quota);
    period = trim(period);
    if (quota == "max" || quota == "-1") return 0.0;
    auto q = parse_long(quota, false);
    auto p = parse_long(period, false);
    if (!q || !p || *p <= 0 || *q <= 0) {
      warn.push_back(what + ": malformed cpu quota; ignored");
      return 0.0;
    }
    return static_cast<double>(*q) / static_cast<double>(*p);
  };
  const fs::path cg = sysfs_root / "fs/cgroup";
  if (auto v2 = read_file(cg / "cpu.max")) {
    std::string_view sv = trim(*v2);
    size_t sp = sv.find_first_of(" \t");
    if (sp == std::string_view::npos) {
      warn.push_back((cg / "cpu.max").string() + ": malformed cpu quota; ignored");
      return 0.0;
    }
    return from_pair((cg / "cpu.max").string(), sv.substr(0, sp), sv.substr(sp + 1));
  }
  for (const char* dir : {"cpu", "cpu,cpuacct"}) {
    auto q = read_file(cg / dir / "cpu.cfs_quota_us");
    auto p = read_file(cg / dir / "cpu.cfs_period_us");
    if (q && p) return from_pair((cg / dir).string(), *q, *p);
  }
  return 0.0;
}

std::string json_escape(const std::string& s) {
  std::string o;
  for (unsigned char c : s) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (c < 0x20) { char b[8]; std::snprintf(b, sizeof b, "\\u%04x", c); o += b; }
        else o += static_cast<char>(c);
    }
  }
  return o;
}

std::string json_ints(const std::vector<int>& v) {
  std::string s = "[";
  for (size_t i = 0; i < v.size(); ++i) { if (i) s += ","; s += std::to_string(v[i]); }
  return s + "]";
}

}  // namespace

// ---------------------------------------------------------------- parsing

std::optional<std::vector<int>> parse_cpulist(std::string_view s) {
  s = trim(s);
  std::vector<int> out;
  if (s.empty()) return out;

  std::vector<std::pair<long, long>> intervals;
  size_t pos = 0;
  while (true) {
    size_t comma = s.find(',', pos);
    std::string_view tok = trim(s.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos));
    if (tok.empty()) return std::nullopt;  // "1,,2" or trailing comma
    long lo, hi;
    size_t dash = tok.find('-');
    if (dash == std::string_view::npos) {
      auto v = parse_long(tok, false);
      if (!v) return std::nullopt;
      lo = hi = *v;
    } else {
      auto a = parse_long(tok.substr(0, dash), false);
      auto b = parse_long(tok.substr(dash + 1), false);
      if (!a || !b || *a > *b) return std::nullopt;
      lo = *a; hi = *b;
    }
    if (hi > kMaxId) return std::nullopt;
    intervals.emplace_back(lo, hi);
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  // Merge first, expand once: bounds the work regardless of token count.
  std::sort(intervals.begin(), intervals.end());
  long cur_lo = intervals[0].first, cur_hi = intervals[0].second;
  auto flush = [&] { for (long i = cur_lo; i <= cur_hi; ++i) out.push_back(static_cast<int>(i)); };
  for (size_t i = 1; i < intervals.size(); ++i) {
    if (intervals[i].first <= cur_hi + 1) cur_hi = std::max(cur_hi, intervals[i].second);
    else { flush(); cur_lo = intervals[i].first; cur_hi = intervals[i].second; }
  }
  flush();
  return out;
}

// -------------------------------------------------------------- Topology

const CpuInfo* Topology::cpu(int id) const {
  auto it = std::lower_bound(cpus.begin(), cpus.end(), id,
                             [](const CpuInfo& c, int v) { return c.id < v; });
  return (it != cpus.end() && it->id == id) ? &*it : nullptr;
}

const NodeInfo* Topology::node(int id) const {
  auto it = std::lower_bound(nodes.begin(), nodes.end(), id,
                             [](const NodeInfo& n, int v) { return n.id < v; });
  return (it != nodes.end() && it->id == id) ? &*it : nullptr;
}

size_t Topology::physical_core_count() const {
  int mx = -1;
  for (const auto& c : cpus) mx = std::max(mx, c.core);
  return static_cast<size_t>(mx + 1);
}

bool Topology::mem_node_allowed(int node_id) const { return contains(allowed_mem_nodes, node_id); }

int Topology::node_distance(int from, int to) const {
  const NodeInfo* f = node(from);
  if (!f || f->distance.size() != nodes.size()) return -1;
  for (size_t j = 0; j < nodes.size(); ++j)
    if (nodes[j].id == to) return f->distance[j];
  return -1;
}

std::string Topology::to_json() const {
  std::string s = "{";
  s += "\"numa_info_available\":" + std::string(numa_info_available ? "true" : "false");
  s += ",\"physical_cores\":" + std::to_string(physical_core_count());
  s += ",\"cgroup_cpu_limit\":" + std::to_string(cgroup_cpu_limit);
  s += ",\"cpus\":[";
  for (size_t i = 0; i < cpus.size(); ++i) {
    const auto& c = cpus[i];
    if (i) s += ",";
    s += "{\"id\":" + std::to_string(c.id) + ",\"core\":" + std::to_string(c.core) +
         ",\"package\":" + std::to_string(c.package) + ",\"node\":" + std::to_string(c.node) +
         ",\"smt_siblings\":" + json_ints(c.smt_siblings) + "}";
  }
  s += "],\"nodes\":[";
  for (size_t i = 0; i < nodes.size(); ++i) {
    const auto& n = nodes[i];
    if (i) s += ",";
    s += "{\"id\":" + std::to_string(n.id) + ",\"cpus\":" + json_ints(n.cpus) +
         ",\"has_memory\":" + std::string(n.has_memory ? "true" : "false") +
         ",\"distance\":" + json_ints(n.distance) + "}";
  }
  s += "],\"allowed_mem_nodes\":" + json_ints(allowed_mem_nodes) + ",\"warnings\":[";
  for (size_t i = 0; i < warnings.size(); ++i) {
    if (i) s += ",";
    s += "\"" + json_escape(warnings[i]) + "\"";
  }
  return s + "]}";
}

std::string Topology::to_text() const {
  std::ostringstream o;
  o << "permitted cpus: " << cpus.size() << ", physical cores: " << physical_core_count()
    << ", numa nodes: " << nodes.size()
    << (numa_info_available ? "" : " (synthetic: NUMA info unavailable)");
  if (cgroup_cpu_limit > 0) o << ", cgroup cpu limit: " << cgroup_cpu_limit;
  o << "\n";
  for (const auto& n : nodes) {
    o << "  node " << n.id << (n.has_memory ? "" : " [no memory]") << " cpus=" << json_ints(n.cpus);
    if (!n.distance.empty()) o << " distance=" << json_ints(n.distance);
    o << "\n";
  }
  o << "  allocatable nodes: " << json_ints(allowed_mem_nodes) << "\n";
  for (const auto& c : cpus)
    o << "  cpu " << c.id << ": core=" << c.core << " package=" << c.package
      << " node=" << c.node << " smt=" << json_ints(c.smt_siblings) << "\n";
  for (const auto& w : warnings) o << "  warning: " << w << "\n";
  return o.str();
}

const Topology& Topology::system() {
  static const Topology t = discover();
  return t;
}

// -------------------------------------------------------------- discover

Topology discover(const DiscoverOptions& opt) {
  Topology t;
  auto& warn = t.warnings;
  const fs::path cpu_dir = opt.sysfs_root / "devices/system/cpu";
  const fs::path node_dir = opt.sysfs_root / "devices/system/node";

  // 1. Permitted CPUs: the affinity mask is the authority.
  std::vector<int> allowed;
  if (opt.affinity) {
    allowed = *opt.affinity;
    for (int c : allowed)
      if (c < 0) throw std::invalid_argument("negative cpu id in affinity list");
    std::sort(allowed.begin(), allowed.end());
    allowed.erase(std::unique(allowed.begin(), allowed.end()), allowed.end());
    if (allowed.empty()) throw std::invalid_argument("empty affinity list");
  } else {
    std::string err;
    if (auto a = query_affinity(err)) allowed = std::move(*a);
    else warn.push_back("sched_getaffinity failed (" + err + "); falling back to sysfs online list");
  }

  // 2. Intersect with online CPUs (offline cpus cannot run workers).
  auto online = read_list(cpu_dir / "online", warn);
  if (allowed.empty()) {
    if (!online || online->empty()) throw std::runtime_error("cannot determine any usable cpu");
    allowed = *online;
  } else if (online) {
    std::vector<int> kept;
    for (int c : allowed) {
      if (contains(*online, c)) kept.push_back(c);
      else warn.push_back("cpu" + std::to_string(c) + " is in the affinity mask but offline; ignored");
    }
    allowed = std::move(kept);
  }
  if (allowed.empty()) throw std::runtime_error("no permitted online cpu");

  // 3. Per-CPU topology. Core identity prefers the kernel's sibling list; falls
  // back to (package, core_id); finally to "each cpu is its own core".
  using CoreKey = std::tuple<int, int, int>;
  std::map<CoreKey, int> core_index;
  t.cpus.reserve(allowed.size());
  for (int id : allowed) {
    CpuInfo ci;
    ci.id = id;
    const fs::path base = cpu_dir / ("cpu" + std::to_string(id)) / "topology";
    ci.package = read_int(base / "physical_package_id", true, warn).value_or(-1);
    auto core_id = read_int(base / "core_id", true, warn);
    auto sib = read_list(base / "thread_siblings_list", warn);

    CoreKey key{2, id, 0};
    if (sib && !sib->empty() && contains(*sib, id)) {
      key = {0, sib->front(), 0};
    } else {
      if (sib) warn.push_back("cpu" + std::to_string(id) + ": sibling list empty or excludes itself");
      if (core_id && ci.package >= 0) key = {1, ci.package, *core_id};
    }
    auto ins = core_index.emplace(key, static_cast<int>(core_index.size()));
    ci.core = ins.first->second;
    t.cpus.push_back(std::move(ci));
  }
  for (auto& c : t.cpus)
    for (const auto& o : t.cpus)
      if (o.core == c.core) c.smt_siblings.push_back(o.id);  // cpus already sorted by id

  t.cgroup_cpu_limit = read_cgroup_cpu_limit(opt.sysfs_root, warn);

  // 4. NUMA nodes.
  std::vector<int> ids;
  {
    std::error_code ec;
    for (fs::directory_iterator it(node_dir, ec), end; !ec && it != end; it.increment(ec)) {
      const std::string name = it->path().filename().string();
      if (name.size() > 4 && name.compare(0, 4, "node") == 0)
        if (auto n = parse_long(std::string_view(name).substr(4), false); n && *n <= kMaxId)
          ids.push_back(static_cast<int>(*n));
    }
  }
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  if (auto on = read_list(node_dir / "online", warn)) {
    std::vector<int> f;
    for (int n : ids) if (contains(*on, n)) f.push_back(n);
    ids = std::move(f);
  }

  bool collapse = ids.empty();
  std::vector<RawNode> raw;
  if (!collapse) {
    auto with_mem = read_list(node_dir / "has_memory", warn);
    for (int n : ids) {
      RawNode r;
      r.id = n;
      const fs::path nd = node_dir / ("node" + std::to_string(n));
      auto cl = read_list(nd / "cpulist", warn);
      if (!cl) { warn.push_back("node" + std::to_string(n) + ": cpulist missing or malformed"); collapse = true; break; }
      r.cpus = std::move(*cl);

      if (with_mem) r.has_mem = contains(*with_mem, n);
      else if (auto m = meminfo_has_memory(nd / "meminfo")) r.has_mem = *m;
      else { r.has_mem = true; warn.push_back("node" + std::to_string(n) + ": cannot tell whether it has memory; assuming yes"); }

      if (auto txt = read_file(nd / "distance")) {
        std::istringstream in(*txt);
        std::vector<int> d;
        long v;
        while (in >> v) d.push_back(static_cast<int>(v));
        if (in.eof() && d.size() == ids.size()) r.dist = std::move(d);
        else warn.push_back("node" + std::to_string(n) + ": distance row malformed or wrong length");
      }
      raw.push_back(std::move(r));
    }
  }

  // Every permitted cpu must be claimed by exactly one node, else we cannot trust the map.
  std::map<int, int> cpu_node;
  if (!collapse) {
    for (int c : allowed) {
      int claims = 0, owner = -1;
      for (const auto& r : raw)
        if (contains(r.cpus, c)) { ++claims; owner = r.id; }
      if (claims != 1) {
        warn.push_back("cpu" + std::to_string(c) + " is claimed by " + std::to_string(claims) +
                       " nodes; NUMA map untrusted");
        collapse = true;
        break;
      }
      cpu_node[c] = owner;
    }
  }

  std::vector<RawNode*> kept;
  if (!collapse) {
    for (auto& r : raw) {
      bool has_permitted = false;
      for (int c : r.cpus) if (cpu_node.count(c) && cpu_node[c] == r.id) { has_permitted = true; break; }
      if (has_permitted || r.has_mem) kept.push_back(&r);
    }
    if (kept.empty()) { warn.push_back("no node with permitted cpus or memory"); collapse = true; }
  }

  if (collapse) {
    t.numa_info_available = false;
    NodeInfo n;
    n.id = 0;
    n.cpus = allowed;
    n.has_memory = true;
    t.nodes.push_back(std::move(n));
    for (auto& c : t.cpus) c.node = 0;
    t.allowed_mem_nodes = {0};
    return t;
  }

  t.numa_info_available = true;
  for (RawNode* r : kept) {
    NodeInfo n;
    n.id = r->id;
    n.has_memory = r->has_mem;
    for (int c : allowed) if (cpu_node[c] == r->id) n.cpus.push_back(c);
    if (!r->dist.empty()) {
      for (RawNode* other : kept) {
        size_t pos = static_cast<size_t>(std::find(ids.begin(), ids.end(), other->id) - ids.begin());
        n.distance.push_back(r->dist[pos]);  // dist.size() == ids.size() was checked
      }
    }
    t.nodes.push_back(std::move(n));
  }
  for (auto& c : t.cpus) c.node = cpu_node[c.id];

  // 5. Memory nodes we may actually allocate from.
  std::vector<int> mem_nodes;
  for (const auto& n : t.nodes) if (n.has_memory) mem_nodes.push_back(n.id);
  std::optional<std::vector<int>> mems;
  if (auto st = read_file(opt.proc_root / "self/status")) {
    std::istringstream in(*st);
    std::string line;
    const std::string key = "Mems_allowed_list:";
    while (std::getline(in, line)) {
      if (line.compare(0, key.size(), key) == 0) { mems = parse_cpulist(line.substr(key.size())); break; }
    }
  }
  if (mems) {
    for (int n : mem_nodes) if (contains(*mems, n)) t.allowed_mem_nodes.push_back(n);
    if (t.allowed_mem_nodes.empty()) warn.push_back("Mems_allowed excludes every node with memory");
  } else {
    warn.push_back("Mems_allowed_list unavailable; assuming all memory nodes are allowed");
    t.allowed_mem_nodes = mem_nodes;
  }
  return t;
}

}  // namespace numart

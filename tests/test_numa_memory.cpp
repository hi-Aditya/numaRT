// Tests for NumaBuffer and the placement queries.
#include <sched.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <functional>
#include <numeric>
#include <sstream>
#include <thread>

#include "numart/numa_memory.hpp"
#include "synth_topology.hpp"
#include "test_harness.hpp"

using namespace numart;

namespace {

const size_t kPage = page_size();

// Run fn on a fresh thread pinned to `cpu`. Returns false if pinning is refused.
bool run_pinned(int cpu, const std::function<void()>& fn) {
  std::atomic<bool> pinned{false};
  std::thread t([&] {
    cpu_set_t s;
    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    if (sched_setaffinity(0, sizeof(s), &s) != 0) return;
    pinned = true;
    fn();
  });
  t.join();
  return pinned;
}

// One representative permitted cpu per node that has cpus.
std::vector<std::pair<int, int>> node_cpu_pairs() {  // (node, cpu)
  std::vector<std::pair<int, int>> v;
  for (const auto& n : Topology::system().nodes) {
    if (!n.cpus.empty()) v.emplace_back(n.id, n.cpus.front());
  }
  return v;
}

size_t resident_bytes() {
  std::ifstream f("/proc/self/statm");
  size_t total = 0, res = 0;
  f >> total >> res;
  return res * kPage;
}

bool is_mapped(const void* p) {
  // msync on an unmapped range fails with ENOMEM.
  return ::msync(const_cast<void*>(p), kPage, MS_ASYNC) == 0;
}

// Does the mapping containing p carry VM_NOHUGEPAGE ("nh")?  nullopt = cannot tell.
std::optional<bool> has_nohugepage_flag(const void* p) {
  std::ifstream f("/proc/self/smaps");
  std::string line;
  const auto a = reinterpret_cast<uintptr_t>(p);
  bool in = false;
  while (std::getline(f, line)) {
    uintptr_t lo = 0, hi = 0;
    if (std::sscanf(line.c_str(), "%lx-%lx ", &lo, &hi) == 2) {
      in = a >= lo && a < hi;
    } else if (in && line.rfind("VmFlags:", 0) == 0) {
      std::istringstream ss(line.substr(8));
      std::string tok;
      while (ss >> tok) if (tok == "nh") return true;
      return false;
    }
  }
  return std::nullopt;
}

Topology two_node_synth() {
  Topology t = tsupport::synth({{tsupport::cores(0, 1)}, {tsupport::cores(1, 1)}});
  return t;
}

}  // namespace

// ---------------------------------------------------------------- ownership / basics

TEST(rounds_to_pages_and_reads_zero) {
  NumaBuffer b = NumaBuffer::allocate(1);
  REQUIRE(b);
  CHECK_EQ(b.size(), size_t{1});
  CHECK_EQ(b.mapped_size(), kPage);
  CHECK_EQ(reinterpret_cast<uintptr_t>(b.data()) % kPage, uintptr_t{0});
  CHECK(!b.fell_back());
  CHECK(b.placement() == Placement::Default);

  NumaBuffer c = NumaBuffer::allocate(kPage + 1);
  CHECK_EQ(c.mapped_size(), 2 * kPage);
  NumaBuffer d = NumaBuffer::allocate(3 * kPage);
  CHECK_EQ(d.mapped_size(), 3 * kPage);

  const auto* p = static_cast<const unsigned char*>(c.data());
  size_t nonzero = 0;
  for (size_t i = 0; i < c.mapped_size(); ++i) nonzero += p[i] != 0;
  CHECK_EQ(nonzero, size_t{0});
  // The whole page-rounded region is writable, not only `size()`.
  std::memset(c.data(), 0xAB, c.mapped_size());
}

TEST(bad_sizes_are_rejected) {
  CHECK_THROWS(NumaBuffer::allocate(0), std::invalid_argument);
  CHECK_THROWS(NumaBuffer::allocate_on_node(0, 0), std::invalid_argument);
  CHECK_THROWS(NumaBuffer::allocate_interleaved(0), std::invalid_argument);
  CHECK_THROWS(NumaBuffer::allocate(SIZE_MAX), std::length_error);
  CHECK_THROWS(NumaBuffer::allocate(SIZE_MAX - kPage + 2), std::length_error);
  // Not representable by the address space: the kernel refuses, we report errno.
  CHECK_THROWS(NumaBuffer::allocate(size_t{1} << 62), std::system_error);
}

TEST(destruction_unmaps) {
  const void* addr;
  {
    NumaBuffer b = NumaBuffer::allocate(4 * kPage);
    addr = b.data();
    CHECK(is_mapped(addr));
  }
  CHECK(!is_mapped(addr));
}

TEST(move_semantics_transfer_ownership_exactly_once) {
  NumaBuffer a = NumaBuffer::allocate_on_node(2 * kPage, 0);
  void* pa = a.data();
  NumaBuffer b(std::move(a));
  CHECK(!a);
  CHECK(a.data() == nullptr);
  CHECK_EQ(a.size(), size_t{0});
  CHECK(b.data() == pa);
  CHECK(b.placement() == Placement::Bound);
  CHECK(is_mapped(pa));

  NumaBuffer c = NumaBuffer::allocate(kPage);
  void* pc = c.data();
  c = std::move(b);  // c's old region must be released
  CHECK(!is_mapped(pc));
  CHECK(c.data() == pa);
  CHECK(!b);

  NumaBuffer& self = c;
  c = std::move(self);  // self-move must not free anything
  CHECK(c.data() == pa);
  CHECK(is_mapped(pa));

  NumaBuffer empty;
  CHECK(!empty);
  CHECK(empty.page_nodes().empty());
  empty.touch(0, 0);  // no-op on an empty buffer
}

TEST(memory_is_returned_to_the_os) {
  const size_t n = 64u << 20;
  const size_t before = resident_bytes();
  size_t during = 0;
  {
    NumaBuffer b = NumaBuffer::allocate(n);
    b.touch();
    during = resident_bytes();
  }
  const size_t after = resident_bytes();
  CHECK(during >= before + n - (2u << 20));
  CHECK(after + (n - (4u << 20)) <= during);
}

TEST(touch_ranges_and_content_preservation) {
  NumaBuffer b = NumaBuffer::allocate(8 * kPage);
  REQUIRE(b);
  // Untouched everywhere.
  auto s0 = b.placement_summary();
  CHECK_EQ(s0.untouched, size_t{8});

  // [kPage+1, 2*kPage+1) overlaps pages 1 and 2 only.
  b.touch(kPage + 1, kPage);
  const auto v = b.page_nodes();
  REQUIRE(v.size() == 8);
  for (size_t i = 0; i < 8; ++i) {
    if (i == 1 || i == 2) CHECK(v[i] >= 0);
    else CHECK_EQ(v[i], -ENOENT);
  }
  CHECK_THROWS(b.touch(8 * kPage - 1, 2), std::out_of_range);
  CHECK_THROWS(b.touch(9 * kPage, 0), std::out_of_range);
  b.touch(8 * kPage, 0);  // empty range at the very end is fine

  // touch() must not clobber data already written.
  auto* p = static_cast<unsigned char*>(b.data());
  for (size_t i = 0; i < b.mapped_size(); ++i) p[i] = static_cast<unsigned char>(i * 7 + 1);
  b.touch();
  size_t bad = 0;
  for (size_t i = 0; i < b.mapped_size(); ++i) bad += p[i] != static_cast<unsigned char>(i * 7 + 1);
  CHECK_EQ(bad, size_t{0});
}

TEST(huge_pages_are_disabled_by_default) {
  NumaBuffer off = NumaBuffer::allocate(4u << 20);
  NumaBuffer on = NumaBuffer::allocate(4u << 20, AllocOptions{.allow_huge_pages = true});
  const auto f_off = has_nohugepage_flag(off.data());
  const auto f_on = has_nohugepage_flag(on.data());
  if (!f_off) SKIP("cannot read VmFlags from /proc/self/smaps on this kernel");
  if (!*f_off && !std::ifstream("/sys/kernel/mm/transparent_hugepage/enabled")) {
    SKIP("kernel has no THP: MADV_NOHUGEPAGE is not applicable");
  }
  CHECK(*f_off);
  CHECK(f_on && !*f_on);
}

// ---------------------------------------------------------------- query helpers

TEST(page_nodes_edge_cases) {
  NumaBuffer b = NumaBuffer::allocate(10 * kPage);
  b.touch();
  CHECK(page_nodes(b.data(), 0).empty());
  CHECK_EQ(page_nodes(b.data(), 10 * kPage).size(), size_t{10});
  CHECK_EQ(page_nodes(b.data(), 10 * kPage, 1).size(), size_t{10});  // stride < page == page
  CHECK_EQ(page_nodes(b.data(), 10 * kPage, 3 * kPage).size(), size_t{4});  // pages 0,3,6,9
  CHECK_EQ(page_nodes(b.data(), 1).size(), size_t{1});
  // A range that starts mid-page and ends mid-next-page covers two pages.
  const auto* mid = static_cast<const char*>(b.data()) + kPage - 1;
  CHECK_EQ(page_nodes(mid, 2).size(), size_t{2});
  // Unmapped memory: per-page error, not an exception, not a bogus node.
  void* hole;
  {
    NumaBuffer t = NumaBuffer::allocate(kPage);
    hole = t.data();
  }
  const auto v = page_nodes(hole, kPage);
  REQUIRE(v.size() == 1);
  CHECK(v[0] < 0);
  CHECK(v[0] != -ENOENT);
}

TEST(summarize_counts_everything) {
  const auto s = summarize({0, 1, 1, -ENOENT, -EFAULT, 3, -ENOENT});
  CHECK_EQ(s.on_node(0), size_t{1});
  CHECK_EQ(s.on_node(1), size_t{2});
  CHECK_EQ(s.on_node(2), size_t{0});
  CHECK_EQ(s.on_node(3), size_t{1});
  CHECK_EQ(s.untouched, size_t{2});
  CHECK_EQ(s.errors, size_t{1});
  CHECK_EQ(s.sampled(), size_t{7});
  CHECK_EQ(s.per_node.size(), size_t{3});
  CHECK_EQ(summarize({}).sampled(), size_t{0});
}

TEST(current_node_matches_topology_for_a_pinned_thread) {
  const auto& t = Topology::system();
  for (const auto& [node, cpu] : node_cpu_pairs()) {
    std::optional<int> got;
    if (!run_pinned(cpu, [&] { got = current_node(); })) SKIP("cannot pin to cpu " + std::to_string(cpu));
    REQUIRE(got.has_value());
    CHECK_EQ(*got, t.cpu(cpu)->node);
    CHECK_EQ(*got, node);
  }
}

// ---------------------------------------------------------------- first touch and placement (real kernel)

TEST(first_touch_places_on_the_toucher_node) {
  for (const auto& [node, cpu] : node_cpu_pairs()) {
    NumaBuffer b = NumaBuffer::allocate(32 * kPage);
    CHECK_EQ(b.placement_summary().untouched, size_t{32});  // nothing is placed by allocation itself
    if (!run_pinned(cpu, [&] { b.touch(); })) SKIP("cannot pin to cpu " + std::to_string(cpu));
    const auto s = b.placement_summary();
    CHECK_EQ(s.on_node(node), size_t{32});
    CHECK_EQ(s.untouched, size_t{0});
    CHECK_EQ(s.errors, size_t{0});
  }
}

TEST(bind_wins_over_first_touch_for_every_cpu_node_and_memory_node_pair) {
  const auto pairs = node_cpu_pairs();
  const auto& mem_nodes = Topology::system().allowed_mem_nodes;
  size_t combos = 0;
  for (int mem : mem_nodes) {
    for (const auto& [cnode, cpu] : pairs) {
      NumaBuffer b = NumaBuffer::allocate_on_node(32 * kPage, mem);
      REQUIRE(!b.fell_back());
      CHECK(b.placement() == Placement::Bound);
      CHECK_EQ(b.requested_nodes(), std::vector<int>{mem});
      if (!run_pinned(cpu, [&] { b.touch(); })) SKIP("cannot pin to cpu " + std::to_string(cpu));
      const auto s = b.placement_summary();
      if (s.on_node(mem) != 32) NUMART_FAIL_("cpu-node " << cnode << " mem-node " << mem << ": " << s.to_string());
      ++combos;
    }
  }
  CHECK(combos >= 1);
}

TEST(interleave_spreads_pages_evenly) {
  const auto& t = Topology::system();
  NumaBuffer b = NumaBuffer::allocate_interleaved(64 * kPage);  // all allowed nodes
  REQUIRE(!b.fell_back());
  CHECK(b.placement() == Placement::Interleaved);
  CHECK_EQ(b.requested_nodes(), t.allowed_mem_nodes);
  b.touch();
  const auto s = b.placement_summary();
  CHECK_EQ(s.errors + s.untouched, size_t{0});
  size_t lo = SIZE_MAX, hi = 0, total = 0;
  for (int n : t.allowed_mem_nodes) {
    lo = std::min(lo, s.on_node(n));
    hi = std::max(hi, s.on_node(n));
    total += s.on_node(n);
  }
  CHECK_EQ(total, size_t{64});
  CHECK(hi - lo <= 1);
}

TEST(policy_is_visible_through_get_mempolicy) {
  const auto& t = Topology::system();
  const int n0 = t.allowed_mem_nodes.front();
  NumaBuffer plain = NumaBuffer::allocate(kPage);
  const auto pp = memory_policy_at(plain.data());
  REQUIRE(pp.has_value());
  CHECK(pp->mode == PolicyMode::Default);

  NumaBuffer bound = NumaBuffer::allocate_on_node(kPage, n0);
  const auto pb = memory_policy_at(bound.data());
  REQUIRE(pb.has_value());
  CHECK(pb->mode == PolicyMode::Bind);
  CHECK_EQ(pb->nodes, std::vector<int>{n0});

  NumaBuffer il = NumaBuffer::allocate_interleaved(kPage);
  const auto pi = memory_policy_at(il.data());
  REQUIRE(pi.has_value());
  CHECK(pi->mode == PolicyMode::Interleave);
  CHECK_EQ(pi->nodes, t.allowed_mem_nodes);

  CHECK(!memory_policy_at(nullptr).has_value());  // not mapped
}

TEST(interleave_dedups_and_sorts_requested_nodes) {
  const auto& t = Topology::system();
  const int n0 = t.allowed_mem_nodes.front();
  NumaBuffer b = NumaBuffer::allocate_interleaved(4 * kPage, {n0, n0, n0});
  CHECK(!b.fell_back());
  CHECK_EQ(b.requested_nodes(), std::vector<int>{n0});
}

// ---------------------------------------------------------------- fallback paths

TEST(node_the_kernel_does_not_have_falls_back_with_a_reason) {
  // Synthetic topology claims node 1 is allocatable; the real kernel here (1 node) says EINVAL.
  const Topology synth = two_node_synth();
  const auto& real = Topology::system();
  if (real.node(1)) SKIP("real node 1 exists: this fallback path needs a kernel without it");
  AllocOptions o;
  o.topology = &synth;
  NumaBuffer b = NumaBuffer::allocate_on_node(4 * kPage, 1, o);
  REQUIRE(b);
  CHECK(b.fell_back());
  CHECK(b.placement() == Placement::Default);
  CHECK(b.fallback_reason().find("mbind failed") != std::string::npos);
  CHECK_EQ(b.requested_nodes(), std::vector<int>{1});
  const auto p = memory_policy_at(b.data());
  REQUIRE(p.has_value());
  CHECK(p->mode == PolicyMode::Default);
  b.touch();  // still a perfectly usable buffer
  CHECK_EQ(b.placement_summary().errors, size_t{0});

  o.fallback = Fallback::Forbidden;
  CHECK_THROWS(NumaBuffer::allocate_on_node(4 * kPage, 1, o), std::runtime_error);
}

TEST(nodes_outside_the_topology_or_not_allowed_never_reach_the_kernel) {
  Topology t = two_node_synth();
  AllocOptions o;
  o.topology = &t;
  o.test_mbind_errno = EIO;

  NumaBuffer neg = NumaBuffer::allocate_on_node(kPage, -1, o);
  CHECK(neg.fell_back());
  CHECK(neg.fallback_reason().find("out of range") != std::string::npos);

  NumaBuffer huge = NumaBuffer::allocate_on_node(kPage, 5000, o);
  CHECK(huge.fell_back());
  CHECK(huge.fallback_reason().find("out of range") != std::string::npos);

  NumaBuffer unk = NumaBuffer::allocate_on_node(kPage, 7, o);
  CHECK(unk.fell_back());
  CHECK(unk.fallback_reason().find("not in the topology") != std::string::npos);

  t.allowed_mem_nodes = {0};
  NumaBuffer deny = NumaBuffer::allocate_on_node(kPage, 1, o);
  CHECK(deny.fell_back());
  CHECK(deny.fallback_reason().find("not an allowed memory node") != std::string::npos);

  // Mixed interleave list: one bad node poisons the request (no partial placement).
  NumaBuffer mixed = NumaBuffer::allocate_interleaved(kPage, {0, 1}, o);
  CHECK(mixed.fell_back());
  CHECK(mixed.fallback_reason().find("not an allowed memory node") != std::string::npos);

  t.allowed_mem_nodes.clear();
  NumaBuffer none = NumaBuffer::allocate_interleaved(kPage, {}, o);
  CHECK(none.fell_back());
  CHECK(none.fallback_reason().find("no memory node") != std::string::npos);
}

TEST(injected_kernel_errors_fall_back_or_throw_without_leaking) {
  const int n0 = Topology::system().allowed_mem_nodes.front();
  for (int e : {EPERM, ENOSYS, EINVAL, ENOMEM}) {
    AllocOptions o;
    o.test_mbind_errno = e;
    NumaBuffer b = NumaBuffer::allocate_on_node(kPage, n0, o);
    CHECK(b.fell_back());
    CHECK(b.placement() == Placement::Default);
    CHECK(b.fallback_reason().find("errno " + std::to_string(e)) != std::string::npos);
    const auto p = memory_policy_at(b.data());  // the syscall was NOT made
    REQUIRE(p.has_value());
    CHECK(p->mode == PolicyMode::Default);

    NumaBuffer il = NumaBuffer::allocate_interleaved(kPage, {}, o);
    CHECK(il.fell_back());
  }

  AllocOptions strict;
  strict.fallback = Fallback::Forbidden;
  strict.test_mbind_errno = EPERM;
  auto vm_kb = [] {
    std::ifstream st("/proc/self/status");
    std::string line;
    size_t kb = 0;
    while (std::getline(st, line)) if (line.rfind("VmSize:", 0) == 0) kb = std::stoul(line.substr(7));
    return kb;
  };
  // Relative measurement: sanitizers inflate absolute VmSize with shadow memory, but a leak of
  // 2000 x 1 MiB mappings would add ~2 GiB regardless.
  const size_t vm_before = vm_kb();
  for (int i = 0; i < 2000; ++i) {
    bool threw = false;
    try {
      (void)NumaBuffer::allocate_on_node(1u << 20, n0, strict);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    if (!threw) { NUMART_FAIL_("strict mode did not throw"); break; }
  }
  CHECK(vm_kb() < vm_before + 256u * 1024);  // < 256 MiB growth (leak would be ~2 GiB)
}

TEST(nodemask_layout_matches_the_kernel_abi) {
  using detail::NodeMask;
  const size_t bits = sizeof(unsigned long) * 8;
  NodeMask a({0});
  CHECK_EQ(a.nbits, bits);
  CHECK_EQ(a.words.size(), size_t{1});
  CHECK_EQ(a.words[0], 1UL);
  CHECK_EQ(a.maxnode_arg(), bits + 1);

  NodeMask b({1, 3});
  CHECK_EQ(b.words[0], 0b1010UL);
  CHECK(b.test(1) && b.test(3) && !b.test(0) && !b.test(2) && !b.test(64000) && !b.test(-1));

  // Ids that need a second/third word (no test machine has these nodes; the layout must still be right).
  NodeMask c({static_cast<int>(bits) - 1, static_cast<int>(bits), static_cast<int>(2 * bits) + 2});
  CHECK_EQ(c.words.size(), size_t{3});
  CHECK_EQ(c.words[0], 1UL << (bits - 1));
  CHECK_EQ(c.words[1], 1UL);
  CHECK_EQ(c.words[2], 1UL << 2);
  CHECK_EQ(c.maxnode_arg(), 3 * bits + 1);
  CHECK(c.test(static_cast<int>(bits)) && c.test(static_cast<int>(2 * bits) + 2) && !c.test(static_cast<int>(2 * bits) + 1));
}

TEST(memory_policy_decoding_covers_every_mode_and_ignores_mode_flags) {
  // Set policies with the raw syscall so the decoder is tested independently of NumaBuffer.
  const int n0 = Topology::system().allowed_mem_nodes.front();
  NumaBuffer b = NumaBuffer::allocate(kPage);
  unsigned long mask = 1UL << n0;
  auto set = [&](int mode, unsigned long* m) {
    return ::syscall(SYS_mbind, b.data(), b.mapped_size(), mode, m, 8 * sizeof(unsigned long) + 1, 0U);
  };
  REQUIRE(set(2 /*BIND*/ | (1 << 15) /*MPOL_F_STATIC_NODES*/, &mask) == 0);
  auto p = memory_policy_at(b.data());
  REQUIRE(p.has_value());
  CHECK(p->mode == PolicyMode::Bind);
  CHECK_EQ(p->nodes, std::vector<int>{n0});

  REQUIRE(set(1 /*PREFERRED*/, &mask) == 0);
  p = memory_policy_at(b.data());
  REQUIRE(p.has_value());
  CHECK(p->mode == PolicyMode::Preferred);
  CHECK_EQ(p->nodes, std::vector<int>{n0});

  REQUIRE(set(4 /*LOCAL*/, nullptr) == 0);
  p = memory_policy_at(b.data());
  REQUIRE(p.has_value());
  CHECK(p->mode == PolicyMode::Local);
  CHECK(p->nodes.empty());

  REQUIRE(set(0 /*DEFAULT*/, nullptr) == 0);
  p = memory_policy_at(b.data());
  REQUIRE(p.has_value());
  CHECK(p->mode == PolicyMode::Default);
}

// ---------------------------------------------------------------- multi-node (loud skip on 1 node)

TEST(multinode_placement_actually_differs_by_node) {
  const auto& t = Topology::system();
  std::vector<int> nodes;
  for (int n : t.allowed_mem_nodes) if (t.node(n) && !t.node(n)->cpus.empty()) nodes.push_back(n);
  if (nodes.size() < 2) {
    SKIP("this machine exposes " + std::to_string(nodes.size()) +
         " NUMA node(s) with cpus; placement-differs assertions need >= 2 (run scripts/t1 or real hardware)");
  }
  const auto pairs = node_cpu_pairs();
  // Same cpu, different bound nodes -> different pages. Different cpus, same bound node -> same pages.
  NumaBuffer a = NumaBuffer::allocate_on_node(16 * kPage, nodes[0]);
  NumaBuffer b = NumaBuffer::allocate_on_node(16 * kPage, nodes[1]);
  REQUIRE(run_pinned(pairs[0].second, [&] { a.touch(); b.touch(); }));
  CHECK_EQ(a.placement_summary().on_node(nodes[0]), size_t{16});
  CHECK_EQ(b.placement_summary().on_node(nodes[1]), size_t{16});

  // First touch from node X lands on X for each node (the locality default the runtime relies on).
  for (const auto& [node, cpu] : pairs) {
    NumaBuffer f = NumaBuffer::allocate(16 * kPage);
    REQUIRE(run_pinned(cpu, [&] { f.touch(); }));
    CHECK_EQ(f.placement_summary().on_node(node), size_t{16});
  }

  // Interleave across exactly two nodes alternates.
  NumaBuffer il = NumaBuffer::allocate_interleaved(32 * kPage, {nodes[0], nodes[1]});
  il.touch();
  const auto s = il.placement_summary();
  CHECK_EQ(s.on_node(nodes[0]), size_t{16});
  CHECK_EQ(s.on_node(nodes[1]), size_t{16});

  // Memory bound to a node stays there even when touched by a remote cpu, and a remote touch of
  // a DEFAULT buffer still lands on the toucher (not on the allocator's) node.
  NumaBuffer d = NumaBuffer::allocate(16 * kPage);
  REQUIRE(run_pinned(node_cpu_pairs().back().second, [&] { d.touch(); }));
  CHECK_EQ(d.placement_summary().on_node(node_cpu_pairs().back().first), size_t{16});
}

int main(int argc, char** argv) { return numart_test::run(argc, argv); }

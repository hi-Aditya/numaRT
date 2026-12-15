#include "numart/numa_memory.hpp"

#include <linux/mempolicy.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace numart {

namespace {

constexpr int kMaxNodeBits = 1024;
constexpr size_t kBitsPerLong = sizeof(unsigned long) * 8;
constexpr size_t kMovePagesBatch = 4096;

[[noreturn]] void throw_errno(int e, const char* what) { throw std::system_error(e, std::generic_category(), what); }

std::string errno_text(int e) {
  std::ostringstream o;
  o << std::strerror(e) << " (errno " << e << ")";
  return o.str();
}

long sys_mbind(void* addr, size_t len, int mode, const detail::NodeMask& m) {
  return ::syscall(SYS_mbind, addr, len, mode, m.words.data(), m.maxnode_arg(), 0U);
}

const Topology& topo_of(const AllocOptions& o) { return o.topology ? *o.topology : Topology::system(); }

// nullopt if every node is usable; otherwise why not.
std::optional<std::string> validate_nodes(const std::vector<int>& nodes, const Topology& t) {
  if (nodes.empty()) return std::string("no memory node available to place on");
  for (int n : nodes) {
    if (n < 0 || n >= kMaxNodeBits) return "node " + std::to_string(n) + " is out of range";
    if (!t.node(n)) return "node " + std::to_string(n) + " is not in the topology";
    if (!t.mem_node_allowed(n)) {
      return "node " + std::to_string(n) + " is not an allowed memory node (cpuset Mems_allowed / memory-less)";
    }
  }
  return std::nullopt;
}

}  // namespace

namespace detail {
NodeMask::NodeMask(const std::vector<int>& nodes) {
  int hi = 0;
  for (int n : nodes) hi = std::max(hi, n);
  nbits = (static_cast<size_t>(hi) / kBitsPerLong + 1) * kBitsPerLong;
  words.assign(nbits / kBitsPerLong, 0UL);
  for (int n : nodes) words[static_cast<size_t>(n) / kBitsPerLong] |= 1UL << (static_cast<size_t>(n) % kBitsPerLong);
}
bool NodeMask::test(int node) const {
  if (node < 0 || static_cast<size_t>(node) >= nbits) return false;
  return words[static_cast<size_t>(node) / kBitsPerLong] & (1UL << (static_cast<size_t>(node) % kBitsPerLong));
}
}  // namespace detail

size_t page_size() {
  static const size_t ps = [] {
    const long v = ::sysconf(_SC_PAGESIZE);
    return v > 0 ? static_cast<size_t>(v) : size_t{4096};
  }();
  return ps;
}

// ---- NumaBuffer -----------------------------------------------------------------------------

void NumaBuffer::swap(NumaBuffer& o) noexcept {
  std::swap(base_, o.base_);
  std::swap(size_, o.size_);
  std::swap(mapped_, o.mapped_);
  std::swap(placement_, o.placement_);
  requested_.swap(o.requested_);
  fallback_reason_.swap(o.fallback_reason_);
}

NumaBuffer& NumaBuffer::operator=(NumaBuffer&& o) noexcept {
  if (this != &o) {
    NumaBuffer tmp(std::move(o));  // takes o's state, leaves o empty
    swap(tmp);
  }
  return *this;
}

NumaBuffer::~NumaBuffer() {
  if (!base_) return;
  if (::munmap(base_, mapped_) != 0) {
    // Only possible if base_/mapped_ were corrupted: an ownership bug we must not hide.
    std::fprintf(stderr, "numart: munmap(%p, %zu) failed: %s\n", base_, mapped_, std::strerror(errno));
    std::abort();
  }
}

namespace {

struct Mapping {
  void* base;
  size_t size, mapped;
};

Mapping map_region(size_t bytes, const AllocOptions& opt) {
  if (bytes == 0) throw std::invalid_argument("NumaBuffer: size must be > 0");
  const size_t ps = page_size();
  if (bytes > std::numeric_limits<size_t>::max() - ps) throw std::length_error("NumaBuffer: size overflows");
  const size_t mapped = (bytes + ps - 1) / ps * ps;
  void* p = ::mmap(nullptr, mapped, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) throw_errno(errno, "NumaBuffer: mmap");
  // Advice failure is harmless (kernel without THP): placement is still correct, only coarser.
  if (!opt.allow_huge_pages) (void)::madvise(p, mapped, MADV_NOHUGEPAGE);
  return {p, bytes, mapped};
}

}  // namespace

NumaBuffer NumaBuffer::allocate(size_t bytes, const AllocOptions& opt) {
  const Mapping m = map_region(bytes, opt);
  NumaBuffer b;
  b.base_ = m.base;
  b.size_ = m.size;
  b.mapped_ = m.mapped;
  return b;
}

// Shared by bind and interleave.
NumaBuffer NumaBuffer::apply_policy(size_t bytes, std::vector<int> nodes, int mode, Placement placed,
                                    const AllocOptions& opt) {
  std::sort(nodes.begin(), nodes.end());
  nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());

  NumaBuffer b = allocate(bytes, opt);
  std::optional<std::string> why = validate_nodes(nodes, topo_of(opt));
  if (!why) {
    int err = 0;
    if (opt.test_mbind_errno != 0) {
      err = opt.test_mbind_errno;
    } else if (sys_mbind(b.base_, b.mapped_, mode, detail::NodeMask(nodes)) != 0) {
      err = errno;
    }
    if (err != 0) why = "mbind failed: " + errno_text(err);
  }
  b.requested_ = std::move(nodes);
  if (why) {
    if (opt.fallback == Fallback::Forbidden) {
      throw std::runtime_error("NumaBuffer: cannot apply requested placement: " + *why);  // b unmaps itself
    }
    b.fallback_reason_ = std::move(*why);
    return b;
  }
  b.placement_ = placed;
  return b;
}

NumaBuffer NumaBuffer::allocate_on_node(size_t bytes, int node, const AllocOptions& opt) {
  return apply_policy(bytes, {node}, MPOL_BIND, Placement::Bound, opt);
}

NumaBuffer NumaBuffer::allocate_interleaved(size_t bytes, std::vector<int> nodes, const AllocOptions& opt) {
  if (nodes.empty()) nodes = topo_of(opt).allowed_mem_nodes;
  return apply_policy(bytes, std::move(nodes), MPOL_INTERLEAVE, Placement::Interleaved, opt);
}

void NumaBuffer::touch() { touch(0, size_); }

void NumaBuffer::touch(size_t offset, size_t len) {
  if (offset > size_ || len > size_ - offset) throw std::out_of_range("NumaBuffer::touch: range outside buffer");
  if (len == 0) return;
  const size_t ps = page_size();
  auto* p = static_cast<volatile unsigned char*>(base_);
  // One byte per page overlapping [offset, offset+len). The read maps the zero page if the page
  // is untouched; the write then faults and allocates a real page on THIS thread's node.
  for (size_t a = offset / ps * ps; a < offset + len; a += ps) p[a] = p[a];
}

std::vector<int> NumaBuffer::page_nodes(size_t stride) const {
  if (!base_) return {};
  auto v = numart::page_nodes(base_, size_, stride);
  // Inside a mapping we own, "no page yet" is reported as -ENOENT by some kernels and -EFAULT by others (6.8 does).
  for (int& n : v)
    if (n == -EFAULT) n = -ENOENT;
  return v;
}

PlacementSummary NumaBuffer::placement_summary(size_t stride) const { return summarize(page_nodes(stride)); }

// ---- queries --------------------------------------------------------------------------------

std::vector<int> page_nodes(const void* p, size_t bytes, size_t stride) {
  std::vector<int> out;
  if (bytes == 0) return out;
  const size_t ps = page_size();
  if (stride < ps) stride = ps;
  const auto start = reinterpret_cast<uintptr_t>(p) / ps * ps;
  const uintptr_t end = reinterpret_cast<uintptr_t>(p) + bytes;  // caller guarantees no wrap
  std::vector<void*> pages;
  for (uintptr_t a = start; a < end; a += stride) {
    pages.push_back(reinterpret_cast<void*>(a));
    if (a > std::numeric_limits<uintptr_t>::max() - stride) break;
  }
  out.resize(pages.size());
  for (size_t i = 0; i < pages.size(); i += kMovePagesBatch) {
    const size_t n = std::min(kMovePagesBatch, pages.size() - i);
    // nodes == nullptr: query only, nothing is moved.
    if (::syscall(SYS_move_pages, 0, static_cast<unsigned long>(n), pages.data() + i, nullptr, out.data() + i, 0) != 0) {
      throw_errno(errno, "move_pages(query)");
    }
  }
  return out;
}

PlacementSummary summarize(const std::vector<int>& nodes) {
  PlacementSummary s;
  std::vector<size_t> count;  // indexed by node id
  for (int n : nodes) {
    if (n >= 0) {
      if (static_cast<size_t>(n) >= count.size()) count.resize(static_cast<size_t>(n) + 1, 0);
      ++count[static_cast<size_t>(n)];
    } else if (n == -ENOENT) {
      ++s.untouched;
    } else {
      ++s.errors;
    }
  }
  for (size_t n = 0; n < count.size(); ++n) {
    if (count[n]) s.per_node.emplace_back(static_cast<int>(n), count[n]);
  }
  return s;
}

size_t PlacementSummary::sampled() const {
  size_t t = untouched + errors;
  for (const auto& [n, c] : per_node) t += c;
  return t;
}

size_t PlacementSummary::on_node(int node) const {
  for (const auto& [n, c] : per_node) {
    if (n == node) return c;
  }
  return 0;
}

std::string PlacementSummary::to_string() const {
  std::ostringstream o;
  for (const auto& [n, c] : per_node) o << "node" << n << "=" << c << " ";
  o << "untouched=" << untouched << " errors=" << errors;
  return o.str();
}

std::optional<MemPolicy> memory_policy_at(const void* addr) {
  int mode = 0;
  std::vector<unsigned long> mask(kMaxNodeBits / kBitsPerLong, 0UL);
  if (::syscall(SYS_get_mempolicy, &mode, mask.data(), static_cast<unsigned long>(kMaxNodeBits), const_cast<void*>(addr),
                static_cast<unsigned long>(MPOL_F_ADDR)) != 0) {
    return std::nullopt;
  }
  MemPolicy p;
  switch (mode & 0xff) {  // high bits are MPOL_F_* mode flags
    case MPOL_DEFAULT: p.mode = PolicyMode::Default; break;
    case MPOL_PREFERRED: p.mode = PolicyMode::Preferred; break;
    case MPOL_BIND: p.mode = PolicyMode::Bind; break;
    case MPOL_INTERLEAVE: p.mode = PolicyMode::Interleave; break;
    case MPOL_LOCAL: p.mode = PolicyMode::Local; break;
    default: p.mode = PolicyMode::Other; break;
  }
  if (p.mode == PolicyMode::Bind || p.mode == PolicyMode::Interleave || p.mode == PolicyMode::Preferred) {
    for (size_t i = 0; i < kMaxNodeBits; ++i) {
      if (mask[i / kBitsPerLong] & (1UL << (i % kBitsPerLong))) p.nodes.push_back(static_cast<int>(i));
    }
  }
  return p;
}

std::optional<int> current_node() {
  unsigned cpu = 0, node = 0;
  if (::syscall(SYS_getcpu, &cpu, &node, nullptr) != 0) return std::nullopt;
  return static_cast<int>(node);
}

}  // namespace numart

// NUMA-aware page-granular memory: placement with mbind(2), verification with
// move_pages(2) / get_mempolicy(2). See docs/DESIGN.md section 6.
// This is NOT a general allocator. It hands out whole mmap regions for large,
// long-lived data (benchmark arrays, per-node slabs). No pooling, no small objects.
// Placement rules worth remembering:
// * Pages are materialised on first WRITE. Under the default policy the kernel
// takes them from the node of the writing cpu, so pinning a thread alone does
// not place memory; the first writer does. A READ of a never-written anonymous
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "numart/topology.hpp"

namespace numart {

// What to do when the requested placement cannot be applied (node unknown, not
// in Mems_allowed, mbind failed, kernel without NUMA support).
enum class Fallback {
  Allowed,    // keep an ordinary mapping; NumaBuffer::fell_back() + fallback_reason() say so
  Forbidden,  // throw std::runtime_error (mapping is released, nothing leaks)
};

struct AllocOptions {
  Fallback fallback = Fallback::Allowed;
  // false => MADV_NOHUGEPAGE. A 2 MiB page is placed as ONE unit, which blurs
  // page-granular placement; leave false unless you specifically want THP.
  bool allow_huge_pages = false;
  // Topology used to validate nodes. nullptr = Topology::system().
  const Topology* topology = nullptr;
  // Test hook: non-zero makes the mbind step behave as if the kernel returned this errno
  // (the syscall is not made).
  int test_mbind_errno = 0;
};

enum class Placement { Default, Bound, Interleaved };

enum class PolicyMode { Default, Preferred, Bind, Interleave, Local, Other };

struct MemPolicy {
  PolicyMode mode = PolicyMode::Default;
  std::vector<int> nodes;  // empty for Default/Local
};

// Result of sampling page placement.
struct PlacementSummary {
  std::vector<std::pair<int, size_t>> per_node;  // (node, pages), sorted by node, count > 0
  size_t untouched = 0;  // page not yet materialised (-ENOENT)
  size_t errors = 0;     // any other per-page failure (e.g. -EFAULT)
  size_t sampled() const;
  size_t on_node(int node) const;
  std::string to_string() const;
};

class NumaBuffer {
 public:
  NumaBuffer() = default;  // empty
  NumaBuffer(NumaBuffer&& o) noexcept { swap(o); }
  NumaBuffer& operator=(NumaBuffer&& o) noexcept;
  NumaBuffer(const NumaBuffer&) = delete;
  NumaBuffer& operator=(const NumaBuffer&) = delete;
  ~NumaBuffer();

  // All factories: bytes == 0 -> std::invalid_argument; overflow -> std::length_error;
  // mmap failure -> std::system_error. The memory reads as zero. Nothing is touched.
  static NumaBuffer allocate(size_t bytes, const AllocOptions& = {});
  static NumaBuffer allocate_on_node(size_t bytes, int node, const AllocOptions& = {});
  // nodes empty => every allowed memory node.
  static NumaBuffer allocate_interleaved(size_t bytes, std::vector<int> nodes = {},
                                         const AllocOptions& = {});

  void* data() { return base_; }
  const void* data() const { return base_; }
  size_t size() const { return size_; }                // bytes requested
  size_t mapped_size() const { return mapped_; }       // page-rounded
  explicit operator bool() const { return base_ != nullptr; }

  Placement placement() const { return placement_; }   // what was actually applied
  const std::vector<int>& requested_nodes() const { return requested_; }
  bool fell_back() const { return !fallback_reason_.empty(); }
  const std::string& fallback_reason() const { return fallback_reason_; }

  // Write (read-modify-write, contents unchanged) one byte of every page in the range so the
  // CALLING thread's cpu first-touches them. A plain read would only map the zero page.
  void touch();
  void touch(size_t offset, size_t len);  // out_of_range if the range leaves the buffer

  // Query where pages currently live. stride 0 = every page.
  std::vector<int> page_nodes(size_t stride = 0) const;
  PlacementSummary placement_summary(size_t stride = 0) const;

  void swap(NumaBuffer& o) noexcept;

 private:
  void* base_ = nullptr;
  size_t size_ = 0;
  size_t mapped_ = 0;
  Placement placement_ = Placement::Default;
  std::vector<int> requested_;
  std::string fallback_reason_;

  static NumaBuffer apply_policy(size_t bytes, std::vector<int> nodes, int mode, Placement placed,
                                 const AllocOptions& opt);
};

// ---- free queries (usable on any memory, not only NumaBuffer) -----------------------------

// Node of each sampled page starting at the page containing `p`, every `stride`
// bytes (0 or < page size => every page), covering [p, p+bytes). Entry >= 0 is a node;
// a negative entry is -errno for that page (-ENOENT = not materialised yet).
// Throws std::system_error if move_pages itself fails.
std::vector<int> page_nodes(const void* p, size_t bytes, size_t stride = 0);
PlacementSummary summarize(const std::vector<int>& nodes);

// Policy governing the page containing `addr` (get_mempolicy with MPOL_F_ADDR).
// nullopt if the syscall fails (e.g. addr not mapped).
std::optional<MemPolicy> memory_policy_at(const void* addr);

// NUMA node of the cpu the calling thread is on right now (getcpu). May be stale
// immediately unless the thread is pinned. nullopt on failure.
std::optional<int> current_node();

size_t page_size();

namespace detail {
// Kernel nodemask for mbind(2): bit n set for each node, sized in whole unsigned longs.
// maxnode_arg() is what the syscall wants: bits + 1 (the kernel decrements it internally).
// Exposed so the bit layout can be unit-tested for node ids a test machine does not have.
struct NodeMask {
  std::vector<unsigned long> words;
  size_t nbits = 0;
  explicit NodeMask(const std::vector<int>& nodes);  // ids must be >= 0
  size_t maxnode_arg() const { return nbits + 1; }
  bool test(int node) const;
};
}  // namespace detail

}  // namespace numart

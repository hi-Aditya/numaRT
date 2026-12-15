// Task (move-only type-erased callable) and TaskDeque (per-worker queue).
#pragma once

#include <atomic>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <type_traits>
#include <utility>

namespace numart {

class Task {
 public:
  Task() noexcept = default;

  template <class F>
    requires(!std::is_same_v<std::decay_t<F>, Task> && std::is_invocable_v<std::decay_t<F>&>)
  explicit Task(F&& f) : impl_(std::make_unique<Model<std::decay_t<F>>>(std::forward<F>(f))) {}

  Task(Task&&) noexcept = default;
  Task& operator=(Task&&) noexcept = default;
  Task(const Task&) = delete;
  Task& operator=(const Task&) = delete;

  explicit operator bool() const noexcept { return impl_ != nullptr; }
  void operator()() { impl_->run(); }  // precondition: non-empty
  void reset() noexcept { impl_.reset(); }

 private:
  struct Concept {
    virtual ~Concept() = default;
    virtual void run() = 0;
  };
  template <class F>
  struct Model final : Concept {
    F f;
    template <class G>
    explicit Model(G&& g) : f(std::forward<G>(g)) {}
    void run() override { static_cast<void>(f()); }
  };
  std::unique_ptr<Concept> impl_;
};

class alignas(64) TaskDeque {
 public:
  // May throw (allocation); on throw the queue is unchanged and `t` is destroyed.
  void push_back(Task t) {
    std::lock_guard<std::mutex> g(m_);
    q_.push_back(std::move(t));
    size_hint_.store(q_.size(), std::memory_order_seq_cst);
  }
  Task pop_back() {  // empty Task if the queue is empty
    std::lock_guard<std::mutex> g(m_);
    if (q_.empty()) return Task();
    Task t = std::move(q_.back());
    q_.pop_back();
    size_hint_.store(q_.size(), std::memory_order_seq_cst);
    return t;
  }
  Task pop_front() {  // empty Task if the queue is empty
    std::lock_guard<std::mutex> g(m_);
    if (q_.empty()) return Task();
    Task t = std::move(q_.front());
    q_.pop_front();
    size_hint_.store(q_.size(), std::memory_order_seq_cst);
    return t;
  }
  // Exact whenever read after the mutation that produced it (it is written under
  // the lock), but may be stale relative to concurrent mutations. seq_cst because
  size_t size_hint() const noexcept { return size_hint_.load(std::memory_order_seq_cst); }

 private:
  std::mutex m_;
  std::deque<Task> q_;
  std::atomic<size_t> size_hint_{0};
};

}  // namespace numart

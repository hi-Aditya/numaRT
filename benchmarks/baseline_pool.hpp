// Configuration B: the conventional fixed-size thread pool this project is compared against.
#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace nb {

class BaselinePool {
 public:
  explicit BaselinePool(size_t workers) {
    if (workers == 0) workers = 1;
    for (size_t i = 0; i < workers; ++i) threads_.emplace_back([this] { loop(); });
  }
  ~BaselinePool() {
    {
      std::lock_guard<std::mutex> lk(m_);
      stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : threads_) t.join();
  }
  BaselinePool(const BaselinePool&) = delete;
  BaselinePool& operator=(const BaselinePool&) = delete;

  // May be called from inside a task.
  void submit(std::function<void()> f) {
    {
      std::lock_guard<std::mutex> lk(m_);
      q_.push_back(std::move(f));
      ++pending_;
    }
    cv_.notify_one();
  }

  // Blocks until every task submitted so far (and their children) has finished.
  void wait() {
    std::unique_lock<std::mutex> lk(m_);
    done_cv_.wait(lk, [this] { return pending_ == 0; });
  }

  size_t workers() const { return threads_.size(); }

 private:
  void loop() {
    for (;;) {
      std::function<void()> f;
      {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait(lk, [this] { return stop_ || !q_.empty(); });
        if (q_.empty()) return;  // stop_ and drained
        f = std::move(q_.front());
        q_.pop_front();
      }
      f();
      f = nullptr;
      bool last;
      {
        std::lock_guard<std::mutex> lk(m_);
        last = --pending_ == 0;
      }
      if (last) done_cv_.notify_all();
    }
  }

  std::mutex m_;
  std::condition_variable cv_, done_cv_;
  std::deque<std::function<void()>> q_;
  size_t pending_ = 0;
  bool stop_ = false;
  std::vector<std::thread> threads_;
};

}  // namespace nb

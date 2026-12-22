#pragma once

// Port of tsc/internal/core/workgroup.go's WorkGroup: queue functions, then run them all and wait. The parallel group
// runs them as TBB tasks; the single-threaded group runs them on the waiting thread, the most recently queued first,
// as Go's does. Running functions may queue more.

#include <atomic>
#include <functional>
#include <mutex>
#include <vector>

#include <tbb/task_group.h>

#include "core/assert.hpp"

namespace tspp::core {

class WorkGroup {
 public:
  explicit WorkGroup(bool singleThreaded) : singleThreaded_(singleThreaded) {}

  void queue(std::function<void()> fn) {
    TSPP_ASSERT(!done_.load(), "Queue called after RunAndWait returned");
    if (singleThreaded_) {
      std::lock_guard lock(fnsMutex_);
      fns_.push_back(std::move(fn));
      return;
    }
    group_.run(std::move(fn));
  }

  void runAndWait() {
    if (singleThreaded_) {
      for (;;) {
        std::function<void()> fn;
        {
          std::lock_guard lock(fnsMutex_);
          if (fns_.empty()) {
            break;
          }
          fn = std::move(fns_.back());
          fns_.pop_back();
        }
        fn();
      }
    } else {
      group_.wait();
    }
    done_.store(true);
  }

 private:
  bool singleThreaded_;
  std::atomic<bool> done_ = false;
  tbb::task_group group_;
  std::mutex fnsMutex_;
  std::vector<std::function<void()>> fns_;
};

// Runs functions on the TBB pool while the owner goes on with other work. Destroying it waits for them.
class BackgroundWork {
 public:
  BackgroundWork() = default;
  BackgroundWork(const BackgroundWork&) = delete;
  BackgroundWork& operator=(const BackgroundWork&) = delete;
  ~BackgroundWork() noexcept { group_.wait(); }

  void run(std::function<void()> fn) { group_.run(std::move(fn)); }

 private:
  tbb::task_group group_;
};

}  // namespace tspp::core

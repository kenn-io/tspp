#pragma once

// A mutex that a link record can hold and still be copied, as records copied from the prelude are: a copy gets a
// lock of its own.

#include <mutex>

namespace tspp::core {

class CopyableMutex {
 public:
  CopyableMutex() = default;
  CopyableMutex(const CopyableMutex& /*other*/) {}
  CopyableMutex& operator=(const CopyableMutex& /*other*/) { return *this; }

  void lock() { m_.lock(); }
  void unlock() { m_.unlock(); }

 private:
  std::mutex m_;
};

}  // namespace tspp::core

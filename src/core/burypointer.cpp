#include "core/burypointer.hpp"

#include <array>
#include <atomic>
#include <cstddef>

#include "core/assert.hpp"

namespace tspp::core {

namespace {

constexpr size_t kSlots = 32;
// Static storage is a root for leak checkers, so whatever these slots point at counts as reachable.
std::array<std::atomic<const void*>, kSlots> buried{};
std::atomic<size_t> buriedCount{0};

}  // namespace

void buryPointer(const void* p) {
  if (p == nullptr) {
    return;
  }
  // Relaxed is enough: the slot only has to hold the pointer for a leak checker that runs after every thread joins.
  size_t index = buriedCount.fetch_add(1, std::memory_order_relaxed);
  TSPP_ASSERT(index < kSlots, "buryPointer: more buried objects than slots");
  buried[index].store(p, std::memory_order_relaxed);
}

}  // namespace tspp::core

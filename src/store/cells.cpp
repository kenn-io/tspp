#include "store/cells.hpp"

#include <sys/mman.h>

#include "core/core.hpp"

namespace tspp::store {

static_assert(std::atomic_ref<uint64_t>::is_always_lock_free);
static_assert(std::atomic_ref<uint64_t>::required_alignment <= alignof(uint64_t));

CellArray::CellArray(size_t capacity) : capacity_(capacity) {
  if (capacity == 0) {
    return;
  }
  // Anonymous memory is zero-filled on first touch, and a page that is never touched is never resident.
  void* p = mmap(nullptr, capacity * sizeof(uint64_t), PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) {
    core::fatal("store: cannot reserve memory for a table");
  }
  cells_ = static_cast<uint64_t*>(p);
}

CellArray::~CellArray() {
  if (cells_ != nullptr) {
    munmap(cells_, capacity_ * sizeof(uint64_t));
  }
}

}  // namespace tspp::store

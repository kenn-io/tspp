#include "store/cells.hpp"

#include <sys/mman.h>

#include "core/core.hpp"

namespace tspp::store {

static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(sizeof(std::atomic<uint64_t>) == sizeof(uint64_t));

CellArray::CellArray(size_t capacity) : capacity_(capacity) {
  // Anonymous memory is zero-filled on first touch, and a zero cell is a valid empty atomic.
  void* p = mmap(nullptr, capacity * sizeof(uint64_t), PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) {
    core::fatal("store: cannot reserve memory for a table");
  }
  cells_ = static_cast<std::atomic<uint64_t>*>(p);
}

CellArray::~CellArray() { munmap(cells_, capacity_ * sizeof(uint64_t)); }

}  // namespace tspp::store

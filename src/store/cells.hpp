#pragma once

// Dense arrays of 64-bit cells over reserved virtual memory. A page that is never written is never resident, so a
// table can be sized for every key of the program and still cost only what is used.

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "core/assert.hpp"
#include "store/ids.hpp"

namespace tspp::store {

// A shared cell: the value in the low 32 bits and the number of the commit that stored it in the high 32 bits, so
// one load reads both. A value of 0 means "not computed".
inline uint64_t packCell(uint32_t value, CommitNumber stamp) { return (uint64_t{stamp} << 32) | value; }
inline uint32_t cellValue(uint64_t cell) { return static_cast<uint32_t>(cell); }
inline CommitNumber cellStamp(uint64_t cell) { return static_cast<CommitNumber>(cell >> 32); }

class CellArray {
 public:
  explicit CellArray(size_t capacity);
  CellArray(const CellArray&) = delete;
  CellArray& operator=(const CellArray&) = delete;
  ~CellArray();

  std::atomic<uint64_t>& at(size_t index) {
    TSPP_ASSERT(index < capacity_, "store cell index out of range");
    return cells_[index];
  }
  const std::atomic<uint64_t>& at(size_t index) const {
    TSPP_ASSERT(index < capacity_, "store cell index out of range");
    return cells_[index];
  }
  size_t capacity() const { return capacity_; }

 private:
  std::atomic<uint64_t>* cells_;
  size_t capacity_;
};

}  // namespace tspp::store

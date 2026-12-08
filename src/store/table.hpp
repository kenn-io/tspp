#pragma once

// Tables keyed by a dense key. See the design doc's "Tables" for the policies.

#include <ankerl/unordered_dense.h>

#include <atomic>
#include <cstdint>

#include "store/cells.hpp"
#include "store/ids.hpp"

namespace tspp::store {

// Filled before tasks start and only read afterwards, so its reads need no stamp.
class FrozenTable {
 public:
  explicit FrozenTable(size_t keys) : cells_(keys) {}

  void set(Key key, uint32_t value) { cells_.at(key).store(value, std::memory_order_relaxed); }
  uint32_t get(Key key) const { return cellValue(cells_.at(key).load(std::memory_order_relaxed)); }

 private:
  CellArray cells_;
};

// Read and written only by the task that owns it, such as results about expressions of the file it is checking or
// transient flags. Never logged or published.
class TaskLocalTable {
 public:
  uint32_t get(Key key) const {
    auto it = values_.find(key);
    return it == values_.end() ? 0 : it->second;
  }
  void set(Key key, uint32_t value) { values_[key] = value; }
  void clear(Key key) { values_.erase(key); }

 private:
  ankerl::unordered_dense::map<Key, uint32_t> values_;
};

}  // namespace tspp::store

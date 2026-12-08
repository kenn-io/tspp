#pragma once

// Results whose serial answer depends on which file reaches them first in program order. The workload's
// order-dependent kind stands in for the checker's (cycles, limits); see the design doc's "Program order and the
// order-dependent kind".

#include "store/cells.hpp"
#include "store/table.hpp"

namespace tspp::store {

// A shared table that also records, per entry, the rank of the file whose task computed it. A task checking an
// earlier file does not use the entry, and a task may publish one only when every earlier file is final. It is not
// a SharedTable to callers, so code written for shared tables cannot read or write it without those rules.
class OrderedTable : private SharedTable {
 public:
  OrderedTable(Program& program, size_t keys) : SharedTable(program, keys), ranks_(keys) {}

  uint32_t rankAt(Key key) const { return static_cast<uint32_t>(ranks_.at(key).load(std::memory_order_relaxed)); }

 private:
  friend class Task;
  CellArray ranks_;
};

}  // namespace tspp::store

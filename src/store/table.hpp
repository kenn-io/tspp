#pragma once

// Tables keyed by a dense key. See docs/design/parallel-checker.md for the policies.

#include <atomic>
#include <cstdint>
#include <memory>

#include "core/arena.hpp"
#include "store/cells.hpp"
#include "store/dense_pages.hpp"
#include "store/ids.hpp"
#include "store/program.hpp"

namespace tspp::store {

// What a table's values are. Values of a Record table are record ids, and a task-local (kLocalBit) id never
// reaches shared storage, since in another task the same number names a different record.
enum class ValueKind : uint8_t { Plain = 0, Record };

// Whether entries belonging to a task's currently visited file stay task-local or are shared on commit.
// KeepVisitedFileLocal keeps visited-file writes task-local (no logging or shared writes, while still reusing any
// entry published cross-file before this visit started) and shares cross-file entries (where file != visited).
enum class TablePolicy : uint8_t { ShareAll = 0, KeepVisitedFileLocal };

// Whether pure (diagnostic-free, non-local) entries of a RecordTable may publish directly via CAS when a task's
// holdBack counter is 0, instead of waiting for commit().
enum class EarlyPublish : uint8_t { CommitOnly = 0, Allow };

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
// transient flags. Never logged or published. Backed by arena-allocated 64-slot pages (no hashing).
class TaskLocalTable {
 public:
  uint32_t get(Key key) const {
    const uint32_t* slot = pages_.tryGet(key);
    return slot != nullptr ? *slot : 0;
  }
  void set(Key key, uint32_t value) { pages_.get(key, arena_) = value; }
  void clear(Key key) {
    if (uint32_t* slot = pages_.tryGet(key); slot != nullptr) {
      *slot = 0;
    }
  }

 private:
  core::Arena arena_;
  DenseLocalPages<uint32_t> pages_;
};

// Results shared between tasks. A task writes into its own task-local part and logs the key; a commit copies logged
// entries here, and the first entry for a key wins. Each cell holds the value and the number of the commit that
// stored it.
class SharedTable {
 public:
  SharedTable(Program& program, size_t keys, ValueKind kind = ValueKind::Plain,
              TablePolicy policy = TablePolicy::ShareAll)
      : cells_(keys),
        index_(program.registerTable()),
        kind_(kind),
        policy_(policy),
        fileWriteWordCount_((program.fileCount() + 63) / 64),
        fileWriteBits_(fileWriteWordCount_ > 0 ? std::make_unique<std::atomic<uint64_t>[]>(fileWriteWordCount_)
                                               : nullptr) {
    for (size_t i = 0; i < fileWriteWordCount_; ++i) {
      fileWriteBits_[i].store(0, std::memory_order_relaxed);
    }
  }
  SharedTable(Program& program, size_t keys, TablePolicy policy)
      : SharedTable(program, keys, ValueKind::Plain, policy) {}

  uint32_t index() const { return index_; }
  ValueKind kind() const { return kind_; }
  TablePolicy policy() const { return policy_; }
  bool fileHasWrite(FileId file) const {
    if (allFilesMayHaveWrite_.load(std::memory_order_relaxed)) [[unlikely]] {
      return true;
    }
    size_t wordIdx = file >> 6;
    if (wordIdx >= fileWriteWordCount_) [[unlikely]] {
      return false;
    }
    return (fileWriteBits_[wordIdx].load(std::memory_order_relaxed) & (uint64_t{1} << (file & 63))) != 0;
  }
  uint64_t load(Key key) const { return cells_.at(key).load(std::memory_order_acquire); }

#ifdef TSPP_STORE_TESTING
  void publishForTest(Key key, uint32_t value, CommitNumber stamp) {
    cells_.at(key).store(packCell(value, stamp), std::memory_order_release);
    allFilesMayHaveWrite_.store(true, std::memory_order_relaxed);
  }
#endif

 private:
  friend class Task;
  void markFileWritten(FileId file) {
    size_t wordIdx = file >> 6;
    if (wordIdx < fileWriteWordCount_) {
      uint64_t mask = uint64_t{1} << (file & 63);
      if ((fileWriteBits_[wordIdx].load(std::memory_order_relaxed) & mask) == 0) {
        fileWriteBits_[wordIdx].fetch_or(mask, std::memory_order_relaxed);
      }
    }
  }
  CellArray cells_;
  uint32_t index_;
  ValueKind kind_;
  TablePolicy policy_;
  size_t fileWriteWordCount_ = 0;
  std::unique_ptr<std::atomic<uint64_t>[]> fileWriteBits_;
  std::atomic<bool> allFilesMayHaveWrite_{false};
};

// Results keyed by a published record. A commit stores them in log order with release stores (and CAS so concurrent
// EarlyPublish::Allow writers cannot be overwritten), so a task that finds one also finds every entry stored before
// it. Results about a task-local record stay in the task.
class RecordTable {
 public:
  RecordTable(Program& program, size_t capacity, ValueKind kind = ValueKind::Plain,
              EarlyPublish earlyPublish = EarlyPublish::CommitOnly)
      : cells_(capacity), index_(program.registerTable()), kind_(kind), earlyPublish_(earlyPublish) {}
  RecordTable(Program& program, size_t capacity, EarlyPublish earlyPublish)
      : RecordTable(program, capacity, ValueKind::Plain, earlyPublish) {}

  uint32_t index() const { return index_; }
  ValueKind kind() const { return kind_; }
  EarlyPublish earlyPublish() const { return earlyPublish_; }
  uint64_t load(RecordId id) const { return cells_.at(id).load(std::memory_order_acquire); }

 private:
  friend class Task;
  CellArray cells_;
  uint32_t index_;
  ValueKind kind_;
  EarlyPublish earlyPublish_;
};

}  // namespace tspp::store

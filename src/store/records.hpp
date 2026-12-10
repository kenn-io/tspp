#pragma once

// Hash-consed records: equal contents give one id, whichever task interns first. Published records live as long as
// the program and never change. Reads probe each shard's grow-only bucket table wait-free; locks are taken only on
// miss.

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "core/arena.hpp"
#include "store/cells.hpp"
#include "store/ids.hpp"
#include "store/interner.hpp"

namespace tspp::store {

uint64_t hashWords(std::span<const uint32_t> words);

class RecordStore {
 public:
  explicit RecordStore(size_t capacity = size_t{1} << 26);
  RecordStore(const RecordStore&) = delete;
  RecordStore& operator=(const RecordStore&) = delete;

  // Returns the id of the published record with these contents, publishing it if no task has. Ids count up from
  // kFirstRecordId.
  RecordId intern(std::span<const uint32_t> words);
  std::span<const uint32_t> contents(RecordId id) const;
  size_t size() const { return next_.load(std::memory_order_relaxed) - kFirstRecordId; }

 private:
  static constexpr size_t kShards = 64;
  static constexpr size_t kInitialShardCapacity = 64;

  struct alignas(64) Shard {
    std::atomic<LockFreeBucketTable*> table{nullptr};
    std::mutex mutex;
    core::Arena arena;
    std::vector<std::unique_ptr<LockFreeBucketTable>> ownedTables;
  };

  bool equalsRecord(std::span<const uint32_t> words, RecordId id) const;
  [[gnu::noinline]] RecordId internSlow(Shard& shard, std::span<const uint32_t> words, uint64_t hash, uint32_t tag);
  LockFreeBucketTable* growLocked(Shard& shard, LockFreeBucketTable* cur);

  // Each slot points to the record's block in its shard's arena: the length, then the words.
  CellArray slots_;
  alignas(64) std::atomic<RecordId> next_{kFirstRecordId};
  std::array<Shard, kShards> shards_;
};

}  // namespace tspp::store

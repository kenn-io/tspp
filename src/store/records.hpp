#pragma once

// Hash-consed records: equal contents give one id, whichever task interns first. Published records live as long as
// the program and never change.

#include <ankerl/unordered_dense.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>

#include "core/arena.hpp"
#include "store/cells.hpp"
#include "store/ids.hpp"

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
  struct Hash {
    const RecordStore* store;
    using is_transparent = void;
    using is_avalanching = void;
    uint64_t operator()(RecordId id) const { return hashWords(store->contents(id)); }
    uint64_t operator()(std::span<const uint32_t> words) const { return hashWords(words); }
  };
  struct Equal {
    const RecordStore* store;
    using is_transparent = void;
    bool operator()(RecordId a, RecordId b) const { return a == b; }
    bool operator()(std::span<const uint32_t> words, RecordId id) const;
    bool operator()(RecordId id, std::span<const uint32_t> words) const { return (*this)(words, id); }
  };
  struct Shard {
    std::mutex mutex;
    core::Arena arena;
    ankerl::unordered_dense::set<RecordId, Hash, Equal> ids;
    explicit Shard(const RecordStore* store) : ids(0, Hash{store}, Equal{store}) {}
  };
  static constexpr size_t kShards = 64;

  // Each slot points to the record's block in its shard's arena: the length, then the words.
  CellArray slots_;
  std::atomic<RecordId> next_{kFirstRecordId};
  std::array<std::unique_ptr<Shard>, kShards> shards_;
};

}  // namespace tspp::store

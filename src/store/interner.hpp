#pragma once

// Lock-free read-side typed interners over program-lifetime arenas, plus a task-local companion for unpublished
// kLocalBit handles (docs/design/parallel-checker.md).
//
// Each shard of TypedInterner holds a grow-only open-addressed BucketTable published through an atomic pointer.
// Retired BucketTables remain owned by the shard until the interner is destroyed, so readers probe wait-free without
// locks, hazard pointers, or epoch reclamation. Shard mutexes are taken only on miss.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <type_traits>
#include <vector>

#include "core/arena.hpp"
#include "core/assert.hpp"
#include "store/cells.hpp"
#include "store/ids.hpp"

namespace tspp::store {

inline constexpr uint64_t packBucketEntry(uint32_t tag, RecordId id) { return (uint64_t{tag} << 32) | id; }
inline constexpr uint32_t bucketTag(uint64_t entry) { return static_cast<uint32_t>(entry >> 32); }
inline constexpr RecordId bucketId(uint64_t entry) { return static_cast<RecordId>(entry); }
inline constexpr uint32_t internerTag(uint64_t hash) { return static_cast<uint32_t>(hash >> 26); }
inline constexpr size_t internerShard(uint64_t hash) { return static_cast<size_t>(hash >> 58); }

// Grow-only open-addressed bucket table. Each 64-bit slot holds 0 (empty) or (tag32 << 32) | id32 (published).
struct LockFreeBucketTable {
  size_t mask = 0;
  uint32_t count = 0;
  uint32_t maxLoad = 0;
  std::unique_ptr<std::atomic<uint64_t>[]> slots;

  explicit LockFreeBucketTable(size_t capacity)
      : mask(capacity - 1),
        maxLoad(static_cast<uint32_t>((capacity * 13) / 20)),  // 65% load factor
        slots(std::make_unique<std::atomic<uint64_t>[]>(capacity)) {
    TSPP_ASSERT(capacity >= 8 && (capacity & (capacity - 1)) == 0, "store: bucket table capacity must be a power of 2");
    for (size_t i = 0; i < capacity; ++i) {
      slots[i].store(0, std::memory_order_relaxed);
    }
  }
};

// Shared hash-consed interner for arena-allocated records of type T.
// Traits must provide:
//   uint64_t hashKey(const KeyView& key) const;
//   uint64_t hashRecord(const T& record) const;
//   bool equals(const KeyView& key, const T& record) const;
//   T* construct(core::Arena& arena, const KeyView& key, RecordId id) const;
template <class T, class KeyView, class Traits>
class TypedInterner {
  static_assert(std::is_trivially_destructible_v<T>, "TypedInterner records live in program-lifetime arenas");

 public:
  static constexpr size_t kShards = 64;
  static constexpr size_t kInitialShardCapacity = 64;

  explicit TypedInterner(size_t capacity = size_t{1} << 24, Traits traits = Traits{})
      : slots_(capacity), traits_(std::move(traits)) {}
  TypedInterner(const TypedInterner&) = delete;
  TypedInterner& operator=(const TypedInterner&) = delete;

  RecordId intern(const KeyView& key) {
    uint64_t hash = traits_.hashKey(key);
    uint32_t tag = internerTag(hash);
    Shard& shard = shards_[internerShard(hash)];

    // Wait-free read pass: no lock on hit.
    if (const LockFreeBucketTable* tbl = shard.table.load(std::memory_order_acquire); tbl != nullptr) {
      size_t mask = tbl->mask;
      size_t idx = static_cast<size_t>(hash) & mask;
      for (;;) {
        uint64_t entry = tbl->slots[idx].load(std::memory_order_acquire);
        if (entry == 0) {
          break;
        }
        if (bucketTag(entry) == tag) {
          RecordId id = bucketId(entry);
          if (traits_.equals(key, *get(id))) {
            return id;
          }
        }
        idx = (idx + 1) & mask;
      }
    }
    return internSlow(shard, key, hash, tag);
  }

  const T* get(RecordId id) const {
    TSPP_ASSERT(!isLocal(id) && id >= kFirstRecordId, "store: not a published record");
    auto* rec = reinterpret_cast<const T*>(slots_.at(id).load(std::memory_order_acquire));
    TSPP_ASSERT(rec != nullptr, "store: record id not published");
    return rec;
  }

  size_t size() const { return next_.load(std::memory_order_relaxed) - kFirstRecordId; }

 private:
  struct alignas(64) Shard {
    std::atomic<LockFreeBucketTable*> table{nullptr};
    std::mutex mutex;
    core::Arena arena;
    std::vector<std::unique_ptr<LockFreeBucketTable>> ownedTables;
  };

  [[gnu::noinline]] RecordId internSlow(Shard& shard, const KeyView& key, uint64_t hash, uint32_t tag) {
    std::lock_guard lock(shard.mutex);
    LockFreeBucketTable* cur = shard.table.load(std::memory_order_relaxed);
    size_t mask = 0;
    size_t idx = 0;
    if (cur == nullptr) {
      cur = growLocked(shard, nullptr);
      mask = cur->mask;
      idx = static_cast<size_t>(hash) & mask;
    } else {
      mask = cur->mask;
      idx = static_cast<size_t>(hash) & mask;
      for (;;) {
        uint64_t entry = cur->slots[idx].load(std::memory_order_relaxed);
        if (entry == 0) {
          break;
        }
        if (bucketTag(entry) == tag) {
          RecordId id = bucketId(entry);
          if (traits_.equals(key, *get(id))) {
            return id;
          }
        }
        idx = (idx + 1) & mask;
      }
      if (cur->count >= cur->maxLoad) {
        cur = growLocked(shard, cur);
        mask = cur->mask;
        idx = static_cast<size_t>(hash) & mask;
        while (cur->slots[idx].load(std::memory_order_relaxed) != 0) {
          idx = (idx + 1) & mask;
        }
      }
    }
    RecordId id = next_.fetch_add(1, std::memory_order_relaxed);
    TSPP_ASSERT(id < slots_.capacity() && !isLocal(id), "store: too many interned records");
    T* rec = traits_.construct(shard.arena, key, id);
    slots_.at(id).store(reinterpret_cast<uint64_t>(rec), std::memory_order_release);
    cur->slots[idx].store(packBucketEntry(tag, id), std::memory_order_release);
    cur->count++;
    return id;
  }

  LockFreeBucketTable* growLocked(Shard& shard, LockFreeBucketTable* cur) {
    size_t newCap = cur == nullptr ? kInitialShardCapacity : (cur->mask + 1) * 2;
    auto grown = std::make_unique<LockFreeBucketTable>(newCap);
    if (cur != nullptr) {
      size_t oldCap = cur->mask + 1;
      size_t newMask = grown->mask;
      for (size_t i = 0; i < oldCap; ++i) {
        uint64_t entry = cur->slots[i].load(std::memory_order_relaxed);
        if (entry == 0) {
          continue;
        }
        RecordId id = bucketId(entry);
        uint64_t h = traits_.hashRecord(*get(id));
        size_t dst = static_cast<size_t>(h) & newMask;
        while (grown->slots[dst].load(std::memory_order_relaxed) != 0) {
          dst = (dst + 1) & newMask;
        }
        grown->slots[dst].store(entry, std::memory_order_relaxed);
      }
      grown->count = cur->count;
    }
    LockFreeBucketTable* nextTbl = grown.get();
    shard.ownedTables.push_back(std::move(grown));
    shard.table.store(nextTbl, std::memory_order_release);
    return nextTbl;
  }

  CellArray slots_;
  alignas(64) std::atomic<RecordId> next_{kFirstRecordId};
  Traits traits_;
  std::array<Shard, kShards> shards_;
};

// Task-local companion interner assigning kLocalBit | idx handles without locks or atomics.
template <class T, class KeyView, class Traits>
class LocalInterner {
  static_assert(std::is_trivially_destructible_v<T>, "LocalInterner records live in a task arena");

 public:
  explicit LocalInterner(core::Arena& arena, Traits traits = Traits{}) : arena_(&arena), traits_(std::move(traits)) {}
  LocalInterner(const LocalInterner&) = delete;
  LocalInterner& operator=(const LocalInterner&) = delete;

  RecordId intern(const KeyView& key) {
    uint64_t hash = traits_.hashKey(key);
    uint32_t tag = internerTag(hash);
    if (!slots_.empty()) {
      size_t mask = slots_.size() - 1;
      size_t idx = static_cast<size_t>(hash) & mask;
      for (;;) {
        uint64_t entry = slots_[idx];
        if (entry == 0) {
          break;
        }
        if (bucketTag(entry) == tag) {
          uint32_t localIdx = static_cast<uint32_t>(entry) - 1;
          if (traits_.equals(key, *items_[localIdx])) {
            return kLocalBit | localIdx;
          }
        }
        idx = (idx + 1) & mask;
      }
    }
    if (items_.size() >= maxLoad_) {
      grow();
    }
    uint32_t localIdx = static_cast<uint32_t>(items_.size());
    TSPP_ASSERT(localIdx < (kLocalBit - 1), "store: too many task-local interned records");
    RecordId id = kLocalBit | localIdx;
    T* rec = traits_.construct(*arena_, key, id);
    items_.push_back(rec);
    size_t mask = slots_.size() - 1;
    size_t idx = static_cast<size_t>(hash) & mask;
    while (slots_[idx] != 0) {
      idx = (idx + 1) & mask;
    }
    slots_[idx] = (uint64_t{tag} << 32) | (localIdx + 1);
    return id;
  }

  const T* get(RecordId id) const {
    TSPP_ASSERT(isLocal(id), "store: expected task-local record id");
    uint32_t localIdx = id & ~kLocalBit;
    TSPP_ASSERT(localIdx < items_.size(), "store: task-local record id out of range");
    return items_[localIdx];
  }

  size_t size() const { return items_.size(); }

  void clear() {
    slots_.clear();
    items_.clear();
    maxLoad_ = 0;
  }

 private:
  void grow() {
    size_t newCap = slots_.empty() ? 64 : slots_.size() * 2;
    std::vector<uint64_t> next(newCap, 0);
    size_t mask = newCap - 1;
    for (uint64_t entry : slots_) {
      if (entry == 0) {
        continue;
      }
      uint32_t localIdx = static_cast<uint32_t>(entry) - 1;
      uint64_t h = traits_.hashRecord(*items_[localIdx]);
      size_t idx = static_cast<size_t>(h) & mask;
      while (next[idx] != 0) {
        idx = (idx + 1) & mask;
      }
      next[idx] = entry;
    }
    slots_ = std::move(next);
    maxLoad_ = (newCap * 13) / 20;
  }

  core::Arena* arena_;
  Traits traits_;
  std::vector<uint64_t> slots_;
  std::vector<const T*> items_;
  size_t maxLoad_ = 0;
};

}  // namespace tspp::store

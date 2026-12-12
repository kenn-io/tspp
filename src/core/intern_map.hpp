#pragma once

// InternMap: a map from a key to the object interned for it, shared by store-mode tasks running on several threads.
//
// A reader probes without locks. A writer takes the lock of the key's shard and inserts only if the key is still
// absent, so the first object published for a key wins and every later insert returns it. The caller builds its
// candidate before inserting, outside any lock, because building a type interns others; a candidate that loses was
// never published and must not have been stored anywhere else.
//
// A map starts private to one checker: one shard and no locks. setShared, called before any entry exists, spreads it
// over shards that lock their writers, for the intern tables tasks on several threads share.
//
// Entries stay at stable addresses in insertion order. Shared shards also retain old bucket tables until
// destruction because a concurrent reader may still be probing one.

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "ankerl/unordered_dense.h"
#include "core/assert.hpp"

namespace tspp::core {

// Owned maps record which writer made each entry, for publish.
template <class K, class V, class Hash = ankerl::unordered_dense::hash<K>, class Eq = std::equal_to<K>,
          bool Owned = false>
class InternMap {
  static_assert(std::is_pointer_v<V>, "InternMap values are pointers; nullptr means absent");

 public:
  InternMap() : shards_(std::make_unique<Shard[]>(1)) {}
  InternMap(const InternMap&) = delete;
  InternMap& operator=(const InternMap&) = delete;

  // shards must be a power of two no larger than 16; a small map that few writers share can use one.
  void setShared(size_t shards = kShards) {
    TSPP_ASSERT(empty(), "InternMap: shared after entries were added");
    TSPP_ASSERT(shards != 0 && shards <= kShards && (shards & (shards - 1)) == 0, "InternMap: bad shard count");
    shards_ = std::make_unique<Shard[]>(shards);
    shardMask_ = shards - 1;
    shared_ = true;
  }

  // The object interned for key, or nullptr.
  V find(const K& key) const {
    uint64_t hash = Hash{}(key);
    const Shard& shard = shards_[shardOf(hash)];
    const Entry* e = probe(shard.table.load(std::memory_order_acquire), hash, key, std::memory_order_acquire);
    return e != nullptr ? e->value.load(std::memory_order_acquire) : nullptr;
  }

  bool contains(const K& key) const { return find(key) != nullptr; }

  // Interns value for key unless the key already has an object, and returns the object the key has now.
  V insert(const K& key, V value) {
    TSPP_ASSERT(value != nullptr, "InternMap: nullptr means absent and cannot be interned");
    uint64_t hash = Hash{}(key);
    Shard& shard = shards_[shardOf(hash)];
    std::unique_lock lock(shard.mutex, std::defer_lock);
    if (shared_) {
      lock.lock();
    }
    if (const Entry* e = probe(shard.table.load(std::memory_order_relaxed), hash, key, std::memory_order_relaxed);
        e != nullptr) {
      return e->value.load(std::memory_order_relaxed);
    }
    insertLocked(shard, hash, key, value);
    return value;
  }

 private:
  struct Shard;
  struct Table;
  struct Entry;

  // A slot holds 0, or an entry's address with 16 bits of its hash above it, so a probe skips other keys without
  // reading their entries.
  static constexpr uint64_t kAddressMask = (uint64_t{1} << 48) - 1;
  static uint64_t slotTag(uint64_t hash) { return (hash >> 32) << 48; }
  static uint64_t packSlot(uint64_t hash, const Entry* e) { return slotTag(hash) | reinterpret_cast<uintptr_t>(e); }
  static const Entry* slotEntry(uint64_t slot) { return reinterpret_cast<const Entry*>(slot & kAddressMask); }

  static const Entry* probe(const Table* table, uint64_t hash, const K& key, std::memory_order order) {
    if (table == nullptr) {
      return nullptr;
    }
    uint64_t tag = slotTag(hash);
    for (size_t i = hash & table->mask;; i = (i + 1) & table->mask) {
      uint64_t slot = table->slots[i].load(order);
      if (slot == 0) {
        return nullptr;
      }
      if ((slot & ~kAddressMask) == tag) {
        const Entry* e = slotEntry(slot);
        if (e->hash == hash && Eq{}(e->key, key)) {
          return e;
        }
      }
    }
  }

  Entry* insertLocked(Shard& shard, uint64_t hash, const K& key, V value) {
    Table* table = shard.table.load(std::memory_order_relaxed);
    if (table == nullptr || table->count.load(std::memory_order_relaxed) >= table->maxLoad) {
      table = shard.grow(shared_);
    }
    Entry* e = shard.append(hash, key, value);
    TSPP_ASSERT((reinterpret_cast<uintptr_t>(e) & ~kAddressMask) == 0, "InternMap: entry address above 48 bits");
    size_t i = hash & table->mask;
    while (table->slots[i].load(std::memory_order_relaxed) != 0) {
      i = (i + 1) & table->mask;
    }
    table->slots[i].store(packSlot(hash, e), std::memory_order_release);
    table->count.store(table->count.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    return e;
  }

 public:
  // Sets key's object, replacing any earlier one. Only for memo caches that store a placeholder while they compute,
  // which store-mode tasks on several threads must not share; an intern table uses insert.
  // For a memo cache that writers on several threads share. Sets key's object to value if the key has none, or if
  // owner made the entry: a writer whose own nested computation cached the key overwrites it with its final result,
  // as one map assignment does. Another writer's entry stays. Returns the object the key has now.
  V publish(const K& key, V value, uint32_t owner)
    requires Owned
  {
    TSPP_ASSERT(value != nullptr, "InternMap: nullptr means absent and cannot be cached");
    uint64_t hash = Hash{}(key);
    Shard& shard = shards_[shardOf(hash)];
    std::unique_lock lock(shard.mutex, std::defer_lock);
    if (shared_) {
      lock.lock();
    }
    if (const Entry* e = probe(shard.table.load(std::memory_order_relaxed), hash, key, std::memory_order_relaxed);
        e != nullptr) {
      if (e->owner != owner) {
        return e->value.load(std::memory_order_relaxed);
      }
      const_cast<Entry*>(e)->value.store(value, std::memory_order_release);
      return value;
    }
    insertLocked(shard, hash, key, value)->owner = owner;
    return value;
  }

  void assign(const K& key, V value) {
    TSPP_ASSERT(value != nullptr, "InternMap: nullptr means absent and cannot be cached");
    uint64_t hash = Hash{}(key);
    Shard& shard = shards_[shardOf(hash)];
    std::unique_lock lock(shard.mutex, std::defer_lock);
    if (shared_) {
      lock.lock();
    }
    if (const Entry* e = probe(shard.table.load(std::memory_order_relaxed), hash, key, std::memory_order_relaxed);
        e != nullptr) {
      const_cast<Entry*>(e)->value.store(value, std::memory_order_release);
      return;
    }
    insertLocked(shard, hash, key, value);
  }

  size_t size() const {
    size_t n = 0;
    for (const Shard& shard : std::span(shards_.get(), shardMask_ + 1)) {
      if (const Table* table = shard.table.load(std::memory_order_acquire); table != nullptr) {
        n += table->count.load(std::memory_order_relaxed);
      }
    }
    return n;
  }
  bool empty() const { return size() == 0; }

  // Calls f(key, value) for every entry, shard by shard in insertion order. Not safe against concurrent inserts.
  template <class F>
  void forEach(F&& f) const {
    for (const Shard& shard : std::span(shards_.get(), shardMask_ + 1)) {
      for (const Chunk& chunk : shard.chunks) {
        for (size_t i = 0; i < chunk.used; i++) {
          const Entry& e = chunk.entries[i];
          f(e.key, e.value.load(std::memory_order_acquire));
        }
      }
    }
  }

  // Interns every entry of other that this map lacks.
  void insertAll(const InternMap& other) {
    other.forEach([&](const K& key, V value) { insert(key, value); });
  }

 private:
  static constexpr size_t kShardBits = 4;
  static constexpr size_t kShards = size_t{1} << kShardBits;
  static constexpr size_t kInitialCapacity = 16;
  static constexpr size_t kMaxChunkEntries = 64;

  size_t shardOf(uint64_t hash) const { return static_cast<size_t>(hash >> (64 - kShardBits)) & shardMask_; }

  struct NoOwner {};
  struct Entry {
    uint64_t hash;
    K key;
    std::atomic<V> value;
    // Set under the shard's lock before the entry is reachable.
    [[no_unique_address]] std::conditional_t<Owned, uint32_t, NoOwner> owner{};
  };

  struct Table {
    size_t mask;
    std::atomic<uint32_t> count{0};  // written under the shard's lock, read by size()
    uint32_t maxLoad;
    std::unique_ptr<std::atomic<uint64_t>[]> slots;

    explicit Table(size_t capacity)
        : mask(capacity - 1),
          maxLoad(static_cast<uint32_t>(capacity * 5 / 8)),
          slots(std::make_unique<std::atomic<uint64_t>[]>(capacity)) {
      for (size_t i = 0; i < capacity; i++) {
        slots[i].store(0, std::memory_order_relaxed);
      }
    }
  };

  // Only the descriptors move when the vector grows. Slots in every table point into the entry arrays.
  struct Chunk {
    Entry* entries;
    size_t capacity;
    size_t used = 0;

    explicit Chunk(size_t n) : entries(std::allocator<Entry>{}.allocate(n)), capacity(n) {}
    Chunk(Chunk&& other) noexcept
        : entries(std::exchange(other.entries, nullptr)), capacity(other.capacity), used(other.used) {}
    ~Chunk() {
      if (entries != nullptr) {
        std::destroy_n(entries, used);
        std::allocator<Entry>{}.deallocate(entries, capacity);
      }
    }
  };

  struct alignas(64) Shard {
    std::atomic<Table*> table{nullptr};
    std::mutex mutex;
    std::vector<std::unique_ptr<Table>> tables;
    std::vector<Chunk> chunks;

    Entry* append(uint64_t hash, const K& key, V value) {
      if (chunks.empty() || chunks.back().used == chunks.back().capacity) {
        // Most per-type instantiation maps have only a few keys. Grow to full chunks in two steps.
        chunks.emplace_back(chunks.empty() ? 4 : std::min(chunks.back().capacity * 4, kMaxChunkEntries));
      }
      Chunk& chunk = chunks.back();
      Entry* e = new (&chunk.entries[chunk.used]) Entry{hash, key, value};
      chunk.used++;
      return e;
    }

    Table* grow(bool shared) {
      Table* old = table.load(std::memory_order_relaxed);
      auto grown = std::make_unique<Table>(old == nullptr ? kInitialCapacity : (old->mask + 1) * 2);
      if (old != nullptr) {
        for (size_t i = 0; i <= old->mask; i++) {
          uint64_t slot = old->slots[i].load(std::memory_order_relaxed);
          if (slot == 0) {
            continue;
          }
          size_t j = slotEntry(slot)->hash & grown->mask;
          while (grown->slots[j].load(std::memory_order_relaxed) != 0) {
            j = (j + 1) & grown->mask;
          }
          grown->slots[j].store(slot, std::memory_order_relaxed);
        }
        grown->count.store(old->count.load(std::memory_order_relaxed), std::memory_order_relaxed);
      }
      Table* next = grown.get();
      if (shared || old == nullptr) {
        tables.push_back(std::move(grown));
      } else {
        tables.back() = std::move(grown);
      }
      table.store(next, std::memory_order_release);
      return next;
    }
  };

  std::unique_ptr<Shard[]> shards_;
  size_t shardMask_ = 0;
  bool shared_ = false;
};

// A create-on-miss memo cache: an InternMap whose entries remember their writer, for publish.
template <class K, class V, class Hash = ankerl::unordered_dense::hash<K>>
using MemoMap = InternMap<K, V, Hash, std::equal_to<K>, true>;

}  // namespace tspp::core

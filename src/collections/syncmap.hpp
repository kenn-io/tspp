#pragma once

// Go's collections.SyncMap (a typed sync.Map), as a cache-line-padded mutex-sharded hash map. Values are copied out
// under the shard's lock, so V is usually a small value or a shared_ptr.

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

#include <ankerl/unordered_dense.h>

namespace tspp::collections {

template <class K, class V, class Hash = ankerl::unordered_dense::hash<K>>
class SyncMap {
 public:
  std::optional<V> load(const K& key) const {
    const Shard& shard = shardFor(key);
    std::lock_guard lock(shard.mutex);
    auto it = shard.map.find(key);
    if (it == shard.map.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  void store(const K& key, V value) {
    Shard& shard = shardFor(key);
    std::lock_guard lock(shard.mutex);
    shard.map.insert_or_assign(key, std::move(value));
  }

  // Returns the existing value for key if present, and whether it was; otherwise stores and returns value.
  std::pair<V, bool> loadOrStore(const K& key, V value) {
    Shard& shard = shardFor(key);
    std::lock_guard lock(shard.mutex);
    auto [it, inserted] = shard.map.try_emplace(key, std::move(value));
    return {it->second, !inserted};
  }

  // Returns the existing value for key if present (loaded=true); otherwise calls makeValue() to construct and store
  // the value under the shard lock (loaded=false). Avoids allocating V on duplicate lookups.
  template <class Fn>
  std::pair<V, bool> loadOrEmplace(const K& key, Fn&& makeValue) {
    Shard& shard = shardFor(key);
    std::lock_guard lock(shard.mutex);
    if (auto it = shard.map.find(key); it != shard.map.end()) {
      return {it->second, true};
    }
    auto [it, inserted] = shard.map.emplace(key, makeValue());
    return {it->second, !inserted};
  }

  void clear() {
    for (Shard& shard : shards_) {
      std::lock_guard lock(shard.mutex);
      shard.map.clear();
    }
  }

  size_t size() const {
    size_t n = 0;
    for (const Shard& shard : shards_) {
      std::lock_guard lock(shard.mutex);
      n += shard.map.size();
    }
    return n;
  }

  // The keys, in no particular order (Go's Keys iterator).
  std::vector<K> keys() const {
    std::vector<K> result;
    for (const Shard& shard : shards_) {
      std::lock_guard lock(shard.mutex);
      for (const auto& entry : shard.map) {
        result.push_back(entry.first);
      }
    }
    return result;
  }

 private:
  static constexpr size_t kNumShards = 64;

  struct alignas(64) Shard {
    mutable std::mutex mutex;
    ankerl::unordered_dense::map<K, V, Hash> map;
  };

  static size_t shardIndex(const K& key) noexcept {
    uint64_t h = static_cast<uint64_t>(Hash{}(key));
    // Finalize top bits so aligned pointers and custom hashes still spread uniformly across shards.
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return static_cast<size_t>(h & (kNumShards - 1));
  }

  Shard& shardFor(const K& key) { return shards_[shardIndex(key)]; }
  const Shard& shardFor(const K& key) const { return shards_[shardIndex(key)]; }
  std::array<Shard, kNumShards> shards_;
};

}  // namespace tspp::collections

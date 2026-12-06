#pragma once

// Go's collections.SyncMap (a typed sync.Map), as a mutex-sharded hash map. Values are copied out under the shard's
// lock, so V is usually a small value or a shared_ptr.

#include <array>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace tspp::collections {

template <class K, class V, class Hash = std::hash<K>>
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
  struct Shard {
    mutable std::mutex mutex;
    std::unordered_map<K, V, Hash> map;
  };
  Shard& shardFor(const K& key) { return shards_[Hash{}(key) % shards_.size()]; }
  const Shard& shardFor(const K& key) const { return shards_[Hash{}(key) % shards_.size()]; }
  std::array<Shard, 64> shards_;
};

}  // namespace tspp::collections

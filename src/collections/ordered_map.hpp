#pragma once

// Port of tsc/internal/collections/ordered_map.go: an insertion-ordered map. Go code holds *OrderedMap, so callers
// share an OrderedMap through std::shared_ptr where Go shares the pointer.

#include <algorithm>
#include <cstddef>
#include <initializer_list>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace tspp::collections {

template <class K, class V>
struct MapEntry {
  K key;
  V value;
};

template <class K, class V, class Hash = std::hash<K>>
class OrderedMap {
 public:
  OrderedMap() = default;

  // Go NewOrderedMapWithSizeHint.
  static std::shared_ptr<OrderedMap> withSizeHint(size_t hint) {
    auto m = std::make_shared<OrderedMap>();
    m->keys_.reserve(hint);
    m->mp_.reserve(hint);
    return m;
  }

  // Go NewOrderedMapFromList.
  static std::shared_ptr<OrderedMap> fromList(std::initializer_list<MapEntry<K, V>> items) {
    auto m = withSizeHint(items.size());
    for (const auto& item : items) {
      m->set(item.key, item.value);
    }
    return m;
  }

  void set(const K& key, V value) {
    auto [it, inserted] = mp_.try_emplace(key, std::move(value));
    if (inserted) {
      keys_.push_back(key);
    } else {
      it->second = std::move(value);
    }
  }

  // Go Get: the value, or nullptr if the key is absent.
  const V* get(const K& key) const {
    auto it = mp_.find(key);
    return it == mp_.end() ? nullptr : &it->second;
  }
  V* get(const K& key) {
    auto it = mp_.find(key);
    return it == mp_.end() ? nullptr : &it->second;
  }

  // Go GetOrZero.
  V getOrZero(const K& key) const {
    auto it = mp_.find(key);
    return it == mp_.end() ? V{} : it->second;
  }

  bool has(const K& key) const { return mp_.contains(key); }

  // Go Delete.
  std::optional<V> erase(const K& key) {
    auto it = mp_.find(key);
    if (it == mp_.end()) {
      return std::nullopt;
    }
    V value = std::move(it->second);
    mp_.erase(it);
    if (keys_.back() == key) {
      keys_.pop_back();
    } else {
      keys_.erase(std::find(keys_.begin(), keys_.end(), key));
    }
    return value;
  }

  void clear() {
    keys_.clear();
    mp_.clear();
  }

  size_t size() const { return keys_.size(); }

  // Keys in insertion order. Go's iterators see entries added during iteration; index-based loops over keys() do
  // too, as long as they reread size().
  const std::vector<K>& keys() const { return keys_; }
  const V& valueAt(const K& key) const { return mp_.at(key); }

  // Calls fn(key, value) for each entry in order, including entries fn adds. fn returns false to stop.
  template <class F>
  void forEach(F&& fn) const {
    for (size_t i = 0; i < keys_.size(); ++i) {
      const K& key = keys_[i];
      if (!fn(key, mp_.at(key))) {
        break;
      }
    }
  }

  // Go Clone: a shallow copy.
  std::shared_ptr<OrderedMap> clone() const { return std::make_shared<OrderedMap>(*this); }

  // Go EqualFunc: keys in the same order and equal values.
  template <class F>
  bool equalFunc(const OrderedMap& other, F&& equal) const {
    if (keys_ != other.keys_) {
      return false;
    }
    for (const K& key : keys_) {
      if (!equal(mp_.at(key), other.mp_.at(key))) {
        return false;
      }
    }
    return true;
  }

 private:
  std::vector<K> keys_;
  std::unordered_map<K, V, Hash> mp_;
};

}  // namespace tspp::collections

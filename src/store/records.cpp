#include "store/records.hpp"

#include <algorithm>
#include <string_view>

namespace tspp::store {

uint64_t hashWords(std::span<const uint32_t> words) {
  return ankerl::unordered_dense::hash<std::string_view>{}(
      std::string_view(reinterpret_cast<const char*>(words.data()), words.size_bytes()));
}

RecordStore::RecordStore(size_t capacity) : slots_(capacity) {
  for (auto& shard : shards_) {
    shard = std::make_unique<Shard>(this);
  }
}

bool RecordStore::Equal::operator()(std::span<const uint32_t> words, RecordId id) const {
  return std::ranges::equal(words, store->contents(id));
}

std::span<const uint32_t> RecordStore::contents(RecordId id) const {
  TSPP_ASSERT(!isLocal(id) && id >= kFirstRecordId, "store: not a published record");
  // Acquire: pairs with intern's release store, so the block's words are visible.
  auto* block = reinterpret_cast<const uint32_t*>(slots_.at(id).load(std::memory_order_acquire));
  TSPP_ASSERT(block != nullptr, "store: record id not published");
  return {block + 1, block[0]};
}

RecordId RecordStore::intern(std::span<const uint32_t> words) {
  uint64_t hash = hashWords(words);
  Shard& shard = *shards_[hash >> 58];
  std::lock_guard lock(shard.mutex);
  if (auto it = shard.ids.find(words); it != shard.ids.end()) {
    return *it;
  }
  RecordId id = next_.fetch_add(1, std::memory_order_relaxed);
  TSPP_ASSERT(id < slots_.capacity() && !isLocal(id), "store: too many records");
  std::span<uint32_t> block = shard.arena.makeArray<uint32_t>(words.size() + 1);
  block[0] = static_cast<uint32_t>(words.size());
  std::ranges::copy(words, block.begin() + 1);
  slots_.at(id).store(reinterpret_cast<uint64_t>(block.data()), std::memory_order_release);
  shard.ids.insert(id);
  return id;
}

}  // namespace tspp::store

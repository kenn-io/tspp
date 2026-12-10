#include "store/records.hpp"

#include <ankerl/unordered_dense.h>

#include <cstring>
#include <string_view>

namespace tspp::store {

uint64_t hashWords(std::span<const uint32_t> words) {
  return ankerl::unordered_dense::hash<std::string_view>{}(
      std::string_view(reinterpret_cast<const char*>(words.data()), words.size_bytes()));
}

RecordStore::RecordStore(size_t capacity) : slots_(capacity) {}

std::span<const uint32_t> RecordStore::contents(RecordId id) const {
  TSPP_ASSERT(!isLocal(id) && id >= kFirstRecordId, "store: not a published record");
  // Acquire: pairs with intern's release store, so the block's words are visible.
  auto* block = reinterpret_cast<const uint32_t*>(slots_.at(id).load(std::memory_order_acquire));
  TSPP_ASSERT(block != nullptr, "store: record id not published");
  return {block + 1, block[0]};
}

bool RecordStore::equalsRecord(std::span<const uint32_t> words, RecordId id) const {
  std::span<const uint32_t> existing = contents(id);
  return existing.size() == words.size() &&
         (words.empty() || std::memcmp(existing.data(), words.data(), words.size_bytes()) == 0);
}

RecordId RecordStore::intern(std::span<const uint32_t> words) {
  uint64_t hash = hashWords(words);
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
        if (equalsRecord(words, id)) {
          return id;
        }
      }
      idx = (idx + 1) & mask;
    }
  }
  return internSlow(shard, words, hash, tag);
}

RecordId RecordStore::internSlow(Shard& shard, std::span<const uint32_t> words, uint64_t hash, uint32_t tag) {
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
        if (equalsRecord(words, id)) {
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
  TSPP_ASSERT(id < slots_.capacity() && !isLocal(id), "store: too many records");
  std::span<uint32_t> block = shard.arena.makeArray<uint32_t>(words.size() + 1);
  block[0] = static_cast<uint32_t>(words.size());
  if (!words.empty()) {
    std::memcpy(block.data() + 1, words.data(), words.size_bytes());
  }
  slots_.at(id).store(reinterpret_cast<uint64_t>(block.data()), std::memory_order_release);
  cur->slots[idx].store(packBucketEntry(tag, id), std::memory_order_release);
  cur->count++;
  return id;
}

LockFreeBucketTable* RecordStore::growLocked(Shard& shard, LockFreeBucketTable* cur) {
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
      uint64_t h = hashWords(contents(id));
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

}  // namespace tspp::store

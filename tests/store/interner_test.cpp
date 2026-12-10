#include "store/interner.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <latch>
#include <thread>
#include <vector>

namespace tspp::store {
namespace {

struct PairRecord {
  uint32_t a;
  uint32_t b;
  RecordId id;
};

struct PairKey {
  uint32_t a;
  uint32_t b;
};

struct PairTraits {
  uint64_t hashKey(const PairKey& k) const {
    uint64_t x = (uint64_t{k.a} << 32) | k.b;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    return x ^ (x >> 33);
  }
  uint64_t hashRecord(const PairRecord& r) const { return hashKey(PairKey{.a = r.a, .b = r.b}); }
  bool equals(const PairKey& k, const PairRecord& r) const { return k.a == r.a && k.b == r.b; }
  PairRecord* construct(core::Arena& arena, const PairKey& k, RecordId id) const {
    return arena.make<PairRecord>(PairRecord{.a = k.a, .b = k.b, .id = id});
  }
};

TEST(Interner, TypedInternerConcurrentInternAndGrow) {
  constexpr int kThreads = 8;
  // 8,192 distinct keys across 64 shards averages 128 keys/shard, forcing multiple resizes from 64 -> 128 -> 256.
  constexpr uint32_t kDistinct = 8192;
  TypedInterner<PairRecord, PairKey, PairTraits> interner(kDistinct + kFirstRecordId + 64);

  std::vector<std::vector<RecordId>> observed(kThreads, std::vector<RecordId>(kDistinct, 0));
  std::latch start(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t] {
      start.arrive_and_wait();
      // Interleave order per thread so writers and wait-free readers collide during resizes.
      for (uint32_t step = 0; step < kDistinct; ++step) {
        uint32_t i = (step * 17u + static_cast<uint32_t>(t) * 997u) % kDistinct;
        RecordId id = interner.intern(PairKey{.a = i, .b = i ^ 0x5a5a5a5au});
        const PairRecord* rec = interner.get(id);
        ASSERT_EQ(rec->a, i);
        ASSERT_EQ(rec->b, i ^ 0x5a5a5a5au);
        ASSERT_EQ(rec->id, id);
        observed[t][i] = id;
      }
      // Second pass: pure wait-free reads on all keys.
      for (uint32_t i = 0; i < kDistinct; ++i) {
        ASSERT_EQ(interner.intern(PairKey{.a = i, .b = i ^ 0x5a5a5a5au}), observed[t][i]);
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }

  EXPECT_EQ(interner.size(), kDistinct);
  for (uint32_t i = 0; i < kDistinct; ++i) {
    RecordId canonical = observed[0][i];
    EXPECT_FALSE(isLocal(canonical));
    EXPECT_GE(canonical, kFirstRecordId);
    for (int t = 1; t < kThreads; ++t) {
      EXPECT_EQ(observed[t][i], canonical);
    }
  }
}

TEST(Interner, LocalInternerDeduplicatesGrowsAndClears) {
  core::Arena arena;
  LocalInterner<PairRecord, PairKey, PairTraits> local(arena);
  std::vector<RecordId> ids;
  ids.reserve(300);
  for (uint32_t i = 0; i < 300; ++i) {
    RecordId id = local.intern(PairKey{.a = i, .b = i + 1});
    EXPECT_TRUE(isLocal(id));
    EXPECT_EQ(id, kLocalBit | i);
    const PairRecord* rec = local.get(id);
    EXPECT_EQ(rec->a, i);
    EXPECT_EQ(rec->b, i + 1);
    EXPECT_EQ(rec->id, id);
    ids.push_back(id);
  }
  EXPECT_EQ(local.size(), 300u);
  for (uint32_t i = 0; i < 300; ++i) {
    EXPECT_EQ(local.intern(PairKey{.a = i, .b = i + 1}), ids[i]);
  }
  local.clear();
  EXPECT_EQ(local.size(), 0u);
  RecordId fresh = local.intern(PairKey{.a = 42, .b = 43});
  EXPECT_EQ(fresh, kLocalBit | 0u);
  EXPECT_EQ(local.get(fresh)->a, 42u);
}

}  // namespace
}  // namespace tspp::store

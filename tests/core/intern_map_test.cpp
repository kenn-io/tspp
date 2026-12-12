#include "core/intern_map.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace tspp::core {
namespace {

TEST(InternMap, FirstInsertWinsAndLaterInsertsReturnIt) {
  InternMap<std::string, const int*> map;
  int a = 1;
  int b = 2;
  EXPECT_EQ(map.find("x"), nullptr);
  EXPECT_EQ(map.insert("x", &a), &a);
  EXPECT_EQ(map.insert("x", &b), &a);
  EXPECT_EQ(map.find("x"), &a);
  EXPECT_EQ(map.size(), 1U);
}

TEST(MemoMap, PublishOverwritesOnlyTheWritersOwnEntry) {
  MemoMap<std::string, const int*> map;
  map.setShared();
  int inner = 1;
  int outer = 2;
  int other = 3;
  // Writer 1's nested computation cached "x"; its outer computation replaces that with its final result.
  EXPECT_EQ(map.publish("x", &inner, 1), &inner);
  EXPECT_EQ(map.publish("x", &outer, 1), &outer);
  // Writer 2 computed "x" at the same time and goes on with writer 1's object.
  EXPECT_EQ(map.publish("x", &other, 2), &outer);
  EXPECT_EQ(map.find("x"), &outer);
}

TEST(InternMap, KeepsEveryKeyAcrossGrowth) {
  InternMap<uint64_t, const uint64_t*> map;
  std::vector<uint64_t> values(10000);
  for (uint64_t i = 0; i < values.size(); i++) {
    values[i] = i;
    ASSERT_EQ(map.insert(i * 7919, &values[i]), &values[i]);
  }
  for (uint64_t i = 0; i < values.size(); i++) {
    ASSERT_EQ(map.find(i * 7919), &values[i]);
  }
  EXPECT_EQ(map.find(1), nullptr);
  size_t seen = 0;
  map.forEach([&](uint64_t key, const uint64_t* value) {
    EXPECT_EQ(key, *value * 7919);
    seen++;
  });
  EXPECT_EQ(seen, values.size());
}

TEST(InternMap, ThreadsInterningTheSameKeysAgreeOnOneObjectEach) {
  // Every thread offers its own candidate for every key, in a different order, while the others read and insert. Each
  // key must end with one object, and every thread must have been handed that object.
  constexpr size_t kThreads = 8;
  constexpr uint64_t kKeys = 4096;
  InternMap<uint64_t, const uint64_t*> map;
  map.setShared();
  std::vector<std::vector<uint64_t>> candidates(kThreads, std::vector<uint64_t>(kKeys));
  std::vector<std::vector<const uint64_t*>> got(kThreads, std::vector<const uint64_t*>(kKeys));
  std::atomic<size_t> ready{0};
  std::vector<std::thread> threads;
  for (size_t t = 0; t < kThreads; t++) {
    threads.emplace_back([&, t] {
      ready.fetch_add(1);
      while (ready.load() < kThreads) {
      }
      for (uint64_t n = 0; n < kKeys; n++) {
        uint64_t k = (n * (2 * t + 1)) % kKeys;
        candidates[t][k] = k;
        const uint64_t* found = map.find(k);
        got[t][k] = found != nullptr ? found : map.insert(k, &candidates[t][k]);
      }
    });
  }
  for (std::thread& th : threads) {
    th.join();
  }
  EXPECT_EQ(map.size(), kKeys);
  for (uint64_t k = 0; k < kKeys; k++) {
    const uint64_t* winner = map.find(k);
    ASSERT_NE(winner, nullptr);
    EXPECT_EQ(*winner, k);
    for (size_t t = 0; t < kThreads; t++) {
      ASSERT_EQ(got[t][k], winner);
    }
  }
}

}  // namespace
}  // namespace tspp::core

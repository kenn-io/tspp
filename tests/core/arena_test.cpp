#include "core/arena.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>

namespace tspp::core {
namespace {

struct Point {
  int32_t x;
  int32_t y;
};

struct alignas(32) Wide {
  char bytes[32];
};

TEST(Arena, MakesObjectsThatStayValidAcrossChunks) {
  Arena arena;
  std::vector<Point*> points;
  for (int i = 0; i < 100000; ++i) {
    points.push_back(arena.make<Point>(Point{i, -i}));
  }
  for (int i = 0; i < 100000; ++i) {
    ASSERT_EQ(points[static_cast<size_t>(i)]->x, i);
    ASSERT_EQ(points[static_cast<size_t>(i)]->y, -i);
  }
  EXPECT_GE(arena.bytesUsed(), 100000 * sizeof(Point));
}

TEST(Arena, RespectsAlignment) {
  Arena arena;
  arena.make<char>('a');
  Wide* w = arena.make<Wide>();
  EXPECT_EQ(reinterpret_cast<uintptr_t>(w) % alignof(Wide), 0u);
}

TEST(Arena, ArraysAreValueInitialized) {
  Arena arena;
  std::span<int64_t> values = arena.makeArray<int64_t>(1000);
  ASSERT_EQ(values.size(), 1000u);
  for (int64_t v : values) {
    ASSERT_EQ(v, 0);
  }
  EXPECT_TRUE(arena.makeArray<int64_t>(0).empty());
}

TEST(Arena, ArrayCanExceedChunkLimitBetweenSmallerAllocations) {
  Arena arena(1024, 2048);
  Point* before = arena.make<Point>(Point{1, 2});
  auto big = arena.makeArray<Wide>(100);
  ASSERT_EQ(big.size(), 100U);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(big.data()) % alignof(Wide), 0u);
  big.front().bytes[0] = 'x';
  big.back().bytes[31] = 'y';
  auto after = arena.makeArray<Point>(128);
  after.back() = {3, 4};
  EXPECT_EQ(before->x, 1);
  EXPECT_EQ(big.front().bytes[0], 'x');
  EXPECT_EQ(big.back().bytes[31], 'y');
  EXPECT_EQ(after.back().x, 3);
}

TEST(Arena, CopiesStrings) {
  Arena arena;
  std::string source = "hello";
  std::string_view copy = arena.copyString(source);
  source[0] = 'j';
  EXPECT_EQ(copy, "hello");
  EXPECT_TRUE(arena.copyString("").empty());
}

TEST(Arena, PreSizedInitialChunkGrowsCleanlyOnOverflow) {
  Arena arena(64 * 1024);
  std::vector<Point*> points;
  points.reserve(20000);
  for (int i = 0; i < 20000; ++i) {
    points.push_back(arena.make<Point>(Point{i, i * 2}));
  }
  for (int i = 0; i < 20000; ++i) {
    ASSERT_EQ(points[static_cast<size_t>(i)]->x, i);
    ASSERT_EQ(points[static_cast<size_t>(i)]->y, i * 2);
  }
  EXPECT_GE(arena.bytesUsed(), 20000 * sizeof(Point));
}

}  // namespace
}  // namespace tspp::core

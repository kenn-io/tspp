#include "core/text.hpp"

#include <gtest/gtest.h>

namespace tspp::core {
namespace {

TEST(TextRange, UndefinedRangeIsInvalid) {
  EXPECT_FALSE(undefinedTextRange().isValid());
  EXPECT_TRUE(newTextRange(0, 0).isValid());
}

TEST(TextRange, ContainmentFollowsGoBoundaries) {
  auto r = newTextRange(2, 5);
  EXPECT_FALSE(r.contains(5));
  EXPECT_TRUE(r.containsInclusive(5));
  EXPECT_FALSE(r.containsExclusive(2));
  EXPECT_EQ(r.len(), 3);
}

TEST(TextRange, TouchingRangesIntersectButDoNotOverlap) {
  EXPECT_FALSE(newTextRange(0, 5).overlaps(newTextRange(5, 10)));
  EXPECT_TRUE(newTextRange(0, 5).intersects(newTextRange(5, 10)));
}

TEST(TextRange, CompareOrdersByPosThenEnd) {
  EXPECT_LT(compareTextRanges(newTextRange(1, 9), newTextRange(2, 3)), 0);
  EXPECT_GT(compareTextRanges(newTextRange(1, 9), newTextRange(1, 3)), 0);
  EXPECT_EQ(compareTextRanges(newTextRange(1, 3), newTextRange(1, 3)), 0);
}

}  // namespace
}  // namespace tspp::core

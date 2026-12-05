#include "core/core.hpp"

#include <gtest/gtest.h>

#include <vector>

namespace tspp::core {
namespace {

TEST(ComputeECMALineStarts, RecognizesEveryECMAScriptLineTerminator) {
  // \r\n counts once; \r alone, U+2028 and U+2029 each end a line.
  EXPECT_EQ(computeECMALineStarts("a\r\nb\rc\xE2\x80\xA8"
                                  "d\xE2\x80\xA9"
                                  "e"),
            (std::vector<TextPos>{0, 3, 5, 9, 13}));
}

TEST(ComputeECMALineStarts, LeadingByteOrderMarkDoesNotStartALine) {
  EXPECT_EQ(computeECMALineStarts("\xEF\xBB\xBFx\ny"), (std::vector<TextPos>{0, 5}));
}

TEST(ComputeECMALineStarts, TrailingNewlineStartsAnEmptyLastLine) {
  EXPECT_EQ(computeECMALineStarts("x\n"), (std::vector<TextPos>{0, 2}));
  EXPECT_EQ(computeECMALineStarts(""), (std::vector<TextPos>{0}));
}

TEST(ComputeECMALineStarts, NextLineIsNotALineTerminator) {
  EXPECT_EQ(computeECMALineStarts("a\xC2\x85"
                                  "b"),
            (std::vector<TextPos>{0}));
}

}  // namespace
}  // namespace tspp::core

#include "jsnum/pseudobigint.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "jsnum/jsnum.hpp"

namespace tspp::jsnum {
namespace {

TEST(ParsePseudoBigInt, StripsBase10LeadingZeros) {
  std::vector<Number> numbers;
  for (int64_t i = 0; i < 1000; ++i) {
    numbers.emplace_back(static_cast<double>(i));
  }
  for (int bits = 0; bits < 53; ++bits) {
    numbers.emplace_back(static_cast<double>(int64_t{1} << bits));
    numbers.emplace_back(static_cast<double>((int64_t{1} << bits) - 1));
  }
  for (Number n : numbers) {
    for (int zeros = 0; zeros < 10; ++zeros) {
      EXPECT_EQ(parsePseudoBigInt(std::string(static_cast<size_t>(zeros), '0') + n.toString() + "n"), n.toString());
    }
  }
}

TEST(ParsePseudoBigInt, ParsesNonDecimalBases) {
  struct Case {
    const char* lit;
    const char* out;
  };
  for (const Case& c : std::vector<Case>{
           {"0b0n", "0"},
           {"0b1n", "1"},
           {"0b1010n", "10"},
           {"0b1010_0101n", "165"},
           {"0B1101n", "13"},
           {"0o0n", "0"},
           {"0o7n", "7"},
           {"0o755n", "493"},
           {"0o7_5_5n", "493"},
           {"0O12n", "10"},
           {"0x0n", "0"},
           {"0xFn", "15"},
           {"0xFFn", "255"},
           {"0xF_Fn", "255"},
           {"0X1Fn", "31"},
       }) {
    EXPECT_EQ(parsePseudoBigInt(c.lit), c.out) << c.lit;
  }
}

TEST(ParsePseudoBigInt, ParsesLargeLiterals) {
  const std::string expected = "123456789012345678901234567890";
  EXPECT_EQ(parsePseudoBigInt("123456789012345678901234567890n"), expected);
  EXPECT_EQ(parsePseudoBigInt(
                "0b1100011101110100100001111111101101100001101110011111000001110111001001110001111110000101011010010n"),
            expected);
  EXPECT_EQ(parsePseudoBigInt("0o143564417755415637016711617605322n"), expected);
  EXPECT_EQ(parsePseudoBigInt("0x18ee90ff6c373e0ee4e3f0ad2n"), expected);
}

TEST(PseudoBigInt, ZeroIsNeverNegative) {
  EXPECT_EQ(newPseudoBigInt("000", true).toString(), "0");
  EXPECT_EQ(parseValidBigInt("-42").toString(), "-42");
  EXPECT_LT(parseValidBigInt("-42").compare(parseValidBigInt("7")), 0);
  EXPECT_GT(parseValidBigInt("100").compare(parseValidBigInt("99")), 0);
}

}  // namespace
}  // namespace tspp::jsnum

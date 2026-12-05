#include "jsnum/string.hpp"

#include <gtest/gtest.h>

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <string>
#include <vector>

#include "jsnum/jsnum.hpp"

namespace tspp::jsnum {
namespace {

struct StringCase {
  Number number;
  std::string str;
};

Number nan() { return Number::nan(); }
Number inf(int sign) { return Number::inf(sign); }
constexpr double maxSafeInteger = 9007199254740991.0;
constexpr double minSafeInteger = -9007199254740991.0;
constexpr uint64_t maxMantissa = (uint64_t{1} << 53) - 1;
Number numberFromBits(uint64_t bits) { return Number(std::bit_cast<double>(bits)); }
Number ieeeParts2Double(bool sign, uint32_t ieeeExponent, uint64_t ieeeMantissa) {
  return numberFromBits((uint64_t{sign} << 63) | (uint64_t{ieeeExponent} << 52) | ieeeMantissa);
}

#include "jsnum/string_cases.inc"

void expectSameNumber(Number got, Number want, const std::string& input) {
  if (got.isNaN() || want.isNaN()) {
    EXPECT_EQ(got.isNaN(), want.isNaN()) << "input: \"" << input << "\"";
  } else {
    EXPECT_EQ(got.value, want.value) << "input: \"" << input << "\"";
  }
}

TEST(NumberToString, MatchesJavaScript) {
  for (const auto& c : stringCases) {
    EXPECT_EQ(c.number.toString(), c.str) << "bits: " << std::bit_cast<uint64_t>(c.number.value);
  }
}

TEST(FromString, ParsesEveryCanonicalStringWithSurroundingSpace) {
  for (const auto& c : stringCases) {
    expectSameNumber(fromString(c.str), c.number, c.str);
    expectSameNumber(fromString(c.str + " "), c.number, c.str + " ");
    expectSameNumber(fromString(" " + c.str), c.number, " " + c.str);
  }
}

TEST(FromString, FollowsStringToNumber) {
  for (const auto& c : fromStringCases) {
    expectSameNumber(fromString(c.str), c.number, c.str);
  }
}

TEST(FromString, RoundTripsCanonicalStrings) {
  for (const auto& c : stringCases) {
    EXPECT_EQ(fromString(c.str).toString(), c.str);
  }
}

TEST(FromString, NegativeZeroKeepsItsSign) {
  EXPECT_TRUE(std::signbit(fromString("-0").value));
  EXPECT_TRUE(std::signbit(fromString("-.0").value));
}

}  // namespace
}  // namespace tspp::jsnum

#include "gostd/utf8.hpp"

#include <gtest/gtest.h>

#include <string>

namespace tspp::gostd::utf8 {
namespace {

TEST(DecodeRuneInString, DecodesMultiByteRunes) {
  EXPECT_EQ(decodeRuneInString("\xF0\x9F\xA6\x80"), (DecodedRune{0x1F980, 4}));
  EXPECT_EQ(decodeRuneInString("\xC3\xA9x"), (DecodedRune{0xE9, 2}));
  EXPECT_EQ(decodeRuneInString("A"), (DecodedRune{'A', 1}));
}

TEST(DecodeRuneInString, InvalidInputIsRuneErrorWidthOne) {
  EXPECT_EQ(decodeRuneInString("\xFF"), (DecodedRune{runeError, 1}));
  EXPECT_EQ(decodeRuneInString("\xE2\x82"), (DecodedRune{runeError, 1}));
  EXPECT_EQ(decodeRuneInString("\xC0\xAF"), (DecodedRune{runeError, 1}));          // overlong
  EXPECT_EQ(decodeRuneInString("\xED\xA0\x80"), (DecodedRune{runeError, 1}));      // surrogate U+D800
  EXPECT_EQ(decodeRuneInString("\xF4\x90\x80\x80"), (DecodedRune{runeError, 1}));  // > U+10FFFF
  EXPECT_EQ(decodeRuneInString(""), (DecodedRune{runeError, 0}));
}

TEST(DecodeLastRuneInString, DecodesFromTheEnd) {
  EXPECT_EQ(decodeLastRuneInString("x\xF0\x9F\xA6\x80"), (DecodedRune{0x1F980, 4}));
  EXPECT_EQ(decodeLastRuneInString("x\xA6"), (DecodedRune{runeError, 1}));
  EXPECT_EQ(decodeLastRuneInString(""), (DecodedRune{runeError, 0}));
}

TEST(AppendRune, EncodesValidRunesAndReplacesInvalidOnes) {
  std::string s;
  appendRune(s, 0x1F980);
  appendRune(s, 0xD800);  // Go's string(rune) refuses surrogates
  appendRune(s, -1);
  EXPECT_EQ(s, "\xF0\x9F\xA6\x80\xEF\xBF\xBD\xEF\xBF\xBD");
  EXPECT_EQ(runeLen(0x7F), 1);
  EXPECT_EQ(runeLen(0x10000), 4);
  EXPECT_EQ(runeLen(0xD800), -1);
}

}  // namespace
}  // namespace tspp::gostd::utf8

#include "gostd/unicode.hpp"

namespace tspp::gostd::unicode {
namespace {

TEST(CaseMapping, MatchesGoSimpleCaseMapping) {
  EXPECT_EQ(toLower('A'), 'a');
  EXPECT_EQ(toLower(0x00C9), 0x00E9);  // É -> é
  EXPECT_EQ(toLower(0x0130), 0x0069);  // İ -> i
  EXPECT_EQ(toLower(0x0100), 0x0101);  // Upper-Lower sequence, even offset
  EXPECT_EQ(toLower(0x0101), 0x0101);
  EXPECT_EQ(toUpper(0x0101), 0x0100);
  EXPECT_EQ(toLower(0x1F980), 0x1F980);  // no mapping
  EXPECT_EQ(toUpper(0x00DF), 0x00DF);    // Go leaves ß unmapped
}

}  // namespace
}  // namespace tspp::gostd::unicode

#include "gostd/strings.hpp"

namespace tspp::gostd {
namespace {

TEST(SimpleFold, WalksTheFoldOrbit) {
  EXPECT_EQ(unicode::simpleFold('A'), 'a');
  EXPECT_EQ(unicode::simpleFold('a'), 'A');
  EXPECT_EQ(unicode::simpleFold('K'), 'k');
  EXPECT_EQ(unicode::simpleFold('k'), 0x212A);  // Kelvin sign
  EXPECT_EQ(unicode::simpleFold(0x212A), 'K');
  EXPECT_EQ(unicode::simpleFold('1'), '1');
}

TEST(EqualFold, UsesUnicodeFolding) {
  EXPECT_TRUE(strings::equalFold("Go", "GO"));
  EXPECT_TRUE(strings::equalFold("k", "\xE2\x84\xAA"));  // Kelvin sign
  EXPECT_FALSE(strings::equalFold("ab", "abc"));
  EXPECT_FALSE(strings::equalFold("a", "b"));
}

TEST(ToLower, MapsRunesAndReplacesInvalidBytes) {
  EXPECT_EQ(strings::toLower("JSX-Runtime"), "jsx-runtime");
  // Go: strings.ToLower("ÀB\xffK") == "àb�k"
  EXPECT_EQ(strings::toLower("\xC3\x80"
                             "B\xFF\xE2\x84\xAA"),
            "\xC3\xA0"
            "b\xEF\xBF\xBD"
            "k");
}

}  // namespace
}  // namespace tspp::gostd

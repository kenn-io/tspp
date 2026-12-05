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

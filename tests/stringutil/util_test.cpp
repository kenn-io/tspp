#include "stringutil/util.hpp"

#include <gtest/gtest.h>

#include "stringutil/identifier.hpp"

namespace tspp::stringutil {
namespace {

TEST(Classification, LineBreaksAreTheFourECMAScriptTerminators) {
  for (Rune ch : {Rune{'\n'}, Rune{'\r'}, Rune{0x2028}, Rune{0x2029}}) {
    EXPECT_TRUE(isLineBreak(ch)) << ch;
  }
  EXPECT_FALSE(isLineBreak(0x0085));
  EXPECT_TRUE(isWhiteSpaceSingleLine(0x0085));
  EXPECT_TRUE(isWhiteSpaceSingleLine(0xFEFF));
  EXPECT_TRUE(isWhiteSpaceLike(0x2028));
  EXPECT_FALSE(isWhiteSpaceLike(-1));
}

TEST(Classification, Digits) {
  EXPECT_TRUE(isOctalDigit('7'));
  EXPECT_FALSE(isOctalDigit('8'));
  EXPECT_TRUE(isHexDigit('f'));
  EXPECT_FALSE(isHexDigit('g'));
  EXPECT_TRUE(isASCIILetter('Z'));
}

TEST(Surrogates, PairsDecodeToSupplementaryCodePoints) {
  EXPECT_TRUE(isHighSurrogate(0xD83E));
  EXPECT_TRUE(isLowSurrogate(0xDD80));
  EXPECT_EQ(surrogatePairToCodePoint(0xD83E, 0xDD80), 0x1F980);
  EXPECT_EQ(surrogatePairToCodePoint(0xDD80, 0xD83E), 0xFFFD);  // Go utf16.DecodeRune on a bad pair
}

TEST(EncodeJSStringRune, LoneSurrogatesUseThreeByteSentinel) {
  std::string s;
  encodeJSStringRune(s, 0xD800);
  encodeJSStringRune(s, 0xDFFF);
  encodeJSStringRune(s, 'a');
  EXPECT_EQ(s,
            "\xED\xA0\x80\xED\xBF\xBF"
            "a");
  EXPECT_EQ(decodeJSStringRune("\xED\xA0\x80"), (gostd::utf8::DecodedRune{0xD800, 3}));
}

TEST(Identifiers, UnicodeStartAndPartTables) {
  EXPECT_TRUE(isUnicodeIdentifierStart(0x00AA));   // ª
  EXPECT_FALSE(isUnicodeIdentifierStart(0x00AB));  // «
  EXPECT_TRUE(isUnicodeIdentifierStart(0x00B5));   // µ, stride 11 entry
  EXPECT_FALSE(isUnicodeIdentifierStart(0x0660));  // Arabic-Indic digit zero
  EXPECT_TRUE(isUnicodeIdentifierPart(0x0660));
  EXPECT_TRUE(isUnicodeIdentifierStart(0x20000));  // CJK Extension B
  EXPECT_FALSE(isUnicodeIdentifierPart(0x1F980));  // emoji
}

}  // namespace
}  // namespace tspp::stringutil

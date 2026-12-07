#pragma once

// Port of tsc/internal/stringutil/util.go (the functions ported so far).

#include <string>
#include <string_view>

#include "gostd/rune.hpp"
#include "gostd/unicode.hpp"
#include "gostd/utf8.hpp"

namespace tspp::stringutil {

bool isWhiteSpaceLike(Rune ch);
bool isWhiteSpaceSingleLine(Rune ch);
bool isLineBreak(Rune ch);

constexpr bool isDigit(Rune ch) { return ch >= '0' && ch <= '9'; }
constexpr bool isOctalDigit(Rune ch) { return ch >= '0' && ch <= '7'; }
constexpr bool isHexDigit(Rune ch) {
  return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F') || (ch >= 'a' && ch <= 'f');
}
constexpr bool isASCIILetter(Rune ch) { return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z'); }

// The boundary between the high and low halves of the UTF-16 surrogate range.
inline constexpr Rune surrogateLowStart = 0xDC00;

constexpr bool isHighSurrogate(Rune ch) { return gostd::utf16::isSurrogate(ch) && ch < surrogateLowStart; }
constexpr bool isLowSurrogate(Rune ch) { return gostd::utf16::isSurrogate(ch) && ch >= surrogateLowStart; }
constexpr bool isSurrogate(Rune ch) { return gostd::utf16::isSurrogate(ch); }
constexpr Rune surrogatePairToCodePoint(Rune high, Rune low) { return gostd::utf16::decodeRune(high, low); }
constexpr gostd::utf16::SurrogatePair codePointToSurrogatePair(Rune ch) { return gostd::utf16::encodeRune(ch); }

// Appends ch to out. A lone surrogate, which UTF-8 cannot encode, is stored as the 3-byte WTF-8 sequence UTF-8
// would use for it, so a JavaScript string value that contains one survives as bytes.
std::string_view stripQuotes(std::string_view name);
// Go UnquoteString: strips the quotes and replaces each backslash and the character after it with that character,
// as Strada does.
std::string unquoteString(std::string_view str);

void encodeJSStringRune(std::string& out, Rune ch);

// Decodes one rune from s, recognizing the lone-surrogate encoding of encodeJSStringRune.
gostd::utf8::DecodedRune decodeJSStringRune(std::string_view s);

// Merges adjacent high+low surrogate sentinel pairs into supplementary code points.
std::string combineSurrogatePairs(std::string_view s);

}  // namespace tspp::stringutil

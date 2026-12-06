#pragma once

// The parts of Go's unicode and unicode/utf16 packages that ported code calls.

#include "gostd/rune.hpp"

namespace tspp::gostd {

namespace unicode {

// Go unicode.IsSpace: Latin-1 spacing characters plus the Unicode White_Space property.
bool isSpace(Rune r);

// Go unicode.ToLower and unicode.ToUpper (simple case mapping, from Go's CaseRanges table).
Rune toLower(Rune r);
Rune toUpper(Rune r);

// Go unicode.SimpleFold: the next rune in r's case-folding orbit (wrapping), or r if it has none.
Rune simpleFold(Rune r);

}  // namespace unicode

namespace utf16 {

inline constexpr Rune replacementChar = 0xFFFD;

// Go utf16.IsSurrogate.
constexpr bool isSurrogate(Rune r) { return r >= 0xD800 && r < 0xE000; }

// Go utf16.DecodeRune: U+FFFD unless (r1, r2) is a valid high-low pair.
constexpr Rune decodeRune(Rune r1, Rune r2) {
  if (r1 >= 0xD800 && r1 < 0xDC00 && r2 >= 0xDC00 && r2 < 0xE000) {
    return ((r1 - 0xD800) << 10 | (r2 - 0xDC00)) + 0x10000;
  }
  return replacementChar;
}

struct SurrogatePair {
  Rune high;
  Rune low;
};

// Go utf16.EncodeRune: {U+FFFD, U+FFFD} unless r is a supplementary code point.
constexpr SurrogatePair encodeRune(Rune r) {
  if (r < 0x10000 || r > 0x10FFFF) {
    return {replacementChar, replacementChar};
  }
  r -= 0x10000;
  return {0xD800 + ((r >> 10) & 0x3FF), 0xDC00 + (r & 0x3FF)};
}

// Go utf16.RuneLen: 1 or 2 UTF-16 code units, or -1 for an invalid rune.
constexpr int runeLen(Rune r) {
  if ((r >= 0 && r < 0xD800) || (r >= 0xE000 && r < 0x10000)) {
    return 1;
  }
  if (r >= 0x10000 && r <= 0x10FFFF) {
    return 2;
  }
  return -1;
}

}  // namespace utf16

}  // namespace tspp::gostd

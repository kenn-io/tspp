#pragma once

// Go's unicode/utf8 semantics. Positions in tspp are UTF-8 byte offsets, as in Go, so decoding must
// match Go exactly: every invalid sequence decodes as runeError with width 1.

#include <cstdint>
#include <string>
#include <string_view>

#include "gostd/rune.hpp"

namespace tspp::gostd::utf8 {

inline constexpr Rune runeError = 0xFFFD;
inline constexpr Rune runeSelf = 0x80;
inline constexpr Rune maxRune = 0x10FFFF;
inline constexpr int32_t utfMax = 4;

struct DecodedRune {
  Rune rune;
  int32_t size;
  friend bool operator==(const DecodedRune&, const DecodedRune&) = default;
};

// Go utf8.DecodeRuneInString. Empty input gives {runeError, 0}.
DecodedRune decodeRuneInString(std::string_view s);

// Go utf8.DecodeLastRuneInString.
DecodedRune decodeLastRuneInString(std::string_view s);

// Go utf8.RuneLen: bytes needed to encode r, or -1 if r is not a valid rune.
int32_t runeLen(Rune r);

// Go utf8.AppendRune (and string(rune)): invalid runes and surrogates encode as U+FFFD.
void appendRune(std::string& out, Rune r);

// Go utf8.ValidRune.
constexpr bool validRune(Rune r) { return (r >= 0 && r < 0xD800) || (r > 0xDFFF && r <= maxRune); }

}  // namespace tspp::gostd::utf8

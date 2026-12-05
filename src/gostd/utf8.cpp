#include "gostd/utf8.hpp"

namespace tspp::gostd::utf8 {

namespace {

constexpr uint8_t locb = 0x80;
constexpr uint8_t hicb = 0xBF;

// Bounds of the second byte for each lead byte, from Go's acceptRanges table.
struct AcceptRange {
  uint8_t lo;
  uint8_t hi;
};

AcceptRange acceptRangeForLead(uint8_t lead) {
  switch (lead) {
    case 0xE0:
      return {0xA0, hicb};
    case 0xED:
      return {locb, 0x9F};
    case 0xF0:
      return {0x90, hicb};
    case 0xF4:
      return {locb, 0x8F};
    default:
      return {locb, hicb};
  }
}

bool isContinuation(uint8_t b) { return b >= locb && b <= hicb; }

}  // namespace

DecodedRune decodeRuneInString(std::string_view s) {
  if (s.empty()) {
    return {runeError, 0};
  }
  auto b0 = static_cast<uint8_t>(s[0]);
  if (b0 < runeSelf) {
    return {b0, 1};
  }
  int32_t size;
  if (b0 >= 0xC2 && b0 <= 0xDF) {
    size = 2;
  } else if (b0 >= 0xE0 && b0 <= 0xEF) {
    size = 3;
  } else if (b0 >= 0xF0 && b0 <= 0xF4) {
    size = 4;
  } else {
    return {runeError, 1};
  }
  if (static_cast<int32_t>(s.size()) < size) {
    // Go still validates the bytes that are present, but any short sequence decodes as an error of width 1.
    return {runeError, 1};
  }
  auto b1 = static_cast<uint8_t>(s[1]);
  AcceptRange accept = acceptRangeForLead(b0);
  if (b1 < accept.lo || b1 > accept.hi) {
    return {runeError, 1};
  }
  if (size == 2) {
    return {static_cast<Rune>((b0 & 0x1F) << 6 | (b1 & 0x3F)), 2};
  }
  auto b2 = static_cast<uint8_t>(s[2]);
  if (!isContinuation(b2)) {
    return {runeError, 1};
  }
  if (size == 3) {
    return {static_cast<Rune>((b0 & 0x0F) << 12 | (b1 & 0x3F) << 6 | (b2 & 0x3F)), 3};
  }
  auto b3 = static_cast<uint8_t>(s[3]);
  if (!isContinuation(b3)) {
    return {runeError, 1};
  }
  return {static_cast<Rune>((b0 & 0x07) << 18 | (b1 & 0x3F) << 12 | (b2 & 0x3F) << 6 | (b3 & 0x3F)), 4};
}

DecodedRune decodeLastRuneInString(std::string_view s) {
  auto end = static_cast<int32_t>(s.size());
  if (end == 0) {
    return {runeError, 0};
  }
  int32_t start = end - 1;
  auto last = static_cast<uint8_t>(s[static_cast<size_t>(start)]);
  if (last < runeSelf) {
    return {last, 1};
  }
  // Back up over at most utfMax-1 continuation bytes to find a lead byte, as Go does.
  int32_t limit = end - utfMax;
  if (limit < 0) {
    limit = 0;
  }
  for (start--; start >= limit; start--) {
    if (!isContinuation(static_cast<uint8_t>(s[static_cast<size_t>(start)]))) {
      break;
    }
  }
  if (start < 0) {
    start = 0;
  }
  DecodedRune d = decodeRuneInString(s.substr(static_cast<size_t>(start)));
  if (start + d.size != end) {
    return {runeError, 1};
  }
  return d;
}

int32_t runeLen(Rune r) {
  if (r < 0) {
    return -1;
  }
  if (r < 0x80) {
    return 1;
  }
  if (r < 0x800) {
    return 2;
  }
  if (r >= 0xD800 && r <= 0xDFFF) {
    return -1;
  }
  if (r < 0x10000) {
    return 3;
  }
  if (r <= maxRune) {
    return 4;
  }
  return -1;
}

void appendRune(std::string& out, Rune r) {
  if (!validRune(r)) {
    r = runeError;
  }
  auto u = static_cast<uint32_t>(r);
  if (u < 0x80) {
    out.push_back(static_cast<char>(u));
  } else if (u < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (u >> 6)));
    out.push_back(static_cast<char>(0x80 | (u & 0x3F)));
  } else if (u < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (u >> 12)));
    out.push_back(static_cast<char>(0x80 | ((u >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (u & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (u >> 18)));
    out.push_back(static_cast<char>(0x80 | ((u >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((u >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (u & 0x3F)));
  }
}

}  // namespace tspp::gostd::utf8

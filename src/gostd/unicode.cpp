#include "gostd/unicode.hpp"

#include <algorithm>

#include "gostd/unicode_case.hpp"

namespace tspp::gostd::unicode {

bool isSpace(Rune r) {
  if (r <= 0xFF) {
    switch (r) {
      case '\t':
      case '\n':
      case '\v':
      case '\f':
      case '\r':
      case ' ':
      case 0x85:
      case 0xA0:
        return true;
      default:
        return false;
    }
  }
  return r == 0x1680 || (r >= 0x2000 && r <= 0x200A) || r == 0x2028 || r == 0x2029 || r == 0x202F || r == 0x205F ||
         r == 0x3000;
}

namespace {

constexpr int upperCase = 0;
constexpr int lowerCase = 1;
constexpr Rune maxRune = 0x10FFFF;

// Go unicode.to: binary search of the case ranges.
Rune to(int caseIndex, Rune r) {
  size_t lo = 0;
  size_t hi = caseRanges.size();
  while (lo < hi) {
    size_t m = (lo + hi) / 2;
    const CaseRange& cr = caseRanges[m];
    auto clo = static_cast<Rune>(cr.lo);
    auto chi = static_cast<Rune>(cr.hi);
    if (clo <= r && r <= chi) {
      Rune delta = cr.delta[caseIndex];
      if (delta > maxRune) {
        // In an Upper-Lower sequence, even offsets are upper case and odd offsets lower case; set or clear the low
        // bit of the offset to map.
        return clo + (((r - clo) & ~Rune{1}) | static_cast<Rune>(caseIndex & 1));
      }
      return r + delta;
    }
    if (r < clo) {
      hi = m;
    } else {
      lo = m + 1;
    }
  }
  return r;
}

}  // namespace

Rune toLower(Rune r) {
  if (r <= 0x7F) {
    if ('A' <= r && r <= 'Z') {
      r += 'a' - 'A';
    }
    return r;
  }
  return to(lowerCase, r);
}

Rune simpleFold(Rune r) {
  if (r < 0 || r > maxRune) {
    return r;
  }
  auto u = static_cast<uint32_t>(r);
  auto it = std::lower_bound(simpleFoldPairs.begin(), simpleFoldPairs.end(), u,
                             [](const FoldPair& pair, uint32_t value) { return pair.rune < value; });
  if (it != simpleFoldPairs.end() && it->rune == u) {
    return static_cast<Rune>(it->fold);
  }
  return r;
}

Rune toUpper(Rune r) {
  if (r <= 0x7F) {
    if ('a' <= r && r <= 'z') {
      r -= 'a' - 'A';
    }
    return r;
  }
  return to(upperCase, r);
}

}  // namespace tspp::gostd::unicode

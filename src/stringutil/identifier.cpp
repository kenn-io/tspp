#include "stringutil/identifier.hpp"

#include <algorithm>
#include <span>

#include "stringutil/identifier_parts.hpp"

namespace tspp::stringutil {

namespace {

// Go unicode.Is for a table of {lo, hi, stride} ranges sorted by lo.
bool isInTable(std::span<const UnicodeRange> table, Rune ch) {
  if (ch < 0) {
    return false;
  }
  auto u = static_cast<uint32_t>(ch);
  auto it = std::upper_bound(table.begin(), table.end(), u,
                             [](uint32_t value, const UnicodeRange& range) { return value < range.lo; });
  if (it == table.begin()) {
    return false;
  }
  const UnicodeRange& range = *--it;
  return u <= range.hi && (range.stride == 1 || (u - range.lo) % range.stride == 0);
}

}  // namespace

bool isUnicodeIdentifierStart(Rune ch) { return isInTable(unicodeESNextIdentifierStart, ch); }

bool isUnicodeIdentifierPart(Rune ch) { return isInTable(unicodeESNextIdentifierPart, ch); }

}  // namespace tspp::stringutil

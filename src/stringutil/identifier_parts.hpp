#pragma once

#include <cstdint>
#include <span>

#include "gostd/rune.hpp"

namespace tspp::stringutil {

struct UnicodeRange {
  uint32_t lo;
  uint32_t hi;
  uint32_t stride;
};

// Go unicode.Is for a table of {lo, hi, stride} ranges sorted by lo.
bool isInTable(std::span<const UnicodeRange> table, Rune ch);

// Generated from tsc/internal/stringutil/identifier_parts_generated.go by tools/gen/identifier-parts.ts.
extern const std::span<const UnicodeRange> unicodeESNextIdentifierStart;
extern const std::span<const UnicodeRange> unicodeESNextIdentifierPart;

}  // namespace tspp::stringutil

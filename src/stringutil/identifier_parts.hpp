#pragma once

#include <cstdint>
#include <span>

namespace tspp::stringutil {

struct UnicodeRange {
  uint32_t lo;
  uint32_t hi;
  uint32_t stride;
};

// Generated from tsc/internal/stringutil/identifier_parts_generated.go by tools/gen/identifier-parts.ts.
extern const std::span<const UnicodeRange> unicodeESNextIdentifierStart;
extern const std::span<const UnicodeRange> unicodeESNextIdentifierPart;

}  // namespace tspp::stringutil

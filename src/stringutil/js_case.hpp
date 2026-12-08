#pragma once

// Port of tsc/internal/stringutil/js_case.go: String.prototype.toUpperCase and toLowerCase.

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "gostd/rune.hpp"
#include "stringutil/identifier_parts.hpp"

namespace tspp::stringutil {

std::string toLowerJS(std::string_view str);
std::string toUpperJS(std::string_view str);

enum class SpecialCasingCondition : uint8_t { None, FinalSigma };

struct SpecialCasingMapping {
  Rune rune;
  std::string_view lower;
  std::string_view upper;
  std::string_view conditionalLower;
  SpecialCasingCondition condition;
};

// Generated from tsc/internal/stringutil/js_case_generated.go by tools/gen/js-case.ts. The mappings are sorted by
// rune; Go keeps them in a map.
extern const std::span<const SpecialCasingMapping> specialCasingMappings;
extern const std::span<const UnicodeRange> unicodeCasedRanges;
extern const std::span<const UnicodeRange> unicodeCaseIgnorableRanges;

}  // namespace tspp::stringutil

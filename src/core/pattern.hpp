#pragma once

// Port of tsc/internal/core/pattern.go (the parts ported so far): module name patterns with at most one `*`.

#include <cstdint>
#include <string_view>

namespace tspp::core {

struct Pattern {
  std::string_view text;
  int32_t starIndex = 0;  // -1 for exact match

  bool isValid() const { return starIndex == -1 || starIndex < static_cast<int32_t>(text.size()); }
};

// The zero Pattern (invalid) when the text has more than one `*`.
inline Pattern tryParsePattern(std::string_view pattern) {
  size_t star = pattern.find('*');
  if (star == std::string_view::npos) {
    return Pattern{pattern, -1};
  }
  if (pattern.find('*', star + 1) == std::string_view::npos) {
    return Pattern{pattern, static_cast<int32_t>(star)};
  }
  return Pattern{};
}

}  // namespace tspp::core

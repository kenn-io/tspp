#pragma once

// Port of tsc/internal/core/pattern.go (the parts ported so far): module name patterns with at most one `*`.

#include <cstdint>
#include <string_view>
#include <vector>

namespace tspp::core {

struct Pattern {
  std::string_view text;
  int32_t starIndex = 0;  // -1 for exact match

  bool isValid() const { return starIndex == -1 || starIndex < static_cast<int32_t>(text.size()); }

  bool matches(std::string_view candidate) const {
    if (starIndex == -1) {
      return text == candidate;
    }
    auto star = static_cast<size_t>(starIndex);
    std::string_view prefix = text.substr(0, star);
    std::string_view suffix = text.substr(star + 1);
    return candidate.size() >= star + suffix.size() && candidate.starts_with(prefix) && candidate.ends_with(suffix);
  }

  // Go MatchedText: the text the star matched in candidate, which must match.
  std::string_view matchedText(std::string_view candidate) const {
    if (starIndex == -1) {
      return "";
    }
    auto star = static_cast<size_t>(starIndex);
    return candidate.substr(star, candidate.size() - text.size() + star + 1 - star);
  }
};

// Go FindBestPatternMatch with core.Identity: the matching pattern with the longest prefix before its star.
inline Pattern findBestPatternMatch(const std::vector<Pattern>& values, std::string_view candidate) {
  Pattern bestPattern;
  int32_t longestMatchPrefixLength = -1;
  for (const Pattern& pattern : values) {
    if ((pattern.starIndex == -1 || pattern.starIndex > longestMatchPrefixLength) && pattern.matches(candidate)) {
      bestPattern = pattern;
      longestMatchPrefixLength = pattern.starIndex;
    }
  }
  return bestPattern;
}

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

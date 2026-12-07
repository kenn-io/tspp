#pragma once

// Port of tsc/internal/stringutil/compare.go (the functions ported so far).

#include <string_view>

namespace tspp::stringutil {

using Comparison = int;

bool equateStringCaseInsensitive(std::string_view a, std::string_view b);
bool equateStringCaseSensitive(std::string_view a, std::string_view b);
Comparison compareStringsCaseInsensitive(std::string_view a, std::string_view b);
Comparison compareStringsCaseSensitive(std::string_view a, std::string_view b);

bool hasPrefixAndSuffixWithoutOverlap(std::string_view text, std::string_view prefix, std::string_view suffix,
                                      bool caseSensitive);

}  // namespace tspp::stringutil

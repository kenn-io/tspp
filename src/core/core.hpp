#pragma once

// Port of tsc/internal/core/core.go (the functions ported so far).

#include <string_view>
#include <vector>

#include "core/text.hpp"

namespace tspp::core {

using ECMALineStarts = std::vector<TextPos>;

// Start positions of every line, splitting on the ECMAScript line terminators (LF, CR, CRLF, U+2028, U+2029).
ECMALineStarts computeECMALineStarts(std::string_view text);

}  // namespace tspp::core

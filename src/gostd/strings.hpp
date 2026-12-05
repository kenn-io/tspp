#pragma once

// The parts of Go's strings package that ported code calls.

#include <string>
#include <string_view>

namespace tspp::gostd::strings {

// Go strings.ToValidUTF8: each run of invalid UTF-8 bytes becomes one copy of replacement.
std::string toValidUTF8(std::string_view s, std::string_view replacement);

}  // namespace tspp::gostd::strings

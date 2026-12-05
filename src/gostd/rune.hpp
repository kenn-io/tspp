#pragma once

#include <cstdint>

namespace tspp {

// A Unicode code point, as Go's rune: signed so the scanner's -1 end-of-text sentinel ports unchanged.
using Rune = std::int32_t;

}  // namespace tspp

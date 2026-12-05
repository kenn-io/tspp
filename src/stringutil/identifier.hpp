#pragma once

// Port of tsc/internal/stringutil/identifier.go.

#include "gostd/rune.hpp"

namespace tspp::stringutil {

// Whether ch has the Unicode ID_Start (or Other_ID_Start) property.
bool isUnicodeIdentifierStart(Rune ch);

// Whether ch has the Unicode ID_Continue (or Other_ID_Continue) property, which includes ID_Start.
bool isUnicodeIdentifierPart(Rune ch);

}  // namespace tspp::stringutil

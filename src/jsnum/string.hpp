#pragma once

// Port of tsc/internal/jsnum/string.go.

#include <string_view>

#include "jsnum/jsnum.hpp"

namespace tspp::jsnum {

// JavaScript StringToNumber (the abstract operation behind `+text`).
Number fromString(std::string_view s);

// Whether ToString(ToNumber(name)) == name, i.e. name is the canonical string of a number.
bool isNumericLiteralName(std::string_view name);

}  // namespace tspp::jsnum

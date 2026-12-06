#pragma once

// Port of tsc/internal/core/tristate.go: the Tristate methods, as free functions.

#include "core/tristate.gen.hpp"

namespace tspp::core {

constexpr bool isTrue(Tristate t) { return t == Tristate::True; }
constexpr bool isTrueOrUnknown(Tristate t) { return t == Tristate::True || t == Tristate::Unknown; }
constexpr bool isFalse(Tristate t) { return t == Tristate::False; }
constexpr bool isFalseOrUnknown(Tristate t) { return t == Tristate::False || t == Tristate::Unknown; }
constexpr bool isUnknown(Tristate t) { return t == Tristate::Unknown; }
constexpr Tristate defaultIfUnknown(Tristate t, Tristate value) { return t == Tristate::Unknown ? value : t; }
constexpr Tristate boolToTristate(bool b) { return b ? Tristate::True : Tristate::False; }

}  // namespace tspp::core

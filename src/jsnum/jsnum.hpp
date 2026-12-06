#pragma once

// Port of tsc/internal/jsnum/jsnum.go: a double with JavaScript semantics.
//
// Ported so far: construction, NaN and infinity helpers. The bitwise and arithmetic operations arrive with the
// constant evaluator, their first consumer.

#include <cmath>
#include <limits>
#include <string>

namespace tspp::jsnum {

struct Number {
  double value = 0;

  constexpr Number() = default;
  constexpr Number(double v) : value(v) {}  // NOLINT: Go's Number is a float64 and converts implicitly.

  static Number nan() { return Number(std::numeric_limits<double>::quiet_NaN()); }
  static Number inf(int sign) {
    return Number(sign >= 0 ? std::numeric_limits<double>::infinity() : -std::numeric_limits<double>::infinity());
  }
  bool isNaN() const { return std::isnan(value); }
  bool isInf() const { return std::isinf(value); }

  // JavaScript Number::toString(10). Defined in string.cpp, as in Go.
  std::string toString() const;

  friend constexpr bool operator==(Number a, Number b) { return a.value == b.value; }
};

inline constexpr Number maxSafeInteger = 9007199254740991.0;
inline constexpr Number minSafeInteger = -9007199254740991.0;

}  // namespace tspp::jsnum

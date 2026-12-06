#pragma once

// Port of tsc/internal/jsnum/jsnum.go: a double with JavaScript semantics.

#include <cmath>
#include <cstdint>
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

  int32_t toInt32() const;
  uint32_t toUint32() const;
  uint32_t toShiftCount() const;

  Number signedRightShift(Number y) const;
  Number unsignedRightShift(Number y) const;
  Number leftShift(Number y) const;
  Number bitwiseNot() const;
  Number bitwiseOr(Number y) const;
  Number bitwiseAnd(Number y) const;
  Number bitwiseXor(Number y) const;
  Number floor() const { return Number(std::floor(value)); }
  Number abs() const { return Number(std::abs(value)); }
  Number remainder(Number d) const;
  Number exponentiate(Number exponent) const;

  // JavaScript Number::toString(10). Defined in string.cpp, as in Go.
  std::string toString() const;

  friend constexpr Number operator-(Number a) { return Number(-a.value); }
  friend constexpr Number operator+(Number a, Number b) { return Number(a.value + b.value); }
  friend constexpr Number operator-(Number a, Number b) { return Number(a.value - b.value); }
  friend constexpr Number operator*(Number a, Number b) { return Number(a.value * b.value); }
  friend constexpr Number operator/(Number a, Number b) { return Number(a.value / b.value); }
  friend constexpr bool operator==(Number a, Number b) { return a.value == b.value; }
};

inline constexpr Number maxSafeInteger = 9007199254740991.0;
inline constexpr Number minSafeInteger = -9007199254740991.0;

}  // namespace tspp::jsnum

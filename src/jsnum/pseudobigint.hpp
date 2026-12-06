#pragma once

// Port of tsc/internal/jsnum/pseudobigint.go.

#include <string>
#include <string_view>

namespace tspp::jsnum {

// A JavaScript bigint as a sign and base-10 digits. The zero value is 0.
struct PseudoBigInt {
  bool negative = false;    // true if the value is a non-zero negative number
  std::string base10Value;  // absolute value in base 10, no leading zeros; zero is the empty string

  std::string toString() const;
  int sign() const;
  int compare(const PseudoBigInt& other) const;
  friend bool operator==(const PseudoBigInt&, const PseudoBigInt&) = default;
};

PseudoBigInt newPseudoBigInt(std::string_view value, bool negative);
PseudoBigInt parseValidBigInt(std::string_view text);

// The base-10 digits of a bigint literal's text (with or without the trailing `n`).
std::string parsePseudoBigInt(std::string_view stringValue);

}  // namespace tspp::jsnum

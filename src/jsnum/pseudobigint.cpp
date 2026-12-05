#include "jsnum/pseudobigint.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "core/assert.hpp"

namespace tspp::jsnum {

namespace {

std::string_view trimLeftZeros(std::string_view s) {
  size_t i = s.find_first_not_of('0');
  return i == std::string_view::npos ? std::string_view{} : s.substr(i);
}

// Converts digits in a power-of-two radix (underscores allowed between digits) to base 10.
std::string toBase10(std::string_view digits, uint32_t radix) {
  std::vector<uint32_t> limbs;  // base 1e9, least significant first
  constexpr uint32_t limbBase = 1'000'000'000;
  for (char c : digits) {
    if (c == '_') {
      continue;
    }
    uint32_t d;
    if (c >= '0' && c <= '9') {
      d = static_cast<uint32_t>(c - '0');
    } else if (c >= 'a' && c <= 'z') {
      d = static_cast<uint32_t>(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'Z') {
      d = static_cast<uint32_t>(c - 'A' + 10);
    } else {
      d = radix;
    }
    TSPP_ASSERT(d < radix, "Failed to parse big int");
    uint64_t carry = d;
    for (uint32_t& limb : limbs) {
      uint64_t v = uint64_t{limb} * radix + carry;
      limb = static_cast<uint32_t>(v % limbBase);
      carry = v / limbBase;
    }
    while (carry != 0) {
      limbs.push_back(static_cast<uint32_t>(carry % limbBase));
      carry /= limbBase;
    }
  }
  if (limbs.empty()) {
    return "0";
  }
  std::string out = std::to_string(limbs.back());
  for (size_t i = limbs.size() - 1; i-- > 0;) {
    std::string part = std::to_string(limbs[i]);
    out.append(9 - part.size(), '0');
    out.append(part);
  }
  return out;
}

}  // namespace

PseudoBigInt newPseudoBigInt(std::string_view value, bool negative) {
  value = trimLeftZeros(value);
  return PseudoBigInt{negative && !value.empty(), std::string(value)};
}

std::string PseudoBigInt::toString() const {
  if (base10Value.empty()) {
    return "0";
  }
  return negative ? "-" + base10Value : base10Value;
}

int PseudoBigInt::sign() const {
  if (base10Value.empty()) {
    return 0;
  }
  return negative ? -1 : 1;
}

int PseudoBigInt::compare(const PseudoBigInt& other) const {
  if (int c = (sign() > other.sign()) - (sign() < other.sign()); c != 0) {
    return c;
  }
  int c = (base10Value.size() > other.base10Value.size()) - (base10Value.size() < other.base10Value.size());
  if (c == 0) {
    int cmp = base10Value.compare(other.base10Value);
    c = (cmp > 0) - (cmp < 0);
  }
  return negative ? -c : c;
}

PseudoBigInt parseValidBigInt(std::string_view text) {
  bool negative = text.starts_with('-');
  if (negative) {
    text.remove_prefix(1);
  }
  return newPseudoBigInt(parsePseudoBigInt(text), negative);
}

std::string parsePseudoBigInt(std::string_view stringValue) {
  if (stringValue.ends_with('n')) {
    stringValue.remove_suffix(1);
  }
  char b1 = stringValue.size() > 1 ? stringValue[1] : '\0';
  switch (b1) {
    case 'b':
    case 'B':
      return toBase10(stringValue.substr(2), 2);
    case 'o':
    case 'O':
      return toBase10(stringValue.substr(2), 8);
    case 'x':
    case 'X':
      return toBase10(stringValue.substr(2), 16);
    default: {
      std::string_view trimmed = trimLeftZeros(stringValue);
      return trimmed.empty() ? "0" : std::string(trimmed);
    }
  }
}

}  // namespace tspp::jsnum

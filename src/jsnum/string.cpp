#include "jsnum/string.hpp"

#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "gostd/utf8.hpp"
#include "stringutil/util.hpp"

namespace tspp::jsnum {

namespace {

// ECMA-262 Number::toString(10) from the shortest round-trip digits.
std::string formatFinite(double x) {
  std::array<char, 32> buf{};
  auto [end, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), x, std::chars_format::scientific);
  std::string_view sci(buf.data(), static_cast<size_t>(end - buf.data()));
  // sci is "d[.ddd]e(+|-)XX"
  size_t ePos = sci.find('e');
  std::string digits;
  digits.push_back(sci[0]);
  if (ePos > 1) {
    digits.append(sci.substr(2, ePos - 2));
  }
  int exponent = 0;
  std::from_chars(sci.data() + ePos + 2, sci.data() + sci.size(), exponent);
  if (sci[ePos + 1] == '-') {
    exponent = -exponent;
  }
  auto k = static_cast<int>(digits.size());
  int n = exponent + 1;  // value = 0.digits * 10^n
  std::string out;
  if (k <= n && n <= 21) {
    out = digits;
    out.append(static_cast<size_t>(n - k), '0');
  } else if (0 < n && n <= 21) {
    out = digits.substr(0, static_cast<size_t>(n));
    out.push_back('.');
    out.append(digits.substr(static_cast<size_t>(n)));
  } else if (-6 < n && n <= 0) {
    out = "0.";
    out.append(static_cast<size_t>(-n), '0');
    out.append(digits);
  } else {
    out.push_back(digits[0]);
    if (k > 1) {
      out.push_back('.');
      out.append(digits.substr(1));
    }
    out.push_back('e');
    out.push_back(n - 1 < 0 ? '-' : '+');
    out.append(std::to_string(std::abs(n - 1)));
  }
  return out;
}

bool isStrWhiteSpace(Rune r) {
  // This is different than stringutil::isWhiteSpaceLike.
  switch (r) {
    // LineTerminator
    case '\n':
    case '\r':
    case 0x2028:
    case 0x2029:
    // WhiteSpace
    case '\t':
    case '\v':
    case '\f':
    case 0xFEFF:
      return true;
    default:
      break;
  }
  // WhiteSpace: Unicode category Zs.
  return r == 0x20 || r == 0xA0 || r == 0x1680 || (r >= 0x2000 && r <= 0x200A) || r == 0x202F || r == 0x205F ||
         r == 0x3000;
}

std::string_view trimStrWhiteSpace(std::string_view s) {
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeRuneInString(s);
    if (!isStrWhiteSpace(r)) {
      break;
    }
    s.remove_prefix(static_cast<size_t>(size));
  }
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeLastRuneInString(s);
    if (!isStrWhiteSpace(r)) {
      break;
    }
    s.remove_suffix(static_cast<size_t>(size));
  }
  return s;
}

bool isNumberRune(Rune r) {
  if (stringutil::isDigit(r)) {
    return true;
  }
  if ('a' <= r && r <= 'f') {
    return true;
  }
  if ('A' <= r && r <= 'F') {
    return true;
  }
  switch (r) {
    case '.':
    case '-':
    case '+':
    case 'x':
    case 'X':
    case 'o':
    case 'O':
      return true;
    default:
      return false;
  }
}

template <typename Pred>
bool allBytes(std::string_view s, Pred pred) {
  for (char c : s) {
    if (!pred(static_cast<Rune>(static_cast<unsigned char>(c)))) {
      return false;
    }
  }
  return true;
}

bool isAllDigits(std::string_view s) { return allBytes(s, stringutil::isDigit); }
bool isAllBinaryDigits(std::string_view s) {
  return allBytes(s, [](Rune r) { return r == '0' || r == '1'; });
}
bool isAllOctalDigits(std::string_view s) { return allBytes(s, stringutil::isOctalDigit); }
bool isAllHexDigits(std::string_view s) { return allBytes(s, stringutil::isHexDigit); }

std::string_view trimLeadingZeros(std::string_view s) {
  if (s.starts_with('0')) {
    size_t i = s.find_first_not_of('0');
    if (i == std::string_view::npos) {
      return "0";
    }
    s.remove_prefix(i);
  }
  return s;
}

std::string_view trimTrailingZeros(std::string_view s) {
  if (s.ends_with('0')) {
    size_t i = s.find_last_not_of('0');
    if (i == std::string_view::npos) {
      return "0";
    }
    s = s.substr(0, i + 1);
  }
  return s;
}

int digitValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  return c - 'A' + 10;
}

// Correctly rounded (to nearest, ties to even) conversion of a power-of-two radix integer, like Go's
// big.Int.Float64.
double powerOfTwoDigitsToDouble(std::string_view digits, int bitsPerDigit) {
  std::vector<uint8_t> bits;  // most significant first, without leading zeros
  for (char c : digits) {
    int v = digitValue(c);
    for (int b = bitsPerDigit - 1; b >= 0; --b) {
      uint8_t bit = static_cast<uint8_t>((v >> b) & 1);
      if (bits.empty() && bit == 0) {
        continue;
      }
      bits.push_back(bit);
    }
  }
  if (bits.empty()) {
    return 0;
  }
  constexpr size_t mantissaBits = 53;
  if (bits.size() <= mantissaBits) {
    uint64_t m = 0;
    for (uint8_t bit : bits) {
      m = m << 1 | bit;
    }
    return static_cast<double>(m);
  }
  uint64_t m = 0;
  for (size_t i = 0; i < mantissaBits; ++i) {
    m = m << 1 | bits[i];
  }
  bool roundBit = bits[mantissaBits] != 0;
  bool sticky = false;
  for (size_t i = mantissaBits + 1; i < bits.size(); ++i) {
    sticky = sticky || bits[i] != 0;
  }
  if (roundBit && (sticky || (m & 1) != 0)) {
    m++;
  }
  auto shift = static_cast<int>(bits.size() - mantissaBits);
  return std::ldexp(static_cast<double>(m), shift);
}

// Go strconv.ParseFloat on plain decimal text: correctly rounded, overflow gives infinity, underflow gives zero,
// and text that is not a complete number (such as "1e") gives NaN.
double decimalToDouble(const std::string& s) {
  char* end = nullptr;
  double value = std::strtod(s.c_str(), &end);
  if (s.empty() || end != s.c_str() + s.size()) {
    return std::nan("");
  }
  return value;
}

struct ParsedInt {
  Number value;
  bool ok;
};

// Go strconv.ParseInt(s, base, 64) success check: all digits valid and the value fits in an int64.
bool fitsInt64(std::string_view digits, int base, int64_t& out) {
  int64_t value = 0;
  auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), value, base);
  if (ec != std::errc() || ptr != digits.data() + digits.size() || digits.empty()) {
    return false;
  }
  out = value;
  return true;
}

ParsedInt tryParseInt(std::string_view s) {
  if (s.size() > 2) {
    std::string_view prefix = s.substr(0, 2);
    std::string_view rest = s.substr(2);
    int bitsPerDigit = 0;
    bool valid = true;
    if (prefix == "0b" || prefix == "0B") {
      bitsPerDigit = 1;
      valid = isAllBinaryDigits(rest);
    } else if (prefix == "0o" || prefix == "0O") {
      bitsPerDigit = 3;
      valid = isAllOctalDigits(rest);
    } else if (prefix == "0x" || prefix == "0X") {
      bitsPerDigit = 4;
      valid = isAllHexDigits(rest);
    }
    if (bitsPerDigit != 0) {
      if (!valid) {
        return {Number::nan(), true};
      }
      int64_t i = 0;
      if (fitsInt64(rest, 1 << bitsPerDigit, i)) {
        return {Number(static_cast<double>(i)), true};
      }
      return {Number(powerOfTwoDigitsToDouble(rest, bitsPerDigit)), true};
    }
  }
  // StringToNumber does not parse leading zeros as octal.
  s = trimLeadingZeros(s);
  if (!isAllDigits(s)) {
    return {Number(0), false};
  }
  int64_t i = 0;
  if (fitsInt64(s, 10, i)) {
    return {Number(static_cast<double>(i)), true};
  }
  return {Number(decimalToDouble(std::string(s))), true};
}

struct Cut {
  std::string_view before;
  std::string_view after;
  bool found;
};

Cut cutAny(std::string_view s, std::string_view cutset) {
  size_t i = s.find_first_of(cutset);
  if (i == std::string_view::npos) {
    return {s, {}, false};
  }
  return {s.substr(0, i), s.substr(i + 1), true};
}

double parseFloatString(std::string_view s) {
  std::string_view a;
  std::string_view b;
  std::string_view c;
  bool hasDot = false;
  bool hasExp = false;

  if (size_t dot = s.find('.'); dot != std::string_view::npos) {
    hasDot = true;
    a = s.substr(0, dot);
    Cut cut = cutAny(s.substr(dot + 1), "eE");
    b = cut.before;
    c = cut.after;
    hasExp = cut.found;
  } else {
    Cut cut = cutAny(s, "eE");
    a = cut.before;
    c = cut.after;
    hasExp = cut.found;
  }

  std::string sb;
  sb.reserve(a.size() + b.size() + c.size() + 3);

  if (a.empty()) {
    if (hasDot && b.empty()) {
      return std::nan("");
    }
    if (hasExp && c.empty()) {
      return std::nan("");
    }
    sb.append("0");
  } else {
    a = trimLeadingZeros(a);
    if (!isAllDigits(a)) {
      return std::nan("");
    }
    sb.append(a);
  }

  if (hasDot) {
    sb.append(".");
    if (b.empty()) {
      sb.append("0");
    } else {
      b = trimTrailingZeros(b);
      if (!isAllDigits(b)) {
        return std::nan("");
      }
      sb.append(b);
    }
  }

  if (hasExp) {
    sb.append("e");
    if (c.starts_with('-')) {
      c.remove_prefix(1);
      sb.append("-");
    } else if (c.starts_with('+')) {
      c.remove_prefix(1);
    }
    c = trimLeadingZeros(c);
    if (!isAllDigits(c)) {
      return std::nan("");
    }
    sb.append(c);
  }

  // Go strconv.ParseFloat: correctly rounded, overflow to infinity, underflow to zero.
  return decimalToDouble(sb);
}

}  // namespace

std::string Number::toString() const {
  if (isNaN()) {
    return "NaN";
  }
  if (isInf()) {
    return value < 0 ? "-Infinity" : "Infinity";
  }
  // Fast path: safe integers print as integers.
  if (minSafeInteger.value <= value && value <= maxSafeInteger.value) {
    auto i = static_cast<int64_t>(value);
    if (static_cast<double>(i) == value) {
      return std::to_string(i);
    }
  }
  if (value < 0) {
    return "-" + formatFinite(-value);
  }
  return formatFinite(value);
}

Number fromString(std::string_view s) {
  s = trimStrWhiteSpace(s);

  if (s.empty()) {
    return 0;
  }
  if (s == "Infinity" || s == "+Infinity") {
    return Number::inf(1);
  }
  if (s == "-Infinity") {
    return Number::inf(-1);
  }

  for (std::string_view rest = s; !rest.empty();) {
    auto [r, size] = gostd::utf8::decodeRuneInString(rest);
    if (!isNumberRune(r)) {
      return Number::nan();
    }
    rest.remove_prefix(static_cast<size_t>(size));
  }

  if (ParsedInt parsed = tryParseInt(s); parsed.ok) {
    return parsed.value;
  }

  // Cut this off first so we can ensure -0 is returned as -0.
  bool negative = s.starts_with('-');
  if (negative) {
    s.remove_prefix(1);
  } else if (s.starts_with('+')) {
    s.remove_prefix(1);
  }

  Rune first = gostd::utf8::decodeRuneInString(s).rune;
  if (!stringutil::isDigit(first) && first != '.') {
    return Number::nan();
  }

  double f = parseFloatString(s);
  if (std::isnan(f)) {
    return Number::nan();
  }
  return std::copysign(f, negative ? -1.0 : 1.0);
}

bool isNumericLiteralName(std::string_view name) { return fromString(name).toString() == name; }

}  // namespace tspp::jsnum

#include "jsnum/jsnum.hpp"

#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

namespace tspp::jsnum {
namespace {

bool isNonFinite(double x) {
  constexpr uint64_t kMask = 0x7FF0000000000000ULL;
  return (std::bit_cast<uint64_t>(x) & kMask) == kMask;
}

// Unsigned arbitrary-precision integer in base 2^32 (little-endian limbs), sufficient for exact
// IEEE-754 double exponentiation results up to 1024 bits (at most 32 limbs).
using Limbs = std::vector<uint32_t>;

void normalize(Limbs& a) {
  while (!a.empty() && a.back() == 0) {
    a.pop_back();
  }
}

Limbs mulLimbs(const Limbs& a, const Limbs& b) {
  if (a.empty() || b.empty()) {
    return {};
  }
  Limbs out(a.size() + b.size(), 0);
  for (size_t i = 0; i < a.size(); ++i) {
    uint64_t carry = 0;
    for (size_t j = 0; j < b.size(); ++j) {
      uint64_t cur = static_cast<uint64_t>(a[i]) * static_cast<uint64_t>(b[j]) + out[i + j] + carry;
      out[i + j] = static_cast<uint32_t>(cur);
      carry = cur >> 32;
    }
    out[i + b.size()] += static_cast<uint32_t>(carry);
  }
  normalize(out);
  return out;
}

// Convert non-zero unsigned limbs to IEEE-754 double using round-to-nearest-even.
double limbsToDouble(const Limbs& a) {
  if (a.empty()) {
    return 0.0;
  }
  uint32_t top = a.back();
  int topBit = 31 - std::countl_zero(top);
  int totalBits = static_cast<int>((a.size() - 1) * 32) + topBit + 1;
  if (totalBits > 1024) {
    return std::numeric_limits<double>::infinity();
  }
  auto getBit = [&](int pos) -> uint64_t {
    if (pos < 0) {
      return 0;
    }
    size_t limb = static_cast<size_t>(pos / 32);
    int bit = pos % 32;
    if (limb >= a.size()) {
      return 0;
    }
    return (a[limb] >> bit) & 1U;
  };
  // Extract top 53 bits [totalBits-1 .. totalBits-53].
  uint64_t sig = 0;
  int lowBit = totalBits - 53;
  for (int i = 0; i < 53; ++i) {
    sig = (sig << 1) | getBit(totalBits - 1 - i);
  }
  // Round-to-nearest-even using guard bit (lowBit - 1) and sticky bits (< lowBit - 1).
  if (lowBit > 0) {
    uint64_t guard = getBit(lowBit - 1);
    bool sticky = false;
    for (int p = lowBit - 2; p >= 0; --p) {
      if (getBit(p) != 0) {
        sticky = true;
        break;
      }
    }
    if (guard != 0 && (sticky || (sig & 1ULL) != 0)) {
      ++sig;
      if (sig == (1ULL << 53)) {
        sig >>= 1;
        ++totalBits;
        if (totalBits > 1024) {
          return std::numeric_limits<double>::infinity();
        }
      }
    }
  }
  uint64_t exp = static_cast<uint64_t>((totalBits - 1) + 1023);
  uint64_t bits = (exp << 52) | (sig & ((1ULL << 52) - 1));
  return std::bit_cast<double>(bits);
}

double exactIntPow(int64_t base, uint64_t exp) {
  bool negative = base < 0 && (exp & 1ULL) != 0;
  uint64_t absBase = base < 0 ? (0ULL - static_cast<uint64_t>(base)) : static_cast<uint64_t>(base);
  Limbs b;
  if (absBase != 0) {
    b.push_back(static_cast<uint32_t>(absBase));
    if ((absBase >> 32) != 0) {
      b.push_back(static_cast<uint32_t>(absBase >> 32));
    }
  }
  Limbs acc = {1U};
  while (exp > 0) {
    if ((exp & 1ULL) != 0) {
      acc = mulLimbs(acc, b);
    }
    exp >>= 1;
    if (exp > 0) {
      b = mulLimbs(b, b);
    }
  }
  double mag = limbsToDouble(acc);
  return negative ? -mag : mag;
}

}  // namespace

uint32_t Number::toUint32() const { return static_cast<uint32_t>(toInt32()); }

int32_t Number::toInt32() const {
  double x = value;
  if (x >= -2147483648.0 && x <= 2147483647.0) {
    int32_t smi = static_cast<int32_t>(x);
    if (static_cast<double>(smi) == x) {
      return smi;
    }
  }
  if (isNonFinite(x) || x == 0.0) {
    return 0;
  }
  x = std::trunc(x);
  x = std::fmod(x, 4294967296.0);
  int64_t i64 = static_cast<int64_t>(x);
  return static_cast<int32_t>(static_cast<uint32_t>(i64));
}

uint32_t Number::toShiftCount() const { return toUint32() & 31U; }

Number Number::signedRightShift(Number y) const { return Number(static_cast<double>(toInt32() >> y.toShiftCount())); }

Number Number::unsignedRightShift(Number y) const {
  return Number(static_cast<double>(toUint32() >> y.toShiftCount()));
}

Number Number::leftShift(Number y) const {
  uint32_t shifted = toUint32() << y.toShiftCount();
  return Number(static_cast<double>(static_cast<int32_t>(shifted)));
}

Number Number::bitwiseNot() const { return Number(static_cast<double>(static_cast<int32_t>(~toUint32()))); }

Number Number::bitwiseOr(Number y) const {
  return Number(static_cast<double>(static_cast<int32_t>(toUint32() | y.toUint32())));
}

Number Number::bitwiseAnd(Number y) const {
  return Number(static_cast<double>(static_cast<int32_t>(toUint32() & y.toUint32())));
}

Number Number::bitwiseXor(Number y) const {
  return Number(static_cast<double>(static_cast<int32_t>(toUint32() ^ y.toUint32())));
}

Number Number::remainder(Number d) const {
  if (isNaN() || d.isNaN() || isInf() || d.value == 0.0) {
    return nan();
  }
  if (d.isInf() || value == 0.0) {
    return *this;
  }
  return Number(std::fmod(value, d.value));
}

Number Number::exponentiate(Number exponent) const {
  if ((value == 1.0 || value == -1.0) && exponent.isInf()) {
    return nan();
  }
  if (value == 1.0 && exponent.isNaN()) {
    return nan();
  }
  double b = value;
  double e = exponent.value;
  constexpr double kMinInt64 = -9223372036854775808.0;
  constexpr double kPow2_63 = 9223372036854775808.0;
  if (b >= kMinInt64 && b < kPow2_63 && b == std::trunc(b) && e >= 0.0 && e < kPow2_63 && e == std::trunc(e) &&
      !std::isinf(e)) {
    double magnitude = e * std::log2(std::abs(b));
    if (magnitude > 53.0 && magnitude <= std::log2(std::numeric_limits<double>::max())) {
      return Number(exactIntPow(static_cast<int64_t>(b), static_cast<uint64_t>(e)));
    }
  }
  return Number(std::pow(b, e));
}

}  // namespace tspp::jsnum

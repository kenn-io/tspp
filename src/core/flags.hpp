#pragma once

// Bit-flag support for `enum class` types ported from Go flag constants.
//
//   enum class TokenFlags : uint32_t { None = 0, PrecedingLineBreak = 1 << 0, ... };
//   TSPP_BITMASK(TokenFlags)
//
// Go `x&F != 0` is hasFlag(x, F); `x&F == F` is hasAllFlags(x, F); `x &^ F` is x & ~F.

#include <type_traits>

#define TSPP_BITMASK(E)                                                                                              \
  [[maybe_unused]] constexpr E operator|(E a, E b) {                                                                 \
    return static_cast<E>(static_cast<std::underlying_type_t<E>>(a) | static_cast<std::underlying_type_t<E>>(b));    \
  }                                                                                                                  \
  [[maybe_unused]] constexpr E operator&(E a, E b) {                                                                 \
    return static_cast<E>(static_cast<std::underlying_type_t<E>>(a) & static_cast<std::underlying_type_t<E>>(b));    \
  }                                                                                                                  \
  [[maybe_unused]] constexpr E operator^(E a, E b) {                                                                 \
    return static_cast<E>(static_cast<std::underlying_type_t<E>>(a) ^ static_cast<std::underlying_type_t<E>>(b));    \
  }                                                                                                                  \
  [[maybe_unused]] constexpr E operator~(E a) { return static_cast<E>(~static_cast<std::underlying_type_t<E>>(a)); } \
  [[maybe_unused]] constexpr E& operator|=(E& a, E b) { return a = a | b; }                                          \
  [[maybe_unused]] constexpr E& operator&=(E& a, E b) { return a = a & b; }                                          \
  [[maybe_unused]] constexpr E& operator^=(E& a, E b) { return a = a ^ b; }

namespace tspp::core {

template <typename E>
  requires std::is_enum_v<E>
constexpr bool hasFlag(E value, E flag) {
  return (static_cast<std::underlying_type_t<E>>(value) & static_cast<std::underlying_type_t<E>>(flag)) != 0;
}

template <typename E>
  requires std::is_enum_v<E>
constexpr bool hasAllFlags(E value, E flags) {
  return (static_cast<std::underlying_type_t<E>>(value) & static_cast<std::underlying_type_t<E>>(flags)) ==
         static_cast<std::underlying_type_t<E>>(flags);
}

}  // namespace tspp::core

#include <atomic>

namespace tspp::core {

// A flag word that tasks on several threads may set at once, such as a symbol's reference marks. Reads and writes
// are relaxed atomics; setting bits is an atomic OR. It orders nothing else.
template <class E>
class RelaxedFlags {
  using U = std::underlying_type_t<E>;

 public:
  constexpr RelaxedFlags() : v_(U{}) {}
  constexpr explicit RelaxedFlags(E v) : v_(static_cast<U>(v)) {}
  RelaxedFlags(const RelaxedFlags& o) : v_(o.v_.load(std::memory_order_relaxed)) {}
  RelaxedFlags& operator=(const RelaxedFlags& o) {
    v_.store(o.v_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    return *this;
  }
  operator E() const { return static_cast<E>(v_.load(std::memory_order_relaxed)); }  // NOLINT
  RelaxedFlags& operator|=(E v) {
    v_.fetch_or(static_cast<U>(v), std::memory_order_relaxed);
    return *this;
  }

 private:
  std::atomic<U> v_;
};

template <class E>
bool hasFlag(const RelaxedFlags<E>& value, E flag) {
  return hasFlag(static_cast<E>(value), flag);
}

}  // namespace tspp::core

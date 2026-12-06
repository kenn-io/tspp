#pragma once

// Port of tsc/internal/core/version.go: the TypeScript version tspp ports, from cmake/Pin.cmake.

#include <string_view>

namespace tspp::core {

inline constexpr std::string_view versionString = TSPP_TS_VERSION;

constexpr std::string_view version() { return versionString; }

// The version up to its second '.', e.g. "7.1" for "7.1.1-rc".
constexpr std::string_view versionMajorMinor() {
  size_t first = versionString.find('.');
  size_t second = versionString.find('.', first + 1);
  return versionString.substr(0, second);
}

}  // namespace tspp::core

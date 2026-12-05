#pragma once

// Port of tsc/internal/diagnostics/diagnostics.go (messages and formatting; localization is out of scope).

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace tspp::diagnostics {

enum class Category : int32_t {
  Warning,
  Error,
  Suggestion,
  Message,
};

std::string_view categoryName(Category category);

// A diagnostic message template. Messages are compared by identity, as Go compares *Message pointers.
struct Message {
  int32_t code;
  Category category;
  std::string_view key;
  std::string_view text;
  bool reportsUnnecessary;
  bool elidedInCompatibilityPyramid;
  bool reportsDeprecated;
};

// Replaces each {N} in text with args[N]. Invalid UTF-8 in an argument becomes U+FFFD, as in Go.
std::string format(std::string_view text, std::span<const std::string> args);

}  // namespace tspp::diagnostics

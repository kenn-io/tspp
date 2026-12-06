#pragma once

// The parts of Go's strings package that ported code calls.

#include <string>
#include <string_view>
#include <vector>

#include "gostd/utf8.hpp"

namespace tspp::gostd::strings {

// Go strings.ToValidUTF8: each run of invalid UTF-8 bytes becomes one copy of replacement.
std::string toValidUTF8(std::string_view s, std::string_view replacement);

// Go strings.EqualFold: equal under simple Unicode case folding.
bool equalFold(std::string_view s, std::string_view t);

// Go strings.ToLower: unicode.ToLower on every rune; invalid UTF-8 bytes become U+FFFD, as strings.Map does.
std::string toLower(std::string_view s);

// Go strings.TrimSpace: without leading and trailing white space (unicode.IsSpace).
std::string_view trimSpace(std::string_view s);

// Go strings.Split with a non-empty separator.
std::vector<std::string_view> split(std::string_view s, std::string_view sep);

// Go strings.Map: mapping applied to every rune, dropping runes it maps to a negative value. Invalid UTF-8 bytes
// reach mapping as U+FFFD and are written as such.
template <class F>
std::string map(F&& mapping, std::string_view s) {
  std::string out;
  out.reserve(s.size());
  while (!s.empty()) {
    auto [r, size] = utf8::decodeRuneInString(s);
    s.remove_prefix(static_cast<size_t>(size));
    Rune mapped = mapping(r);
    if (mapped >= 0) {
      utf8::appendRune(out, mapped);
    }
  }
  return out;
}

}  // namespace tspp::gostd::strings

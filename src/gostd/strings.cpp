#include "gostd/strings.hpp"

#include "gostd/utf8.hpp"

namespace tspp::gostd::strings {

std::string toValidUTF8(std::string_view s, std::string_view replacement) {
  std::string out;
  out.reserve(s.size());
  bool invalid = false;  // previous byte was part of an invalid run
  while (!s.empty()) {
    auto c = static_cast<unsigned char>(s[0]);
    if (c < utf8::runeSelf) {
      out.push_back(static_cast<char>(c));
      s.remove_prefix(1);
      invalid = false;
      continue;
    }
    auto [r, size] = utf8::decodeRuneInString(s);
    if (r == utf8::runeError && size == 1) {
      if (!invalid) {
        out.append(replacement);
        invalid = true;
      }
    } else {
      out.append(s.substr(0, static_cast<size_t>(size)));
      invalid = false;
    }
    s.remove_prefix(static_cast<size_t>(size));
  }
  return out;
}

}  // namespace tspp::gostd::strings

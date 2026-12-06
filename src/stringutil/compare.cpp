// Port of tsc/internal/stringutil/compare.go (the functions ported so far).

#include "stringutil/compare.hpp"

#include "gostd/strings.hpp"
#include "gostd/unicode.hpp"
#include "gostd/utf8.hpp"

namespace tspp::stringutil {

bool equateStringCaseInsensitive(std::string_view a, std::string_view b) { return gostd::strings::equalFold(a, b); }

bool equateStringCaseSensitive(std::string_view a, std::string_view b) { return a == b; }

Comparison compareStringsCaseInsensitive(std::string_view a, std::string_view b) {
  if (a == b) {
    return 0;
  }
  for (;;) {
    auto [ca, sa] = gostd::utf8::decodeRuneInString(a);
    auto [cb, sb] = gostd::utf8::decodeRuneInString(b);
    if (sa == 0) {
      if (sb == 0) {
        return 0;
      }
      return -1;
    }
    if (sb == 0) {
      return 1;
    }
    Rune lca = gostd::unicode::toLower(ca);
    Rune lcb = gostd::unicode::toLower(cb);
    if (lca != lcb) {
      return lca < lcb ? -1 : 1;
    }
    a.remove_prefix(static_cast<size_t>(sa));
    b.remove_prefix(static_cast<size_t>(sb));
  }
}

Comparison compareStringsCaseSensitive(std::string_view a, std::string_view b) {
  int c = a.compare(b);
  return c < 0 ? -1 : (c > 0 ? 1 : 0);
}

}  // namespace tspp::stringutil

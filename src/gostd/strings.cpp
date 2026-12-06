#include "gostd/strings.hpp"

#include <utility>

#include "gostd/unicode.hpp"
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

bool equalFold(std::string_view s, std::string_view t) {
  while (!s.empty() && !t.empty()) {
    auto [sr, sSize] = utf8::decodeRuneInString(s);
    auto [tr, tSize] = utf8::decodeRuneInString(t);
    s.remove_prefix(static_cast<size_t>(sSize));
    t.remove_prefix(static_cast<size_t>(tSize));
    if (tr == sr) {
      continue;
    }
    // Make sr < tr to simplify what follows.
    if (tr < sr) {
      std::swap(tr, sr);
    }
    // Fast check for ASCII.
    if (tr < utf8::runeSelf) {
      if ('A' <= sr && sr <= 'Z' && tr == sr + 'a' - 'A') {
        continue;
      }
      return false;
    }
    // General case: SimpleFold(x) returns the next equivalent rune > x or wraps around to smaller values.
    Rune r = unicode::simpleFold(sr);
    while (r != sr && r < tr) {
      r = unicode::simpleFold(r);
    }
    if (r == tr) {
      continue;
    }
    return false;
  }
  // One string is empty. Are both?
  return s.size() == t.size();
}

std::string toLower(std::string_view s) {
  bool isASCII = true;
  for (char ch : s) {
    if (static_cast<unsigned char>(ch) >= utf8::runeSelf) {
      isASCII = false;
      break;
    }
  }
  std::string out;
  out.reserve(s.size());
  if (isASCII) {
    for (char ch : s) {
      out.push_back(ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch);
    }
    return out;
  }
  while (!s.empty()) {
    auto [r, size] = utf8::decodeRuneInString(s);
    s.remove_prefix(static_cast<size_t>(size));
    utf8::appendRune(out, unicode::toLower(r));
  }
  return out;
}

std::string_view trimSpace(std::string_view s) {
  while (!s.empty()) {
    auto [r, size] = utf8::decodeRuneInString(s);
    if (!unicode::isSpace(r)) {
      break;
    }
    s.remove_prefix(static_cast<size_t>(size));
  }
  while (!s.empty()) {
    auto [r, size] = utf8::decodeLastRuneInString(s);
    if (!unicode::isSpace(r)) {
      break;
    }
    s.remove_suffix(static_cast<size_t>(size));
  }
  return s;
}

std::vector<std::string_view> split(std::string_view s, std::string_view sep) {
  std::vector<std::string_view> result;
  for (;;) {
    size_t i = s.find(sep);
    if (i == std::string_view::npos) {
      result.push_back(s);
      return result;
    }
    result.push_back(s.substr(0, i));
    s.remove_prefix(i + sep.size());
  }
}

}  // namespace tspp::gostd::strings

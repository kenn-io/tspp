#include "scanner/utilities.hpp"

#include "core/core.hpp"
#include "gostd/utf8.hpp"
#include "scanner/scanner.hpp"
#include "stringutil/util.hpp"

namespace tspp::scanner {

namespace {

std::string_view trimLeftWhiteSpaceLike(std::string_view s) {
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeRuneInString(s);
    if (!stringutil::isWhiteSpaceLike(r)) {
      break;
    }
    s.remove_prefix(static_cast<size_t>(size));
  }
  return s;
}

std::string_view trimRightLineBreaks(std::string_view s) {
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeLastRuneInString(s);
    if (!stringutil::isLineBreak(r)) {
      break;
    }
    s.remove_suffix(static_cast<size_t>(size));
  }
  return s;
}

}  // namespace

std::string normalizeJSDocTypeSourceText(std::string_view text) {
  core::ECMALineStarts lineStarts = core::computeECMALineStarts(text);
  if (lineStarts.size() == 1) {
    return std::string(stripLeadingJSDocComment(text));
  }
  std::string result;
  result.reserve(text.size());
  for (size_t i = 0; i < lineStarts.size(); ++i) {
    if (i > 0) {
      result.push_back('\n');
    }
    size_t lineEnd = i + 1 < lineStarts.size() ? static_cast<size_t>(lineStarts[i + 1]) : text.size();
    auto lineStart = static_cast<size_t>(lineStarts[i]);
    std::string_view line = trimRightLineBreaks(text.substr(lineStart, lineEnd - lineStart));
    result.append(stripLeadingJSDocComment(line));
  }
  return result;
}

std::string_view stripLeadingJSDocComment(std::string_view line) {
  line = trimLeftWhiteSpaceLike(line);
  if (!line.empty() && line[0] == '*') {
    line.remove_prefix(1);
  }
  return trimLeftWhiteSpaceLike(line);
}

bool isIdentifierText(std::string_view name, core::LanguageVariant languageVariant) {
  auto [first, size] = gostd::utf8::decodeRuneInString(name);
  if (!isIdentifierStart(first)) {
    return false;
  }
  for (auto i = static_cast<size_t>(size); i < name.size();) {
    auto [c, n] = gostd::utf8::decodeRuneInString(name.substr(i));
    if (!isIdentifierPartEx(c, languageVariant)) {
      return false;
    }
    i += static_cast<size_t>(n);
  }
  return true;
}

bool isIntrinsicJsxName(std::string_view name) {
  return !name.empty() && ((name[0] >= 'a' && name[0] <= 'z') || name.find('-') != std::string_view::npos);
}

}  // namespace tspp::scanner

#include "core/core.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "core/assert.hpp"
#include "gostd/utf8.hpp"
#include "stringutil/util.hpp"

namespace tspp::core {

void fatal(std::string_view message, std::source_location where) {
  std::fprintf(stderr, "tspp: fatal: %.*s\n  at %s:%u (%s)\n", static_cast<int>(message.size()), message.data(),
               where.file_name(), static_cast<unsigned>(where.line()), where.function_name());
  std::abort();
}

ECMALineStarts computeECMALineStarts(std::string_view text) {
  ECMALineStarts result;
  result.reserve(static_cast<size_t>(std::count(text.begin(), text.end(), '\n')) + 1);
  auto textLen = static_cast<TextPos>(text.size());
  TextPos pos = 0;
  TextPos lineStart = 0;
  while (pos < textLen) {
    auto b = static_cast<unsigned char>(text[static_cast<size_t>(pos)]);
    if (b < gostd::utf8::runeSelf) {
      pos++;
      switch (b) {
        case '\r':
          if (pos < textLen && text[static_cast<size_t>(pos)] == '\n') {
            pos++;
          }
          [[fallthrough]];
        case '\n':
          result.push_back(lineStart);
          lineStart = pos;
          break;
        default:
          break;
      }
    } else {
      auto [ch, size] = gostd::utf8::decodeRuneInString(text.substr(static_cast<size_t>(pos)));
      pos += size;
      if (stringutil::isLineBreak(ch)) {
        result.push_back(lineStart);
        lineStart = pos;
      }
    }
  }
  result.push_back(lineStart);
  return result;
}

}  // namespace tspp::core

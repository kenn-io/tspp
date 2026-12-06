#include "core/core.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "core/assert.hpp"
#include "gostd/strings.hpp"
#include "gostd/unicode.hpp"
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

std::vector<Rune> runesOf(std::string_view s) {
  std::vector<Rune> runes;
  runes.reserve(s.size());
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeRuneInString(s);
    runes.push_back(r);
    s.remove_prefix(static_cast<size_t>(size));
  }
  return runes;
}

bool spellingCandidateAllowed(std::string_view name, size_t nameRuneCount, std::string_view candidateName) {
  auto runeCount = static_cast<int64_t>(nameRuneCount);
  int64_t maximumLengthDifference = std::max<int64_t>(2, static_cast<int64_t>(static_cast<double>(runeCount) * 0.34));
  // Go compares the candidate's byte length with the name's rune count.
  auto candidateLength = static_cast<int64_t>(candidateName.size());
  int64_t maxLen = std::max(candidateLength, runeCount);
  int64_t minLen = std::min(candidateLength, runeCount);
  if (candidateName.empty() || maxLen - minLen > maximumLengthDifference) {
    return false;
  }
  if (candidateName == name) {
    return false;
  }
  // Only consider candidates less than 3 characters long when they differ by case.
  // Otherwise, don't bother, since a user would usually notice differences of a 2-character name.
  if (candidateName.size() < 3 && !gostd::strings::equalFold(candidateName, name)) {
    return false;
  }
  return true;
}

int32_t utf16Len(std::string_view s) {
  int32_t n = 0;
  while (!s.empty()) {
    if (static_cast<unsigned char>(s[0]) < 0x80) {
      n++;
      s.remove_prefix(1);
      continue;
    }
    auto [r, size] = gostd::utf8::decodeRuneInString(s);
    n += r >= 0x10000 ? 2 : 1;
    s.remove_prefix(static_cast<size_t>(size));
  }
  return n;
}

ScriptKind getScriptKindFromFileName(std::string_view fileName) {
  // Go fileName.AnyExtension(nil, CaseSensitive): the base name's text from its last dot.
  std::string_view base = fileName.substr(fileName.rfind('/') == std::string_view::npos ? 0 : fileName.rfind('/') + 1);
  size_t dot = base.rfind('.');
  if (dot != std::string_view::npos) {
    std::string extension(base.substr(dot));
    for (char& c : extension) {
      if (c >= 'A' && c <= 'Z') {
        c = static_cast<char>(c - 'A' + 'a');
      }
    }
    if (extension == ".js" || extension == ".cjs" || extension == ".mjs") {
      return ScriptKind::JS;
    }
    if (extension == ".jsx") {
      return ScriptKind::JSX;
    }
    if (extension == ".ts" || extension == ".cts" || extension == ".mts") {
      return ScriptKind::TS;
    }
    if (extension == ".tsx") {
      return ScriptKind::TSX;
    }
    if (extension == ".json") {
      return ScriptKind::JSON;
    }
  }
  return ScriptKind::Unknown;
}

ScriptKind ensureScriptKindFromFileName(std::string_view fileName) {
  if (ScriptKind kind = getScriptKindFromFileName(fileName); kind != ScriptKind::Unknown) {
    return kind;
  }
  return ScriptKind::TS;
}

double levenshteinWithMax(const std::vector<Rune>& s1, const std::vector<Rune>& s2, double maxValue) {
  size_t bufferSize = s2.size() + 1;
  std::vector<double> previous(bufferSize);
  std::vector<double> current(bufferSize);
  double big = maxValue + 0.01;
  for (size_t i = 0; i < previous.size(); ++i) {
    previous[i] = static_cast<double>(i);
  }
  auto s2Len = static_cast<int64_t>(s2.size());
  for (size_t i = 1; i <= s1.size(); ++i) {
    Rune c1 = s1[i - 1];
    auto di = static_cast<double>(i);
    int64_t minJ = std::max<int64_t>(static_cast<int64_t>(std::ceil(di - maxValue)), 1);
    int64_t maxJ = std::min<int64_t>(static_cast<int64_t>(std::floor(maxValue + di)), s2Len);
    double colMin = di;
    current[0] = colMin;
    for (int64_t j = 1; j < minJ; ++j) {
      current[static_cast<size_t>(j)] = big;
    }
    for (int64_t j = minJ; j <= maxJ; ++j) {
      auto uj = static_cast<size_t>(j);
      double substitutionDistance;
      double dist;
      if (gostd::unicode::toLower(s1[i - 1]) == gostd::unicode::toLower(s2[uj - 1])) {
        substitutionDistance = previous[uj - 1] + 0.1;
      } else {
        substitutionDistance = previous[uj - 1] + 2;
      }
      if (c1 == s2[uj - 1]) {
        dist = previous[uj - 1];
      } else {
        dist = std::min(previous[uj] + 1, std::min(current[uj - 1] + 1, substitutionDistance));
      }
      current[uj] = dist;
      colMin = std::min(colMin, dist);
    }
    for (int64_t j = maxJ + 1; j <= s2Len; ++j) {
      current[static_cast<size_t>(j)] = big;
    }
    if (colMin > maxValue) {
      // Give up -- everything in this column is > max and it can't get better in future columns.
      return -1;
    }
    std::swap(previous, current);
  }
  double res = previous[s2.size()];
  if (res > maxValue) {
    return -1;
  }
  return res;
}

}  // namespace tspp::core

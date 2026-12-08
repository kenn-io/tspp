#include "stringutil/js_case.hpp"

#include <algorithm>
#include <optional>

#include "gostd/utf8.hpp"
#include "stringutil/util.hpp"

namespace tspp::stringutil {

namespace {

std::optional<std::string> toLowerASCII(std::string_view str);
std::optional<std::string> toUpperASCII(std::string_view str);
bool isFinalSigmaContext(bool casedBefore, std::string_view str, size_t afterOffset);
bool isSigmaCased(Rune r);
bool isUnicodeCaseIgnorable(Rune r);

// Go's map lookup in specialCasingMappings.
const SpecialCasingMapping* findSpecialCasing(Rune r) {
  auto it = std::lower_bound(specialCasingMappings.begin(), specialCasingMappings.end(), r,
                             [](const SpecialCasingMapping& m, Rune value) { return m.rune < value; });
  return it != specialCasingMappings.end() && it->rune == r ? &*it : nullptr;
}

}  // namespace

std::string toLowerJS(std::string_view str) {
  if (auto ascii = toLowerASCII(str)) {
    return *std::move(ascii);
  }
  std::string builder;
  builder.reserve(str.size());
  // casedBefore tracks whether the most recent non-Case_Ignorable code point is cased, the backward half of the
  // Final_Sigma context, so the loop never scans backwards.
  bool casedBefore = false;
  for (size_t i = 0; i < str.size();) {
    auto [r, size] = decodeJSStringRune(str.substr(i));
    i += static_cast<size_t>(size);
    if (isSurrogate(r)) {
      // A lone surrogate has no case mapping; it is preserved, as String.prototype.toLowerCase does.
      encodeJSStringRune(builder, r);
    } else if (const SpecialCasingMapping* mapping = findSpecialCasing(r)) {
      if (mapping->condition == SpecialCasingCondition::FinalSigma && isFinalSigmaContext(casedBefore, str, i)) {
        builder += mapping->conditionalLower;
      } else {
        builder += mapping->lower;
      }
    } else {
      gostd::utf8::appendRune(builder, r);
    }
    if (!isUnicodeCaseIgnorable(r)) {
      casedBefore = isSigmaCased(r);
    }
  }
  return builder;
}

std::string toUpperJS(std::string_view str) {
  if (auto ascii = toUpperASCII(str)) {
    return *std::move(ascii);
  }
  std::string builder;
  builder.reserve(str.size());
  for (size_t i = 0; i < str.size();) {
    auto [r, size] = decodeJSStringRune(str.substr(i));
    if (isSurrogate(r)) {
      // A lone surrogate has no case mapping; its bytes are copied, as String.prototype.toUpperCase preserves it.
      builder += str.substr(i, static_cast<size_t>(size));
    } else if (const SpecialCasingMapping* mapping = findSpecialCasing(r)) {
      builder += mapping->upper;
    } else {
      gostd::utf8::appendRune(builder, r);
    }
    i += static_cast<size_t>(size);
  }
  return builder;
}

namespace {

std::optional<std::string> toLowerASCII(std::string_view str) {
  bool needsMapping = false;
  for (char c : str) {
    auto ch = static_cast<unsigned char>(c);
    if (ch >= gostd::utf8::runeSelf) {
      return std::nullopt;
    }
    needsMapping = needsMapping || ('A' <= ch && ch <= 'Z');
  }
  std::string buf(str);
  if (needsMapping) {
    for (char& ch : buf) {
      if ('A' <= ch && ch <= 'Z') {
        ch = static_cast<char>(ch + ('a' - 'A'));
      }
    }
  }
  return buf;
}

std::optional<std::string> toUpperASCII(std::string_view str) {
  bool needsMapping = false;
  for (char c : str) {
    auto ch = static_cast<unsigned char>(c);
    if (ch >= gostd::utf8::runeSelf) {
      return std::nullopt;
    }
    needsMapping = needsMapping || ('a' <= ch && ch <= 'z');
  }
  std::string buf(str);
  if (needsMapping) {
    for (char& ch : buf) {
      if ('a' <= ch && ch <= 'z') {
        ch = static_cast<char>(ch - ('a' - 'A'));
      }
    }
  }
  return buf;
}

bool hasSigmaCasedAfter(std::string_view str, size_t start);

// Whether a sigma is in Final_Sigma context (Unicode Table 3-17): preceded by a cased code point and not followed by
// one, skipping Case_Ignorable code points. casedBefore carries the backward half; afterOffset is the byte offset
// just past the sigma.
bool isFinalSigmaContext(bool casedBefore, std::string_view str, size_t afterOffset) {
  return casedBefore && !hasSigmaCasedAfter(str, afterOffset);
}

bool hasSigmaCasedAfter(std::string_view str, size_t start) {
  for (size_t i = start; i < str.size();) {
    auto [r, size] = decodeJSStringRune(str.substr(i));
    i += static_cast<size_t>(size);
    if (isUnicodeCaseIgnorable(r)) {
      continue;
    }
    return isSigmaCased(r);
  }
  return false;
}

bool isSigmaCased(Rune r) { return isInTable(unicodeCasedRanges, r); }

bool isUnicodeCaseIgnorable(Rune r) { return isInTable(unicodeCaseIgnorableRanges, r); }

}  // namespace

}  // namespace tspp::stringutil

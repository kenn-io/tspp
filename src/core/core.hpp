#pragma once

// Port of tsc/internal/core/core.go (the functions ported so far).

#include <cmath>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/scriptkind.gen.hpp"
#include "core/text.hpp"
#include "gostd/rune.hpp"

namespace tspp::core {

using ECMALineStarts = std::vector<TextPos>;

// Start positions of every line, splitting on the ECMAScript line terminators (LF, CR, CRLF, U+2028, U+2029).
ECMALineStarts computeECMALineStarts(std::string_view text);

// Go levenshteinWithMax: the case-aware edit distance between s1 and s2 (a case-only substitution costs 0.1), or
// -1 if it exceeds maxValue.
// Go UTF16Len: the UTF-16 length of s, counting each invalid byte as one code unit (Go's RuneError).
int32_t utf16Len(std::string_view s);

// Go GetScriptKindFromFileName and EnsureScriptKindFromFileName, on a normalized file name.
ScriptKind getScriptKindFromFileName(std::string_view fileName);
ScriptKind ensureScriptKindFromFileName(std::string_view fileName);

double levenshteinWithMax(const std::vector<Rune>& s1, const std::vector<Rune>& s2, double maxValue);

// Go core.Same: whether two slices are the same slice (equal length and, when non-empty, the same first element).
template <class T>
bool same(std::span<T> s1, std::span<T> s2) {
  if (s1.size() == s2.size()) {
    return s1.empty() || s1.data() == s2.data();
  }
  return false;
}

// Go []rune(s).
std::vector<Rune> runesOf(std::string_view s);

// Whether candidate is close enough to name to suggest, and if so its distance; see getSpellingSuggestion.
bool spellingCandidateAllowed(std::string_view name, size_t nameRuneCount, std::string_view candidateName);

// Go GetSpellingSuggestion: the candidate whose name is closest to name, ties broken by compare. Returns a
// default-constructed T if nothing is close enough.
template <typename Range, typename GetName, typename Compare>
auto getSpellingSuggestion(std::string_view name, const Range& candidates, GetName getName, Compare compare) {
  using T = std::decay_t<decltype(*std::begin(candidates))>;
  std::vector<Rune> runeName = runesOf(name);
  auto runeCount = static_cast<double>(runeName.size());
  double bestDistance = std::floor(runeCount * 0.4) + 0.9;  // If the best result is worse than this, don't bother.
  T bestCandidate{};
  bool hasBest = false;
  for (const auto& candidate : candidates) {
    std::string_view candidateName = getName(candidate);
    if (!spellingCandidateAllowed(name, runeName.size(), candidateName)) {
      continue;
    }
    double distance = levenshteinWithMax(runeName, runesOf(candidateName), bestDistance);
    if (distance < 0) {
      continue;
    }
    if (distance < bestDistance) {
      bestDistance = distance;
      bestCandidate = candidate;
      hasBest = true;
    } else if (!hasBest || compare(candidate, bestCandidate) < 0) {
      bestCandidate = candidate;
      hasBest = true;
    }
  }
  return bestCandidate;
}

template <typename Range>
std::string getSpellingSuggestionForStrings(std::string_view name, const Range& candidates) {
  return std::string(getSpellingSuggestion(
      name, candidates, [](const auto& s) { return std::string_view(s); },
      [](const auto& a, const auto& b) { return std::string_view(a).compare(std::string_view(b)); }));
}

}  // namespace tspp::core

// Port of tsc/internal/semver/version_range.go (without String). Go's regular expressions are spelled with explicit
// ASCII classes, since RE2's \d and \s are ASCII-only.

#include <regex>

#include "gostd/unicode.hpp"
#include "gostd/utf8.hpp"
#include "semver/semver.hpp"

namespace tspp::semver {

namespace {

constexpr std::string_view whitespaceClass = "\t\n\f\r ";

const std::regex& partialRegExp() {
  static const std::regex re(
      R"(^([x*0]|[1-9][0-9]*)(?:\.([x*0]|[1-9][0-9]*)(?:\.([x*0]|[1-9][0-9]*)(?:-([a-z0-9-.]+))?(?:\+([a-z0-9-.]+))?)?)?$)",
      std::regex::icase);
  return re;
}

const std::regex& hyphenRegExp() {
  static const std::regex re(R"(^[\t\n\f\r ]*([a-z0-9-+.*]+)[\t\n\f\r ]+-[\t\n\f\r ]+([a-z0-9-+.*]+)[\t\n\f\r ]*$)",
                             std::regex::icase);
  return re;
}

const std::regex& rangeRegExp() {
  static const std::regex re(R"(^([~^<>=]|<=|>=)?[\t\n\f\r ]*([a-z0-9-+.*]+)$)", std::regex::icase);
  return re;
}

// Go strings.TrimSpace (unicode.IsSpace).
std::string_view trimSpace(std::string_view s) {
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeRuneInString(s);
    if (!gostd::unicode::isSpace(r)) {
      break;
    }
    s.remove_prefix(static_cast<size_t>(size));
  }
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeLastRuneInString(s);
    if (!gostd::unicode::isSpace(r)) {
      break;
    }
    s.remove_suffix(static_cast<size_t>(size));
  }
  return s;
}

// Go (*Regexp).Split(s, -1) given the match spans, including its handling of a match at the end.
std::vector<std::string_view> splitAt(std::string_view s, const std::vector<std::pair<size_t, size_t>>& matches) {
  if (s.empty()) {
    return {""};
  }
  std::vector<std::string_view> parts;
  size_t beg = 0;
  size_t end = 0;
  for (const auto& [matchStart, matchEnd] : matches) {
    end = matchStart;
    if (matchEnd != 0) {
      parts.push_back(s.substr(beg, end - beg));
    }
    beg = matchEnd;
  }
  if (end != s.size()) {
    parts.push_back(s.substr(beg));
  }
  return parts;
}

// logicalOrRegExp `\|\|`.
std::vector<std::string_view> splitLogicalOr(std::string_view s) {
  std::vector<std::pair<size_t, size_t>> matches;
  for (size_t at = s.find("||"); at != std::string_view::npos; at = s.find("||", at + 2)) {
    matches.emplace_back(at, at + 2);
  }
  return splitAt(s, matches);
}

// whitespaceRegExp `\s+`.
std::vector<std::string_view> splitWhitespace(std::string_view s) {
  std::vector<std::pair<size_t, size_t>> matches;
  for (size_t at = s.find_first_of(whitespaceClass); at != std::string_view::npos;) {
    size_t end = s.find_first_not_of(whitespaceClass, at);
    if (end == std::string_view::npos) {
      end = s.size();
    }
    matches.emplace_back(at, end);
    at = s.find_first_of(whitespaceClass, end);
  }
  return splitAt(s, matches);
}

bool isWildcard(std::string_view text) { return text == "*" || text == "x" || text == "X"; }

bool getUintComponent(std::string_view text, uint32_t& result) {
  if (text.empty()) {
    return false;
  }
  uint64_t value = 0;
  for (char c : text) {
    if (c < '0' || c > '9') {
      return false;
    }
    value = value * 10 + static_cast<uint64_t>(c - '0');
    if (value > UINT32_MAX) {
      return false;
    }
  }
  result = static_cast<uint32_t>(value);
  return true;
}

std::vector<std::string> splitDots(const std::string& text) {
  std::vector<std::string> parts;
  size_t start = 0;
  for (;;) {
    size_t dot = text.find('.', start);
    if (dot == std::string::npos) {
      parts.push_back(text.substr(start));
      return parts;
    }
    parts.push_back(text.substr(start, dot - start));
    start = dot + 1;
  }
}

using Comparator = VersionRange::Comparator;
using Operator = VersionRange::Operator;

bool testComparator(const Comparator& comparator, const Version& version) {
  int cmp = version.compare(comparator.operand);
  switch (comparator.op) {
    case Operator::LessThan:
      return cmp < 0;
    case Operator::LessThanEqual:
      return cmp <= 0;
    case Operator::Equal:
      return cmp == 0;
    case Operator::GreaterThanEqual:
      return cmp >= 0;
    case Operator::GreaterThan:
      return cmp > 0;
  }
  return false;
}

bool testAlternative(const std::vector<Comparator>& alternative, const Version& version) {
  for (const Comparator& comparator : alternative) {
    if (!testComparator(comparator, version)) {
      return false;
    }
  }
  return true;
}

bool testDisjunction(const std::vector<std::vector<Comparator>>& alternatives, const Version& version) {
  if (alternatives.empty()) {
    return true;
  }
  for (const auto& alternative : alternatives) {
    if (testAlternative(alternative, version)) {
      return true;
    }
  }
  return false;
}

struct PartialVersion {
  Version version;
  std::string majorStr;
  std::string minorStr;
  std::string patchStr;
};

bool parsePartial(const std::string& text, PartialVersion& result) {
  std::smatch match;
  if (!std::regex_match(text, match, partialRegExp())) {
    return false;
  }
  std::string majorStr = match[1].str();
  std::string minorStr = match[2].str();
  std::string patchStr = match[3].str();
  std::string prereleaseStr = match[4].str();
  std::string buildStr = match[5].str();
  if (minorStr.empty()) {
    minorStr = "*";
  }
  if (patchStr.empty()) {
    patchStr = "*";
  }
  uint32_t majorNumeric = 0;
  uint32_t minorNumeric = 0;
  uint32_t patchNumeric = 0;
  if (!isWildcard(majorStr)) {
    if (!getUintComponent(majorStr, majorNumeric)) {
      return false;
    }
    if (!isWildcard(minorStr)) {
      if (!getUintComponent(minorStr, minorNumeric)) {
        return false;
      }
      if (!isWildcard(patchStr) && !getUintComponent(patchStr, patchNumeric)) {
        return false;
      }
    }
  }
  result.version = Version();
  result.version.major = majorNumeric;
  result.version.minor = minorNumeric;
  result.version.patch = patchNumeric;
  if (!prereleaseStr.empty()) {
    result.version.prerelease = splitDots(prereleaseStr);
  }
  if (!buildStr.empty()) {
    result.version.build = splitDots(buildStr);
  }
  result.majorStr = std::move(majorStr);
  result.minorStr = std::move(minorStr);
  result.patchStr = std::move(patchStr);
  return true;
}

bool parseHyphen(const std::string& left, const std::string& right, std::vector<Comparator>& comparators) {
  PartialVersion leftResult;
  if (!parsePartial(left, leftResult)) {
    return false;
  }
  PartialVersion rightResult;
  if (!parsePartial(right, rightResult)) {
    return false;
  }
  if (!isWildcard(leftResult.majorStr)) {
    comparators.push_back({Operator::GreaterThanEqual, leftResult.version});
  }
  if (!isWildcard(rightResult.majorStr)) {
    Operator op;
    Version operand = rightResult.version;
    if (isWildcard(rightResult.minorStr)) {
      operand = operand.incrementMajor();
      op = Operator::LessThan;
    } else if (isWildcard(rightResult.patchStr)) {
      operand = operand.incrementMinor();
      op = Operator::LessThan;
    } else {
      op = Operator::LessThanEqual;
    }
    comparators.push_back({op, operand});
  }
  return true;
}

bool parseComparator(const std::string& op, const std::string& text, std::vector<Comparator>& comparators) {
  PartialVersion result;
  if (!parsePartial(text, result)) {
    return false;
  }
  Version zero;
  zero.prerelease = {"0"};
  if (!isWildcard(result.majorStr)) {
    if (op == "~") {
      Version secondVersion =
          isWildcard(result.minorStr) ? result.version.incrementMajor() : result.version.incrementMinor();
      comparators.push_back({Operator::GreaterThanEqual, result.version});
      comparators.push_back({Operator::LessThan, secondVersion});
    } else if (op == "^") {
      Version secondVersion;
      if (result.version.major > 0 || isWildcard(result.minorStr)) {
        secondVersion = result.version.incrementMajor();
      } else if (result.version.minor > 0 || isWildcard(result.patchStr)) {
        secondVersion = result.version.incrementMinor();
      } else {
        secondVersion = result.version.incrementPatch();
      }
      comparators.push_back({Operator::GreaterThanEqual, result.version});
      comparators.push_back({Operator::LessThan, secondVersion});
    } else if (op == "<" || op == ">=") {
      Version version = result.version;
      if (isWildcard(result.minorStr) || isWildcard(result.patchStr)) {
        version.prerelease = {"0"};
      }
      comparators.push_back({op == "<" ? Operator::LessThan : Operator::GreaterThanEqual, version});
    } else if (op == "<=" || op == ">") {
      Operator oper = op == "<=" ? Operator::LessThanEqual : Operator::GreaterThan;
      Version version = result.version;
      if (isWildcard(result.minorStr)) {
        oper = oper == Operator::LessThanEqual ? Operator::LessThan : Operator::GreaterThanEqual;
        version = version.incrementMajor();
        version.prerelease = {"0"};
      } else if (isWildcard(result.patchStr)) {
        oper = oper == Operator::LessThanEqual ? Operator::LessThan : Operator::GreaterThanEqual;
        version = version.incrementMinor();
        version.prerelease = {"0"};
      }
      comparators.push_back({oper, version});
    } else {
      // "=" or ""
      if (isWildcard(result.minorStr) || isWildcard(result.patchStr)) {
        Version firstVersion = result.version;
        firstVersion.prerelease = {"0"};
        Version secondVersion =
            isWildcard(result.minorStr) ? result.version.incrementMajor() : result.version.incrementMinor();
        secondVersion.prerelease = {"0"};
        comparators.push_back({Operator::GreaterThanEqual, firstVersion});
        comparators.push_back({Operator::LessThan, secondVersion});
      } else {
        comparators.push_back({Operator::Equal, result.version});
      }
    }
  } else if (op == "<" || op == ">") {
    comparators.push_back({Operator::LessThan, zero});
  }
  return true;
}

bool parseAlternatives(std::string_view text, std::vector<std::vector<Comparator>>& alternatives) {
  text = trimSpace(text);
  for (std::string_view r : splitLogicalOr(text)) {
    r = trimSpace(r);
    if (r.empty()) {
      continue;
    }
    std::vector<Comparator> comparators;
    std::string range(r);
    std::smatch hyphenMatch;
    if (std::regex_match(range, hyphenMatch, hyphenRegExp())) {
      if (!parseHyphen(hyphenMatch[1].str(), hyphenMatch[2].str(), comparators)) {
        return false;
      }
    } else {
      for (std::string_view simple : splitWhitespace(r)) {
        std::string trimmed(trimSpace(simple));
        std::smatch match;
        if (!std::regex_match(trimmed, match, rangeRegExp())) {
          return false;
        }
        if (!parseComparator(match[1].str(), match[2].str(), comparators)) {
          return false;
        }
      }
    }
    alternatives.push_back(std::move(comparators));
  }
  return true;
}

}  // namespace

bool VersionRange::test(const Version& version) const { return testDisjunction(alternatives, version); }

bool tryParseVersionRange(std::string_view text, VersionRange& result) {
  std::vector<std::vector<Comparator>> alternatives;
  bool ok = parseAlternatives(text, alternatives);
  result.alternatives = ok ? std::move(alternatives) : std::vector<std::vector<Comparator>>{};
  return ok;
}

}  // namespace tspp::semver

// Port of tsc/internal/semver/version.go. Go's regular expressions are spelled with explicit ASCII classes, since
// RE2's \d and \s are ASCII-only.

#include <algorithm>
#include <regex>

#include "core/assert.hpp"
#include "semver/semver.hpp"

namespace tspp::semver {

namespace {

const std::regex& versionRegexp() {
  static const std::regex re(
      R"(^(0|[1-9][0-9]*)(?:\.(0|[1-9][0-9]*)(?:\.(0|[1-9][0-9]*)(?:-([a-z0-9-.]+))?(?:\+([a-z0-9-.]+))?)?)?$)",
      std::regex::icase);
  return re;
}

const std::regex& prereleaseRegexp() {
  static const std::regex re(R"(^(?:0|[1-9][0-9]*|[a-z-][a-z0-9-]*)(?:\.(?:0|[1-9][0-9]*|[a-zA-Z-][a-zA-Z0-9-]*))*$)",
                             std::regex::icase);
  return re;
}

const std::regex& buildRegExp() {
  static const std::regex re(R"(^[a-z0-9-]+(?:\.[a-z0-9-]+)*$)", std::regex::icase);
  return re;
}

const std::regex& numericIdentifierRegExp() {
  static const std::regex re(R"(^(?:0|[1-9][0-9]*)$)");
  return re;
}

// Go strconv.ParseUint(text, 10, 32).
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

int compareInts(uint64_t a, uint64_t b) { return a < b ? -1 : (a > b ? 1 : 0); }

int compareStrings(std::string_view a, std::string_view b) {
  int c = a.compare(b);
  return c < 0 ? -1 : (c > 0 ? 1 : 0);
}

int comparePreReleaseIdentifier(const std::string& left, const std::string& right) {
  int compareResult = compareStrings(left, right);
  if (compareResult == 0) {
    return compareResult;
  }
  bool leftIsNumeric = std::regex_match(left, numericIdentifierRegExp());
  bool rightIsNumeric = std::regex_match(right, numericIdentifierRegExp());
  if (leftIsNumeric || rightIsNumeric) {
    if (!rightIsNumeric) {
      return -1;
    }
    if (!leftIsNumeric) {
      return 1;
    }
    uint32_t leftAsNumber = 0;
    uint32_t rightAsNumber = 0;
    if (!getUintComponent(left, leftAsNumber) || !getUintComponent(right, rightAsNumber)) {
      int lenCompare = compareInts(left.size(), right.size());
      if (lenCompare == 0) {
        return compareResult;
      }
      return lenCompare;
    }
    return compareInts(leftAsNumber, rightAsNumber);
  }
  return compareResult;
}

int comparePreReleaseIdentifiers(const std::vector<std::string>& left, const std::vector<std::string>& right) {
  if (left.empty()) {
    if (right.empty()) {
      return 0;
    }
    return 1;
  }
  if (right.empty()) {
    return -1;
  }
  // Go slices.CompareFunc.
  size_t n = std::min(left.size(), right.size());
  for (size_t i = 0; i < n; ++i) {
    if (int c = comparePreReleaseIdentifier(left[i], right[i]); c != 0) {
      return c;
    }
  }
  return compareInts(left.size(), right.size());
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

}  // namespace

Version Version::incrementMajor() const {
  Version v;
  v.major = major + 1;
  return v;
}

Version Version::incrementMinor() const {
  Version v;
  v.major = major;
  v.minor = minor + 1;
  return v;
}

Version Version::incrementPatch() const {
  Version v;
  v.major = major;
  v.minor = minor;
  v.patch = patch + 1;
  return v;
}

int Version::compare(const Version& b) const {
  if (this == &b) {
    return 0;
  }
  if (int r = compareInts(major, b.major); r != 0) {
    return r;
  }
  if (int r = compareInts(minor, b.minor); r != 0) {
    return r;
  }
  if (int r = compareInts(patch, b.patch); r != 0) {
    return r;
  }
  return comparePreReleaseIdentifiers(prerelease, b.prerelease);
}

std::string Version::toString() const {
  std::string s = std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
  auto join = [](const std::vector<std::string>& parts) {
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
      if (i > 0) {
        out.push_back('.');
      }
      out += parts[i];
    }
    return out;
  };
  if (!prerelease.empty()) {
    s += "-" + join(prerelease);
  }
  if (!build.empty()) {
    s += "+" + join(build);
  }
  return s;
}

std::optional<Version> tryParseVersion(std::string_view text) {
  Version result;
  std::string input(text);
  std::smatch match;
  if (!std::regex_match(input, match, versionRegexp())) {
    return std::nullopt;
  }
  std::string majorStr = match[1].str();
  std::string minorStr = match[2].str();
  std::string patchStr = match[3].str();
  std::string prereleaseStr = match[4].str();
  std::string buildStr = match[5].str();
  if (!getUintComponent(majorStr, result.major)) {
    return std::nullopt;
  }
  if (!minorStr.empty() && !getUintComponent(minorStr, result.minor)) {
    return std::nullopt;
  }
  if (!patchStr.empty() && !getUintComponent(patchStr, result.patch)) {
    return std::nullopt;
  }
  if (!prereleaseStr.empty()) {
    if (!std::regex_match(prereleaseStr, prereleaseRegexp())) {
      return std::nullopt;
    }
    result.prerelease = splitDots(prereleaseStr);
  }
  if (!buildStr.empty()) {
    if (!std::regex_match(buildStr, buildRegExp())) {
      return std::nullopt;
    }
    result.build = splitDots(buildStr);
  }
  return result;
}

Version mustParse(std::string_view text) {
  std::optional<Version> v = tryParseVersion(text);
  if (!v.has_value()) {
    core::fatal("Could not parse version string from \"" + std::string(text) + "\"");
  }
  return *v;
}

}  // namespace tspp::semver

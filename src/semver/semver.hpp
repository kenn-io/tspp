#pragma once

// Port of tsc/internal/semver (version.go, version_range.go): the parts tsc uses to match package.json
// typesVersions keys and versioned "types@..." export conditions against the compiler version.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tspp::semver {

class Version {
 public:
  Version() = default;

  Version incrementMajor() const;
  Version incrementMinor() const;
  Version incrementPatch() const;

  // Go (*Version).Compare: -1, 0 or 1.
  int compare(const Version& b) const;
  std::string toString() const;

  uint32_t major = 0;
  uint32_t minor = 0;
  uint32_t patch = 0;
  std::vector<std::string> prerelease;
  std::vector<std::string> build;
};

// Go TryParseVersion: nothing on a parse error.
std::optional<Version> tryParseVersion(std::string_view text);
Version mustParse(std::string_view text);

class VersionRange {
 public:
  bool test(const Version& version) const;

  enum class Operator : uint8_t { LessThan, LessThanEqual, Equal, GreaterThanEqual, GreaterThan };
  struct Comparator {
    Operator op;
    Version operand;
  };
  std::vector<std::vector<Comparator>> alternatives;
};

// Go TryParseVersionRange.
bool tryParseVersionRange(std::string_view text, VersionRange& result);

}  // namespace tspp::semver

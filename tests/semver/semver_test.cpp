// Cases from tsc/internal/semver/version_range_test.go (TestVersionRanges and the tilde, caret and hyphen tests).

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "semver/semver.hpp"

namespace tspp::semver {
namespace {

void expectRange(std::string_view range, const std::vector<std::string>& good, const std::vector<std::string>& bad) {
  VersionRange parsed;
  ASSERT_TRUE(tryParseVersionRange(range, parsed)) << range;
  for (const std::string& v : good) {
    EXPECT_TRUE(parsed.test(mustParse(v))) << range << " should match " << v;
  }
  for (const std::string& v : bad) {
    EXPECT_FALSE(parsed.test(mustParse(v))) << range << " should not match " << v;
  }
}

TEST(SemverTest, VersionRanges) {
  expectRange("1", {"1.0.0", "1.9.9", "1.0.0-pre", "1.0.0+build"}, {"0.0.0", "2.0.0", "0.0.0-pre", "0.0.0+build"});
  expectRange("1.2", {"1.2.0", "1.2.9", "1.2.0-pre", "1.2.0+build"}, {"1.1.0", "1.3.0", "1.1.0-pre", "1.1.0+build"});
  expectRange("1.2.3", {"1.2.3", "1.2.3+build"}, {"1.2.2", "1.2.4", "1.2.2-pre", "1.2.2+build", "1.2.3-pre"});
  expectRange(
      "1.2.3-pre", {"1.2.3-pre", "1.2.3-pre+build.stuff"},
      {"1.2.3", "1.2.3-pre.0", "1.2.3-pre.9", "1.2.3-pre.0+build", "1.2.3-pre.9+build", "1.2.3+build", "1.2.4"});
  expectRange("<3.8.0", {"3.6", "3.7"}, {"3.8", "3.9", "4.0"});
  expectRange("<=3.8.0", {"3.6", "3.7", "3.8"}, {"3.9", "4.0"});
  expectRange(">3.8.0", {"3.9", "4.0"}, {"3.6", "3.7", "3.8"});
  expectRange(">=3.8.0", {"3.8", "3.9", "4.0"}, {"3.6", "3.7"});
  expectRange("<3.8.0-0", {"3.6", "3.7"}, {"3.8", "3.9", "4.0"});
  expectRange("<=3.8.0-0", {"3.6", "3.7"}, {"3.8", "3.9", "4.0"});
  // Big numbers in prerelease strings.
  std::string ones(320, '1');
  expectRange(">=1.2.3-1" + ones, {"1.2.3-1" + ones, "1.2.3-11" + ones + ".1", "1.2.3-1" + ones + ".1+build"},
              {"1.2.3-" + ones + ".1+build"});
}

TEST(SemverTest, ConjunctionsDisjunctionsAndHyphens) {
  expectRange(">1.0.0 <2.0.0", {"1.0.1", "1.9.9"}, {"1.0.0", "2.0.0"});
  expectRange("<1.0.0 || >2.0.0", {"0.9.9", "2.0.1"}, {"1.0.0", "1.5.0", "2.0.0"});
  expectRange("1.0.0 - 2.0.0", {"1.0.0", "2.0.0"}, {"0.9.9", "2.0.1"});
  expectRange("1.0.0 - 2", {"1.0.0", "2.9.9"}, {"3.0.0"});
}

TEST(SemverTest, TildesAndCarets) {
  expectRange("~0", {"0.0.0", "0.9.9"}, {"1.0.0"});
  expectRange("~1.2.3", {"1.2.3", "1.2.9"}, {"1.2.2", "1.3.0"});
  expectRange("^1.2.3", {"1.2.3", "1.9.9"}, {"1.2.2", "2.0.0"});
  expectRange("^0.1.2", {"0.1.2", "0.1.9"}, {"0.1.1", "0.2.0"});
  expectRange("^0.0.1", {"0.0.1"}, {"0.0.0", "0.0.2"});
}

TEST(SemverTest, InvalidRanges) {
  VersionRange range;
  EXPECT_FALSE(tryParseVersionRange("not a range", range));
  EXPECT_FALSE(tryParseVersionRange(">=01.0.0", range));
  // Go's strings.TrimSpace trims a vertical tab, though RE2's \s (used to split comparators) does not match it.
  EXPECT_TRUE(tryParseVersionRange("1.0.0\v", range));
}

TEST(SemverTest, ParseAndCompare) {
  EXPECT_FALSE(tryParseVersion("01.0.0").has_value());
  EXPECT_FALSE(tryParseVersion("1.0.0-01").has_value());
  EXPECT_EQ(mustParse("1.2.3-alpha.1+build.5").toString(), "1.2.3-alpha.1+build.5");
  EXPECT_LT(mustParse("1.0.0-alpha").compare(mustParse("1.0.0")), 0);
  EXPECT_LT(mustParse("1.0.0-2").compare(mustParse("1.0.0-10")), 0);
  EXPECT_LT(mustParse("1.0.0-9").compare(mustParse("1.0.0-alpha")), 0);
}

}  // namespace
}  // namespace tspp::semver

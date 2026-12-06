#pragma once

// Port of tsc/internal/testutil/baseline/baseline.go: comparing a test's baseline with tsgo's reference baseline. Go
// writes mismatches under testdata/baselines/local; tspp writes them under Options::localRoot (nowhere when empty),
// to keep the ts-ref checkout clean. Diffs against the old TypeScript baselines are not ported.

#include <string>
#include <string_view>

namespace tspp::testutil::baseline {

struct Options {
  std::string subfolder;
  // Where a baseline that differs is written, or empty for nowhere.
  std::string localRoot;
};

inline constexpr std::string_view noContent = "<no content>";

// Go Run: compares actual with the reference baseline. Returns the test failure, or empty when they match.
std::string run(std::string_view fileName, std::string_view actual, const Options& opts);

}  // namespace tspp::testutil::baseline

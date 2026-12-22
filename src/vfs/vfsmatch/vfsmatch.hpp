#pragma once

// Port of tsc/internal/vfs/vfsmatch/vfsmatch.go: include/exclude glob matching and the directory walk that finds a
// config's files.

#include <climits>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vfs/vfs.hpp"

namespace tspp::vfs::vfsmatch {

enum class Usage : int8_t {
  Files,
  Directories,
  Exclude,
  // matches include specs without discovery's hidden/package-folder exclusions.
  ContentMapperInclude,
};

// UnlimitedDepth can be passed as the depth argument to indicate there is no depth limit.
inline constexpr int unlimitedDepth = INT_MAX;

// The files below path matching the include and exclude patterns. Unless singleThreaded (Go
// ReadDirectorySingleThreaded), directories are read several at a time ahead of the walk, so host must allow that.
std::vector<tspath::RootedFilePath> readDirectory(FS& host, const tspath::RootedDirectoryPath& path,
                                                  std::span<const std::string_view> extensions,
                                                  std::span<const std::string> excludes,
                                                  std::span<const std::string> includes, int depth,
                                                  bool singleThreaded);

// Whether a path component is implicitly a glob: an "includes" path "foo" is implicitly "foo/**/*" if its last
// component has no extension and no glob characters.
bool isImplicitGlob(std::string_view lastPathComponent);

class GlobPattern;

// SpecMatcher wraps multiple glob patterns for matching paths.
class SpecMatcher {
 public:
  explicit SpecMatcher(std::vector<GlobPattern> patterns);
  ~SpecMatcher();
  bool matchString(std::string_view path) const;
  bool matchFileName(const tspath::RootedFilePath& path) const { return matchString(path.asString()); }
  int matchIndex(std::string_view path) const;
  int matchFileNameIndex(const tspath::RootedFilePath& path) const { return matchIndex(path.asString()); }

 private:
  std::vector<GlobPattern> patterns_;
};

// A matcher for one or more glob specs, or null if none compiles.
std::unique_ptr<SpecMatcher> newSpecMatcher(std::span<const std::string> specs,
                                            const tspath::RootedDirectoryPath& basePath, Usage usage,
                                            tspath::CaseSensitivity caseSensitivity);

}  // namespace tspp::vfs::vfsmatch

#pragma once

#include <unordered_set>
#include "tspath/path.hpp"

namespace tspp::symlinks {

// Built from the program's resolution results and published once, before concurrent reads.
class KnownSymlinks {
 public:
  explicit KnownSymlinks(tspath::CaseSensitivity sensitivity) : caseSensitivity_(sensitivity) {}
  bool hasDirectory(const tspath::PathKey& key) const { return directories_.contains(key); }
  const auto& directoriesByRealpath() const { return directoriesByRealpath_; }
  void processResolution(const tspath::RootedFilePath& originalFileName,
                         const tspath::RootedFilePath& resolvedFileName);

 private:
  std::pair<tspath::RootedDirectoryPath, tspath::RootedDirectoryPath> guessDirectorySymlinkFromFilePaths(
      tspath::RootedFilePath a, tspath::RootedFilePath b) const;
  bool isNodeModulesOrScopedPackageDirectory(std::string_view name) const;
  tspath::CaseSensitivity caseSensitivity_;
  std::unordered_set<tspath::PathKey> directories_;
  ankerl::unordered_dense::map<tspath::PathKey, std::vector<tspath::RootedDirectoryPath>> directoriesByRealpath_;
};
}  // namespace tspp::symlinks

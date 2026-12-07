// Port of tsc/internal/symlinks/knownsymlinks.go. Specifier generation uses the directory index.
#include "symlinks/knownsymlinks.hpp"

namespace tspp::symlinks {
void KnownSymlinks::processResolution(const tspath::RootedFilePath& originalFileName,
                                      const tspath::RootedFilePath& resolvedFileName) {
  if (originalFileName.empty() || resolvedFileName.empty()) {
    return;
  }
  const auto [real, original] = guessDirectorySymlinkFromFilePaths(resolvedFileName, originalFileName);
  if (real.empty() || original.empty()) {
    return;
  }
  const auto key = caseSensitivity_.pathKey(original.asPath());
  const auto& path = key.asString();
  if (path.find("/node_modules/.") != path.npos || path.find("/.git") != path.npos || path.find(".#") != path.npos) {
    return;
  }
  if (directories_.insert(key).second) {
    directoriesByRealpath_[caseSensitivity_.pathKey(real.asPath())].push_back(original);
  }
}

std::pair<tspath::RootedDirectoryPath, tspath::RootedDirectoryPath> KnownSymlinks::guessDirectorySymlinkFromFilePaths(
    tspath::RootedFilePath a, tspath::RootedFilePath b) const {
  bool isDirectory = false;
  for (;;) {
    auto aParent = a.directory(), bParent = b.directory();
    if (aParent.asPath() == a.asPath() || bParent.asPath() == b.asPath() ||
        isNodeModulesOrScopedPackageDirectory(aParent.baseName()) ||
        isNodeModulesOrScopedPackageDirectory(bParent.baseName()) ||
        caseSensitivity_.canonicalize(a.baseName()) != caseSensitivity_.canonicalize(b.baseName())) {
      break;
    }
    a = tspath::rootedFilePathFromPath(aParent.asPath());
    b = tspath::rootedFilePathFromPath(bParent.asPath());
    isDirectory = true;
  }
  if (!isDirectory) {
    return {};
  }
  return {tspath::rootedDirectoryPathFromPath(a.asPath()), tspath::rootedDirectoryPathFromPath(b.asPath())};
}

bool KnownSymlinks::isNodeModulesOrScopedPackageDirectory(std::string_view name) const {
  return name.starts_with("@") || caseSensitivity_.canonicalize(name) == "node_modules";
}
}  // namespace tspp::symlinks

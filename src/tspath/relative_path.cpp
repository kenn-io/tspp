// Port of tsc/internal/tspath/relative_path.go, module_specifier.go and source_map_location.go (the functions ported
// so far).

#include "tspath/path.hpp"

namespace tspp::tspath {

// relative_path.go

ModuleSpecifier RelativePath::asModuleSpecifier() const { return ModuleSpecifier(ensurePathIsNonModuleName(value_)); }

RelativePath RelativePath::withoutTrailingDirectorySeparator() const {
  if (!hasTrailingDirectorySeparator()) {
    return *this;
  }
  return RelativePath(removeTrailingDirectorySeparator(value_));
}

RelativePath RelativePath::withTrailingDirectorySeparator() const {
  if (value_.empty() || hasTrailingDirectorySeparator()) {
    return *this;
  }
  return RelativePath(value_ + "/");
}

bool CaseSensitivity::relativePathFromDirectory(const RootedDirectoryPath& directory, const RootedFilePath& fileName,
                                                RelativePath& result) const {
  return relativePathFromPath(directory, fileName.asPath(), result);
}

bool CaseSensitivity::relativePathFromPath(const RootedDirectoryPath& directory, const RootedPath& rootedPath,
                                           RelativePath& result) const {
  std::string path = relativePathFromNormalizedPaths(directory.asString(), rootedPath.asString(), *this);
  if (getEncodedRootLength(path) != 0) {
    return false;
  }
  result = RelativePath(std::move(path));
  return true;
}

bool CaseSensitivity::relativePathFromFile(const RootedFilePath& from, const RootedFilePath& to,
                                           RelativePath& result) const {
  return relativePathFromFileToPath(from, to.asPath(), result);
}

bool CaseSensitivity::relativePathFromFileToPath(const RootedFilePath& from, const RootedPath& to,
                                                 RelativePath& result) const {
  return relativePathFromPath(from.directory(), to, result);
}

// source_map_location.go

SourceMapLocation toSourceMapLocation(std::string_view path) { return SourceMapLocation(normalizeSlashes(path)); }

}  // namespace tspp::tspath

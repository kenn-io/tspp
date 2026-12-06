// Port of tsc/internal/tspath/rooted_path.go (the functions ported so far).

#include <algorithm>
#include <optional>

#include "core/assert.hpp"
#include "stringutil/compare.hpp"
#include "tspath/path.hpp"

namespace tspp::tspath {

namespace {

bool hasURLRoot(std::string_view path) {
  return getEncodedRootLength(path) < 0 && path.find(urlSchemeSeparator) != std::string_view::npos;
}

bool hasRootedURLSuffix(std::string_view path) {
  if (!hasURLRoot(path)) {
    return false;
  }
  std::string_view afterScheme = path.substr(path.find(urlSchemeSeparator) + urlSchemeSeparator.size());
  return afterScheme.find_first_of("?#") != std::string_view::npos;
}

std::string ensureRootedPathRootSeparator(std::string path) {
  if (getRootLength(path) == static_cast<int32_t>(path.size())) {
    if (!hasTrailingDirectorySeparator(path)) {
      path.push_back(directorySeparator);
    }
  }
  return path;
}

int32_t lastDirectorySeparator(std::string_view path) {
  size_t i = path.rfind(directorySeparator);
  return i == std::string_view::npos ? -1 : static_cast<int32_t>(i);
}

bool canAppendPathWithoutNormalization(std::string_view path);
bool isNormalizedSlashesRelativePath(std::string_view path);
bool appendPathWithLeadingDotSegments(const RootedDirectoryPath& directory, std::string_view path, std::string& result);
std::string appendPathToDirectory(const RootedDirectoryPath& directory, std::string_view path);
RootedFilePath rootedFilePathFromResolved(std::string path);

void validateFileNameSuffix(std::string_view prefix, std::string_view suffix) {
  TSPP_ASSERT(!(prefix.empty() && !suffix.empty()), "cannot append a suffix to an empty file name");
  TSPP_ASSERT(suffix.find_first_of("/\\") == std::string_view::npos,
              "file name suffix must not contain a directory separator");
}

void validateFileExtension(std::string_view extension) {
  TSPP_ASSERT(extension.find_first_of("/\\") == std::string_view::npos,
              "file extension must not contain a directory separator");
}

RootedFilePath rootedFilePathFromExtensionMutation(std::string path) {
  std::string_view baseName = getBaseFileNameFromNormalized(path);
  TSPP_ASSERT(!(baseName == "." || baseName == ".." ||
                (hasTrailingDirectorySeparator(path) && static_cast<int32_t>(path.size()) > getRootLength(path))),
              "file extension change must preserve path normalization");
  return rootedFilePathFromResolved(std::move(path));
}

}  // namespace

RootedPath toRootedPath(std::string_view path, const RootedDirectoryPath& currentDirectory) {
  TSPP_ASSERT(!path.empty(), "path must not be empty");
  TSPP_ASSERT(!hasRootedURLSuffix(path), "path must not contain a URL query or fragment");
  TSPP_ASSERT(!(getEncodedRootLength(path) == 0 && hasURLRoot(currentDirectory.asString()) &&
                path.find_first_of("?#") != std::string_view::npos),
              "relative URL path must not contain a query or fragment");
  std::string normalized = getNormalizedAbsolutePathFromDirectory(path, currentDirectory);
  TSPP_ASSERT(getEncodedRootLength(normalized) != 0 && !hasRootedURLSuffix(normalized), "path must be rooted");
  return RootedPath(ensureRootedPathRootSeparator(std::move(normalized)));
}

RootedPath rootedPathFromAbsolute(std::string_view path) {
  RootedPath result;
  TSPP_ASSERT(tryRootedPathFromAbsolute(path, result), "path must be absolute");
  return result;
}

bool tryRootedPathFromAbsolute(std::string_view path, RootedPath& result) {
  if (hasRootedURLSuffix(path) || !pathIsAbsolute(path)) {
    return false;
  }
  result = RootedPath(ensureRootedPathRootSeparator(getNormalizedAbsolutePath(path, RootedDirectoryPath())));
  return true;
}

RootedPath rootedPathFromNormalized(std::string_view path) {
  RootedPath result;
  if (!tryRootedPathFromNormalized(path, result)) {
    core::fatal("path must be rooted and normalized: " + std::string(path));
  }
  return result;
}

bool tryRootedPathFromNormalized(std::string_view path, RootedPath& result) {
  if (hasRootedURLSuffix(path)) {
    return false;
  }
  int32_t rootLength = getEncodedRootLength(path);
  if (rootLength < 0) {
    rootLength = ~rootLength;
  }
  auto length = static_cast<int32_t>(path.size());
  if (path.empty() || rootLength == 0 || path.find('\\') != std::string_view::npos ||
      (rootLength < length && path[rootLength] == '/') || hasRelativePathSegment(path.substr(rootLength)) ||
      (length == rootLength && !hasTrailingDirectorySeparator(path)) ||
      (length > rootLength && hasTrailingDirectorySeparator(path))) {
    return false;
  }
  result = RootedPath(path);
  return true;
}

RootedFilePath toRootedFilePath(std::string_view fileName, const RootedDirectoryPath& currentDirectory) {
  return RootedFilePath(toRootedPath(fileName, currentDirectory).asString());
}

RootedFilePath rootedFilePathFromNormalized(std::string_view fileName) {
  return RootedFilePath(rootedPathFromNormalized(fileName).asString());
}

RootedDirectoryPath toRootedDirectoryPath(std::string_view directory, const RootedDirectoryPath& currentDirectory) {
  return RootedDirectoryPath(toRootedPath(directory, currentDirectory).asString());
}

RootedDirectoryPath rootedDirectoryPathFromAbsolute(std::string_view directory) {
  return RootedDirectoryPath(rootedPathFromAbsolute(directory).asString());
}

RootedDirectoryPath rootedDirectoryPathFromNormalized(std::string_view directory) {
  return RootedDirectoryPath(rootedPathFromNormalized(directory).asString());
}

ModuleSpecifier RootedFilePath::asModuleSpecifier() const { return ModuleSpecifier(value_); }

RootedDirectoryPath RootedFilePath::directory() const { return asPath().directory(); }

RootedDirectoryPath RootedPath::directory() const {
  std::string_view path = value_;
  int32_t rootLength = getRootLength(path);
  if (rootLength == static_cast<int32_t>(path.size())) {
    return RootedDirectoryPath(value_);
  }
  path = removeTrailingDirectorySeparator(path);
  return RootedDirectoryPath(path.substr(0, static_cast<size_t>(std::max(rootLength, lastDirectorySeparator(path)))));
}

std::pair<RootedDirectoryPath, std::string_view> RootedPath::rootAndRelativePath() const {
  auto rootLength = static_cast<size_t>(getRootLength(value_));
  return {RootedDirectoryPath(value_.substr(0, rootLength)), std::string_view(value_).substr(rootLength)};
}

RootedFilePath RootedFilePath::appendSuffix(std::string_view suffix) const {
  validateFileNameSuffix(value_, suffix);
  RootedFilePath result(value_ + std::string(suffix));
  if (!result.empty()) {
    rootedPathFromNormalized(result.asString());
  }
  return result;
}

FileNameStem RootedFilePath::asStem() const { return FileNameStem(value_); }

FileNameStem RootedFilePath::removeFileExtension() const { return FileNameStem(tspath::removeFileExtension(value_)); }

FileNameStem RootedFilePath::removeExtension(std::string_view extension) const {
  validateFileExtension(extension);
  if (!std::string_view(value_).ends_with(extension)) {
    core::fatal("file name does not have extension: " + std::string(extension));
  }
  return FileNameStem(tspath::removeExtension(value_, extension));
}

RootedFilePath FileNameStem::appendSuffix(std::string_view suffix) const {
  validateFileNameSuffix(value_, suffix);
  std::string result = value_ + std::string(suffix);
  if (result.empty()) {
    return {};
  }
  return rootedFilePathFromNormalized(result);
}

RootedFilePath RootedFilePath::changeExtension(std::string_view extension) const {
  validateFileExtension(extension);
  return rootedFilePathFromExtensionMutation(tspath::changeExtension(value_, extension));
}

std::string_view RootedFilePath::baseName() const { return getBaseFileNameFromNormalized(value_); }

std::string_view RootedPath::baseName() const { return getBaseFileNameFromNormalized(value_); }

bool RootedFilePath::extensionIs(std::string_view extension) const { return fileExtensionIs(value_, extension); }

bool RootedFilePath::extensionIsOneOf(std::span<const std::string_view> extensions) const {
  return fileExtensionIsOneOf(value_, extensions);
}

std::string_view RootedFilePath::extension() const { return tryGetExtensionFromPath(value_); }

std::string_view RootedFilePath::anyExtension() const { return getAnyExtensionFromNormalizedPath(value_); }

std::string RootedFilePath::withoutRoot() const { return value_.substr(static_cast<size_t>(getRootLength(value_))); }

std::string RootedFilePath::declarationEmitExtension() const { return getDeclarationEmitExtensionForPath(value_); }

std::string RootedFilePath::longestExtension(std::span<const std::string> extensions,
                                             CaseSensitivity caseSensitivity) const {
  return getLongestExtensionFromPath(value_, extensions, caseSensitivity);
}

bool RootedFilePath::hasImplementationTSFileExtension() const {
  return tspath::hasImplementationTSFileExtension(value_);
}

std::string_view RootedFilePath::tryExtractTSExtension() const { return tspath::tryExtractTSExtension(value_); }

std::vector<std::string> RootedFilePath::possibleOriginalInputExtensions() const {
  return getPossibleOriginalInputExtensionForExtension(value_);
}

bool RootedFilePath::hasJSFileExtension() const { return tspath::hasJSFileExtension(value_); }

bool RootedPath::isDynamic() const { return isDynamicFileName(value_); }

bool RootedFilePath::isDeclarationFile() const { return !getDeclarationFileExtensionFromNormalized(value_).empty(); }

bool RootedFilePath::relativeTo(const RootedDirectoryPath& directory, RelativePath& result) const {
  return asPath().relativeTo(directory, result);
}

bool RootedPath::relativeTo(const RootedDirectoryPath& directory, RelativePath& result) const {
  std::string_view relative;
  if (!caseSensitive.trimContainedPath(directory.asString(), value_, relative)) {
    return false;
  }
  result = RelativePath(relative);
  return true;
}

bool RootedFilePath::splitAtLastComponent(std::string_view component, RootedDirectoryPath& before,
                                          RootedDirectoryPath& through) const {
  TSPP_ASSERT(!(component.empty() || component.find_first_of("/\\") != std::string_view::npos || component == "." ||
                component == ".."),
              "invalid path component");
  std::string needle = "/" + std::string(component);
  std::string_view path = value_;
  auto rootLength = static_cast<size_t>(getRootLength(path));
  for (size_t end = path.size(); end > 0;) {
    size_t index = path.substr(0, end).rfind(needle);
    if (index == std::string_view::npos) {
      return false;
    }
    size_t componentEnd = index + needle.size();
    if (index + 1 >= rootLength && (componentEnd == path.size() || path[componentEnd] == directorySeparator)) {
      size_t beforeEnd = std::max(index, rootLength);
      before = RootedDirectoryPath(path.substr(0, beforeEnd));
      through = RootedDirectoryPath(path.substr(0, componentEnd));
      return true;
    }
    end = index;
  }
  return false;
}

int CaseSensitivity::compareFilePaths(const RootedFilePath& a, const RootedFilePath& b) const {
  return comparePaths(a.asPath(), b.asPath());
}

int CaseSensitivity::comparePaths(const RootedPath& a, const RootedPath& b) const {
  return compareRootedText(a.asString(), b.asString());
}

int CaseSensitivity::compareRootedText(std::string_view aString, std::string_view bString) const {
  if (aString == bString) {
    return 0;
  }
  if (aString.empty()) {
    return -1;
  }
  if (bString.empty()) {
    return 1;
  }
  if (isEncodedDynamicFileName(aString) || isEncodedDynamicFileName(bString)) {
    return stringutil::compareStringsCaseSensitive(canonicalDynamicURIPath(aString), canonicalDynamicURIPath(bString));
  }
  auto aRootLength = static_cast<size_t>(getRootLength(aString));
  auto bRootLength = static_cast<size_t>(getRootLength(bString));
  if (int result =
          stringutil::compareStringsCaseInsensitive(aString.substr(0, aRootLength), bString.substr(0, bRootLength));
      result != 0) {
    return result;
  }
  return compare(aString.substr(aRootLength), bString.substr(bRootLength));
}

bool CaseSensitivity::containsFilePath(const RootedDirectoryPath& parent, const RootedFilePath& child) const {
  return containsPath(parent, child.asPath());
}

bool CaseSensitivity::containsPath(const RootedDirectoryPath& parent, const RootedPath& child) const {
  std::string_view relative;
  return trimContainedPath(parent.asString(), child.asString(), relative);
}

bool CaseSensitivity::relativeFilePathFromDirectory(const RootedDirectoryPath& directory,
                                                    const RootedFilePath& fileName, RelativePath& result) const {
  return relativePathWithinDirectory(directory, fileName.asPath(), result);
}

bool CaseSensitivity::relativePathWithinDirectory(const RootedDirectoryPath& directory, const RootedPath& path,
                                                  RelativePath& result) const {
  std::string_view relative;
  if (!trimContainedPath(directory.asString(), path.asString(), relative)) {
    return false;
  }
  result = RelativePath(relative);
  return true;
}

bool CaseSensitivity::trimContainedPath(std::string_view parent, std::string_view child,
                                        std::string_view& relative) const {
  if (parent.empty() || child.empty()) {
    return false;
  }
  auto parentRootLength = static_cast<size_t>(getRootLength(parent));
  auto childRootLength = static_cast<size_t>(getRootLength(child));
  std::string_view parentRoot = parent.substr(0, parentRootLength);
  std::string_view childRoot = child.substr(0, childRootLength);
  CaseSensitivity c = *this;
  bool dynamic = isEncodedDynamicFileName(parent) || isEncodedDynamicFileName(child);
  if (dynamic) {
    if (parentRoot.ends_with(directorySeparator)) {
      parentRoot.remove_suffix(1);
    }
    if (childRoot.ends_with(directorySeparator)) {
      childRoot.remove_suffix(1);
    }
    c = caseSensitive;
  }
  bool rootsEqual = stringutil::equateStringCaseInsensitive(parentRoot, childRoot);
  if (dynamic) {
    rootsEqual = parentRoot == childRoot;
  }
  if (!rootsEqual) {
    return false;
  }
  std::string_view rest;
  bool ok = c.trimPrefix(child.substr(childRootLength), parent.substr(parentRootLength), rest);
  if (!ok || (!rest.empty() && !hasTrailingDirectorySeparator(parent) && parent.size() != parentRootLength &&
              rest[0] != directorySeparator)) {
    return false;
  }
  if (rest.starts_with(directorySeparator)) {
    rest.remove_prefix(1);
  }
  relative = rest;
  return true;
}

RootedDirectoryPath CaseSensitivity::commonDirectoryOfFiles(std::span<const RootedFilePath> fileNames) const {
  std::optional<std::vector<std::string>> commonPathComponents;
  for (const RootedFilePath& fileName : fileNames) {
    std::vector<std::string> components = getPathComponents(fileName.asString());
    components.pop_back();
    if (!commonPathComponents.has_value()) {
      commonPathComponents = std::move(components);
      continue;
    }
    size_t n = std::min(commonPathComponents->size(), components.size());
    CaseSensitivity effectiveCaseSensitivity = *this;
    if (isEncodedDynamicFileName(fileName.asString()) ||
        isEncodedDynamicFileName(getPathFromPathComponents(*commonPathComponents))) {
      effectiveCaseSensitivity = caseSensitive;
      if ((*commonPathComponents)[0].ends_with('/')) {
        (*commonPathComponents)[0].pop_back();
      }
      if (components[0].ends_with('/')) {
        components[0].pop_back();
      }
    }
    for (size_t i = 0; i < n; ++i) {
      if (effectiveCaseSensitivity.canonicalize((*commonPathComponents)[i]) !=
          effectiveCaseSensitivity.canonicalize(components[i])) {
        if (i == 0) {
          return RootedDirectoryPath();
        }
        commonPathComponents->resize(i);
        break;
      }
    }
    if (components.size() < commonPathComponents->size()) {
      commonPathComponents->resize(components.size());
    }
  }
  if (!commonPathComponents.has_value() || commonPathComponents->empty()) {
    return RootedDirectoryPath();
  }
  return RootedDirectoryPath(getPathFromPathComponents(*commonPathComponents));
}

std::string relativePathFromNormalizedPaths(std::string_view from, std::string_view to,
                                            CaseSensitivity caseSensitivity) {
  std::vector<std::string> fromComponents = pathComponents(from, getRootLength(from));
  std::vector<std::string> toComponents = pathComponents(to, getRootLength(to));
  if (isEncodedDynamicFileName(from) || isEncodedDynamicFileName(to)) {
    if (fromComponents[0].ends_with(directorySeparator)) {
      fromComponents[0].pop_back();
    }
    if (toComponents[0].ends_with(directorySeparator)) {
      toComponents[0].pop_back();
    }
    if (fromComponents[0] != toComponents[0]) {
      return std::string(to);
    }
    caseSensitivity = caseSensitive;
  }
  return getPathFromPathComponents(
      getPathComponentsRelativeTo(std::move(fromComponents), std::move(toComponents), caseSensitivity));
}

std::string_view RootedDirectoryPath::baseName() const { return getBaseFileNameFromNormalized(value_); }

RootedFilePath RootedDirectoryPath::resolveFile(std::string_view path) const {
  TSPP_ASSERT(!empty(), "cannot resolve from an empty directory name");
  if (path.empty()) {
    return RootedFilePath(value_);
  }
  TSPP_ASSERT(
      !(getEncodedRootLength(path) == 0 && hasURLRoot(value_) && path.find_first_of("?#") != std::string_view::npos),
      "relative URL path must not contain a query or fragment");
  if (canAppendPathWithoutNormalization(path)) {
    return rootedFilePathFromResolved(appendPathToDirectory(*this, path));
  }
  if (isNormalizedSlashesRelativePath(path)) {
    if (std::string resolved; appendPathWithLeadingDotSegments(*this, path, resolved)) {
      return rootedFilePathFromResolved(std::move(resolved));
    }
    return rootedFilePathFromResolved(
        getNormalizedAbsolutePathFromNormalizedSlashes(appendPathToDirectory(*this, path)));
  }
  return toRootedFilePath(path, *this);
}

RootedFilePath RootedDirectoryPath::resolveRelativeFile(const RelativePath& path) const {
  TSPP_ASSERT(!empty(), "cannot resolve from an empty directory name");
  if (path.empty()) {
    return RootedFilePath(value_);
  }
  TSPP_ASSERT(!(hasURLRoot(value_) && path.asString().find_first_of("?#") != std::string::npos),
              "relative URL path must not contain a query or fragment");
  if (path.requiresResolution()) {
    return toRootedFilePath(path.asString(), *this);
  }
  return rootedFilePathFromResolved(appendPathToDirectory(*this, path.asString()));
}

RootedFilePath RootedDirectoryPath::resolveFileFromNormalizedRelative(std::string_view path) const {
  TSPP_ASSERT(!empty(), "cannot resolve from an empty directory path");
  TSPP_ASSERT(!path.empty(), "path must not be empty");
  TSPP_ASSERT(
      !(getEncodedRootLength(path) == 0 && hasURLRoot(value_) && path.find_first_of("?#") != std::string_view::npos),
      "relative URL path must not contain a query or fragment");
  if (isAnyDirectorySeparator(path[0]) || normalizeSlashes(path) != path || hasRelativePathSegment(path) ||
      hasTrailingDirectorySeparator(path)) {
    core::fatal("path must be relative and normalized: " + std::string(path));
  }
  return rootedFilePathFromResolved(appendPathToDirectory(*this, path));
}

RootedDirectoryPath RootedDirectoryPath::resolveDirectory(std::string_view path) const {
  TSPP_ASSERT(!empty(), "cannot resolve from an empty directory name");
  if (path.empty()) {
    return *this;
  }
  TSPP_ASSERT(
      !(getEncodedRootLength(path) == 0 && hasURLRoot(value_) && path.find_first_of("?#") != std::string_view::npos),
      "relative URL path must not contain a query or fragment");
  if (canAppendPathWithoutNormalization(path)) {
    return RootedDirectoryPath(rootedFilePathFromResolved(appendPathToDirectory(*this, path)).asString());
  }
  if (isNormalizedSlashesRelativePath(path)) {
    if (std::string resolved; appendPathWithLeadingDotSegments(*this, path, resolved)) {
      return RootedDirectoryPath(rootedFilePathFromResolved(std::move(resolved)).asString());
    }
    return RootedDirectoryPath(
        rootedFilePathFromResolved(getNormalizedAbsolutePathFromNormalizedSlashes(appendPathToDirectory(*this, path)))
            .asString());
  }
  return toRootedDirectoryPath(path, *this);
}

namespace {

RootedFilePath rootedFilePathFromResolved(std::string path) {
  TSPP_ASSERT(!hasRootedURLSuffix(path), "path must not contain a URL query or fragment");
  return RootedFilePath(std::move(path));
}

bool canAppendPathWithoutNormalization(std::string_view path) {
  return isNormalizedSlashesRelativePath(path) && !hasRelativePathSegment(path) && !hasTrailingDirectorySeparator(path);
}

bool isNormalizedSlashesRelativePath(std::string_view path) {
  return !path.empty() && getEncodedRootLength(path) == 0 && path.find('\\') == std::string_view::npos;
}

bool appendPathWithLeadingDotSegments(const RootedDirectoryPath& directory, std::string_view path,
                                      std::string& result) {
  std::string_view dir = directory.asString();
  std::string_view rest = path;
  for (;;) {
    if (rest.starts_with("./")) {
      rest.remove_prefix(2);
    } else if (rest.starts_with("../")) {
      std::string_view parent = getDirectoryPathFromNormalized(dir);
      if (parent == dir) {
        return false;
      }
      dir = parent;
      rest.remove_prefix(3);
    } else {
      break;
    }
  }
  if (rest.size() == path.size() || !canAppendPathWithoutNormalization(rest)) {
    return false;
  }
  result = appendPathToDirectory(RootedDirectoryPath(dir), rest);
  return true;
}

std::string appendPathToDirectory(const RootedDirectoryPath& directory, std::string_view path) {
  if (hasTrailingDirectorySeparator(directory.asString())) {
    return directory.asString() + std::string(path);
  }
  return directory.asString() + "/" + std::string(path);
}

}  // namespace

}  // namespace tspp::tspath

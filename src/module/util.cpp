// Port of tsc/internal/module/util.go (the functions ported so far).

#include "core/version.hpp"
#include "module/module.hpp"
#include "semver/semver.hpp"

namespace tspp::module {

namespace {

int moveToNextDirectorySeparatorIfAvailable(std::string_view path, int prevSeparatorIndex, bool isFolder);

tspath::RootedDirectoryPath parseNodeModulePackageRoot(std::string_view path, bool isDirectory) {
  size_t idx = path.rfind("/node_modules/");
  if (idx == std::string_view::npos) {
    return {};
  }
  auto indexAfterNodeModules = static_cast<int>(idx + std::string_view("/node_modules/").size());
  int indexAfterPackageName = moveToNextDirectorySeparatorIfAvailable(path, indexAfterNodeModules, isDirectory);
  if (path[static_cast<size_t>(indexAfterNodeModules)] == '@') {
    indexAfterPackageName = moveToNextDirectorySeparatorIfAvailable(path, indexAfterPackageName, isDirectory);
  }
  return tspath::rootedDirectoryPathFromAbsolute(path.substr(0, static_cast<size_t>(indexAfterPackageName)));
}

// resolver.go's moveToNextDirectorySeparatorIfAvailable.
int moveToNextDirectorySeparatorIfAvailable(std::string_view path, int prevSeparatorIndex, bool isFolder) {
  int offset = prevSeparatorIndex + 1;
  int nextSeparatorIndex = -1;
  if (offset <= static_cast<int>(path.size())) {
    size_t found = path.substr(static_cast<size_t>(offset)).find('/');
    nextSeparatorIndex = found == std::string_view::npos ? -1 : static_cast<int>(found);
  }
  if (nextSeparatorIndex == -1) {
    if (isFolder) {
      return static_cast<int>(path.size());
    }
    return prevSeparatorIndex;
  }
  return nextSeparatorIndex + offset;
}

}  // namespace

bool isApplicableVersionedTypesKey(std::string_view key) {
  static const semver::Version typeScriptVersion = semver::mustParse(core::version());
  if (!key.starts_with("types@")) {
    return false;
  }
  semver::VersionRange range;
  if (!semver::tryParseVersionRange(key.substr(std::string_view("types@").size()), range)) {
    return false;
  }
  return range.test(typeScriptVersion);
}

tspath::RootedDirectoryPath nodeModulePackageRootForFile(const tspath::RootedFilePath& resolved) {
  return parseNodeModulePackageRoot(resolved.asString(), false /*isDirectory*/);
}

std::pair<std::string, std::string> parsePackageName(std::string_view moduleName) {
  size_t idx = moduleName.find('/');
  if (!moduleName.empty() && moduleName[0] == '@') {
    // Go: offset := idx + 1, which is 0 when there is no '/'.
    size_t offset = idx == std::string_view::npos ? 0 : idx + 1;
    size_t next = moduleName.substr(offset).find('/');
    idx = next == std::string_view::npos ? std::string_view::npos : next + offset;
  }
  if (idx == std::string_view::npos) {
    return {std::string(moduleName), ""};
  }
  return {std::string(moduleName.substr(0, idx)), std::string(moduleName.substr(idx + 1))};
}

std::string mangleScopedPackageName(std::string_view packageName) {
  if (!packageName.empty() && packageName[0] == '@') {
    size_t idx = packageName.find('/');
    if (idx == std::string_view::npos) {
      return std::string(packageName);
    }
    return std::string(packageName.substr(1, idx - 1)) + "__" + std::string(packageName.substr(idx + 1));
  }
  return std::string(packageName);
}

int comparePatternKeys(std::string_view a, std::string_view b) {
  size_t aPatternIndex = a.find('*');
  size_t bPatternIndex = b.find('*');
  size_t baseLenA = aPatternIndex == std::string_view::npos ? a.size() : aPatternIndex + 1;
  size_t baseLenB = bPatternIndex == std::string_view::npos ? b.size() : bPatternIndex + 1;
  if (baseLenA > baseLenB) {
    return -1;
  }
  if (baseLenB > baseLenA) {
    return 1;
  }
  if (aPatternIndex == std::string_view::npos) {
    return 1;
  }
  if (bPatternIndex == std::string_view::npos) {
    return -1;
  }
  if (a.size() > b.size()) {
    return -1;
  }
  if (b.size() > a.size()) {
    return 1;
  }
  return 0;
}

}  // namespace tspp::module

// Port of tsc/internal/modulespecifiers/util.go.
#include "core/assert.hpp"
#include "modulespecifiers/internal.hpp"

namespace tspp::modulespecifiers {
int comparePathsByRedirect(const ModulePath& a, const ModulePath& b, tspath::CaseSensitivity sensitivity) {
  if (a.isRedirect != b.isRedirect) {
    return a.isRedirect ? -1 : 1;
  }
  auto depthA = std::ranges::count(a.fileName.asString(), '/');
  auto depthB = std::ranges::count(b.fileName.asString(), '/');
  if (depthA != depthB) {
    return depthA < depthB ? -1 : 1;
  }
  return sensitivity.compareFilePaths(a.fileName, b.fileName);
}

bool pathIsBareSpecifier(const tspath::ModuleSpecifier& path) {
  return !tspath::pathIsAbsolute(path.asString()) && !tspath::pathIsRelative(path.asString());
}

std::string getJSExtensionForDeclarationFileExtension(std::string_view ext) {
  if (ext == ".d.ts") {
    return ".js";
  }
  if (ext == ".d.mts") {
    return ".mjs";
  }
  if (ext == ".d.cts") {
    return ".cjs";
  }
  TSPP_ASSERT(ext.starts_with(".d.") && ext.ends_with(".ts"), "invalid declaration file extension");
  return std::string(ext.substr(2, ext.size() - 5));
}

std::string tryGetRealFileNameForNonJSDeclarationFileName(std::string_view name) {
  if (!name.ends_with(".ts") || name.ends_with(".d.ts") || tspath::getBaseFileName(name).find(".d.") == name.npos) {
    return {};
  }
  name.remove_suffix(3);
  return std::string(name.substr(0, name.find(".d."))) + std::string(name.substr(name.rfind('.')));
}

std::string getJSExtensionForFile(std::string_view name, const core::CompilerOptions& options) {
  auto ext = module::tryGetJSExtensionForFile(name, options);
  TSPP_ASSERT(!ext.empty(), "unsupported JS extension");
  return std::string(ext);
}

bool tryGetAnyFileFromPath(ModuleSpecifierGenerationHost& host, const tspath::RootedFilePath& path) {
  for (const auto& group : tspath::allSupportedExtensions) {
    for (auto ext : group) {
      if (host.fileExists(path.appendSuffix(ext))) {
        return true;
      }
    }
  }
  return host.fileExists(path.appendSuffix(".node")) || host.fileExists(path.appendSuffix(".json"));
}

std::vector<tspath::RelativePath> getPathsRelativeToRootDirs(const tspath::RootedFilePath& path,
                                                             const core::Slice<tspath::RootedDirectoryPath>& rootDirs,
                                                             tspath::CaseSensitivity sensitivity) {
  std::vector<tspath::RelativePath> results;
  for (const auto& dir : rootDirs) {
    tspath::RelativePath relative;
    sensitivity.relativePathFromDirectory(dir, path, relative);
    if (!relative.isParentRelative()) {
      results.push_back(relative);
    }
  }
  return results;
}

std::string resolvePathPatternIfInSameVolume(std::string_view path, const tspath::RootedDirectoryPath& directory,
                                             tspath::CaseSensitivity sensitivity) {
  auto relative =
      tspath::resolveRelativePathToDirectoryOrUrl(directory.asString(), path, false, directory, sensitivity);
  return tspath::isRootedDiskPath(relative) ? "" : relative;
}

bool packageJsonPathsAreEqual(const tspath::RootedDirectoryPath& a, const tspath::RootedDirectoryPath& b,
                              tspath::CaseSensitivity sensitivity) {
  return a == b || (!a.empty() && !b.empty() && sensitivity.comparePaths(a.asPath(), b.asPath()) == 0);
}

bool prefersTsExtension(const std::vector<ModuleSpecifierEnding>& endings) {
  auto js = std::ranges::find(endings, ModuleSpecifierEnding::JsExtension);
  return js != endings.end() && std::ranges::find(endings, ModuleSpecifierEnding::TsExtension) < js;
}

std::string replaceFirstStar(std::string_view s, std::string_view replacement) {
  std::string result(s);
  if (auto star = result.find('*'); star != result.npos) {
    result.replace(star, 1, replacement);
  }
  return result;
}

std::optional<NodeModulePathParts> getNodeModulePathParts(const tspath::RootedFilePath& fileName) {
  const std::string_view path = fileName.asString();
  constexpr std::string_view marker = "/node_modules/";
  auto first = path.find(marker);
  if (first == path.npos) {
    return std::nullopt;
  }
  auto packageStart = first + marker.size();
  bool nested = false;
  for (;;) {
    if (packageStart == path.size()) {
      return std::nullopt;
    }
    auto end = path.find('/', packageStart);
    if (path[packageStart] == '@' && end != path.npos) {
      end = path.find('/', end + 1);
    }
    auto next = end == path.npos ? path.npos : path.find(marker, end);
    if (next == path.npos) {
      NodeModulePathParts result;
      result.topLevelNodeModulesSearchRoot = tspath::RootedDirectoryPath(
          path.substr(0, std::max(first, static_cast<size_t>(tspath::getRootLength(path)))));
      result.topLevelNodeModulesDirectory = tspath::RootedDirectoryPath(path.substr(0, first + marker.size() - 1));
      result.packageName = path.substr(packageStart, end - packageStart);
      result.hasNestedNodeModules = nested;
      result.isDirectNodeModulesFile = end == path.npos;
      if (!result.isDirectNodeModulesFile) {
        result.packageRootDirectory = tspath::RootedDirectoryPath(path.substr(0, end));
        result.packageRelativePath = tspath::RelativePath(path.substr(end + 1));
      }
      return result;
    }
    packageStart = next + marker.size();
    nested = true;
  }
}
}  // namespace tspp::modulespecifiers

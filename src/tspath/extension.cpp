// Port of tsc/internal/tspath/extension.go (the functions ported so far).

#include <algorithm>
#include <array>
#include <string>

#include "tspath/path.hpp"

namespace tspp::tspath {

const std::vector<std::string_view> supportedDeclarationExtensions = {extensionDts, extensionDcts, extensionDmts};
const std::vector<std::string_view> supportedTSImplementationExtensions = {extensionTs, extensionTsx, extensionMts,
                                                                           extensionCts};

namespace {

const std::vector<std::string_view> supportedTSExtensionsForExtractExtension = {
    extensionDts, extensionDcts, extensionDmts, extensionTs, extensionTsx, extensionMts, extensionCts};

constexpr std::array<std::string_view, 12> extensionsToRemove = {
    extensionDts, extensionDmts, extensionDcts, extensionMjs, extensionMts, extensionCjs,
    extensionCts, extensionTs,   extensionJs,   extensionTsx, extensionJsx, extensionJson};

}  // namespace

const ExtensionGroups allSupportedExtensions = {{extensionTs, extensionTsx, extensionDts, extensionJs, extensionJsx},
                                                {extensionCts, extensionDcts, extensionCjs},
                                                {extensionMts, extensionDmts, extensionMjs}};
const ExtensionGroups supportedTSExtensions = {
    {extensionTs, extensionTsx, extensionDts}, {extensionCts, extensionDcts}, {extensionMts, extensionDmts}};
const std::vector<std::string_view> supportedTSExtensionsFlat = {
    extensionTs, extensionTsx, extensionDts, extensionCts, extensionDcts, extensionMts, extensionDmts};
const std::vector<std::string_view> supportedJSExtensionsFlat = {extensionJs, extensionJsx, extensionMjs, extensionCjs};
const ExtensionGroups allSupportedExtensionsWithJson = [] {
  ExtensionGroups groups = allSupportedExtensions;
  groups.push_back({extensionJson});
  return groups;
}();
const ExtensionGroups supportedTSExtensionsWithJson = [] {
  ExtensionGroups groups = supportedTSExtensions;
  groups.push_back({extensionJson});
  return groups;
}();

const std::vector<std::string_view> supportedTSExtensionsWithJsonFlat = [] {
  std::vector<std::string_view> extensions = supportedTSExtensionsFlat;
  extensions.push_back(extensionJson);
  return extensions;
}();

const std::vector<std::string_view> extensionsNotSupportingExtensionlessResolution = {
    extensionMts, extensionDmts, extensionMjs, extensionCts, extensionDcts, extensionCjs};
bool extensionIsTs(std::string_view ext) {
  return ext == extensionTs || ext == extensionTsx || ext == extensionDts || ext == extensionMts ||
         ext == extensionDmts || ext == extensionCts || ext == extensionDcts ||
         (ext.size() >= 7 && ext.substr(0, 3) == ".d." && ext.substr(ext.size() - 3) == ".ts");
}

std::string removeFileExtension(std::string_view path) {
  // Remove any known extension even if it has more than one dot
  for (std::string_view ext : extensionsToRemove) {
    if (path.ends_with(ext)) {
      return std::string(path.substr(0, path.size() - ext.size()));
    }
  }
  return std::string(path);
}

std::string_view tryGetExtensionFromPath(std::string_view p) {
  for (std::string_view ext : extensionsToRemove) {
    if (fileExtensionIs(p, ext)) {
      return ext;
    }
  }
  return "";
}

std::string removeExtension(std::string_view path, std::string_view extension) {
  return std::string(path.substr(0, path.size() - extension.size()));
}

bool fileExtensionIsOneOf(std::string_view path, std::span<const std::string_view> extensions) {
  for (std::string_view ext : extensions) {
    if (fileExtensionIs(path, ext)) {
      return true;
    }
  }
  return false;
}

std::string_view tryExtractTSExtension(std::string_view fileName) {
  for (std::string_view ext : supportedTSExtensionsForExtractExtension) {
    if (fileExtensionIs(fileName, ext)) {
      return ext;
    }
  }
  return "";
}

bool hasTSFileExtension(std::string_view path) { return fileExtensionIsOneOf(path, supportedTSExtensionsFlat); }

bool hasImplementationTSFileExtension(std::string_view path) {
  return fileExtensionIsOneOf(path, supportedTSImplementationExtensions) && !isDeclarationFileName(path);
}

bool hasJSFileExtension(std::string_view path) { return fileExtensionIsOneOf(path, supportedJSExtensionsFlat); }

bool isDeclarationFileName(std::string_view fileName) { return !getDeclarationFileExtension(fileName).empty(); }

bool extensionIsOneOf(std::string_view ext, std::span<const std::string_view> extensions) {
  return std::find(extensions.begin(), extensions.end(), ext) != extensions.end();
}

std::string getDeclarationFileExtension(std::string_view fileName) {
  std::string normalized = normalizeSlashes(fileName);
  return std::string(getDeclarationFileExtensionFromNormalized(normalized));
}

std::string getDeclarationEmitExtensionForPath(std::string_view path) {
  static constexpr std::array<std::string_view, 2> esm{extensionMjs, extensionMts};
  static constexpr std::array<std::string_view, 2> cjs{extensionCjs, extensionCts};
  static constexpr std::array<std::string_view, 4> plain{extensionTs, extensionTsx, extensionJs, extensionJsx};
  if (fileExtensionIsOneOf(path, esm)) {
    return std::string(extensionDmts);
  }
  if (fileExtensionIsOneOf(path, cjs)) {
    return std::string(extensionDcts);
  }
  if (fileExtensionIsOneOf(path, plain)) {
    return std::string(extensionDts);
  }
  if (std::string ext = getAnyExtensionFromPath(path, {}, caseSensitive); !ext.empty()) {
    return ".d" + ext + ".ts";
  }
  return std::string(extensionDts);
}

std::string_view getDeclarationFileExtensionFromNormalized(std::string_view fileName) {
  std::string_view base = getBaseFileNameFromNormalized(fileName);
  for (std::string_view ext : supportedDeclarationExtensions) {
    if (base.ends_with(ext)) {
      return ext;
    }
  }
  if (base.ends_with(extensionTs)) {
    size_t index = base.find(".d.");
    if (index != std::string_view::npos) {
      return base.substr(index);
    }
  }
  return "";
}

std::string changeAnyExtension(std::string_view path, std::string_view ext,
                               std::span<const std::string_view> extensions, CaseSensitivity caseSensitivity) {
  std::string pathext = getAnyExtensionFromPath(path, extensions, caseSensitivity);
  if (!pathext.empty()) {
    std::string result(path.substr(0, path.size() - pathext.size()));
    if (ext.empty()) {
      return result;
    }
    if (ext.starts_with(".")) {
      return result + std::string(ext);
    }
    return result + "." + std::string(ext);
  }
  return std::string(path);
}

std::string changeExtension(std::string_view path, std::string_view newExtension) {
  return changeAnyExtension(path, newExtension, extensionsToRemove, caseSensitive);
}

std::string changeFullExtension(std::string_view path, std::string_view ext) {
  auto old = getDeclarationFileExtension(path);
  if (old.empty()) return changeExtension(path, ext);
  auto result = removeExtension(path, old);
  if (!ext.empty() && !ext.starts_with(".")) result += ".";
  return result + std::string(ext);
}
std::vector<std::string> getPossibleOriginalInputExtensionForExtension(std::string_view path) {
  if (fileExtensionIsOneOf(path, std::vector<std::string_view>{extensionDmts, extensionMjs, extensionMts})) {
    return {std::string(extensionMts), std::string(extensionMjs)};
  }
  if (fileExtensionIsOneOf(path, std::vector<std::string_view>{extensionDcts, extensionCjs, extensionCts})) {
    return {std::string(extensionCts), std::string(extensionCjs)};
  }
  // Handle any custom .d.x.ts extension (e.g., .d.json.ts -> .json, .d.css.ts -> .css)
  if (std::string ext = getDeclarationFileExtension(path); !ext.empty() && ext != extensionDts) {
    std::string inner = ext.substr(std::string_view(".d.").size(),
                                   ext.size() - std::string_view(".d.").size() - std::string_view(".ts").size());
    return {"." + inner};
  }
  return {std::string(extensionTsx), std::string(extensionTs), std::string(extensionJsx), std::string(extensionJs)};
}

}  // namespace tspp::tspath

// Port of tsc/internal/tspath/extension.go (the functions ported so far).

#include <array>
#include <string>

#include "tspath/path.hpp"

namespace tspp::tspath {

namespace {

constexpr std::array<std::string_view, 3> supportedDeclarationExtensions = {extensionDts, extensionDcts, extensionDmts};

constexpr std::array<std::string_view, 12> extensionsToRemove = {
    extensionDts, extensionDmts, extensionDcts, extensionMjs, extensionMts, extensionCjs,
    extensionCts, extensionTs,   extensionJs,   extensionTsx, extensionJsx, extensionJson};

}  // namespace

const ExtensionGroups allSupportedExtensions = {{extensionTs, extensionTsx, extensionDts, extensionJs, extensionJsx},
                                                {extensionCts, extensionDcts, extensionCjs},
                                                {extensionMts, extensionDmts, extensionMjs}};
const ExtensionGroups supportedTSExtensions = {
    {extensionTs, extensionTsx, extensionDts}, {extensionCts, extensionDcts}, {extensionMts, extensionDmts}};
const std::vector<std::string_view> supportedJSExtensionsFlat = {extensionJs, extensionJsx, extensionMjs,
                                                                 extensionCjs};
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

bool fileExtensionIsOneOf(std::string_view path, std::span<const std::string_view> extensions) {
  for (std::string_view ext : extensions) {
    if (fileExtensionIs(path, ext)) {
      return true;
    }
  }
  return false;
}

bool hasJSFileExtension(std::string_view path) { return fileExtensionIsOneOf(path, supportedJSExtensionsFlat); }

bool isDeclarationFileName(std::string_view fileName) { return !getDeclarationFileExtension(fileName).empty(); }

std::string getDeclarationFileExtension(std::string_view fileName) {
  std::string normalized = normalizeSlashes(fileName);
  return std::string(getDeclarationFileExtensionFromNormalized(normalized));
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

std::string changeAnyExtension(std::string_view path, std::string_view ext, std::span<const std::string_view> extensions,
                               CaseSensitivity caseSensitivity) {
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

}  // namespace tspp::tspath

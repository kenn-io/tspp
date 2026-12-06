// Port of tsc/internal/tspath/extension.go (the functions ported so far).

#include <array>
#include <string>

#include "tspath/path.hpp"

namespace tspp::tspath {

namespace {

constexpr std::array<std::string_view, 12> extensionsToRemove = {
    extensionDts, extensionDmts, extensionDcts, extensionMjs, extensionMts, extensionCjs,
    extensionCts, extensionTs,   extensionJs,   extensionTsx, extensionJsx, extensionJson};

}  // namespace

std::string removeFileExtension(std::string_view path) {
  // Remove any known extension even if it has more than one dot
  for (std::string_view ext : extensionsToRemove) {
    if (path.ends_with(ext)) {
      return std::string(path.substr(0, path.size() - ext.size()));
    }
  }
  return std::string(path);
}

bool isDeclarationFileName(std::string_view fileName) { return !getDeclarationFileExtension(fileName).empty(); }

namespace {

constexpr std::array<std::string_view, 3> supportedDeclarationExtensions = {extensionDts, extensionDcts, extensionDmts};

std::string getDeclarationFileExtensionFromNormalized(std::string_view fileName) {
  std::string_view base = getBaseFileNameFromNormalized(fileName);
  for (std::string_view ext : supportedDeclarationExtensions) {
    if (base.ends_with(ext)) {
      return std::string(ext);
    }
  }
  if (base.ends_with(extensionTs)) {
    size_t index = base.find(".d.");
    if (index != std::string_view::npos) {
      return std::string(base.substr(index));
    }
  }
  return "";
}

}  // namespace

std::string getDeclarationFileExtension(std::string_view fileName) {
  return getDeclarationFileExtensionFromNormalized(normalizeSlashes(fileName));
}

}  // namespace tspp::tspath

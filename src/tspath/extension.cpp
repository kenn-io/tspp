// Port of tsc/internal/tspath/extension.go (the functions ported so far).

#include <array>
#include <string>

#include "tspath/path.hpp"

namespace tspp::tspath {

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

// Port of tsc/internal/tsoptions/enummaps.go (the functions ported so far; the maps themselves are generated in
// declarations.gen.cpp).

#include <unordered_set>

#include "core/compileroptions.hpp"
#include "tsoptions/tsoptions.hpp"

namespace tspp::tsoptions {

const std::vector<std::string>& libs() {
  static const std::vector<std::string> value = [] {
    std::vector<std::string> result;
    for (const std::string& key : libMap()->keys()) {
      result.push_back(key);
    }
    return result;
  }();
  return value;
}

namespace {

const std::unordered_set<std::string>& libFilesSet() {
  static const std::unordered_set<std::string> value = [] {
    std::unordered_set<std::string> result;
    for (const std::string& key : libMap()->keys()) {
      result.insert(*libMap()->get(key)->asString());
    }
    return result;
  }();
  return value;
}

}  // namespace

std::optional<std::string> getLibFileName(std::string_view libName) {
  // checks if the libName is a valid lib name or file name and converts the lib name to the filename if needed
  std::string name = tspath::toFileNameLowerCase(libName);
  if (libFilesSet().contains(name)) {
    return name;
  }
  const Any* lib = libMap()->get(name);
  if (lib == nullptr) {
    return std::nullopt;
  }
  return *lib->asString();
}

std::string getDefaultLibFileName(const core::CompilerOptions& options) {
  core::ScriptTarget target = core::getEmitScriptTarget(options);
  for (const auto& [libTarget, name] : targetToLibMap()) {
    if (libTarget == target) {
      return std::string(name);
    }
  }
  return "lib.d.ts";
}

}  // namespace tspp::tsoptions

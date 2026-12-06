// Port of tsc/internal/tsoptions/namemap.go.

#include "gostd/strings.hpp"
#include "tsoptions/tsoptions.hpp"

namespace tspp::tsoptions {

const NameMap& compilerNameMap() {
  static const NameMap map(optionsDeclarations());
  return map;
}

const NameMap& buildNameMap() {
  static const NameMap map(buildOpts());
  return map;
}

NameMap::NameMap(const std::vector<const CommandLineOption*>& optDecls) {
  optionsNames_.reserve(optDecls.size());
  for (const CommandLineOption* option : optDecls) {
    optionsNames_.insert_or_assign(gostd::strings::toLower(option->name), option);
    if (!option->shortName.empty()) {
      shortOptionNames_.insert_or_assign(std::string(option->shortName), std::string(option->name));
    }
  }
}

const CommandLineOption* NameMap::get(std::string_view name) const {
  auto it = optionsNames_.find(gostd::strings::toLower(name));
  return it == optionsNames_.end() ? nullptr : it->second;
}

const CommandLineOption* NameMap::getFromShort(std::string_view shortName) const {
  // returns option only if shortName is a valid short option
  auto it = shortOptionNames_.find(std::string(shortName));
  if (it == shortOptionNames_.end()) {
    return nullptr;
  }
  return get(it->second);
}

const CommandLineOption* NameMap::getOptionDeclarationFromName(std::string_view optionName, bool allowShort) const {
  std::string name = gostd::strings::toLower(optionName);
  // Try to translate short option names to their full equivalents.
  if (allowShort) {
    if (auto it = shortOptionNames_.find(name); it != shortOptionNames_.end() && !it->second.empty()) {
      name = it->second;
    }
  }
  return get(name);
}

}  // namespace tspp::tsoptions

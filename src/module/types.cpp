// Port of tsc/internal/module/types.go (the functions ported so far).

#include "module/module.hpp"

namespace tspp::module {

std::string PackageId::toString() const { return packageName() + "@" + version + peerDependencies; }

std::string PackageId::packageName() const {
  if (!subModuleName.empty()) {
    return name + "/" + subModuleName;
  }
  return name;
}

std::string toString(Extensions e) {
  std::string result;
  auto add = [&](std::string_view name) {
    if (!result.empty()) {
      result += ", ";
    }
    result += name;
  };
  if (core::hasFlag(e, Extensions::TypeScript)) {
    add("TypeScript");
  }
  if (core::hasFlag(e, Extensions::JavaScript)) {
    add("JavaScript");
  }
  if (core::hasFlag(e, Extensions::Declaration)) {
    add("Declaration");
  }
  if (core::hasFlag(e, Extensions::Json)) {
    add("JSON");
  }
  return result;
}

}  // namespace tspp::module

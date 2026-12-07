#pragma once

// Port of tsc/internal/printer/emitresolver.go: the types the declaration emitter and the checker share. The parts
// ported so far.

#include <cstdint>
#include <string>
#include <vector>

#include "ast/node.hpp"

namespace tspp::printer {

enum class SymbolAccessibility : int32_t {
  Accessible,
  NotAccessible,
  CannotBeNamed,
  NotResolved,
};

struct SymbolAccessibilityResult {
  SymbolAccessibility accessibility = SymbolAccessibility::Accessible;
  std::vector<ast::Node*> aliasesToMakeVisible;  // aliases that need to have this symbol visible
  std::string errorSymbolName;                   // Optional - symbol name that results in error
  ast::Node* errorNode = nullptr;                // Optional - node that results in error
  std::string errorModuleName;                   // Optional - If the symbol is not visible from module, module's name
};

}  // namespace tspp::printer

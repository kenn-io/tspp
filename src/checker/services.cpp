// Port of tsc/internal/checker/services.go (the functions ported so far).

#include "ast/utilities.hpp"
#include "checker/checker.hpp"

namespace tspp::checker {

evaluator::Value Checker::getConstantValue(ast::Node* node) {
  if (node->kind == ast::Kind::EnumMember) {
    return getEnumMemberValue(node).value;
  }
  if (symbolNodeLinks_.get(node)->resolvedSymbol == nullptr) {
    checkExpressionCached(node);  // ensure the cached resolved symbol is set
  }
  ast::Symbol* symbol = symbolNodeLinks_.get(node)->resolvedSymbol;
  if (symbol == nullptr && ast::isEntityNameExpression(node)) {
    symbol = resolveEntityName(node, ast::SymbolFlags::Value, true /*ignoreErrors*/, false /*dontResolveAlias*/,
                               nullptr /*location*/);
  }
  if (symbol != nullptr && core::hasFlag(symbol->flags(), ast::SymbolFlags::EnumMember)) {
    // Only property and element accesses of const enums are inlined.
    ast::Node* member = symbol->valueDeclaration();
    if (ast::isEnumConst(member->parent)) {
      return getEnumMemberValue(member).value;
    }
  }
  return {};
}

}  // namespace tspp::checker

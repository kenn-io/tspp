// Port of tsc/internal/checker/emitsupport.go: declaration visibility for declaration emit.

#include <algorithm>
#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"

namespace tspp::checker {

ast::SymbolFlags getMeaningOfEntityNameReference(ast::Node* entityName) {
  ast::Node* parent = entityName->parent;
  // get symbol of the first identifier of the entityName
  if (parent->kind == ast::Kind::TypeQuery ||
      (parent->kind == ast::Kind::ExpressionWithTypeArguments && !ast::isPartOfTypeNode(parent)) ||
      parent->kind == ast::Kind::ComputedPropertyName ||
      (parent->kind == ast::Kind::TypePredicate && parent->asTypePredicateNode()->parameterName == entityName) ||
      parent->kind == ast::Kind::BinaryExpression) {
    // Typeof value
    return ast::SymbolFlags::Value | ast::SymbolFlags::ExportValue;
  }
  if (entityName->kind == ast::Kind::QualifiedName || entityName->kind == ast::Kind::PropertyAccessExpression ||
      parent->kind == ast::Kind::ImportEqualsDeclaration ||
      (parent->kind == ast::Kind::QualifiedName && parent->asQualifiedName()->left == entityName) ||
      (parent->kind == ast::Kind::PropertyAccessExpression && parent->expression() == entityName) ||
      (parent->kind == ast::Kind::ElementAccessExpression && parent->expression() == entityName)) {
    // Left identifier from type reference or TypeAlias
    // Entity name of the import declaration
    return ast::SymbolFlags::Namespace;
  }
  // Type Reference or TypeAlias entity = Identifier
  return ast::SymbolFlags::Type;
}

bool Checker::isDeclarationVisible(ast::Node* node) {
  if (node == nullptr || core::hasFlag(node->flags, ast::NodeFlags::Synthesized)) {
    return false;
  }
  // Printing a type in two files can ask about the same declaration. An
  // explicit request to make an alias visible takes precedence over a cache fill.
  std::atomic_ref visible(declarationLinks_.get(node)->isVisible);
  core::Tristate value = visible.load(std::memory_order_acquire);
  if (value == core::Tristate::Unknown) {
    bool result = determineIfDeclarationIsVisible(node);
    if (visible.compare_exchange_strong(value, result ? core::Tristate::True : core::Tristate::False)) {
      return result;
    }
  }
  return value == core::Tristate::True;
}

bool Checker::determineIfDeclarationIsVisible(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::JSDocCallbackTag:
    case ast::Kind::JSDocTypedefTag:
      // Top-level jsdoc type aliases are considered exported
      // First parent is comment node, second is hosting declaration or token; we only care about those tokens or
      // declarations whose parent is a source file
      return node->parent != nullptr && node->parent->parent != nullptr && node->parent->parent->parent != nullptr &&
             ast::isSourceFile(node->parent->parent->parent);
    case ast::Kind::BindingElement:
      return isDeclarationVisible(node->parent->parent);
    case ast::Kind::VariableDeclaration:
    case ast::Kind::ModuleDeclaration:
    case ast::Kind::ClassDeclaration:
    case ast::Kind::InterfaceDeclaration:
    case ast::Kind::TypeAliasDeclaration:
    case ast::Kind::JSTypeAliasDeclaration:
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::EnumDeclaration:
    case ast::Kind::ImportEqualsDeclaration: {
      if (ast::isVariableDeclaration(node)) {
        if (ast::isBindingPattern(node->name()) && node->name()->elements().empty()) {
          // If the binding pattern is empty, this variable declaration is not visible
          return false;
        }
        // falls through
      }
      // External module augmentation is always visible
      // A @typedef at top-level in an external module is always visible
      if (ast::isExternalModuleAugmentation(node) || ast::isImplicitlyExportedJSDocDeclaration(node)) {
        return true;
      }
      ast::Node* parent = getDeclarationContainer(node);
      // If the node is not exported or it is not ambient module element (except import declaration)
      if (!core::hasFlag(getCombinedModifierFlagsCached(node), ast::ModifierFlags::Export) &&
          !(node->kind != ast::Kind::ImportEqualsDeclaration && parent->kind != ast::Kind::SourceFile &&
            core::hasFlag(parent->flags, ast::NodeFlags::Ambient))) {
        return ast::isGlobalSourceFile(parent);
      }
      // Exported members/ambient module elements (exception import declaration) are visible if parent is visible
      return isDeclarationVisible(parent);
    }
    case ast::Kind::PropertyDeclaration:
    case ast::Kind::PropertySignature:
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
    case ast::Kind::MethodDeclaration:
    case ast::Kind::MethodSignature:
      if (getEffectiveDeclarationFlags(node, ast::ModifierFlags::Private | ast::ModifierFlags::Protected) !=
          ast::ModifierFlags::None) {
        // Private/protected properties/methods are not visible
        return false;
      }
      // Public properties/methods are visible if its parents are visible, so:
      return isDeclarationVisible(node->parent);
    case ast::Kind::Constructor:
    case ast::Kind::ConstructSignature:
    case ast::Kind::CallSignature:
    case ast::Kind::IndexSignature:
    case ast::Kind::Parameter:
    case ast::Kind::ModuleBlock:
    case ast::Kind::FunctionType:
    case ast::Kind::ConstructorType:
    case ast::Kind::TypeLiteral:
    case ast::Kind::TypeReference:
    case ast::Kind::ArrayType:
    case ast::Kind::TupleType:
    case ast::Kind::UnionType:
    case ast::Kind::IntersectionType:
    case ast::Kind::ParenthesizedType:
    case ast::Kind::NamedTupleMember:
      return isDeclarationVisible(node->parent);
    // Default binding, import specifier and namespace import is visible
    // only on demand so by default it is not visible
    case ast::Kind::ImportClause:
    case ast::Kind::NamespaceImport:
    case ast::Kind::ImportSpecifier:
      return false;
    // Type parameters are always visible
    case ast::Kind::TypeParameter:
      return true;
    // Source file and namespace export are always visible
    case ast::Kind::SourceFile:
    case ast::Kind::NamespaceExportDeclaration:
      return true;
    // Export assignments do not create name bindings outside the module
    case ast::Kind::ExportAssignment:
      return false;
    // An `export {X}` (without a module specifier) is itself a visible re-export of
    // the named binding; it contributes to the symbol's external visibility.
    case ast::Kind::ExportSpecifier: {
      ast::Node* exportDecl = node->parent->parent;
      if (ast::isExportDeclaration(exportDecl) && exportDecl->asExportDeclaration()->moduleSpecifier == nullptr) {
        return isDeclarationVisible(exportDecl->parent);
      }
      return false;
    }
    default:
      return false;
  }
}

printer::SymbolAccessibilityResult Checker::isEntityNameVisible(ast::Node* entityName, ast::Node* enclosingDeclaration,
                                                                bool shouldComputeAliasToMakeVisible) {
  if (core::hasFlag(entityName->flags, ast::NodeFlags::Synthesized)) {
    printer::SymbolAccessibilityResult r;
    r.accessibility = printer::SymbolAccessibility::NotAccessible;
    return r;
  }
  ast::SymbolFlags meaning = getMeaningOfEntityNameReference(entityName);
  ast::Node* firstIdentifier = ast::getFirstIdentifier(entityName);
  ast::Symbol* symbol =
      resolveName(enclosingDeclaration, firstIdentifier->text(), meaning, nullptr, false /*isUse*/, false);
  if (symbol != nullptr && core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeParameter) &&
      core::hasFlag(meaning, ast::SymbolFlags::Type)) {
    return printer::SymbolAccessibilityResult{};
  }
  if (symbol == nullptr && ast::isThisIdentifier(firstIdentifier)) {
    ast::Symbol* sym = getSymbolOfDeclaration(ast::getThisContainer(firstIdentifier, false, false));
    if (isSymbolAccessible(sym, enclosingDeclaration, meaning, false).accessibility ==
        printer::SymbolAccessibility::Accessible) {
      return printer::SymbolAccessibilityResult{};
    }
  }
  if (symbol == nullptr) {
    printer::SymbolAccessibilityResult r;
    r.accessibility = printer::SymbolAccessibility::NotResolved;
    r.errorSymbolName = std::string(firstIdentifier->text());
    r.errorNode = firstIdentifier;
    return r;
  }
  if (std::optional<printer::SymbolAccessibilityResult> visible =
          hasVisibleDeclarations(symbol, shouldComputeAliasToMakeVisible);
      visible.has_value()) {
    return *visible;
  }
  printer::SymbolAccessibilityResult r;
  r.accessibility = printer::SymbolAccessibility::NotAccessible;
  r.errorSymbolName = std::string(firstIdentifier->text());
  r.errorNode = firstIdentifier;
  return r;
}

std::optional<printer::SymbolAccessibilityResult> Checker::hasVisibleDeclarations(
    ast::Symbol* symbol, bool shouldComputeAliasToMakeVisible) {
  // Go collects the aliasing statements in a map keyed by node id and returns its values; tspp keeps the first
  // insertion order of the keys.
  std::vector<std::pair<ast::Node*, ast::Node*>> aliasesToMakeVisible;
  auto addVisibleAlias = [&](ast::Node* declaration, ast::Node* aliasingStatement) {
    if (!shouldComputeAliasToMakeVisible) {
      return;
    }
    storeField(declarationLinks_.get(declaration)->isVisible, core::Tristate::True);
    for (auto& entry : aliasesToMakeVisible) {
      if (entry.first == declaration) {
        entry.second = aliasingStatement;
        return;
      }
    }
    aliasesToMakeVisible.emplace_back(declaration, aliasingStatement);
  };
  for (ast::Node* declaration : symbol->declarations()) {
    if (ast::isIdentifier(declaration)) {
      continue;
    }
    if (!isDeclarationVisible(declaration)) {
      // Mark the unexported alias as visible if its parent is visible
      // because these kind of aliases can be used to name types in declaration file
      ast::Node* anyImportSyntax = getAnyImportSyntax(declaration);
      if (anyImportSyntax != nullptr &&
          !ast::hasSyntacticModifier(anyImportSyntax, ast::ModifierFlags::Export) &&  // import clause without export
          isDeclarationVisible(anyImportSyntax->parent)) {
        addVisibleAlias(declaration, anyImportSyntax);
        continue;
      }
      if (ast::isVariableDeclaration(declaration) && ast::isVariableStatement(declaration->parent->parent) &&
          !ast::hasSyntacticModifier(declaration->parent->parent,
                                     ast::ModifierFlags::Export) &&  // unexported variable statement
          isDeclarationVisible(declaration->parent->parent->parent)) {
        addVisibleAlias(declaration, declaration->parent->parent);
        continue;
      }
      if (isLateVisibilityPaintedStatement(declaration) &&  // unexported top-level statement
          !ast::hasSyntacticModifier(declaration, ast::ModifierFlags::Export) &&
          isDeclarationVisible(declaration->parent)) {
        addVisibleAlias(declaration, declaration);
        continue;
      }
      if (ast::isBindingElement(declaration)) {
        ast::Node* p = declaration->parent;
        ast::Node* pp = p != nullptr ? p->parent : nullptr;
        ast::Node* stmt = (pp != nullptr && pp->parent != nullptr) ? pp->parent->parent : nullptr;
        if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias) && ast::isInJSFile(declaration) &&
            pp != nullptr &&  // exported import-like top-level JS require statement
            ast::isVariableDeclaration(pp) && stmt != nullptr && ast::isVariableStatement(stmt) &&
            !ast::hasSyntacticModifier(stmt, ast::ModifierFlags::Export) &&
            stmt->parent != nullptr &&  // check if the thing containing the variable statement is visible (the file)
            isDeclarationVisible(stmt->parent)) {
          addVisibleAlias(declaration, stmt);
          continue;
        }
        if (core::hasFlag(symbol->flags(), ast::SymbolFlags::BlockScopedVariable)) {
          ast::Node* rootDeclaration = ast::walkUpBindingElementsAndPatterns(declaration);
          if (ast::isParameterDeclaration(rootDeclaration)) {
            return std::nullopt;
          }
          ast::Node* variableStatement = rootDeclaration->parent->parent;
          if (!ast::isVariableStatement(variableStatement)) {
            return std::nullopt;
          }
          if (ast::hasSyntacticModifier(variableStatement, ast::ModifierFlags::Export)) {
            continue;  // no alias to add, already exported
          }
          if (!isDeclarationVisible(variableStatement->parent)) {
            return std::nullopt;  // not visible
          }
          addVisibleAlias(declaration, variableStatement);
          continue;
        }
      }
      // Declaration is not visible
      return std::nullopt;
    }
  }
  printer::SymbolAccessibilityResult result;
  for (auto& entry : aliasesToMakeVisible) {
    result.aliasesToMakeVisible.push_back(entry.second);
  }
  return result;
}

bool Checker::requiresAddingImplicitUndefined(ast::Node* declaration, ast::Symbol* symbol,
                                              ast::Node* enclosingDeclaration) {
  if (core::hasFlag(declaration->flags, ast::NodeFlags::Synthesized)) {
    return false;
  }
  switch (declaration->kind) {
    case ast::Kind::PropertyDeclaration:
    case ast::Kind::PropertySignature:
    case ast::Kind::JSDocPropertyTag: {
      if (symbol == nullptr) {
        symbol = getSymbolOfDeclaration(declaration);
      }
      Type* t = getTypeOfSymbol(symbol);
      ReverseMappedSymbolLinks* reverse = reverseMappedSymbolLinks_.tryGet(symbol);
      Type* candidate = core::hasFlag(t->flags, TypeFlags::Union) ? t->types()[0] : t;
      return core::hasFlag(symbol->flags(), ast::SymbolFlags::Property) &&
             core::hasFlag(symbol->flags(), ast::SymbolFlags::Optional) && isOptionalDeclaration(declaration) &&
             reverse != nullptr && reverse->mappedType != nullptr &&
             core::hasFlag(candidate->flags, TypeFlags::Undefined) && candidate != missingType_;
    }
    case ast::Kind::Parameter:
    case ast::Kind::JSDocParameterTag:
      return requiresAddingImplicitUndefinedWorker(declaration, enclosingDeclaration);
    default:
      core::fatal("Node cannot possibly require adding undefined");
  }
}

bool Checker::requiresAddingImplicitUndefinedWorker(ast::Node* parameter, ast::Node* enclosingDeclaration) {
  return (isRequiredInitializedParameter(parameter, enclosingDeclaration) ||
          isOptionalUninitializedParameterProperty(parameter)) &&
         !declaredParameterTypeContainsUndefined(parameter);
}

bool Checker::declaredParameterTypeContainsUndefined(ast::Node* parameter) {
  ast::Node* typeNode = parameter->type();
  if (typeNode == nullptr) {
    return false;
  }
  Type* t = getTypeFromTypeNode(typeNode);
  // allow error type here to avoid confusing errors that the annotation has to contain undefined when it does in
  // cases like this:
  //
  // export function fn(x?: Unresolved | undefined): void {}
  return isErrorType(t) || containsUndefinedType(t);
}

bool Checker::isOptionalUninitializedParameterProperty(ast::Node* parameter) {
  return strictNullChecks_ && isOptionalParameter(parameter) && parameter->initializer() == nullptr &&
         ast::hasSyntacticModifier(parameter, ast::ModifierFlags::ParameterPropertyModifier);
}

bool Checker::isRequiredInitializedParameter(ast::Node* parameter, ast::Node* enclosingDeclaration) {
  if (!strictNullChecks_ || isOptionalParameter(parameter) || parameter->initializer() == nullptr) {
    return false;
  }
  if (ast::hasSyntacticModifier(parameter, ast::ModifierFlags::ParameterPropertyModifier)) {
    return enclosingDeclaration != nullptr && ast::isFunctionLikeDeclaration(enclosingDeclaration);
  }
  return true;
}

}  // namespace tspp::checker

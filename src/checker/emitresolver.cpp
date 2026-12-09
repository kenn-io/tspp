// Port of tsc/internal/checker/emitresolver.go. The parts ported so far.

#include "checker/emitresolver.hpp"

#include <functional>
#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "checker/nodebuilder.hpp"
#include "scanner/utilities.hpp"

namespace tspp::checker {

namespace {

bool isCommonJSModuleExports(ast::Node* node) {
  if (ast::isBinaryExpression(node) && ast::isExpressionStatement(node->parent) &&
      ast::isSourceFile(node->parent->parent) &&
      node->parent->parent->asSourceFile()->commonJSModuleIndicator != nullptr) {
    switch (ast::getAssignmentDeclarationKind(node)) {
      case ast::JSDeclarationKind::ModuleExports:
      case ast::JSDeclarationKind::ExportsProperty:
        return true;
      default:
        break;
    }
  }
  return false;
}

}  // namespace

EmitResolver::EmitResolver(Checker& checker) : checker_(&checker), emitContext_(&checker.declarationEmitContext()) {}

EmitResolver::~EmitResolver() = default;

NodeBuilder& EmitResolver::nodeBuilder() {
  if (requestNodeBuilder_ == nullptr) {
    requestNodeBuilder_ = std::make_unique<NodeBuilder>(checker_, emitContext_);
  }
  return *requestNodeBuilder_;
}

bool EmitResolver::isOptionalParameter(ast::Node* node) { return checker_->isOptionalParameter(node); }

bool EmitResolver::isLateBound(ast::Node* node) {
  if (node == nullptr || core::hasFlag(node->flags, ast::NodeFlags::Synthesized)) {
    return false;
  }
  ast::Symbol* symbol = checker_->getSymbolOfDeclaration(node);
  if (symbol == nullptr) {
    return false;
  }
  return core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Late);
}

evaluator::Result EmitResolver::getEnumMemberValue(ast::Node* node) {
  checker_->computeEnumMemberValues(node->parent);
  if (const EnumMemberLinks* links = checker_->enumMemberLinks_.tryGet(node); links != nullptr) {
    return links->value;
  }
  return evaluator::newResult({}, false, false, false);
}

bool EmitResolver::isDeclarationVisible(ast::Node* node) { return checker_->isDeclarationVisible(node); }

void EmitResolver::precalculateDeclarationEmitVisibility(ast::SourceFile* file) {
  DeclarationFileLinks* links = checker_->declarationFileLinks_.get(file);
  if (links->aliasesMarked) {
    return;
  }
  links->aliasesMarked = true;
  file->forEachChild([this](ast::Node* n) { return aliasMarkingVisitor(n); });
}

bool EmitResolver::aliasMarkingVisitor(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::BinaryExpression:
      if (isCommonJSModuleExports(node) && ast::isIdentifier(node->asBinaryExpression()->right)) {
        markLinkedAliases(node->asBinaryExpression()->right);
      }
      break;
    case ast::Kind::ExportAssignment:
      if (node->expression()->kind == ast::Kind::Identifier) {
        markLinkedAliases(node->expression());
      }
      break;
    case ast::Kind::ExportSpecifier:
      markLinkedAliases(node->propertyNameOrName());
      break;
    default:
      break;
  }
  return node->forEachChild([this](ast::Node* n) { return aliasMarkingVisitor(n); });
}

// Sets the isVisible link on statements the Identifier or ExportName node points at
// Follows chains of import d = a.b.c
void EmitResolver::markLinkedAliases(ast::Node* node) {
  constexpr ast::SymbolFlags all =
      ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace | ast::SymbolFlags::Alias;
  ast::Symbol* exportSymbol = nullptr;
  if (node->kind != ast::Kind::StringLiteral && node->parent != nullptr &&
      (ast::isExportAssignment(node->parent) || isCommonJSModuleExports(node->parent))) {
    exportSymbol = checker_->resolveName(node, node->text(), all, nullptr, false /*isUse*/, false);
  } else if (node->parent->kind == ast::Kind::ExportSpecifier) {
    exportSymbol = checker_->getTargetOfExportSpecifier(node->parent, all, false);
  }
  ankerl::unordered_dense::set<ast::Symbol*> visited;  // guard against circular imports
  while (exportSymbol != nullptr) {
    if (!visited.insert(exportSymbol).second) {
      break;
    }
    ast::Symbol* nextSymbol = nullptr;
    for (ast::Node* declaration : exportSymbol->declarations()) {
      checker_->declarationLinks_.get(declaration)->isVisible = core::Tristate::True;
      if (ast::isInternalModuleImportEqualsDeclaration(declaration)) {
        // Add the referenced top container visible
        ast::Node* internalModuleReference = declaration->asImportEqualsDeclaration()->moduleReference;
        ast::Node* firstIdentifier = ast::getFirstIdentifier(internalModuleReference);
        nextSymbol = checker_->resolveName(declaration, firstIdentifier->text(), all, nullptr, false /*isUse*/, false);
      }
    }
    exportSymbol = nextSymbol;
  }
}

printer::SymbolAccessibilityResult EmitResolver::isEntityNameVisible(ast::Node* entityName,
                                                                     ast::Node* enclosingDeclaration) {
  return checker_->isEntityNameVisible(entityName, enclosingDeclaration, true);
}

bool EmitResolver::isImplementationOfOverload(ast::Node* node) {
  if (core::hasFlag(node->flags, ast::NodeFlags::Synthesized)) {
    return false;
  }
  if (ast::nodeIsPresent(node->body())) {
    if (ast::isGetAccessorDeclaration(node) || ast::isSetAccessorDeclaration(node)) {
      return false;  // Get or set accessors can never be overload implementations, but can have up to 2 signatures
    }
    ast::Symbol* symbol = checker_->getSymbolOfDeclaration(node);
    std::span<Signature* const> signaturesOfSymbol = checker_->getSignaturesOfSymbol(symbol);
    // If this function body corresponds to function with multiple signature, it is implementation of overload
    // e.g.: function foo(a: string): string;
    //       function foo(a: number): number;
    //       function foo(a: any) { // This is implementation of the overloads
    //           return a;
    //       }
    if (signaturesOfSymbol.size() > 1) {
      return true;
    }
    // If there is single signature for the symbol, it is overload if that signature isn't coming from the node
    // e.g.: function foo(a: string): string;
    //       function foo(a: any) { // This is implementation of the overloads
    //           return a;
    //       }
    if (signaturesOfSymbol.size() == 1) {
      Signature* signature = signaturesOfSymbol[0];
      if (signature == checker_->getSignatureOfFullSignatureType(node)) {
        return false;
      }
      ast::Node* declaration = signature->declaration;
      if (declaration != node && !core::hasFlag(declaration->flags, ast::NodeFlags::JSDoc)) {
        return true;
      }
    }
  }
  return false;
}

bool EmitResolver::isImportRequiredByAugmentation(ast::Node* decl) {
  ast::SourceFile* file = ast::getSourceFileOfNode(decl);
  if (ast::nodeSymbol(file) == nullptr) {
    // script file
    return false;
  }
  ast::SourceFile* importTarget = checker_->getExternalModuleFileFromDeclaration(decl);
  if (importTarget == nullptr) {
    return false;
  }
  if (importTarget == file) {
    return false;
  }
  ast::SymbolTable* exports = checker_->getExportsOfModule(ast::nodeSymbol(file));
  for (size_t i = 0; exports != nullptr && i < exports->size(); ++i) {
    ast::Symbol* s = exports->symbolAt(i);
    ast::Symbol* merged = checker_->getMergedSymbol(s);
    if (merged != s) {
      for (ast::Node* d : merged->declarations()) {
        if (ast::getSourceFileOfNode(d) == importTarget) {
          return true;
        }
      }
    }
  }
  return false;
}

bool EmitResolver::isDefinitelyReferenceToGlobalSymbolObject(ast::Node* node) {
  if (!ast::isPropertyAccessExpression(node) || !ast::isIdentifier(node->name()) ||
      (!ast::isPropertyAccessExpression(node->expression()) && !ast::isIdentifier(node->expression()))) {
    return false;
  }
  if (node->expression()->kind == ast::Kind::Identifier) {
    if (node->expression()->text() != "Symbol") {
      return false;
    }
    // Exactly `Symbol.something` and `Symbol` either does not resolve or definitely resolves to the global Symbol
    return checker_->getResolvedSymbol(node->expression()) ==
           checker_->getGlobalSymbol("Symbol", ast::SymbolFlags::Value | ast::SymbolFlags::ExportValue,
                                     nullptr /*diagnostic*/);
  }
  if (node->expression()->expression()->kind != ast::Kind::Identifier ||
      node->expression()->expression()->text() != "globalThis" || node->expression()->name()->text() != "Symbol") {
    return false;
  }
  // Exactly `globalThis.Symbol.something` and `globalThis` resolves to the global `globalThis`
  return checker_->getResolvedSymbol(node->expression()->expression()) == checker_->globalThisSymbol_;
}

bool EmitResolver::isLiteralConstDeclaration(ast::Node* node) {
  if (core::hasFlag(node->flags, ast::NodeFlags::Synthesized)) {
    return false;
  }
  if (isDeclarationReadonly(node) ||
      (ast::isVariableDeclaration(node) &&
       (ast::getCombinedNodeFlags(node) & ast::NodeFlags::BlockScoped) == ast::NodeFlags::Const)) {
    ast::Symbol* s = checker_->getSymbolOfDeclaration(node);
    if (s == nullptr) {
      return false;
    }
    return isFreshLiteralType(checker_->getTypeOfSymbol(s));
  }
  return false;
}

bool EmitResolver::isExpandoFunctionDeclaration(ast::Node* node) {
  // this is substantially different from strada, but so is expando property checking
  for (ast::Symbol* p : getPropertiesOfContainerFunction(node)) {
    if (ast::isExpandoPropertyDeclaration(p->valueDeclaration())) {
      return true;
    }
  }
  return false;
}

printer::SymbolAccessibilityResult EmitResolver::isSymbolAccessible(ast::Symbol* symbol,
                                                                    ast::Node* enclosingDeclaration,
                                                                    ast::SymbolFlags meaning,
                                                                    bool shouldComputeAliasToMarkVisible) {
  return checker_->isSymbolAccessible(symbol, enclosingDeclaration, meaning, shouldComputeAliasToMarkVisible);
}

ast::ModifierFlags EmitResolver::getEffectiveDeclarationFlags(ast::Node* node, ast::ModifierFlags flags) {
  return checker_->getEffectiveDeclarationFlags(node, flags);
}

bool EmitResolver::requiresAddingImplicitUndefined(ast::Node* node, ast::Symbol* symbol,
                                                   ast::Node* enclosingDeclaration) {
  return checker_->requiresAddingImplicitUndefined(node, symbol, enclosingDeclaration);
}

void EmitResolver::recordNotPorted(std::string_view fn) { checker_->recordNotPorted(fn); }

void EmitResolver::markLinkedReferencesRecursively(ast::SourceFile* file) {
  if (!ast::isParseTreeNode(file)) {
    return;
  }
  std::function<bool(ast::Node*)> visit = [&](ast::Node* n) {
    if (ast::isImportEqualsDeclaration(n) && !core::hasFlag(n->modifierFlags(), ast::ModifierFlags::Export)) {
      return false;  // These are deferred and marked in a chain when referenced.
    }
    if (ast::isImportDeclaration(n)) {
      return false;  // Likewise, these are what marking other nodes ultimately marks.
    }
    checker_->markLinkedReferences(n, ReferenceHint::Unspecified, nullptr /*propSymbol*/, nullptr /*parentType*/);
    n->forEachChild(visit);
    return false;
  };
  file->forEachChild(visit);
}

std::string EmitResolver::getElementAccessExpressionName(ast::Node* expression) {
  return checker_->tryGetElementAccessExpressionName(expression).value_or(std::string());
}

// Go referenceResolver.GetReferencedValueDeclaration. A name written as a string literal resolves where the literal
// is, as Go resolves the identifier it makes from it.
ast::Node* EmitResolver::getReferencedValueDeclaration(ast::Node* node) {
  ast::Symbol* symbol = ast::isIdentifier(node) ? checker_->getResolvedSymbolOrNil(node) : nullptr;
  if (symbol == nullptr) {
    symbol = checker_->resolveName(node, node->text(),
                                   ast::SymbolFlags::ExportValue | ast::SymbolFlags::Value | ast::SymbolFlags::Alias,
                                   nullptr /*nameNotFoundMessage*/, false /*isUse*/, false /*excludeGlobals*/);
  }
  if (symbol == nullptr) {
    return nullptr;
  }
  return checker_->getExportSymbolOfValueSymbolIfExported(symbol)->valueDeclaration();
}

ast::Node* EmitResolver::getReferencedMemberValueDeclaration(ast::Node* node) {
  // member references are `this.something` or `this[something]`, so should always simply have a resolved symbol
  ast::Symbol* s = checker_->getResolvedSymbolOrNil(node);
  if (s == nullptr && ast::nodeSymbol(node) != nullptr) {
    // might be a declaration instead of a ref, get the merged declaration symbol
    s = checker_->getMergedSymbol(ast::nodeSymbol(node));
  }
  if (s == nullptr) {
    return nullptr;
  }
  return checker_->getExportSymbolOfValueSymbolIfExported(s)->valueDeclaration();
}

ast::Node* EmitResolver::createReturnTypeOfSignatureDeclaration(ast::Node* signatureDeclaration,
                                                                ast::Node* enclosingDeclaration,
                                                                nodebuilder::Flags flags,
                                                                nodebuilder::InternalFlags internalFlags,
                                                                nodebuilder::SymbolTracker* tracker) {
  return nodeBuilder().serializeReturnTypeForSignature(signatureDeclaration, enclosingDeclaration, flags, internalFlags,
                                                       tracker);
}

std::vector<ast::Node*> EmitResolver::createTypeParametersOfSignatureDeclaration(
    ast::Node* signatureDeclaration, ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
    nodebuilder::InternalFlags internalFlags, nodebuilder::SymbolTracker* tracker) {
  return nodeBuilder().serializeTypeParametersForSignature(signatureDeclaration, enclosingDeclaration, flags,
                                                           internalFlags, tracker);
}

ast::Node* EmitResolver::createTypeOfDeclaration(ast::Node* declaration, ast::Node* enclosingDeclaration,
                                                 nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                                 nodebuilder::SymbolTracker* tracker) {
  // Get type of the symbol if this is the valid symbol otherwise get type at location
  ast::Symbol* symbol = checker_->getSymbolOfDeclaration(declaration);
  return nodeBuilder().serializeTypeForDeclaration(declaration, symbol, enclosingDeclaration,
                                                   flags | nodebuilder::Flags::MultilineObjectLiterals, internalFlags,
                                                   tracker);
}

ast::Node* EmitResolver::createLiteralConstValue(ast::Node* node, nodebuilder::SymbolTracker* tracker) {
  Checker& c = *checker_;
  Type* t = c.getTypeOfSymbol(c.getSymbolOfDeclaration(node));
  if (t == nullptr) {
    return nullptr;
  }
  ast::NodeFactory& f = emitContext_->factory();
  ast::Node* enumResult = nullptr;
  if (core::hasFlag(t->flags, TypeFlags::EnumLike)) {
    enumResult = nodeBuilder().symbolToExpression(t->symbol, ast::SymbolFlags::Value, node, nodebuilder::Flags::None,
                                                  nodebuilder::InternalFlags::None, tracker);
    // What about regularTrueType/regularFalseType - since those aren't fresh, we never make initializers from them
  } else if (t == c.trueType_) {
    enumResult = f.newKeywordExpression(ast::Kind::TrueKeyword);
  } else if (t == c.falseType_) {
    enumResult = f.newKeywordExpression(ast::Kind::FalseKeyword);
  }
  if (enumResult != nullptr) {
    return enumResult;
  }
  if (!core::hasFlag(t->flags, TypeFlags::Literal)) {
    return nullptr;  // non-literal type
  }
  const LiteralValue& value = t->asLiteralType()->value;
  if (const auto* str = std::get_if<std::string_view>(&value)) {
    return f.newStringLiteral(*str, ast::TokenFlags::None);
  }
  if (const auto* num = std::get_if<jsnum::Number>(&value)) {
    if (num->isInf()) {
      if (num->value > 0) {
        return f.newIdentifier("Infinity");
      }
      return f.newPrefixUnaryExpression(ast::Kind::MinusToken, f.newIdentifier("Infinity"));
    }
    if (num->isNaN()) {
      return f.newIdentifier("NaN");
    }
    if (num->abs() != *num) {
      std::string text = num->toString();
      return f.newPrefixUnaryExpression(ast::Kind::MinusToken,
                                        f.newNumericLiteral(std::string_view(text).substr(1), ast::TokenFlags::None));
    }
    return f.newNumericLiteral(num->toString(), ast::TokenFlags::None);
  }
  if (const auto* big = std::get_if<BigIntValue>(&value)) {
    return f.newBigIntLiteral(big->toPseudoBigInt().toString() + "n", ast::TokenFlags::None);
  }
  if (const auto* b = std::get_if<bool>(&value)) {
    return f.newKeywordExpression(*b ? ast::Kind::TrueKeyword : ast::Kind::FalseKeyword);
  }
  core::fatal("unhandled literal const value kind");
}

ast::Node* EmitResolver::createTypeOfExpression(ast::Node* expression, ast::Node* enclosingDeclaration,
                                                nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                                nodebuilder::SymbolTracker* tracker) {
  return nodeBuilder().serializeTypeForExpression(
      expression, enclosingDeclaration, flags | nodebuilder::Flags::MultilineObjectLiterals, internalFlags, tracker);
}

std::vector<ast::Node*> EmitResolver::createLateBoundIndexSignatures(ast::Node* container,
                                                                     ast::Node* enclosingDeclaration,
                                                                     nodebuilder::Flags flags,
                                                                     nodebuilder::InternalFlags internalFlags,
                                                                     nodebuilder::SymbolTracker* tracker) {
  Checker& c = *checker_;
  ast::NodeFactory& f = emitContext_->factory();
  ast::Symbol* sym = ast::nodeSymbol(container);
  std::vector<IndexInfo*> staticInfos;
  for (IndexInfo* info : c.getIndexInfosOfType(c.getTypeOfSymbol(sym))) {
    staticInfos.push_back(info);
  }
  std::vector<IndexInfo*> instanceInfos;
  if (ast::Symbol* instanceIndexSymbol = c.getIndexSymbol(sym); instanceIndexSymbol != nullptr) {
    std::vector<ast::Symbol*> siblingSymbols;
    if (ast::SymbolTable* members = c.getMembersOfSymbol(sym); members != nullptr) {
      for (size_t i = 0; i < members->size(); ++i) {
        siblingSymbols.push_back(members->symbolAt(i));
      }
    }
    for (IndexInfo* info : c.getIndexInfosOfIndexSymbol(instanceIndexSymbol, siblingSymbols)) {
      instanceInfos.push_back(info);
    }
  }

  NodeBuilder& requestNodeBuilder = nodeBuilder();

  std::vector<ast::Node*> result;
  bool isStatic = true;
  for (const std::vector<IndexInfo*>* infoList : {&staticInfos, &instanceInfos}) {
    for (IndexInfo* info : *infoList) {
      if (info->declaration != nullptr) {
        continue;
      }
      if (info == c.anyBaseTypeIndexInfo_) {
        continue;  // inherited, but looks like a late-bound signature because it has no declarations
      }
      if (!info->components.empty()) {
        bool allComponentComputedNamesSerializable =
            enclosingDeclaration != nullptr && std::ranges::all_of(info->components, [&](ast::Node* comp) {
              return comp->name() != nullptr && ast::isComputedPropertyName(comp->name()) &&
                     ast::isEntityNameExpression(comp->name()->expression()) &&
                     c.isEntityNameVisible(comp->name()->expression(), enclosingDeclaration, false).accessibility ==
                         printer::SymbolAccessibility::Accessible;
            });
        if (allComponentComputedNamesSerializable) {
          for (ast::Node* comp : info->components) {
            if (c.hasLateBindableName(comp)) {
              // skip late bound props that contribute to the index signature - they'll be preserved via other means
              continue;
            }
            ast::Node* firstIdentifier = ast::getFirstIdentifier(comp->name()->expression());
            ast::Symbol* name = c.resolveName(
                firstIdentifier, firstIdentifier->text(), ast::SymbolFlags::Value | ast::SymbolFlags::ExportValue,
                nullptr /*nameNotFoundMessage*/, true /*isUse*/, false /*excludeGlobals*/);
            if (name != nullptr) {
              tracker->trackSymbol(name, enclosingDeclaration, ast::SymbolFlags::Value);
            }
            std::vector<ast::Node*> mods;
            if (isStatic) {
              mods.push_back(f.newModifier(ast::Kind::StaticKeyword));
            }
            if (info->isReadonly) {
              mods.push_back(f.newModifier(ast::Kind::ReadonlyKeyword));
            }
            ast::Node* decl = f.newPropertyDeclaration(
                mods.empty() ? nullptr : f.newModifierList(mods), comp->name(), comp->questionToken(),
                requestNodeBuilder.typeToTypeNode(c.getTypeOfSymbol(ast::nodeSymbol(comp)), enclosingDeclaration, flags,
                                                  internalFlags, tracker),
                nullptr);
            result.push_back(decl);
          }
          continue;
        }
      }
      ast::Node* node = requestNodeBuilder.indexInfoToIndexSignatureDeclaration(info, enclosingDeclaration, flags,
                                                                                internalFlags, tracker);
      if (node != nullptr && isStatic) {
        std::vector<ast::Node*> modNodes{f.newModifier(ast::Kind::StaticKeyword)};
        if (ast::ModifierList* existing = node->modifiers(); existing != nullptr) {
          modNodes.insert(modNodes.end(), existing->nodes.begin(), existing->nodes.end());
        }
        node = f.updateIndexSignatureDeclaration(node->asIndexSignatureDeclaration(), f.newModifierList(modNodes),
                                                 node->parameterList(), node->type());
      }
      if (node != nullptr) {
        result.push_back(node);
      }
    }
    isStatic = false;
  }
  return result;
}

evaluator::Value EmitResolver::getConstantValue(ast::Node* node) { return checker_->getConstantValue(node); }

std::span<ast::Symbol* const> EmitResolver::getPropertiesOfContainerFunction(ast::Node* node) {
  if (node == nullptr) {
    return {};
  }
  ast::Symbol* s = checker_->getSymbolOfDeclaration(node);
  if (s == nullptr) {
    return {};
  }
  return checker_->getPropertiesOfType(checker_->getTypeOfSymbol(s));
}

ast::Node* EmitResolver::tryJSTypeNodeToTypeNode(ast::Node* typeNode, ast::Node* enclosingDeclaration,
                                                 nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                                 nodebuilder::SymbolTracker* tracker) {
  return nodeBuilder().tryJSTypeNodeToTypeNode(typeNode, enclosingDeclaration, flags, internalFlags, tracker);
}

// IsThisPropertyAssignmentDeclarationRedundant reports whether a JS `this.<name> = ...` expando assignment should be
// omitted from declaration emit because the member it would synthesize is already provided by an `extends` base type.
bool EmitResolver::isThisPropertyAssignmentDeclarationRedundant(ast::Node* node) {
  if (node == nullptr) {
    return false;
  }
  ast::Symbol* s = checker_->getSymbolOfDeclaration(node);
  if (s == nullptr || s->parent() == nullptr) {
    return false;
  }
  Type* parentType = checker_->getDeclaredTypeOfSymbol(s->parent());
  if (parentType == nullptr) {
    return false;
  }
  for (Type* base : checker_->getBaseTypes(parentType)) {
    ast::Symbol* baseProp = checker_->getPropertyOfType(base, s->name());
    if (baseProp == nullptr) {
      continue;
    }
    if (core::hasFlag(baseProp->flags(),
                      ast::SymbolFlags::Accessor | ast::SymbolFlags::Method | ast::SymbolFlags::Function)) {
      return true;
    }
    if (checker_->isReadonlySymbol(baseProp) == checker_->isReadonlySymbol(s) &&
        core::hasFlag(s->flags(), ast::SymbolFlags::Optional) ==
            core::hasFlag(baseProp->flags(), ast::SymbolFlags::Optional) &&
        checker_->isTypeIdenticalTo(checker_->getTypeOfSymbol(s), checker_->getTypeOfSymbol(baseProp))) {
      return true;
    }
  }
  return false;
}

// The node builder's pseudochecker, which the checker owns.

pseudochecker::PseudoChecker& Checker::pseudoChecker() {
  if (pseudoChecker_ == nullptr) {
    pseudoChecker_ = std::make_unique<pseudochecker::PseudoChecker>(strictNullChecks_, exactOptionalPropertyTypes_);
  }
  return *pseudoChecker_;
}

}  // namespace tspp::checker

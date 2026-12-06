// Port of tsc/internal/checker/checker.go, part 2 (lines ~5900..~14260: variables, expressions, operators,
// identifiers).

#include <cmath>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "binder/binder.hpp"
#include "checker/checker.hpp"
#include "core/compileroptions.hpp"
#include "diagnostics/messages.gen.hpp"
#include "jsnum/pseudobigint.hpp"
#include "jsnum/string.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"

namespace tspp::checker {

namespace {

enum class DeclarationSpaces : uint8_t {
  None = 0,
  ExportType = 1 << 0,
  ExportValue = 1 << 1,
  ExportNamespace = 1 << 2,
};
TSPP_BITMASK(DeclarationSpaces)

ast::ModifierFlags getSelectedModifierFlags(ast::Node* node, ast::ModifierFlags flags) {
  return ast::getCombinedModifierFlags(node) & flags;
}

ast::Node* getEnclosingContainer(ast::Node* node) {
  return ast::findAncestor(node->parent, [](ast::Node* n) {
    return core::hasFlag(binder::getContainerFlags(n), binder::ContainerFlags::IsContainer);
  });
}

ast::Node* getDeclarationContainer(ast::Node* node) {
  ast::Node* found = ast::findAncestor(ast::getRootDeclaration(node), [](ast::Node* n) {
    switch (n->kind) {
      case ast::Kind::VariableDeclaration:
      case ast::Kind::VariableDeclarationList:
      case ast::Kind::ImportSpecifier:
      case ast::Kind::NamedImports:
      case ast::Kind::NamespaceImport:
      case ast::Kind::ImportClause:
        return false;
      default:
        return true;
    }
  });
  return found != nullptr ? found->parent : nullptr;
}

bool isLiteralExpressionOfObject(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::ObjectLiteralExpression:
    case ast::Kind::ArrayLiteralExpression:
    case ast::Kind::RegularExpressionLiteral:
    case ast::Kind::FunctionExpression:
    case ast::Kind::ClassExpression:
      return true;
    default:
      return false;
  }
}

bool isConstEnumObjectType(const Type* t) {
  return t->symbol != nullptr && core::hasFlag(t->symbol->flags(), ast::SymbolFlags::ConstEnum) &&
         !core::hasFlag(t->flags, TypeFlags::EnumLike);
}

bool isTemplateLiteralContextNode(ast::Node* node) {
  ast::Node* parent = node->parent;
  if (parent == nullptr) {
    return false;
  }
  return (ast::isParenthesizedExpression(parent) && isTemplateLiteralContextNode(parent)) ||
         (ast::isElementAccessExpression(parent) && parent->asElementAccessExpression()->argumentExpression == node);
}

bool isSimpleConstContext(ast::Node* node) {
  ast::Node* parent = node->parent;
  if (parent == nullptr) {
    return false;
  }
  if (ast::isConstAssertion(parent)) {
    return true;
  }
  if (ast::isParenthesizedExpression(parent) || ast::isArrayLiteralExpression(parent) || ast::isSpreadElement(parent)) {
    return isSimpleConstContext(parent);
  }
  if (ast::isPropertyAssignment(parent) || ast::isShorthandPropertyAssignment(parent) || ast::isTemplateSpan(parent)) {
    return parent->parent != nullptr && isSimpleConstContext(parent->parent);
  }
  return false;
}

bool hasDecoratorsOnNode(ast::Node* node) {
  for (ast::Node* mod : node->modifierNodes()) {
    if (mod->kind == ast::Kind::Decorator) {
      return true;
    }
  }
  return false;
}

bool isInPropertyInitializerOrClassStaticBlock(ast::Node* node) {
  return ast::findAncestorOrQuit(node, [](ast::Node* n) {
           if (ast::isFunctionLikeDeclaration(n) && !ast::isArrowFunction(n)) {
             return ast::FindAncestorResult::Quit;
           }
           if (ast::isPropertyDeclaration(n) || ast::isClassStaticBlockDeclaration(n)) {
             return ast::FindAncestorResult::True;
           }
           return ast::FindAncestorResult::False;
         }) != nullptr;
}

}  // namespace

void Checker::checkVariableStatement(ast::Node* node) {
  ast::VariableStatement* varStatement = node->asVariableStatement();
  ast::Node* declarationList = varStatement->declarationList;
  if (!checkGrammarModifiers(node) &&
      !checkGrammarVariableDeclarationList(declarationList->asVariableDeclarationList())) {
    checkGrammarForDisallowedBlockScopedVariableStatement(varStatement);
  }
  checkVariableDeclarationList(declarationList);
}

void Checker::checkVariableDeclarationList(ast::Node* node) {
  ast::NodeFlags blockScopeKind = ast::getCombinedNodeFlags(node) & ast::NodeFlags::BlockScoped;
  if (blockScopeKind == ast::NodeFlags::Using || blockScopeKind == ast::NodeFlags::AwaitUsing) {
    recordNotPorted("checkVariableDeclarationList.using");
  }
  checkSourceElements(node->asVariableDeclarationList()->declarations->nodes);
}

void Checker::checkVariableDeclaration(ast::Node* node) {
  checkGrammarVariableDeclaration(node->asVariableDeclaration());
  checkVariableLikeDeclaration(node);
}

void Checker::checkVariableLikeDeclaration(ast::Node* node) {
  if (ast::canHaveDecorators(node) && hasDecoratorsOnNode(node)) {
    recordNotPorted("checkDecorators");
  }
  ast::Node* name = node->name();
  if (name == nullptr) {
    return;
  }
  ast::Node* typeNode = node->type();
  ast::Node* initializer = node->initializer();
  if (!ast::isBindingElement(node)) {
    checkSourceElement(typeNode);
  }
  if (ast::isComputedPropertyName(name)) {
    recordNotPorted("checkComputedPropertyName");
    if (initializer != nullptr) {
      checkExpressionCached(initializer);
    }
  }
  if (ast::isBindingElement(node)) {
    recordNotPorted("checkVariableLikeDeclaration.bindingElement");
    return;
  }
  if (ast::isBindingPattern(name)) {
    recordNotPorted("checkVariableLikeDeclaration.bindingPattern");
    return;
  }
  if (initializer != nullptr && ast::isPartOfParameterDeclaration(node)) {
    ast::Node* fn = ast::getContainingFunction(node);
    if (fn != nullptr && ast::nodeIsMissing(fn->body())) {
      error(node, diagnostics::A_parameter_initializer_is_only_allowed_in_a_function_or_constructor_implementation);
      return;
    }
  }
  ast::Symbol* symbol = getSymbolOfDeclaration(node);
  if (symbol == nullptr) {
    return;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias) && ast::isVariableDeclarationInitializedToRequire(node)) {
    recordNotPorted("checkAliasSymbol");
    return;
  }
  if (ast::isBigIntLiteral(name)) {
    error(name, diagnostics::A_bigint_literal_cannot_be_used_as_a_property_name);
  }
  Type* t = convertAutoToAny(getTypeOfSymbol(symbol));
  if (node == symbol->valueDeclaration()) {
    if (initializer != nullptr &&
        !(node->parent != nullptr && node->parent->parent != nullptr && ast::isForInStatement(node->parent->parent))) {
      Type* initializerType = checkExpressionCached(initializer);
      checkTypeAssignableToAndOptionallyElaborate(initializerType, t, node, initializer, nullptr /*headMessage*/,
                                                  nullptr);
      ast::NodeFlags blockScopeKind = getCombinedNodeFlagsCached(node) & ast::NodeFlags::BlockScoped;
      if (blockScopeKind == ast::NodeFlags::AwaitUsing || blockScopeKind == ast::NodeFlags::Using) {
        recordNotPorted("checkVariableLikeDeclaration.using");
      }
    }
    if (symbol->declarations().size() > 1) {
      for (ast::Node* d : symbol->declarations()) {
        if (d != node && ast::isVariableLike(d) && !areDeclarationFlagsIdentical(d, node)) {
          error(name, diagnostics::All_declarations_of_0_must_have_identical_modifiers,
                {scanner::declarationNameToString(name)});
          break;
        }
      }
    }
  } else {
    Type* declarationType = convertAutoToAny(getWidenedTypeForVariableLikeDeclaration(node, false /*reportErrors*/));
    if (!isErrorType(t) && !isErrorType(declarationType) && !isTypeIdenticalTo(t, declarationType) &&
        !core::hasFlag(symbol->flags(), ast::SymbolFlags::Assignment)) {
      errorNextVariableOrPropertyDeclarationMustHaveSameType(symbol->valueDeclaration(), t, node, declarationType);
    }
    if (initializer != nullptr) {
      checkTypeAssignableToAndOptionallyElaborate(checkExpressionCached(initializer), declarationType, node,
                                                  initializer, nullptr /*headMessage*/, nullptr);
    }
    if (symbol->valueDeclaration() != nullptr && !areDeclarationFlagsIdentical(node, symbol->valueDeclaration())) {
      error(name, diagnostics::All_declarations_of_0_must_have_identical_modifiers,
            {scanner::declarationNameToString(name)});
    }
  }
  if (!ast::isPropertyDeclaration(node) && !ast::isPropertySignatureDeclaration(node)) {
    checkExportsOnMergedDeclarations(node);
    if (ast::isVariableDeclaration(node) || ast::isBindingElement(node)) {
      checkVarDeclaredNamesNotShadowed(node);
    }
    checkCollisionsForDeclarationName(node, node->name());
  }
}

void Checker::errorNextVariableOrPropertyDeclarationMustHaveSameType(ast::Node* firstDeclaration, Type* firstType,
                                                                     ast::Node* nextDeclaration, Type* nextType) {
  ast::Node* nextDeclarationName = ast::getNameOfDeclaration(nextDeclaration);
  const diagnostics::Message& message =
      (ast::isPropertyDeclaration(nextDeclaration) || ast::isPropertySignatureDeclaration(nextDeclaration))
          ? diagnostics::
                Subsequent_property_declarations_must_have_the_same_type_Property_0_must_be_of_type_1_but_here_has_type_2
          : diagnostics::
                Subsequent_variable_declarations_must_have_the_same_type_Variable_0_must_be_of_type_1_but_here_has_type_2;
  std::string declName = scanner::declarationNameToString(nextDeclarationName);
  ast::DiagnosticPtr err =
      error(nextDeclarationName, message, {declName, typeToString(firstType), typeToString(nextType)});
  if (firstDeclaration != nullptr) {
    err->addRelatedInfo(newDiagnosticForNode(firstDeclaration, diagnostics::X_0_was_also_declared_here, {declName}));
  }
}

void Checker::checkVarDeclaredNamesNotShadowed(ast::Node* node) {
  if (core::hasFlag(getCombinedNodeFlagsCached(node), ast::NodeFlags::BlockScoped) ||
      ast::isPartOfParameterDeclaration(node)) {
    return;
  }
  ast::Symbol* symbol = getSymbolOfDeclaration(node);
  ast::Node* name = node->name();
  if (symbol != nullptr && core::hasFlag(symbol->flags(), ast::SymbolFlags::FunctionScopedVariable)) {
    TSPP_ASSERT(ast::isIdentifier(name), "Identifier expected");
    ast::Symbol* localDeclarationSymbol =
        resolveName(node, name->text(), ast::SymbolFlags::Variable, nullptr /*nameNotFoundMessage*/, false /*isUse*/,
                    false /*excludeGlobals*/);
    if (localDeclarationSymbol != nullptr && localDeclarationSymbol != symbol &&
        core::hasFlag(localDeclarationSymbol->flags(), ast::SymbolFlags::BlockScopedVariable)) {
      ast::Node* valDecl = localDeclarationSymbol->valueDeclaration();
      ast::NodeFlags valFlags = valDecl != nullptr ? getCombinedNodeFlagsCached(valDecl) : ast::NodeFlags::None;
      if (core::hasFlag(valFlags, ast::NodeFlags::BlockScoped)) {
        ast::Node* varDeclList =
            ast::findAncestor(valDecl, [](ast::Node* n) { return n->kind == ast::Kind::VariableDeclarationList; });
        ast::Node* container = nullptr;
        if (varDeclList != nullptr && varDeclList->parent != nullptr && ast::isVariableStatement(varDeclList->parent) &&
            varDeclList->parent->parent != nullptr) {
          container = varDeclList->parent->parent;
        }
        bool namesShareScope =
            container != nullptr &&
            ((ast::isBlock(container) && container->parent != nullptr && ast::isFunctionLike(container->parent)) ||
             ast::isModuleBlock(container) || ast::isModuleDeclaration(container) || ast::isSourceFile(container));
        if (!namesShareScope) {
          std::string symName = symbolToString(localDeclarationSymbol);
          error(node,
                diagnostics::Cannot_initialize_outer_scoped_variable_0_in_the_same_scope_as_block_scoped_declaration_1,
                {symName, symName});
        }
      }
    }
  }
}

bool Checker::areDeclarationFlagsIdentical(ast::Node* left, ast::Node* right) {
  if ((ast::isParameterDeclaration(left) && ast::isVariableDeclaration(right)) ||
      (ast::isVariableDeclaration(left) && ast::isParameterDeclaration(right))) {
    return true;
  }
  if (isOptionalDeclaration(left) != isOptionalDeclaration(right)) {
    return false;
  }
  ast::ModifierFlags interestingFlags = ast::ModifierFlags::Private | ast::ModifierFlags::Protected |
                                        ast::ModifierFlags::Async | ast::ModifierFlags::Abstract |
                                        ast::ModifierFlags::Readonly | ast::ModifierFlags::Static;
  return getSelectedModifierFlags(left, interestingFlags) == getSelectedModifierFlags(right, interestingFlags);
}

void Checker::checkExportsOnMergedDeclarations(ast::Node* node) {
  ast::Symbol* symbol = ast::nodeLocalSymbol(node);
  if (symbol == nullptr) {
    symbol = getSymbolOfDeclaration(node);
    if (symbol == nullptr || symbol->exportSymbol() == nullptr) {
      return;
    }
  }
  if (symbol->declarations().size() < 2 || !mergedExportsChecked_.insert(symbol).second) {
    return;
  }

  auto getDeclarationSpaces = [this](ast::Node* decl) -> DeclarationSpaces {
    switch (decl->kind) {
      case ast::Kind::InterfaceDeclaration:
      case ast::Kind::TypeAliasDeclaration:
      case ast::Kind::JSTypeAliasDeclaration:
      case ast::Kind::JSDocTypedefTag:
      case ast::Kind::JSDocCallbackTag:
        return DeclarationSpaces::ExportType;
      case ast::Kind::ModuleDeclaration:
        if (ast::isAmbientModule(decl) ||
            ast::getModuleInstanceState(decl) != ast::ModuleInstanceState::NonInstantiated) {
          return DeclarationSpaces::ExportNamespace | DeclarationSpaces::ExportValue;
        }
        return DeclarationSpaces::ExportNamespace;
      case ast::Kind::ClassDeclaration:
      case ast::Kind::EnumDeclaration:
      case ast::Kind::EnumMember:
        return DeclarationSpaces::ExportType | DeclarationSpaces::ExportValue;
      case ast::Kind::SourceFile:
        return DeclarationSpaces::ExportType | DeclarationSpaces::ExportValue | DeclarationSpaces::ExportNamespace;
      case ast::Kind::VariableDeclaration:
      case ast::Kind::BindingElement:
      case ast::Kind::FunctionDeclaration:
      case ast::Kind::ImportSpecifier:
        return DeclarationSpaces::ExportValue;
      case ast::Kind::MethodSignature:
      case ast::Kind::PropertySignature:
        return DeclarationSpaces::ExportType;
      default:
        recordNotPorted("getDeclarationSpaces");
        return DeclarationSpaces::None;
    }
  };

  auto getEffectiveDeclFlags = [this](ast::Node* n, ast::ModifierFlags flagsToCheck) -> ast::ModifierFlags {
    ast::ModifierFlags flags = getCombinedModifierFlagsCached(n);
    if (n->parent != nullptr && !ast::isInterfaceDeclaration(n->parent) && !ast::isClassDeclaration(n->parent) &&
        !ast::isClassExpression(n->parent) && core::hasFlag(n->flags, ast::NodeFlags::Ambient)) {
      ast::Node* container = getEnclosingContainer(n);
      if (container != nullptr && core::hasFlag(container->flags, ast::NodeFlags::ExportContext) &&
          !core::hasFlag(flags, ast::ModifierFlags::Ambient) &&
          !(ast::isModuleBlock(n->parent) && ast::isGlobalScopeAugmentation(n->parent->parent))) {
        flags |= ast::ModifierFlags::Export;
      }
      flags |= ast::ModifierFlags::Ambient;
    }
    return flags & flagsToCheck;
  };

  DeclarationSpaces exportedDeclarationSpaces = DeclarationSpaces::None;
  DeclarationSpaces nonExportedDeclarationSpaces = DeclarationSpaces::None;
  DeclarationSpaces defaultExportedDeclarationSpaces = DeclarationSpaces::None;
  for (ast::Node* d : symbol->declarations()) {
    DeclarationSpaces declarationSpaces = getDeclarationSpaces(d);
    ast::ModifierFlags effectiveDeclarationFlags =
        getEffectiveDeclFlags(d, ast::ModifierFlags::Export | ast::ModifierFlags::Default);
    if (core::hasFlag(effectiveDeclarationFlags, ast::ModifierFlags::Export)) {
      if (core::hasFlag(effectiveDeclarationFlags, ast::ModifierFlags::Default)) {
        defaultExportedDeclarationSpaces |= declarationSpaces;
      } else {
        exportedDeclarationSpaces |= declarationSpaces;
      }
    } else {
      nonExportedDeclarationSpaces |= declarationSpaces;
    }
  }
  DeclarationSpaces nonDefaultExportedDeclarationSpaces = exportedDeclarationSpaces | nonExportedDeclarationSpaces;
  DeclarationSpaces commonForExportsAndLocals = exportedDeclarationSpaces & nonExportedDeclarationSpaces;
  DeclarationSpaces commonForDefaultAndNonDefault =
      defaultExportedDeclarationSpaces & nonDefaultExportedDeclarationSpaces;
  if (commonForExportsAndLocals != DeclarationSpaces::None ||
      commonForDefaultAndNonDefault != DeclarationSpaces::None) {
    for (ast::Node* d : symbol->declarations()) {
      DeclarationSpaces declarationSpaces = getDeclarationSpaces(d);
      ast::Node* declName = ast::getNameOfDeclaration(d);
      if ((declarationSpaces & commonForDefaultAndNonDefault) != DeclarationSpaces::None) {
        error(
            declName,
            diagnostics::
                Merged_declaration_0_cannot_include_a_default_export_declaration_Consider_adding_a_separate_export_default_0_declaration_instead,
            {scanner::declarationNameToString(declName)});
      } else if ((declarationSpaces & commonForExportsAndLocals) != DeclarationSpaces::None) {
        error(declName, diagnostics::Individual_declarations_in_merged_declaration_0_must_be_all_exported_or_all_local,
              {scanner::declarationNameToString(declName)});
      }
    }
  }
}

void Checker::checkExpressionStatement(ast::Node* node) {
  checkGrammarStatementInAmbientContext(node);
  checkExpression(node->expression());
}

Type* Checker::getTypeOfExpression(ast::Node* node) {
  Type* quickType = getQuickTypeOfExpression(node);
  if (quickType != nullptr) {
    return quickType;
  }
  auto it = flowTypeCache_.find(node);
  if (it != flowTypeCache_.end()) {
    return it->second;
  }
  uint32_t startInvocationCount = flowInvocationCount_;
  Type* t = checkExpressionEx(node, CheckMode::TypeOnly);
  if (flowInvocationCount_ != startInvocationCount) {
    flowTypeCache_[node] = t;
  }
  return t;
}

Type* Checker::getQuickTypeOfExpression(ast::Node* node) {
  ast::Node* expr = ast::skipParentheses(node);
  if (ast::isAssertionExpression(expr) && !ast::isConstTypeReference(expr->type())) {
    return getTypeFromTypeNode(expr->type());
  }
  if (ast::isLiteralExpression(node) || ast::isBooleanLiteral(node)) {
    return checkExpression(node);
  }
  return nullptr;
}

Type* Checker::checkNonNullExpression(ast::Node* node) { return checkNonNullType(checkExpression(node), node); }

Type* Checker::checkNonNullType(Type* t, ast::Node* node) {
  if (strictNullChecks_ && core::hasFlag(t->flags, TypeFlags::Unknown)) {
    if (ast::isEntityNameExpression(node)) {
      std::string nodeText = entityNameToString(node);
      if (nodeText.size() < 100) {
        error(node, diagnostics::X_0_is_of_type_unknown, {std::move(nodeText)});
        return errorType_;
      }
    }
    error(node, diagnostics::Object_is_of_type_unknown);
    return errorType_;
  }
  TypeFacts facts = getTypeFacts(t, TypeFacts::IsUndefinedOrNull);
  if (core::hasFlag(facts, TypeFacts::IsUndefinedOrNull)) {
    reportObjectPossiblyNullOrUndefinedError(node, facts);
    Type* nonNullable = getNonNullableType(t);
    if (core::hasFlag(nonNullable->flags, TypeFlags::Nullable | TypeFlags::Never)) {
      return errorType_;
    }
    return nonNullable;
  }
  return t;
}

Type* Checker::checkNonNullNonVoidType(Type* t, ast::Node* node) {
  Type* nonNullType = checkNonNullType(t, node);
  if (core::hasFlag(nonNullType->flags, TypeFlags::Void)) {
    if (ast::isEntityNameExpression(node)) {
      std::string nodeText = entityNameToString(node);
      if (ast::isIdentifier(node) && nodeText == "undefined") {
        error(node, diagnostics::The_value_0_cannot_be_used_here, {std::move(nodeText)});
        return nonNullType;
      }
      if (nodeText.size() < 100) {
        error(node, diagnostics::X_0_is_possibly_undefined, {std::move(nodeText)});
        return nonNullType;
      }
    }
    error(node, diagnostics::Object_is_possibly_undefined);
  }
  return nonNullType;
}

void Checker::reportObjectPossiblyNullOrUndefinedError(ast::Node* node, TypeFacts facts) {
  std::string nodeText;
  if (ast::isEntityNameExpression(node)) {
    nodeText = entityNameToString(node);
  }
  if (node->kind == ast::Kind::NullKeyword) {
    error(node, diagnostics::The_value_0_cannot_be_used_here, {"null"});
    return;
  }
  if (!nodeText.empty() && nodeText.size() < 100) {
    if (ast::isIdentifier(node) && nodeText == "undefined") {
      error(node, diagnostics::The_value_0_cannot_be_used_here, {"undefined"});
      return;
    }
    const diagnostics::Message& msg =
        core::hasFlag(facts, TypeFacts::IsUndefined)
            ? (core::hasFlag(facts, TypeFacts::IsNull) ? diagnostics::X_0_is_possibly_null_or_undefined
                                                       : diagnostics::X_0_is_possibly_undefined)
            : diagnostics::X_0_is_possibly_null;
    error(node, msg, {std::move(nodeText)});
  } else {
    const diagnostics::Message& msg =
        core::hasFlag(facts, TypeFacts::IsUndefined)
            ? (core::hasFlag(facts, TypeFacts::IsNull) ? diagnostics::Object_is_possibly_null_or_undefined
                                                       : diagnostics::Object_is_possibly_undefined)
            : diagnostics::Object_is_possibly_null;
    error(node, msg);
  }
}

Type* Checker::checkExpressionCached(ast::Node* node) { return checkExpressionCachedEx(node, CheckMode::Normal); }

Type* Checker::checkExpressionCachedEx(ast::Node* node, CheckMode checkMode) {
  if (checkMode != CheckMode::Normal) {
    return checkExpressionEx(node, checkMode);
  }
  TypeNodeLinks* links = typeNodeLinks_.get(node);
  if (links->resolvedType == nullptr) {
    auto saveFlowTypeCache = std::move(flowTypeCache_);
    flowTypeCache_.clear();
    links->resolvedType = checkExpressionEx(node, checkMode);
    flowTypeCache_ = std::move(saveFlowTypeCache);
  }
  return links->resolvedType;
}

Type* Checker::checkExpression(ast::Node* node) { return checkExpressionEx(node, CheckMode::Normal); }

Type* Checker::checkExpressionEx(ast::Node* node, CheckMode checkMode) {
  ast::Node* saveCurrentNode = currentNode_;
  currentNode_ = node;
  instantiationCount_ = 0;
  Type* uninstantiatedType = checkExpressionWorker(node, checkMode);
  Type* t = uninstantiatedType;
  if (isConstEnumObjectType(t)) {
    recordNotPorted("checkConstEnumAccess");
  }
  currentNode_ = saveCurrentNode;
  return t;
}

Type* Checker::checkExpressionWorker(ast::Node* node, CheckMode checkMode) {
  switch (node->kind) {
    case ast::Kind::Identifier:
      return checkIdentifier(node, checkMode);
    case ast::Kind::NullKeyword:
      return nullWideningType_;
    case ast::Kind::StringLiteral:
    case ast::Kind::NoSubstitutionTemplateLiteral:
      return getFreshTypeOfLiteralType(getStringLiteralType(node->text()));
    case ast::Kind::NumericLiteral:
      checkGrammarNumericLiteral(node->asNumericLiteral());
      return getFreshTypeOfLiteralType(getNumberLiteralType(jsnum::fromString(node->text())));
    case ast::Kind::BigIntLiteral: {
      checkGrammarBigIntLiteral(node->asBigIntLiteral());
      jsnum::PseudoBigInt bi = jsnum::newPseudoBigInt(jsnum::parsePseudoBigInt(node->text()), false /*negative*/);
      return getFreshTypeOfLiteralType(getBigIntLiteralType(BigIntValue{bi.negative, bi.base10Value}));
    }
    case ast::Kind::TrueKeyword:
      return trueType_;
    case ast::Kind::FalseKeyword:
      return falseType_;
    case ast::Kind::TemplateExpression:
      return checkTemplateExpression(node);
    case ast::Kind::RegularExpressionLiteral:
      return checkRegularExpressionLiteral(node);
    case ast::Kind::ParenthesizedExpression:
      return checkParenthesizedExpression(node, checkMode);
    case ast::Kind::TypeOfExpression:
      return checkTypeOfExpression(node);
    case ast::Kind::NonNullExpression:
      return checkNonNullAssertion(node);
    case ast::Kind::VoidExpression:
      return checkVoidExpression(node);
    case ast::Kind::PrefixUnaryExpression:
      return checkPrefixUnaryExpression(node);
    case ast::Kind::PostfixUnaryExpression:
      return checkPostfixUnaryExpression(node);
    case ast::Kind::BinaryExpression:
      return checkBinaryExpression(node, checkMode);
    case ast::Kind::ConditionalExpression:
      return checkConditionalExpression(node, checkMode);
    case ast::Kind::OmittedExpression:
      return undefinedWideningType_;
    case ast::Kind::PrivateIdentifier:
      recordNotPorted("checkPrivateIdentifierExpression");
      return anyType_;
    case ast::Kind::ThisKeyword:
      recordNotPorted("checkThisExpression");
      return anyType_;
    case ast::Kind::SuperKeyword:
      recordNotPorted("checkSuperExpression");
      return errorType_;
    case ast::Kind::ArrayLiteralExpression:
      recordNotPorted("checkArrayLiteral");
      return anyArrayType_;
    case ast::Kind::ObjectLiteralExpression:
      recordNotPorted("checkObjectLiteral");
      return emptyObjectType_;
    case ast::Kind::PropertyAccessExpression:
      recordNotPorted("checkPropertyAccessExpression");
      return errorType_;
    case ast::Kind::QualifiedName:
      recordNotPorted("checkQualifiedName");
      return errorType_;
    case ast::Kind::ElementAccessExpression:
      recordNotPorted("checkIndexedAccess");
      return errorType_;
    case ast::Kind::CallExpression:
      recordNotPorted(ast::isImportCall(node) ? "checkImportCallExpression" : "checkCallExpression");
      return anyType_;
    case ast::Kind::NewExpression:
      recordNotPorted("checkNewExpression");
      return anyType_;
    case ast::Kind::TaggedTemplateExpression:
      recordNotPorted("checkTaggedTemplateExpression");
      return anyType_;
    case ast::Kind::ClassExpression:
      recordNotPorted("checkClassExpression");
      return anyType_;
    case ast::Kind::FunctionExpression:
    case ast::Kind::ArrowFunction:
      recordNotPorted("checkFunctionExpressionOrObjectLiteralMethod");
      return anyFunctionType_;
    case ast::Kind::TypeAssertionExpression:
    case ast::Kind::AsExpression:
      recordNotPorted("checkAssertion");
      return anyType_;
    case ast::Kind::ExpressionWithTypeArguments:
      recordNotPorted("checkExpressionWithTypeArguments");
      return anyType_;
    case ast::Kind::SatisfiesExpression:
      recordNotPorted("checkSatisfiesExpression");
      return anyType_;
    case ast::Kind::MetaProperty:
      recordNotPorted("checkMetaProperty");
      return anyType_;
    case ast::Kind::DeleteExpression:
      recordNotPorted("checkDeleteExpression");
      return booleanType_;
    case ast::Kind::AwaitExpression:
      recordNotPorted("checkAwaitExpression");
      return anyType_;
    case ast::Kind::SpreadElement:
      recordNotPorted("checkSpreadExpression");
      return anyType_;
    case ast::Kind::YieldExpression:
      recordNotPorted("checkYieldExpression");
      return anyType_;
    case ast::Kind::JsxExpression:
    case ast::Kind::JsxElement:
    case ast::Kind::JsxSelfClosingElement:
    case ast::Kind::JsxFragment:
    case ast::Kind::JsxAttributes:
      recordNotPorted("checkJsxExpression");
      return anyType_;
    default:
      recordNotPorted("checkExpressionWorker");
      return errorType_;
  }
}

Type* Checker::checkTemplateExpression(ast::Node* node) {
  ast::TemplateExpression* expr = node->asTemplateExpression();
  auto spans = expr->templateSpans->nodes;
  std::vector<std::string_view> texts;
  std::vector<Type*> types;
  texts.reserve(spans.size() + 1);
  types.reserve(spans.size());
  texts.push_back(expr->head->text());

  bool allSimpleLiterals = true;
  bool anyPotentiallyEvaluatable = false;
  std::string evaluated;
  evaluated.append(expr->head->text());

  for (ast::Node* span : spans) {
    ast::Node* spanExpr = span->expression();
    Type* t = checkExpression(spanExpr);
    if (maybeTypeOfKindConsideringBaseConstraint(t, TypeFlags::ESSymbolLike)) {
      error(
          spanExpr,
          diagnostics::
              Implicit_conversion_of_a_symbol_to_a_string_will_fail_at_runtime_Consider_wrapping_this_expression_in_String);
    }
    std::string_view litText = span->asTemplateSpan()->literal->text();
    texts.push_back(litText);
    types.push_back(isTypeAssignableTo(t, templateConstraintType_) ? t : stringType_);

    if (spanExpr->kind == ast::Kind::StringLiteral || spanExpr->kind == ast::Kind::NoSubstitutionTemplateLiteral) {
      if (allSimpleLiterals) {
        evaluated.append(spanExpr->text());
        evaluated.append(litText);
      }
    } else if (spanExpr->kind == ast::Kind::NumericLiteral) {
      if (allSimpleLiterals) {
        evaluated.append(jsnum::fromString(spanExpr->text()).toString());
        evaluated.append(litText);
      }
    } else {
      allSimpleLiterals = false;
      switch (spanExpr->kind) {
        case ast::Kind::Identifier:
        case ast::Kind::BinaryExpression:
        case ast::Kind::PrefixUnaryExpression:
        case ast::Kind::ParenthesizedExpression:
        case ast::Kind::TemplateExpression:
        case ast::Kind::PropertyAccessExpression:
        case ast::Kind::ElementAccessExpression:
          anyPotentiallyEvaluatable = true;
          break;
        default:
          break;
      }
    }
  }
  if (node->parent == nullptr || !ast::isTaggedTemplateExpression(node->parent)) {
    if (allSimpleLiterals) {
      std::string_view interned = arena_.copyString(evaluated);
      return getFreshTypeOfLiteralType(getStringLiteralType(interned));
    }
    if (anyPotentiallyEvaluatable) {
      recordNotPorted("evaluate.templateExpression");
    }
  }
  if (isSimpleConstContext(node) || isTemplateLiteralContextNode(node)) {
    return getTemplateLiteralType(texts, types);
  }
  return stringType_;
}

Type* Checker::checkRegularExpressionLiteral(ast::Node* node) {
  NodeLinks* links = nodeLinks_.get(node);
  if (!core::hasFlag(links->flags, NodeCheckFlags::TypeChecked)) {
    links->flags |= NodeCheckFlags::TypeChecked;
    checkGrammarRegularExpressionLiteral(node->asRegularExpressionLiteral());
  }
  return globalRegExpType_;
}

Type* Checker::checkParenthesizedExpression(ast::Node* node, CheckMode checkMode) {
  return checkExpressionEx(node->expression(), checkMode);
}

void Checker::checkCollisionsForDeclarationName(ast::Node* node, ast::Node* name) {
  if (name == nullptr) {
    return;
  }
  checkCollisionWithRequireExportsInGeneratedCode(node, name);
  checkCollisionWithGlobalObjectInGeneratedCode(node, name);
}

void Checker::checkCollisionWithRequireExportsInGeneratedCode(ast::Node* node, ast::Node* name) {
  if (program_.getEmitModuleFormatOfFile(ast::getSourceFileOfNode(node)) >= core::ModuleKind::ES2015) {
    return;
  }
  if (name == nullptr || (!needCollisionCheckForIdentifier(node, name, "require") &&
                          !needCollisionCheckForIdentifier(node, name, "exports"))) {
    return;
  }
  if (ast::isModuleDeclaration(node) && ast::getModuleInstanceState(node) != ast::ModuleInstanceState::Instantiated) {
    return;
  }
  ast::Node* parent = getDeclarationContainer(node);
  if (parent != nullptr && ast::isSourceFile(parent) && ast::isExternalOrCommonJSModule(parent->asSourceFile())) {
    std::string declName = scanner::declarationNameToString(name);
    errorSkippedOnNoEmit(name,
                         diagnostics::Duplicate_identifier_0_Compiler_reserves_name_1_in_top_level_scope_of_a_module,
                         {declName, declName});
  }
}

void Checker::checkCollisionWithGlobalObjectInGeneratedCode(ast::Node* node, ast::Node* name) {
  if (name == nullptr || ast::isClassLike(node) || !needCollisionCheckForIdentifier(node, name, "Object")) {
    return;
  }
  if (ast::isModuleDeclaration(node) && ast::getModuleInstanceState(node) != ast::ModuleInstanceState::Instantiated) {
    return;
  }
  ast::Node* parent = getDeclarationContainer(node);
  if (parent != nullptr && ast::isSourceFile(parent) && ast::isExternalOrCommonJSModule(parent->asSourceFile()) &&
      program_.getEmitModuleFormatOfFile(parent->asSourceFile()) == core::ModuleKind::CommonJS) {
    std::string declName = scanner::declarationNameToString(name);
    errorSkippedOnNoEmit(name,
                         diagnostics::Duplicate_identifier_0_Compiler_reserves_name_1_in_top_level_scope_of_a_module,
                         {declName, declName});
  }
}

bool Checker::needCollisionCheckForIdentifier(ast::Node* node, ast::Node* identifier, std::string_view name) {
  if (identifier != nullptr && identifier->text() != name) {
    return false;
  }
  switch (node->kind) {
    case ast::Kind::PropertyDeclaration:
    case ast::Kind::PropertySignature:
    case ast::Kind::MethodDeclaration:
    case ast::Kind::MethodSignature:
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
    case ast::Kind::PropertyAssignment:
      return false;
    default:
      break;
  }
  if (core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
    return false;
  }
  if (ast::isImportClause(node) || ast::isImportEqualsDeclaration(node) || ast::isImportSpecifier(node)) {
    if (ast::isTypeOnlyImportDeclaration(node)) {
      return false;
    }
  }
  ast::Node* root = ast::getRootDeclaration(node);
  if (root != nullptr && ast::isParameterDeclaration(root) && root->parent != nullptr &&
      ast::nodeIsMissing(root->parent->body())) {
    return false;
  }
  return true;
}

Type* Checker::checkTypeOfExpression(ast::Node* node) {
  checkExpression(node->expression());
  return typeofType_;
}

Type* Checker::checkNonNullAssertion(ast::Node* node) {
  if (core::hasFlag(node->flags, ast::NodeFlags::OptionalChain)) {
    recordNotPorted("checkNonNullChain");
    return getNonNullableType(checkExpression(node->expression()));
  }
  return getNonNullableType(checkExpression(node->expression()));
}

Type* Checker::checkVoidExpression(ast::Node* node) {
  checkNodeDeferred(node);
  return undefinedWideningType_;
}

Type* Checker::checkPrefixUnaryExpression(ast::Node* node) {
  ast::PrefixUnaryExpression* expr = node->asPrefixUnaryExpression();
  Type* operandType = checkExpression(expr->operand);
  if (operandType == silentNeverType_) {
    return silentNeverType_;
  }
  switch (expr->operand->kind) {
    case ast::Kind::NumericLiteral:
      if (expr->operator_ == ast::Kind::MinusToken) {
        return getFreshTypeOfLiteralType(
            getNumberLiteralType(jsnum::Number(-jsnum::fromString(expr->operand->text()).value)));
      }
      if (expr->operator_ == ast::Kind::PlusToken) {
        return getFreshTypeOfLiteralType(getNumberLiteralType(jsnum::fromString(expr->operand->text())));
      }
      break;
    case ast::Kind::BigIntLiteral:
      if (expr->operator_ == ast::Kind::MinusToken) {
        jsnum::PseudoBigInt bi =
            jsnum::newPseudoBigInt(jsnum::parsePseudoBigInt(expr->operand->text()), true /*negative*/);
        return getFreshTypeOfLiteralType(getBigIntLiteralType(BigIntValue{bi.negative, bi.base10Value}));
      }
      break;
    default:
      break;
  }
  switch (expr->operator_) {
    case ast::Kind::PlusToken:
    case ast::Kind::MinusToken:
    case ast::Kind::TildeToken:
      checkNonNullType(operandType, expr->operand);
      if (maybeTypeOfKindConsideringBaseConstraint(operandType, TypeFlags::ESSymbolLike)) {
        error(expr->operand, diagnostics::The_0_operator_cannot_be_applied_to_type_symbol,
              {std::string(scanner::tokenToString(expr->operator_))});
      }
      if (expr->operator_ == ast::Kind::PlusToken) {
        if (maybeTypeOfKindConsideringBaseConstraint(operandType, TypeFlags::BigIntLike)) {
          error(expr->operand, diagnostics::Operator_0_cannot_be_applied_to_type_1,
                {std::string(scanner::tokenToString(expr->operator_)),
                 typeToString(getBaseTypeOfLiteralType(operandType))});
        }
        return numberType_;
      }
      return getUnaryResultType(operandType);
    case ast::Kind::ExclamationToken: {
      checkTruthinessOfType(operandType, expr->operand);
      TypeFacts facts = getTypeFacts(operandType, TypeFacts::Truthy | TypeFacts::Falsy);
      if (facts == TypeFacts::Truthy) {
        return falseType_;
      }
      if (facts == TypeFacts::Falsy) {
        return trueType_;
      }
      return booleanType_;
    }
    case ast::Kind::PlusPlusToken:
    case ast::Kind::MinusMinusToken: {
      bool ok = checkArithmeticOperandType(
          expr->operand, checkNonNullType(operandType, expr->operand),
          diagnostics::An_arithmetic_operand_must_be_of_type_any_number_bigint_or_an_enum_type, false);
      if (ok) {
        checkReferenceExpression(
            expr->operand,
            diagnostics::The_operand_of_an_increment_or_decrement_operator_must_be_a_variable_or_a_property_access,
            diagnostics::The_operand_of_an_increment_or_decrement_operator_may_not_be_an_optional_property_access);
      }
      return getUnaryResultType(operandType);
    }
    default:
      return errorType_;
  }
}

Type* Checker::checkPostfixUnaryExpression(ast::Node* node) {
  ast::PostfixUnaryExpression* expr = node->asPostfixUnaryExpression();
  Type* operandType = checkExpression(expr->operand);
  if (operandType == silentNeverType_) {
    return silentNeverType_;
  }
  bool ok = checkArithmeticOperandType(
      expr->operand, checkNonNullType(operandType, expr->operand),
      diagnostics::An_arithmetic_operand_must_be_of_type_any_number_bigint_or_an_enum_type, false);
  if (ok) {
    checkReferenceExpression(
        expr->operand,
        diagnostics::The_operand_of_an_increment_or_decrement_operator_must_be_a_variable_or_a_property_access,
        diagnostics::The_operand_of_an_increment_or_decrement_operator_may_not_be_an_optional_property_access);
  }
  return getUnaryResultType(operandType);
}

Type* Checker::getUnaryResultType(Type* operandType) {
  if (maybeTypeOfKind(operandType, TypeFlags::BigIntLike)) {
    if (isTypeAssignableToKind(operandType, TypeFlags::AnyOrUnknown) ||
        maybeTypeOfKind(operandType, TypeFlags::NumberLike)) {
      return numberOrBigIntType_;
    }
    return bigintType_;
  }
  return numberType_;
}

Type* Checker::checkConditionalExpression(ast::Node* node, CheckMode checkMode) {
  ast::ConditionalExpression* cond = node->asConditionalExpression();
  Type* t = checkTruthinessExpression(cond->condition, checkMode);
  if (strictNullChecks_ &&
      (core::hasFlag(t->flags, TypeFlags::Object | TypeFlags::Instantiable | TypeFlags::EnumLiteral) ||
       ast::isLogicalOrCoalescingBinaryExpression(ast::skipParentheses(cond->condition)))) {
    recordNotPorted("checkTestingKnownTruthyCallableOrAwaitableOrEnumMemberType");
  }
  Type* type1 = checkExpressionEx(cond->whenTrue, checkMode);
  Type* type2 = checkExpressionEx(cond->whenFalse, checkMode);
  std::array<Type*, 2> types = {type1, type2};
  return getUnionTypeEx(types, UnionReduction::Subtype, nullptr, nullptr);
}

Type* Checker::checkTruthinessExpression(ast::Node* node, CheckMode checkMode) {
  return checkTruthinessOfType(checkExpressionEx(node, checkMode), node);
}

Type* Checker::checkIdentifier(ast::Node* node, CheckMode /*checkMode*/) {
  if (ast::isThisInTypeQuery(node)) {
    recordNotPorted("checkThisExpression");
    return anyType_;
  }
  ast::Symbol* symbol = getResolvedSymbol(node);
  if (symbol == unknownSymbol_) {
    return errorType_;
  }
  if (symbol == argumentsSymbol_) {
    if (isInPropertyInitializerOrClassStaticBlock(node)) {
      error(
          node,
          diagnostics::X_arguments_cannot_be_referenced_in_property_initializers_or_class_static_initialization_blocks);
      return errorType_;
    }
    return getTypeOfSymbol(symbol);
  }
  ast::Symbol* localOrExportSymbol = getExportSymbolOfValueSymbolIfExported(symbol);
  if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Alias)) {
    recordNotPorted("checkIdentifier.alias");
  }
  ast::Node* declaration = localOrExportSymbol->valueDeclaration();
  ast::Node* immediateDeclaration = declaration;
  if (declaration != nullptr && declaration->kind == ast::Kind::BindingElement) {
    recordNotPorted("checkIdentifier.bindingElement");
  }
  Type* t = getTypeOfSymbol(localOrExportSymbol);
  AssignmentKind assignmentKind = getAssignmentTargetKind(node);
  if (assignmentKind != AssignmentKind::None) {
    if (!core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Variable) &&
        !(ast::isInJSFile(node) && core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::ValueModule))) {
      const diagnostics::Message* assignmentError = nullptr;
      if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Enum)) {
        assignmentError = &diagnostics::Cannot_assign_to_0_because_it_is_an_enum;
      } else if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Class)) {
        assignmentError = &diagnostics::Cannot_assign_to_0_because_it_is_a_class;
      } else if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Module)) {
        assignmentError = &diagnostics::Cannot_assign_to_0_because_it_is_a_namespace;
      } else if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Function)) {
        assignmentError = &diagnostics::Cannot_assign_to_0_because_it_is_a_function;
      } else if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Alias)) {
        assignmentError = &diagnostics::Cannot_assign_to_0_because_it_is_an_import;
      } else {
        assignmentError = &diagnostics::Cannot_assign_to_0_because_it_is_not_a_variable;
      }
      error(node, *assignmentError, {symbolToString(symbol)});
      return errorType_;
    }
    if (isReadonlySymbol(localOrExportSymbol)) {
      if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Variable)) {
        error(node, diagnostics::Cannot_assign_to_0_because_it_is_a_constant, {symbolToString(symbol)});
      } else {
        error(node, diagnostics::Cannot_assign_to_0_because_it_is_a_read_only_property, {symbolToString(symbol)});
      }
      return errorType_;
    }
  }
  bool isAlias = core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Alias);
  if (core::hasFlag(localOrExportSymbol->flags(), ast::SymbolFlags::Variable)) {
    if (assignmentKind == AssignmentKind::Definite) {
      if (isInCompoundLikeAssignment(node)) {
        return getBaseTypeOfLiteralType(t);
      }
      return t;
    }
  } else if (isAlias) {
    recordNotPorted("getDeclarationOfAliasSymbol");
    return t;
  } else {
    return t;
  }
  if (declaration == nullptr) {
    return t;
  }
  if (core::hasFlag(t->flags, TypeFlags::Instantiable)) {
    recordNotPorted("getNarrowableTypeForReference");
  }
  ast::Node* rootDecl = ast::getRootDeclaration(declaration);
  bool isParameter = rootDecl != nullptr && rootDecl->kind == ast::Kind::Parameter;
  ast::Node* declarationContainer = getControlFlowContainer(declaration);
  ast::Node* flowContainer = getControlFlowContainer(node);
  bool isOuterVariable = flowContainer != declarationContainer;
  bool isSpreadDestructuringAssignmentTarget =
      node->parent != nullptr && node->parent->parent != nullptr && ast::isSpreadAssignment(node->parent);
  bool isModuleExports = core::hasFlag(symbol->flags(), ast::SymbolFlags::ModuleExports);
  bool typeIsAutomatic = t == autoType_ || t == autoArrayType_;
  bool isAutomaticTypeInNonNull =
      typeIsAutomatic && node->parent != nullptr && node->parent->kind == ast::Kind::NonNullExpression;

  while (flowContainer != declarationContainer && flowContainer != nullptr &&
         (ast::isFunctionExpressionOrArrowFunction(flowContainer) ||
          ast::isObjectLiteralOrClassExpressionMethodOrAccessor(flowContainer))) {
    if (isConstantVariable(localOrExportSymbol) && t != autoArrayType_) {
      flowContainer = getControlFlowContainer(flowContainer);
    } else if (isParameterOrMutableLocalVariable(localOrExportSymbol)) {
      recordNotPorted("isPastLastAssignment");
      break;
    } else {
      break;
    }
  }

  bool isNeverInitialized = false;
  if (isOuterVariable && immediateDeclaration != nullptr && ast::isVariableDeclaration(immediateDeclaration) &&
      immediateDeclaration->parent != nullptr && immediateDeclaration->parent->parent != nullptr &&
      !ast::isForInOrOfStatement(immediateDeclaration->parent->parent) &&
      immediateDeclaration->initializer() == nullptr &&
      immediateDeclaration->asVariableDeclaration()->exclamationToken == nullptr &&
      isMutableLocalVariableDeclaration(immediateDeclaration)) {
    recordNotPorted("isSymbolAssignedDefinitely");
  }

  bool assumeInitialized =
      isParameter || isAlias || (isOuterVariable && !isNeverInitialized) || isSpreadDestructuringAssignmentTarget ||
      isModuleExports ||
      (t != autoType_ && t != autoArrayType_ &&
       (!strictNullChecks_ || core::hasFlag(t->flags, TypeFlags::AnyOrUnknown | TypeFlags::Void) ||
        isInTypeQuery(node) || isInAmbientOrTypeNode(node) ||
        (node->parent != nullptr && node->parent->kind == ast::Kind::ExportSpecifier))) ||
      (node->parent != nullptr && ast::isNonNullExpression(node->parent)) ||
      (ast::isVariableDeclaration(declaration) && declaration->asVariableDeclaration()->exclamationToken != nullptr) ||
      core::hasFlag(declaration->flags, ast::NodeFlags::Ambient);

  Type* initialType = nullptr;
  if (isAutomaticTypeInNonNull) {
    initialType = undefinedType_;
  } else if (assumeInitialized && isParameter) {
    initialType = t;
    if (strictNullChecks_ && declaration->initializer() != nullptr && hasTypeFacts(t, TypeFacts::IsUndefined)) {
      recordNotPorted("removeOptionalityFromDeclaredType");
    }
  } else if (assumeInitialized) {
    initialType = t;
  } else if (typeIsAutomatic) {
    initialType = undefinedType_;
  } else {
    initialType = getOptionalType(t, false /*isProperty*/);
  }

  Type* flowType = isAutomaticTypeInNonNull
                       ? getNonNullableType(getFlowTypeOfReferenceEx(node, t, initialType, flowContainer, nullptr))
                       : getFlowTypeOfReferenceEx(node, t, initialType, flowContainer, nullptr);

  if (t == autoType_ || t == autoArrayType_) {
    if (flowType == autoType_ || flowType == autoArrayType_) {
      if (noImplicitAny_) {
        error(ast::getNameOfDeclaration(declaration),
              diagnostics::Variable_0_implicitly_has_type_1_in_some_locations_where_its_type_cannot_be_determined,
              {symbolToString(symbol), typeToString(flowType)});
        error(node, diagnostics::Variable_0_implicitly_has_an_1_type, {symbolToString(symbol), typeToString(flowType)});
      }
      return convertAutoToAny(flowType);
    }
  } else if (!assumeInitialized && !containsUndefinedType(t) && containsUndefinedType(flowType)) {
    error(node, diagnostics::Variable_0_is_used_before_being_assigned, {symbolToString(symbol)});
    return t;
  }
  if (assignmentKind != AssignmentKind::None) {
    return getBaseTypeOfLiteralType(flowType);
  }
  return flowType;
}

bool Checker::checkAndReportErrorForExtendingInterface(ast::Node* errorLocation) {
  ast::Node* expression = getEntityNameForExtendingInterface(errorLocation);
  if (expression != nullptr &&
      resolveEntityName(expression, ast::SymbolFlags::Interface, true /*ignoreErrors*/, false, nullptr) != nullptr) {
    error(errorLocation, diagnostics::Cannot_extend_an_interface_0_Did_you_mean_implements,
          {scanner::getTextOfNode(expression)});
    return true;
  }
  return false;
}

ast::Node* Checker::getEntityNameForExtendingInterface(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::Identifier:
    case ast::Kind::QualifiedName:
    case ast::Kind::PropertyAccessExpression:
      if (node->parent != nullptr) {
        return getEntityNameForExtendingInterface(node->parent);
      }
      return nullptr;
    case ast::Kind::TypeReference:
      return node->asTypeReferenceNode()->typeName;
    case ast::Kind::ExpressionWithTypeArguments:
      if (ast::isEntityNameExpression(node->expression())) {
        return node->expression();
      }
      return nullptr;
    default:
      return nullptr;
  }
}

Type* Checker::checkBinaryExpression(ast::Node* node, CheckMode checkMode) {
  ast::BinaryExpression* binary = node->asBinaryExpression();
  return checkBinaryLikeExpression(binary->left, binary->operatorToken, binary->right, checkMode, node);
}

Type* Checker::checkBinaryLikeExpression(ast::Node* left, ast::Node* operatorToken, ast::Node* right,
                                         CheckMode checkMode, ast::Node* errorNode) {
  ast::Kind op = operatorToken->kind;
  if (op == ast::Kind::EqualsToken &&
      (left->kind == ast::Kind::ObjectLiteralExpression || left->kind == ast::Kind::ArrayLiteralExpression)) {
    recordNotPorted("checkDestructuringAssignment");
    return checkExpressionEx(right, checkMode);
  }
  Type* leftType = checkExpressionEx(left, checkMode);
  Type* rightType = checkExpressionEx(right, checkMode);
  if (ast::isLogicalOrCoalescingBinaryOperator(op)) {
    ast::Node* parent = left->parent != nullptr ? left->parent->parent : nullptr;
    while (parent != nullptr &&
           (ast::isParenthesizedExpression(parent) || ast::isLogicalOrCoalescingBinaryExpression(parent))) {
      parent = parent->parent;
    }
    if (op == ast::Kind::AmpersandAmpersandToken || (parent != nullptr && ast::isIfStatement(parent))) {
      if (strictNullChecks_ &&
          (core::hasFlag(leftType->flags, TypeFlags::Object | TypeFlags::Instantiable | TypeFlags::EnumLiteral) ||
           ast::isLogicalOrCoalescingBinaryExpression(ast::skipParentheses(left)))) {
        recordNotPorted("checkTestingKnownTruthyCallableOrAwaitableOrEnumMemberType");
      }
    }
    if (ast::isLogicalBinaryOperator(op)) {
      checkTruthinessOfType(leftType, left);
    }
  }
  switch (op) {
    case ast::Kind::AsteriskToken:
    case ast::Kind::AsteriskAsteriskToken:
    case ast::Kind::AsteriskEqualsToken:
    case ast::Kind::AsteriskAsteriskEqualsToken:
    case ast::Kind::SlashToken:
    case ast::Kind::SlashEqualsToken:
    case ast::Kind::PercentToken:
    case ast::Kind::PercentEqualsToken:
    case ast::Kind::MinusToken:
    case ast::Kind::MinusEqualsToken:
    case ast::Kind::LessThanLessThanToken:
    case ast::Kind::LessThanLessThanEqualsToken:
    case ast::Kind::GreaterThanGreaterThanToken:
    case ast::Kind::GreaterThanGreaterThanEqualsToken:
    case ast::Kind::GreaterThanGreaterThanGreaterThanToken:
    case ast::Kind::GreaterThanGreaterThanGreaterThanEqualsToken:
    case ast::Kind::BarToken:
    case ast::Kind::BarEqualsToken:
    case ast::Kind::CaretToken:
    case ast::Kind::CaretEqualsToken:
    case ast::Kind::AmpersandToken:
    case ast::Kind::AmpersandEqualsToken: {
      if (leftType == silentNeverType_ || rightType == silentNeverType_) {
        return silentNeverType_;
      }
      leftType = checkNonNullType(leftType, left);
      rightType = checkNonNullType(rightType, right);
      if (core::hasFlag(leftType->flags, TypeFlags::BooleanLike) &&
          core::hasFlag(rightType->flags, TypeFlags::BooleanLike)) {
        ast::Kind suggestedOperator = getSuggestedBooleanOperator(op);
        if (suggestedOperator != ast::Kind::Unknown) {
          error(operatorToken, diagnostics::The_0_operator_is_not_allowed_for_boolean_types_Consider_using_1_instead,
                {std::string(scanner::tokenToString(operatorToken->kind)),
                 std::string(scanner::tokenToString(suggestedOperator))});
          return numberType_;
        }
      }
      bool leftOk = checkArithmeticOperandType(
          left, leftType,
          diagnostics::The_left_hand_side_of_an_arithmetic_operation_must_be_of_type_any_number_bigint_or_an_enum_type,
          true /*isAwaitValid*/);
      bool rightOk = checkArithmeticOperandType(
          right, rightType,
          diagnostics::The_right_hand_side_of_an_arithmetic_operation_must_be_of_type_any_number_bigint_or_an_enum_type,
          true /*isAwaitValid*/);
      Type* resultType = nullptr;
      if ((isTypeAssignableToKind(leftType, TypeFlags::AnyOrUnknown) &&
           isTypeAssignableToKind(rightType, TypeFlags::AnyOrUnknown)) ||
          (!maybeTypeOfKind(leftType, TypeFlags::BigIntLike) && !maybeTypeOfKind(rightType, TypeFlags::BigIntLike))) {
        resultType = numberType_;
      } else if (bothAreBigIntLike(leftType, rightType)) {
        if (op == ast::Kind::GreaterThanGreaterThanGreaterThanToken ||
            op == ast::Kind::GreaterThanGreaterThanGreaterThanEqualsToken) {
          reportOperatorError(leftType, op, rightType, errorNode, nullptr);
        } else if (op == ast::Kind::AsteriskAsteriskToken || op == ast::Kind::AsteriskAsteriskEqualsToken) {
          if (languageVersion_ < core::ScriptTarget::ES2016) {
            error(
                errorNode,
                diagnostics::
                    Exponentiation_cannot_be_performed_on_bigint_values_unless_the_target_option_is_set_to_es2016_or_later);
          }
        }
        resultType = bigintType_;
      } else {
        reportOperatorError(leftType, op, rightType, errorNode,
                            [this](Type* l, Type* r) { return bothAreBigIntLike(l, r); });
        resultType = errorType_;
      }
      if (leftOk && rightOk) {
        checkAssignmentOperator(left, op, right, leftType, resultType);
        switch (op) {
          case ast::Kind::LessThanLessThanToken:
          case ast::Kind::LessThanLessThanEqualsToken:
          case ast::Kind::GreaterThanGreaterThanToken:
          case ast::Kind::GreaterThanGreaterThanEqualsToken:
          case ast::Kind::GreaterThanGreaterThanGreaterThanToken:
          case ast::Kind::GreaterThanGreaterThanGreaterThanEqualsToken: {
            ast::Node* enclosing =
                right->parent != nullptr ? ast::walkUpParenthesizedExpressions(right->parent->parent) : nullptr;
            if (enclosing != nullptr && ast::isEnumMember(enclosing)) {
              recordNotPorted("evaluate.shiftInEnum");
            }
            break;
          }
          default:
            break;
        }
      }
      return resultType;
    }
    case ast::Kind::PlusToken:
    case ast::Kind::PlusEqualsToken: {
      if (leftType == silentNeverType_ || rightType == silentNeverType_) {
        return silentNeverType_;
      }
      if (!isTypeAssignableToKind(leftType, TypeFlags::StringLike) &&
          !isTypeAssignableToKind(rightType, TypeFlags::StringLike)) {
        leftType = checkNonNullType(leftType, left);
        rightType = checkNonNullType(rightType, right);
      }
      Type* resultType = nullptr;
      if (isTypeAssignableToKindEx(leftType, TypeFlags::NumberLike, true /*strict*/) &&
          isTypeAssignableToKindEx(rightType, TypeFlags::NumberLike, true /*strict*/)) {
        resultType = numberType_;
      } else if (isTypeAssignableToKindEx(leftType, TypeFlags::BigIntLike, true /*strict*/) &&
                 isTypeAssignableToKindEx(rightType, TypeFlags::BigIntLike, true /*strict*/)) {
        resultType = bigintType_;
      } else if (isTypeAssignableToKindEx(leftType, TypeFlags::StringLike, true /*strict*/) ||
                 isTypeAssignableToKindEx(rightType, TypeFlags::StringLike, true /*strict*/)) {
        resultType = stringType_;
      } else if (isTypeAny(leftType) || isTypeAny(rightType)) {
        resultType = (isErrorType(leftType) || isErrorType(rightType)) ? errorType_ : anyType_;
      }
      if (resultType != nullptr && !checkForDisallowedESSymbolOperand(left, right, leftType, rightType, op)) {
        return resultType;
      }
      if (resultType == nullptr) {
        TypeFlags closeEnoughKind =
            TypeFlags::NumberLike | TypeFlags::BigIntLike | TypeFlags::StringLike | TypeFlags::AnyOrUnknown;
        reportOperatorError(leftType, op, rightType, errorNode, [this, closeEnoughKind](Type* l, Type* r) {
          return isTypeAssignableToKind(l, closeEnoughKind) && isTypeAssignableToKind(r, closeEnoughKind);
        });
        return anyType_;
      }
      if (op == ast::Kind::PlusEqualsToken) {
        checkAssignmentOperator(left, op, right, leftType, resultType);
      }
      return resultType;
    }
    case ast::Kind::LessThanToken:
    case ast::Kind::GreaterThanToken:
    case ast::Kind::LessThanEqualsToken:
    case ast::Kind::GreaterThanEqualsToken: {
      if (checkForDisallowedESSymbolOperand(left, right, leftType, rightType, op)) {
        leftType = getBaseTypeOfLiteralTypeForComparison(checkNonNullType(leftType, left));
        rightType = getBaseTypeOfLiteralTypeForComparison(checkNonNullType(rightType, right));
        reportOperatorErrorUnless(leftType, op, rightType, errorNode, [this](Type* l, Type* r) {
          if (isTypeAny(l) || isTypeAny(r)) {
            return true;
          }
          bool leftAssignableToNumber = isTypeAssignableTo(l, numberOrBigIntType_);
          bool rightAssignableToNumber = isTypeAssignableTo(r, numberOrBigIntType_);
          return (leftAssignableToNumber && rightAssignableToNumber) ||
                 (!leftAssignableToNumber && !rightAssignableToNumber && areTypesComparable(l, r));
        });
      }
      return booleanType_;
    }
    case ast::Kind::EqualsEqualsToken:
    case ast::Kind::ExclamationEqualsToken:
    case ast::Kind::EqualsEqualsEqualsToken:
    case ast::Kind::ExclamationEqualsEqualsToken: {
      if (!core::hasFlag(checkMode, CheckMode::TypeOnly)) {
        if ((isLiteralExpressionOfObject(left) || isLiteralExpressionOfObject(right)) &&
            (!ast::isInJSFile(left) || op == ast::Kind::EqualsEqualsEqualsToken ||
             op == ast::Kind::ExclamationEqualsEqualsToken)) {
          bool eqType = op == ast::Kind::EqualsEqualsToken || op == ast::Kind::EqualsEqualsEqualsToken;
          error(
              errorNode,
              diagnostics::This_condition_will_always_return_0_since_JavaScript_compares_objects_by_reference_not_value,
              {eqType ? "false" : "true"});
        }
        checkNaNEquality(errorNode, op, left, right);
        reportOperatorErrorUnless(leftType, op, rightType, errorNode, [this](Type* l, Type* r) {
          return isTypeEqualityComparableTo(l, r) || isTypeEqualityComparableTo(r, l);
        });
      }
      return booleanType_;
    }
    case ast::Kind::InstanceOfKeyword:
      recordNotPorted("checkInstanceOfExpression");
      return booleanType_;
    case ast::Kind::InKeyword:
      recordNotPorted("checkInExpression");
      return booleanType_;
    case ast::Kind::AmpersandAmpersandToken:
    case ast::Kind::AmpersandAmpersandEqualsToken: {
      Type* resultType = leftType;
      if (hasTypeFacts(leftType, TypeFacts::Truthy)) {
        Type* t = leftType;
        if (!strictNullChecks_) {
          t = getBaseTypeOfLiteralType(rightType);
        }
        std::array<Type*, 2> types = {extractDefinitelyFalsyTypes(t), rightType};
        resultType = getUnionType(types);
      }
      if (op == ast::Kind::AmpersandAmpersandEqualsToken) {
        checkAssignmentOperator(left, op, right, leftType, rightType);
      }
      return resultType;
    }
    case ast::Kind::BarBarToken:
    case ast::Kind::BarBarEqualsToken: {
      Type* resultType = leftType;
      if (hasTypeFacts(leftType, TypeFacts::Falsy)) {
        std::array<Type*, 2> types = {getNonNullableType(removeDefinitelyFalsyTypes(leftType)), rightType};
        resultType = getUnionTypeEx(types, UnionReduction::Subtype, nullptr, nullptr);
      }
      if (op == ast::Kind::BarBarEqualsToken) {
        checkAssignmentOperator(left, op, right, leftType, rightType);
      }
      return resultType;
    }
    case ast::Kind::QuestionQuestionToken:
    case ast::Kind::QuestionQuestionEqualsToken: {
      if (op == ast::Kind::QuestionQuestionToken) {
        // Port of checkNullishCoalesceOperands + checkNullishCoalesceOperandLeft.
        if (left->parent != nullptr && left->parent->parent != nullptr &&
            ast::isBinaryExpression(left->parent->parent)) {
          auto* gpBin = left->parent->parent->asBinaryExpression();
          if (ast::isBinaryExpression(gpBin->left) && gpBin->operatorToken->kind == ast::Kind::BarBarToken) {
            grammarErrorOnNode(gpBin->left, diagnostics::X_0_and_1_operations_cannot_be_mixed_without_parentheses,
                               {std::string(scanner::tokenToString(ast::Kind::QuestionQuestionToken)),
                                std::string(scanner::tokenToString(gpBin->operatorToken->kind))});
          }
        } else if (ast::isBinaryExpression(left)) {
          ast::Kind lop = left->asBinaryExpression()->operatorToken->kind;
          if (lop == ast::Kind::BarBarToken || lop == ast::Kind::AmpersandAmpersandToken) {
            grammarErrorOnNode(left, diagnostics::X_0_and_1_operations_cannot_be_mixed_without_parentheses,
                               {std::string(scanner::tokenToString(lop)),
                                std::string(scanner::tokenToString(ast::Kind::QuestionQuestionToken))});
          }
        } else if (ast::isBinaryExpression(right)) {
          ast::Kind rop = right->asBinaryExpression()->operatorToken->kind;
          if (rop == ast::Kind::AmpersandAmpersandToken) {
            grammarErrorOnNode(right, diagnostics::X_0_and_1_operations_cannot_be_mixed_without_parentheses,
                               {std::string(scanner::tokenToString(ast::Kind::QuestionQuestionToken)),
                                std::string(scanner::tokenToString(rop))});
          }
        }
        auto getNullishSemantics = [this](auto& self, ast::Node* n) -> PredicateSemantics {
          n = ast::skipOuterExpressions(n, ast::OuterExpressionKinds::All);
          switch (n->kind) {
            case ast::Kind::AwaitExpression:
            case ast::Kind::CallExpression:
            case ast::Kind::TaggedTemplateExpression:
            case ast::Kind::ElementAccessExpression:
            case ast::Kind::MetaProperty:
            case ast::Kind::NewExpression:
            case ast::Kind::PropertyAccessExpression:
            case ast::Kind::YieldExpression:
            case ast::Kind::ThisKeyword:
              return PredicateSemantics::Sometimes;
            case ast::Kind::BinaryExpression: {
              auto* b = n->asBinaryExpression();
              switch (b->operatorToken->kind) {
                case ast::Kind::BarBarToken:
                case ast::Kind::BarBarEqualsToken:
                case ast::Kind::AmpersandAmpersandToken:
                case ast::Kind::AmpersandAmpersandEqualsToken:
                  return PredicateSemantics::Sometimes;
                case ast::Kind::CommaToken:
                case ast::Kind::EqualsToken:
                  return self(self, b->right);
                case ast::Kind::QuestionQuestionToken:
                case ast::Kind::QuestionQuestionEqualsToken: {
                  PredicateSemantics leftSem = self(self, b->left);
                  PredicateSemantics res = leftSem & PredicateSemantics::Never;
                  if (core::hasFlag(leftSem, PredicateSemantics::Always)) {
                    res |= self(self, b->right);
                  }
                  return res;
                }
                default:
                  return PredicateSemantics::Never;
              }
            }
            case ast::Kind::ConditionalExpression:
              return self(self, n->asConditionalExpression()->whenTrue) |
                     self(self, n->asConditionalExpression()->whenFalse);
            case ast::Kind::NullKeyword:
              return PredicateSemantics::Always;
            case ast::Kind::Identifier:
              return getResolvedSymbol(n) == undefinedSymbol_ ? PredicateSemantics::Always
                                                              : PredicateSemantics::Sometimes;
            default:
              return PredicateSemantics::Never;
          }
        };
        ast::Node* leftTarget = ast::skipOuterExpressions(left, ast::OuterExpressionKinds::All);
        PredicateSemantics nullishSemantics = getNullishSemantics(getNullishSemantics, leftTarget);
        if (nullishSemantics != PredicateSemantics::Sometimes) {
          if (nullishSemantics == PredicateSemantics::Always) {
            error(leftTarget, diagnostics::This_expression_is_always_nullish);
          } else {
            error(leftTarget, diagnostics::Right_operand_of_is_unreachable_because_the_left_operand_is_never_nullish);
          }
        }
      }
      Type* resultType = leftType;
      if (hasTypeFacts(leftType, TypeFacts::EQUndefinedOrNull)) {
        std::array<Type*, 2> types = {getNonNullableType(leftType), rightType};
        resultType = getUnionTypeEx(types, UnionReduction::Subtype, nullptr, nullptr);
      }
      if (op == ast::Kind::QuestionQuestionEqualsToken) {
        checkAssignmentOperator(left, op, right, leftType, rightType);
      }
      return resultType;
    }
    case ast::Kind::EqualsToken:
      checkAssignmentOperator(left, op, right, leftType, rightType);
      return rightType;
    case ast::Kind::CommaToken: {
      if (compilerOptions_.allowUnreachableCode != core::Tristate::True && isSideEffectFree(left) &&
          !(left->parent != nullptr && isIndirectCall(left->parent))) {
        ast::SourceFile* sf = ast::getSourceFileOfNode(left);
        int32_t start = scanner::skipTrivia(sf->text, left->pos());
        bool isInDiag2657 = false;
        for (const ast::DiagnosticPtr& d : sf->diagnostics) {
          if (d->code() == diagnostics::JSX_expressions_must_have_one_parent_element.code && d->loc().contains(start)) {
            isInDiag2657 = true;
            break;
          }
        }
        if (!isInDiag2657) {
          error(left, diagnostics::Left_side_of_comma_operator_is_unused_and_has_no_side_effects);
        }
      }
      return rightType;
    }
    default:
      core::fatal("Unhandled case in checkBinaryLikeExpression");
  }
}

void Checker::reportOperatorError(Type* leftType, ast::Kind op, Type* rightType, ast::Node* errorNode,
                                  const std::function<bool(Type*, Type*)>& isRelated) {
  if (isRelated && (core::hasFlag(leftType->flags, TypeFlags::Object | TypeFlags::Instantiable) ||
                    core::hasFlag(rightType->flags, TypeFlags::Object | TypeFlags::Instantiable))) {
    recordNotPorted("getAwaitedTypeNoAlias");
  }
  Type* effectiveLeft = leftType;
  Type* effectiveRight = rightType;
  if (isRelated) {
    auto [el, er] = getBaseTypesIfUnrelated(leftType, rightType, isRelated);
    effectiveLeft = el;
    effectiveRight = er;
  }
  auto [leftStr, rightStr] = getTypeNamesForErrorDisplay(effectiveLeft, effectiveRight);
  switch (op) {
    case ast::Kind::EqualsEqualsEqualsToken:
    case ast::Kind::EqualsEqualsToken:
    case ast::Kind::ExclamationEqualsEqualsToken:
    case ast::Kind::ExclamationEqualsToken:
      error(errorNode,
            diagnostics::This_comparison_appears_to_be_unintentional_because_the_types_0_and_1_have_no_overlap,
            {std::move(leftStr), std::move(rightStr)});
      break;
    default:
      error(errorNode, diagnostics::Operator_0_cannot_be_applied_to_types_1_and_2,
            {std::string(scanner::tokenToString(op)), std::move(leftStr), std::move(rightStr)});
      break;
  }
}

void Checker::reportOperatorErrorUnless(Type* leftType, ast::Kind op, Type* rightType, ast::Node* errorNode,
                                        const std::function<bool(Type*, Type*)>& typesAreCompatible) {
  if (!typesAreCompatible(leftType, rightType)) {
    reportOperatorError(leftType, op, rightType, errorNode, typesAreCompatible);
  }
}

std::pair<Type*, Type*> Checker::getBaseTypesIfUnrelated(Type* leftType, Type* rightType,
                                                         const std::function<bool(Type*, Type*)>& isRelated) {
  Type* leftBase = getBaseTypeOfLiteralType(leftType);
  Type* rightBase = getBaseTypeOfLiteralType(rightType);
  if (!isRelated(leftBase, rightBase)) {
    return {leftBase, rightBase};
  }
  return {leftType, rightType};
}

void Checker::checkAssignmentOperator(ast::Node* left, ast::Kind op, ast::Node* right, Type* leftType,
                                      Type* rightType) {
  if (!ast::isAssignmentOperator(op)) {
    return;
  }
  if (left->parent != nullptr && ast::isDeclarationNode(left->parent) &&
      ast::getAssignmentDeclarationKind(left->parent) == ast::JSDeclarationKind::ExportsProperty) {
    ast::Symbol* sym = symbolNodeLinks_.get(left)->resolvedSymbol;
    if (sym != nullptr && sym->declarations().size() > 1 && core::hasFlag(rightType->flags, TypeFlags::Undefined)) {
      return;
    }
  }
  if (ast::isCompoundAssignmentOperator(op) && ast::isPropertyAccessExpression(left)) {
    recordNotPorted("checkPropertyAccessExpression.writeOnly");
  }
  if (checkReferenceExpression(
          left, diagnostics::The_left_hand_side_of_an_assignment_expression_must_be_a_variable_or_a_property_access,
          diagnostics::The_left_hand_side_of_an_assignment_expression_may_not_be_an_optional_property_access)) {
    const diagnostics::Message* headMessage = nullptr;
    if (exactOptionalPropertyTypes_ && ast::isPropertyAccessExpression(left) &&
        maybeTypeOfKind(rightType, TypeFlags::Undefined)) {
      recordNotPorted("isExactOptionalPropertyMismatch");
    }
    checkTypeAssignableToAndOptionallyElaborate(rightType, leftType, left, right, headMessage, nullptr);
  }
}

bool Checker::bothAreBigIntLike(Type* left, Type* right) {
  return isTypeAssignableToKind(left, TypeFlags::BigIntLike) && isTypeAssignableToKind(right, TypeFlags::BigIntLike);
}

ast::Kind Checker::getSuggestedBooleanOperator(ast::Kind op) {
  switch (op) {
    case ast::Kind::BarToken:
    case ast::Kind::BarEqualsToken:
      return ast::Kind::BarBarToken;
    case ast::Kind::CaretToken:
    case ast::Kind::CaretEqualsToken:
      return ast::Kind::ExclamationEqualsEqualsToken;
    case ast::Kind::AmpersandToken:
    case ast::Kind::AmpersandEqualsToken:
      return ast::Kind::AmpersandAmpersandToken;
    default:
      return ast::Kind::Unknown;
  }
}

bool Checker::checkArithmeticOperandType(ast::Node* operand, Type* t, const diagnostics::Message& diagnostic,
                                         bool isAwaitValid) {
  if (!isTypeAssignableTo(t, numberOrBigIntType_)) {
    if (isAwaitValid && core::hasFlag(t->flags, TypeFlags::Object | TypeFlags::Instantiable)) {
      recordNotPorted("getAwaitedTypeOfPromise");
    }
    error(operand, diagnostic);
    return false;
  }
  return true;
}

bool Checker::checkForDisallowedESSymbolOperand(ast::Node* left, ast::Node* right, Type* leftType, Type* rightType,
                                                ast::Kind op) {
  ast::Node* offendingSymbolOperand = nullptr;
  if (maybeTypeOfKindConsideringBaseConstraint(leftType, TypeFlags::ESSymbolLike)) {
    offendingSymbolOperand = left;
  } else if (maybeTypeOfKindConsideringBaseConstraint(rightType, TypeFlags::ESSymbolLike)) {
    offendingSymbolOperand = right;
  }
  if (offendingSymbolOperand != nullptr) {
    error(offendingSymbolOperand, diagnostics::The_0_operator_cannot_be_applied_to_type_symbol,
          {std::string(scanner::tokenToString(op))});
    return false;
  }
  return true;
}

void Checker::checkNaNEquality(ast::Node* errorNode, ast::Kind op, ast::Node* left, ast::Node* right) {
  bool isLeftNaN = isGlobalNaN(ast::skipParentheses(left));
  bool isRightNaN = isGlobalNaN(ast::skipParentheses(right));
  if (isLeftNaN || isRightNaN) {
    bool isEq = op == ast::Kind::EqualsEqualsEqualsToken || op == ast::Kind::EqualsEqualsToken;
    ast::DiagnosticPtr err =
        error(errorNode, diagnostics::This_condition_will_always_return_0,
              {std::string(scanner::tokenToString(isEq ? ast::Kind::FalseKeyword : ast::Kind::TrueKeyword))});
    if (isLeftNaN && isRightNaN) {
      return;
    }
    std::string_view opStr = (op == ast::Kind::ExclamationEqualsEqualsToken || op == ast::Kind::ExclamationEqualsToken)
                                 ? scanner::tokenToString(ast::Kind::ExclamationToken)
                                 : std::string_view{};
    ast::Node* location = isLeftNaN ? right : left;
    ast::Node* expression = ast::skipParentheses(location);
    std::string entityName = ast::isEntityNameExpression(expression) ? entityNameToString(expression) : "...";
    std::string suggestion = std::string(opStr) + "Number.isNaN(" + entityName + ")";
    err->addRelatedInfo(newDiagnosticForNode(location, diagnostics::Did_you_mean_0, {std::move(suggestion)}));
  }
}

bool Checker::isGlobalNaN(ast::Node* expr) {
  if (ast::isIdentifier(expr) && expr->text() == "NaN") {
    ast::Symbol* globalNaNSymbol = getGlobalNaNSymbolOrNil();
    return globalNaNSymbol != nullptr && globalNaNSymbol == getResolvedSymbol(expr);
  }
  return false;
}

ast::Symbol* Checker::getGlobalNaNSymbolOrNil() {
  if (!globalNaNSymbolResolved_) {
    globalNaNSymbolResolved_ = true;
    globalNaNSymbol_ = getGlobalSymbol("NaN", ast::SymbolFlags::Value, nullptr);
  }
  return globalNaNSymbol_;
}

bool Checker::isTypeEqualityComparableTo(Type* source, Type* target) {
  return core::hasFlag(target->flags, TypeFlags::Nullable) || isTypeComparableTo(source, target);
}

Type* Checker::checkTruthinessOfType(Type* t, ast::Node* node) {
  if (core::hasFlag(t->flags, TypeFlags::Void)) {
    error(node, diagnostics::An_expression_of_type_void_cannot_be_tested_for_truthiness);
    return t;
  }
  PredicateSemantics semantics = getSyntacticTruthySemantics(node);
  if (semantics != PredicateSemantics::Sometimes) {
    error(node, semantics == PredicateSemantics::Always ? diagnostics::This_kind_of_expression_is_always_truthy
                                                        : diagnostics::This_kind_of_expression_is_always_falsy);
  }
  return t;
}

PredicateSemantics Checker::getSyntacticTruthySemantics(ast::Node* node) {
  node = ast::skipOuterExpressions(node, ast::OuterExpressionKinds::All);
  switch (node->kind) {
    case ast::Kind::NumericLiteral:
      if (node->text() == "0" || node->text() == "1") {
        return PredicateSemantics::Sometimes;
      }
      return PredicateSemantics::Always;
    case ast::Kind::ArrayLiteralExpression:
    case ast::Kind::ArrowFunction:
    case ast::Kind::BigIntLiteral:
    case ast::Kind::ClassExpression:
    case ast::Kind::FunctionExpression:
    case ast::Kind::JsxElement:
    case ast::Kind::JsxSelfClosingElement:
    case ast::Kind::ObjectLiteralExpression:
    case ast::Kind::RegularExpressionLiteral:
      return PredicateSemantics::Always;
    case ast::Kind::VoidExpression:
    case ast::Kind::NullKeyword:
      return PredicateSemantics::Never;
    case ast::Kind::NoSubstitutionTemplateLiteral:
    case ast::Kind::StringLiteral:
      return !node->text().empty() ? PredicateSemantics::Always : PredicateSemantics::Never;
    case ast::Kind::ConditionalExpression:
      return getSyntacticTruthySemantics(node->asConditionalExpression()->whenTrue) |
             getSyntacticTruthySemantics(node->asConditionalExpression()->whenFalse);
    case ast::Kind::Identifier:
      if (getResolvedSymbol(node) == undefinedSymbol_) {
        return PredicateSemantics::Never;
      }
      break;
    default:
      break;
  }
  return PredicateSemantics::Sometimes;
}

bool Checker::checkReferenceExpression(ast::Node* expr, const diagnostics::Message& invalidReferenceMessage,
                                       const diagnostics::Message& invalidOptionalChainMessage) {
  ast::Node* node =
      ast::skipOuterExpressions(expr, ast::OuterExpressionKinds::Assertions | ast::OuterExpressionKinds::Parentheses);
  if (node->kind != ast::Kind::Identifier && !ast::isAccessExpression(node)) {
    error(expr, invalidReferenceMessage);
    return false;
  }
  if (core::hasFlag(node->flags, ast::NodeFlags::OptionalChain)) {
    error(expr, invalidOptionalChainMessage);
    return false;
  }
  return true;
}

ast::Symbol* Checker::getResolvedSymbol(ast::Node* node) {
  SymbolNodeLinks* links = symbolNodeLinks_.get(node);
  if (links->resolvedSymbol == nullptr) {
    ast::Symbol* symbol = nullptr;
    if (!ast::nodeIsMissing(node)) {
      symbol = resolveName(node, node->text(), ast::SymbolFlags::Value | ast::SymbolFlags::ExportValue,
                           getCannotFindNameDiagnosticForName(node), !ast::isWriteOnlyAccess(node),
                           false /*excludeGlobals*/);
    }
    links->resolvedSymbol = symbol != nullptr ? symbol : unknownSymbol_;
  }
  return links->resolvedSymbol;
}

ast::Symbol* Checker::getResolvedSymbolOrNil(ast::Node* node) { return symbolNodeLinks_.get(node)->resolvedSymbol; }

const diagnostics::Message* Checker::getCannotFindNameDiagnosticForName(ast::Node* node) {
  std::string_view text = node->text();
  if (text == "document" || text == "console") {
    return &diagnostics::
        Cannot_find_name_0_Do_you_need_to_change_your_target_library_Try_changing_the_lib_compiler_option_to_include_dom;
  }
  if (text == "$") {
    return core::usesWildcardTypes(compilerOptions_)
               ? &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_jQuery_Try_npm_i_save_dev_types_Slashjquery
               : &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_jQuery_Try_npm_i_save_dev_types_Slashjquery_and_then_add_jquery_to_the_types_field_in_your_tsconfig;
  }
  if (text == "beforeEach" || text == "describe" || text == "suite" || text == "it" || text == "test") {
    return core::usesWildcardTypes(compilerOptions_)
               ? &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_a_test_runner_Try_npm_i_save_dev_types_Slashjest_or_npm_i_save_dev_types_Slashmocha
               : &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_a_test_runner_Try_npm_i_save_dev_types_Slashjest_or_npm_i_save_dev_types_Slashmocha_and_then_add_jest_or_mocha_to_the_types_field_in_your_tsconfig;
  }
  if (text == "process" || text == "require" || text == "Buffer" || text == "module" || text == "NodeJS") {
    return core::usesWildcardTypes(compilerOptions_)
               ? &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_node_Try_npm_i_save_dev_types_Slashnode
               : &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_node_Try_npm_i_save_dev_types_Slashnode_and_then_add_node_to_the_types_field_in_your_tsconfig;
  }
  if (text == "Bun") {
    return core::usesWildcardTypes(compilerOptions_)
               ? &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_Bun_Try_npm_i_save_dev_types_Slashbun
               : &diagnostics::
                     Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_Bun_Try_npm_i_save_dev_types_Slashbun_and_then_add_bun_to_the_types_field_in_your_tsconfig;
  }
  if (text == "Map" || text == "Set" || text == "Promise" || text == "Symbol" || text == "WeakMap" ||
      text == "WeakSet" || text == "Iterator" || text == "AsyncIterator" || text == "SharedArrayBuffer" ||
      text == "Atomics" || text == "AsyncIterable" || text == "AsyncIterableIterator" || text == "AsyncGenerator" ||
      text == "AsyncGeneratorFunction" || text == "BigInt" || text == "Reflect" || text == "BigInt64Array" ||
      text == "BigUint64Array") {
    return &diagnostics::
        Cannot_find_name_0_Do_you_need_to_change_your_target_library_Try_changing_the_lib_compiler_option_to_1_or_later;
  }
  if (text == "await" && node->parent != nullptr && ast::isCallExpression(node->parent)) {
    return &diagnostics::Cannot_find_name_0_Did_you_mean_to_write_this_in_an_async_function;
  }
  if (node->parent != nullptr && node->parent->kind == ast::Kind::ShorthandPropertyAssignment) {
    return &diagnostics::
        No_value_exists_in_scope_for_the_shorthand_property_0_Either_declare_one_or_provide_an_initializer;
  }
  return &diagnostics::Cannot_find_name_0;
}

}  // namespace tspp::checker

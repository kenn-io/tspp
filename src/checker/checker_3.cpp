// Port of tsc/internal/checker/checker.go (part 3: diagnostics, symbol merging, entity resolution, symbol types,
// declared types, widening, type resolution cycle tracking).
//
// Functions appear in Go's order so subsequent slices slot in cleanly.

#include <algorithm>
#include <array>
#include <utility>

#include "ast/ast.hpp"
#include "binder/binder.hpp"
#include "checker/checker.hpp"
#include "core/compileroptions.hpp"
#include "core/tristate.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"

namespace tspp::checker {

namespace {

constexpr int32_t maxSerializationLevel = 10;

ast::Node* getAdjustedNodeForError(ast::Node* node) {
  ast::Node* name = ast::getNameOfDeclaration(node);
  return name != nullptr ? name : node;
}

ast::Node* getFirstDeclaration(ast::Symbol* symbol) {
  auto decls = symbol->declarations();
  return decls.empty() ? nullptr : decls[0];
}

ast::SymbolFlags getExcludedSymbolFlags(ast::SymbolFlags flags) {
  ast::SymbolFlags result = ast::SymbolFlags::None;
  if (core::hasFlag(flags, ast::SymbolFlags::BlockScopedVariable)) {
    result |= ast::SymbolFlags::BlockScopedVariableExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::FunctionScopedVariable)) {
    result |= ast::SymbolFlags::FunctionScopedVariableExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::Property)) {
    result |= ast::SymbolFlags::PropertyExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::EnumMember)) {
    result |= ast::SymbolFlags::EnumMemberExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::Function)) {
    result |= ast::SymbolFlags::FunctionExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::Class)) {
    result |= ast::SymbolFlags::ClassExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::Interface)) {
    result |= ast::SymbolFlags::InterfaceExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::RegularEnum)) {
    result |= ast::SymbolFlags::RegularEnumExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::ConstEnum)) {
    result |= ast::SymbolFlags::ConstEnumExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::ValueModule)) {
    result |= ast::SymbolFlags::ValueModuleExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::Method)) {
    result |= ast::SymbolFlags::MethodExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::GetAccessor)) {
    result |= ast::SymbolFlags::GetAccessorExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::SetAccessor)) {
    result |= ast::SymbolFlags::SetAccessorExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::TypeParameter)) {
    result |= ast::SymbolFlags::TypeParameterExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::TypeAlias)) {
    result |= ast::SymbolFlags::TypeAliasExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::Alias)) {
    result |= ast::SymbolFlags::AliasExcludes;
  }
  if (core::hasFlag(flags, ast::SymbolFlags::ReplaceableByMethod)) {
    result &= ~ast::SymbolFlags::Method;
  }
  return result;
}

bool declarationBelongsToPrivateAmbientMember(ast::Node* declaration) {
  return core::hasFlag(declaration->flags, ast::NodeFlags::Ambient) &&
         ast::hasSyntacticModifier(declaration, ast::ModifierFlags::Private);
}

}  // namespace

std::vector<ast::DiagnosticPtr> Checker::getDiagnostics(ast::SourceFile* sourceFile) {
  bool checkUnused = core::isTrue(compilerOptions_.noUnusedLocals) || core::isTrue(compilerOptions_.noUnusedParameters);
  checkSourceFile(sourceFile, checkUnused);
  return diagnostics_.getDiagnosticsForFile(sourceFile);
}

std::vector<ast::DiagnosticPtr> Checker::getGlobalDiagnostics() {
  produceDeferredDiagnostics();
  return diagnostics_.getGlobalDiagnostics();
}

void Checker::produceDeferredDiagnostics() {
  auto callbacks = std::move(deferredDiagnosticCallbacks_);
  deferredDiagnosticCallbacks_.clear();
  for (const auto& cb : callbacks) {
    cb();
  }
}

ast::DiagnosticPtr Checker::addDiagnostic(ast::DiagnosticPtr diagnostic) {
  TSPP_ASSERT(diagnostic->category() != diagnostics::Category::Message,
              "Cannot report a Message-category diagnostic as an error.");
  if (serializationLevel_ < maxSerializationLevel) {
    return diagnostics_.add(std::move(diagnostic));
  }
  return diagnostic;
}

ast::DiagnosticPtr Checker::addSuggestionDiagnostic(ast::DiagnosticPtr diagnostic) {
  if (serializationLevel_ < maxSerializationLevel) {
    return suggestionDiagnostics_.add(std::move(diagnostic));
  }
  return diagnostic;
}

ast::DiagnosticPtr Checker::error(ast::Node* location, const diagnostics::Message& message,
                                  std::vector<std::string> args) {
  return addDiagnostic(newDiagnosticForNode(location, message, std::move(args)));
}

ast::DiagnosticPtr Checker::errorSkippedOnNoEmit(ast::Node* location, const diagnostics::Message& message,
                                                 std::vector<std::string> args) {
  ast::DiagnosticPtr diagnostic = error(location, message, std::move(args));
  diagnostic->setSkippedOnNoEmit();
  return diagnostic;
}

void Checker::errorOrSuggestion(bool isError, ast::Node* location, const diagnostics::Message& message,
                                std::vector<std::string> args) {
  addErrorOrSuggestion(isError, newDiagnosticForNode(location, message, std::move(args)));
}

void Checker::addErrorOrSuggestion(bool isError, ast::DiagnosticPtr diagnostic) {
  if (isError) {
    addDiagnostic(std::move(diagnostic));
  } else {
    auto suggestion = std::make_shared<ast::Diagnostic>(*diagnostic);
    suggestion->setCategory(diagnostics::Category::Suggestion);
    addSuggestionDiagnostic(std::move(suggestion));
  }
}

bool Checker::hasParseDiagnostics(const ast::SourceFile* sourceFile) const { return !sourceFile->diagnostics.empty(); }

ast::Symbol* Checker::newSymbol(ast::SymbolFlags flags, std::string_view name) {
  symbolCount_++;
  ast::Symbol* result = ast::newSymbol(arena_);
  result->setFlags(flags | ast::SymbolFlags::Transient);
  result->setName(arena_.copyString(name));
  return result;
}

ast::Symbol* Checker::newSymbolEx(ast::SymbolFlags flags, std::string_view name, ast::CheckFlags checkFlags) {
  ast::Symbol* result = newSymbol(flags, name);
  result->setCheckFlags(checkFlags);
  return result;
}

void Checker::mergeSymbolTable(ast::SymbolTable* target, const ast::SymbolTable* source, bool unidirectional,
                               ast::Symbol* mergedParent) {
  if (source == nullptr) {
    return;
  }
  for (size_t i = 0; i < source->size(); ++i) {
    std::string_view id = source->keyAt(i);
    ast::Symbol* sourceSymbol = source->symbolAt(i);
    ast::Symbol* targetSymbol = target->get(id);
    ast::Symbol* merged = targetSymbol != nullptr ? mergeSymbol(targetSymbol, sourceSymbol, unidirectional)
                                                  : getMergedSymbol(sourceSymbol);
    if (mergedParent != nullptr && targetSymbol != nullptr) {
      if (core::hasFlag(merged->flags(), ast::SymbolFlags::Transient)) {
        merged->setParent(mergedParent);
      }
    }
    target->set(arena_, id, merged);
  }
}

ast::Symbol* Checker::mergeSymbol(ast::Symbol* target, ast::Symbol* source, bool unidirectional) {
  if (!core::hasFlag(target->flags(), getExcludedSymbolFlags(source->flags())) ||
      core::hasFlag(source->flags() | target->flags(), ast::SymbolFlags::Assignment)) {
    if (source == target) {
      return target;
    }
    if (!core::hasFlag(target->flags(), ast::SymbolFlags::Transient)) {
      ast::Symbol* resolvedTarget = resolveSymbol(target);
      if (resolvedTarget == unknownSymbol_) {
        return source;
      }
      if (!core::hasFlag(resolvedTarget->flags(), getExcludedSymbolFlags(source->flags())) ||
          core::hasFlag(source->flags() | resolvedTarget->flags(), ast::SymbolFlags::Assignment)) {
        target = cloneSymbol(resolvedTarget);
      } else {
        reportMergeSymbolError(target, source);
        return source;
      }
    }
    if (core::hasFlag(source->flags(), ast::SymbolFlags::ValueModule) &&
        core::hasFlag(target->flags(), ast::SymbolFlags::ValueModule) &&
        core::hasFlag(target->flags(), ast::SymbolFlags::ConstEnumOnlyModule) &&
        !core::hasFlag(source->flags(), ast::SymbolFlags::ConstEnumOnlyModule)) {
      target->setFlags(target->flags() & ~ast::SymbolFlags::ConstEnumOnlyModule);
    }
    ast::SymbolFlags sourceFlags = source->flags();
    if (!core::hasFlag(target->flags(), ast::SymbolFlags::ConstEnumOnlyModule)) {
      sourceFlags &= ~ast::SymbolFlags::ConstEnumOnlyModule;
    }
    target->setFlags(target->flags() | sourceFlags);
    if (source->valueDeclaration() != nullptr) {
      binder::setValueDeclaration(target, source->valueDeclaration());
    }
    for (ast::Node* decl : source->declarations()) {
      target->appendDeclaration(arena_, decl);
    }
    if (source->members() != nullptr) {
      mergeSymbolTable(ast::getMembers(target, arena_), source->members(), unidirectional, nullptr);
    }
    if (source->exports() != nullptr) {
      mergeSymbolTable(ast::getExports(target, arena_), source->exports(), unidirectional, target);
    }
    if (!unidirectional) {
      recordMergedSymbol(target, source);
    }
  } else if (core::hasFlag(target->flags(), ast::SymbolFlags::NamespaceModule)) {
    if (target != globalThisSymbol_) {
      error(ast::getNameOfDeclaration(getFirstDeclaration(source)),
            diagnostics::Cannot_augment_module_0_with_value_exports_because_it_resolves_to_a_non_module_entity,
            {symbolToString(target)});
    }
  } else {
    reportMergeSymbolError(target, source);
  }
  return target;
}

void Checker::reportMergeSymbolError(ast::Symbol* target, ast::Symbol* source) {
  bool isEitherEnum =
      core::hasFlag(target->flags(), ast::SymbolFlags::Enum) || core::hasFlag(source->flags(), ast::SymbolFlags::Enum);
  bool isEitherBlockScoped = core::hasFlag(target->flags(), ast::SymbolFlags::BlockScopedVariable) ||
                             core::hasFlag(source->flags(), ast::SymbolFlags::BlockScopedVariable);
  const diagnostics::Message* message = &diagnostics::Duplicate_identifier_0;
  if (isEitherEnum) {
    message = &diagnostics::Enum_declarations_can_only_merge_with_namespace_or_other_enum_declarations;
  } else if (isEitherBlockScoped) {
    message = &diagnostics::Cannot_redeclare_block_scoped_variable_0;
  }
  ast::SourceFile* sourceSymbolFile = ast::getSourceFileOfNode(getFirstDeclaration(source));
  ast::SourceFile* targetSymbolFile = ast::getSourceFileOfNode(getFirstDeclaration(target));
  bool isSourcePlainJS = ast::isPlainJSFile(sourceSymbolFile, compilerOptions_.checkJs);
  bool isTargetPlainJS = ast::isPlainJSFile(targetSymbolFile, compilerOptions_.checkJs);
  std::string name = symbolToString(source);
  if (!isSourcePlainJS) {
    addDuplicateDeclarationErrorsForSymbols(source, *message, name, target);
  }
  if (!isTargetPlainJS) {
    addDuplicateDeclarationErrorsForSymbols(target, *message, name, source);
  }
}

void Checker::addDuplicateDeclarationErrorsForSymbols(ast::Symbol* target, const diagnostics::Message& message,
                                                      std::string_view symbolName, ast::Symbol* source) {
  for (ast::Node* node : target->declarations()) {
    addDuplicateDeclarationError(node, message, symbolName, source->declarations());
  }
}

void Checker::addDuplicateDeclarationError(ast::Node* node, const diagnostics::Message& message,
                                           std::string_view symbolName, std::span<ast::Node* const> relatedNodes) {
  ast::Node* errorNode = getAdjustedNodeForError(node);
  if (errorNode == nullptr) {
    errorNode = node;
  }
  ast::DiagnosticPtr err = lookupOrIssueError(errorNode, message, {std::string(symbolName)});
  for (ast::Node* relatedNode : relatedNodes) {
    ast::Node* adjustedNode = getAdjustedNodeForError(relatedNode);
    if (adjustedNode == errorNode) {
      continue;
    }
    ast::DiagnosticPtr leadingMessage =
        newDiagnosticForNode(adjustedNode, diagnostics::X_0_was_also_declared_here, {std::string(symbolName)});
    ast::DiagnosticPtr followOnMessage = newDiagnosticForNode(adjustedNode, diagnostics::X_and_here);
    auto existing = err->relatedInformation();
    if (existing.size() >= 5 || std::ranges::any_of(existing, [&](const ast::DiagnosticPtr& d) {
          return ast::compareDiagnostics(*d, *followOnMessage) == 0 ||
                 ast::compareDiagnostics(*d, *leadingMessage) == 0;
        })) {
      continue;
    }
    if (existing.empty()) {
      err->addRelatedInfo(std::move(leadingMessage));
    } else {
      err->addRelatedInfo(std::move(followOnMessage));
    }
  }
}

ast::DiagnosticPtr Checker::lookupOrIssueError(ast::Node* location, const diagnostics::Message& message,
                                               std::vector<std::string> args) {
  return addDiagnostic(newDiagnosticForNode(location, message, std::move(args)));
}

ast::Symbol* Checker::cloneSymbol(ast::Symbol* symbol) {
  ast::Symbol* result = newSymbol(symbol->flags(), symbol->name());
  result->setDeclarations(arena_, symbol->declarations());
  result->setParent(symbol->parent());
  result->setValueDeclaration(symbol->valueDeclaration());
  if (symbol->members() != nullptr) {
    result->setMembers(symbol->members()->clone(arena_), arena_);
  }
  if (symbol->exports() != nullptr) {
    result->setExports(symbol->exports()->clone(arena_), arena_);
  }
  recordMergedSymbol(result, symbol);
  return result;
}

ast::Symbol* Checker::getMergedSymbol(ast::Symbol* symbol) {
  if (symbol != nullptr) {
    if (ast::Symbol** merged = mergedSymbols_.tryGet(symbol); merged != nullptr && *merged != nullptr) {
      return *merged;
    }
  }
  return symbol;
}

void Checker::recordMergedSymbol(ast::Symbol* target, ast::Symbol* source) { *mergedSymbols_.get(source) = target; }

ast::Symbol* Checker::getExportSymbolOfValueSymbolIfExported(ast::Symbol* symbol) {
  if (symbol != nullptr && symbol->exportSymbol() != nullptr) {
    return getMergedSymbol(symbol->exportSymbol());
  }
  return getMergedSymbol(symbol);
}

ast::Symbol* Checker::getSymbolOfDeclaration(ast::Node* node) {
  ast::DeclarationBase* decl = node->declarationData();
  ast::Symbol* symbol = decl == nullptr ? nullptr : decl->symbol;
  if (symbol != nullptr) {
    return getMergedSymbol(getLateBoundSymbol(symbol));
  }
  return nullptr;
}

ast::Symbol* Checker::getLateBoundSymbol(ast::Symbol* symbol) {
  if (!core::hasFlag(symbol->flags(), ast::SymbolFlags::ClassMember) ||
      symbol->name() != ast::internalSymbolNameComputed) {
    return symbol;
  }
  recordNotPorted("getLateBoundSymbol");
  return symbol;
}

ast::Symbol* Checker::resolveSymbol(ast::Symbol* symbol) { return resolveSymbolEx(symbol, false); }

ast::Symbol* Checker::resolveSymbolEx(ast::Symbol* symbol, bool dontResolveAlias) {
  if (!dontResolveAlias &&
      ast::isNonLocalAlias(symbol, ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace)) {
    recordNotPorted("resolveAlias");
    return unknownSymbol_;
  }
  return symbol;
}

ast::Symbol* Checker::resolveEntityName(ast::Node* name, ast::SymbolFlags meaning, bool ignoreErrors,
                                        bool dontResolveAlias, ast::Node* location) {
  if (ast::nodeIsMissing(name)) {
    return nullptr;
  }
  ast::Symbol* symbol = nullptr;
  switch (name->kind) {
    case ast::Kind::Identifier: {
      const diagnostics::Message* message = nullptr;
      if (!ignoreErrors) {
        if (meaning == ast::SymbolFlags::Namespace || core::hasFlag(name->flags, ast::NodeFlags::Synthesized)) {
          message = &diagnostics::Cannot_find_namespace_0;
        } else {
          message = getCannotFindNameDiagnosticForName(ast::getFirstIdentifier(name));
        }
      }
      ast::Node* resolveLocation = location != nullptr ? location : name;
      if (meaning == ast::SymbolFlags::Namespace) {
        symbol = getMergedSymbol(
            resolveName(resolveLocation, name->text(), meaning, nullptr, true /*isUse*/, false /*excludeGlobals*/));
        if (symbol == nullptr) {
          ast::Symbol* alias = getMergedSymbol(resolveName(resolveLocation, name->text(), ast::SymbolFlags::Alias,
                                                           nullptr, true /*isUse*/, false /*excludeGlobals*/));
          if (alias != nullptr && alias->name() == ast::internalSymbolNameExportEquals) {
            symbol = alias->parent();
          }
        }
        if (symbol == nullptr && message != nullptr) {
          resolveName(resolveLocation, name->text(), meaning, message, true /*isUse*/, false /*excludeGlobals*/);
        }
      } else {
        symbol = getMergedSymbol(
            resolveName(resolveLocation, name->text(), meaning, message, true /*isUse*/, false /*excludeGlobals*/));
      }
      break;
    }
    case ast::Kind::QualifiedName: {
      ast::QualifiedName* qualified = name->asQualifiedName();
      symbol = resolveQualifiedName(name, qualified->left, qualified->right, meaning, ignoreErrors, location);
      break;
    }
    case ast::Kind::PropertyAccessExpression: {
      ast::PropertyAccessExpression* access = name->asPropertyAccessExpression();
      symbol = resolveQualifiedName(name, access->expression, access->name(), meaning, ignoreErrors, location);
      break;
    }
    default:
      core::fatal("Unknown entity name kind");
  }
  if (symbol != nullptr && symbol != unknownSymbol_) {
    if (!core::hasFlag(name->flags, ast::NodeFlags::Synthesized) && ast::isEntityName(name) &&
        (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias) ||
         (name->parent != nullptr && name->parent->kind == ast::Kind::ExportAssignment))) {
      recordNotPorted("markSymbolOfAliasDeclarationIfTypeOnly");
    }
    if (!core::hasFlag(symbol->flags(), meaning) && !dontResolveAlias &&
        core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
      recordNotPorted("resolveAlias");
      return unknownSymbol_;
    }
  }
  return symbol;
}

ast::Symbol* Checker::resolveQualifiedName(ast::Node* /*name*/, ast::Node* left, ast::Node* right,
                                           ast::SymbolFlags meaning, bool ignoreErrors, ast::Node* location) {
  ast::Symbol* ns =
      resolveEntityName(left, ast::SymbolFlags::Namespace, ignoreErrors, false /*dontResolveAlias*/, location);
  if (ns == nullptr || ast::nodeIsMissing(right)) {
    return nullptr;
  }
  if (ns == unknownSymbol_) {
    return ns;
  }
  recordNotPorted("resolveQualifiedName");
  (void)meaning;
  return nullptr;
}

ast::SymbolFlags Checker::getSymbolFlags(ast::Symbol* symbol) {
  ast::SymbolFlags flags = symbol->flags();
  if (core::hasFlag(flags, ast::SymbolFlags::Alias)) {
    recordNotPorted("resolveAlias");
  }
  return flags;
}

Type* Checker::getTypeOfSymbol(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::DeferredType)) {
    recordNotPorted("getTypeOfSymbolWithDeferredType");
    return errorType_;
  }
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Instantiated)) {
    recordNotPorted("getTypeOfInstantiatedSymbol");
    return errorType_;
  }
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Mapped)) {
    recordNotPorted("getTypeOfMappedSymbol");
    return errorType_;
  }
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::ReverseMapped)) {
    recordNotPorted("getTypeOfReverseMappedSymbol");
    return errorType_;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Accessor)) {
    recordNotPorted("getTypeOfAccessors");
    return errorType_;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Variable | ast::SymbolFlags::Property)) {
    return getTypeOfVariableOrParameterOrProperty(symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Function | ast::SymbolFlags::Method | ast::SymbolFlags::Class |
                                         ast::SymbolFlags::Enum | ast::SymbolFlags::ValueModule)) {
    recordNotPorted("getTypeOfFuncClassEnumModule");
    return errorType_;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::EnumMember)) {
    recordNotPorted("getTypeOfEnumMember");
    return errorType_;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
    recordNotPorted("getTypeOfAlias");
    return errorType_;
  }
  return errorType_;
}

Type* Checker::getTypeOfVariableOrParameterOrProperty(ast::Symbol* symbol) {
  ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
  if (links->resolvedType == nullptr) {
    Type* t = getTypeOfVariableOrParameterOrPropertyWorker(symbol);
    TSPP_ASSERT(t != nullptr, "Unexpected nil type");
    if (links->resolvedType == nullptr) {
      links->resolvedType = t;
    }
    return t;
  }
  return links->resolvedType;
}

Type* Checker::getTypeOfVariableOrParameterOrPropertyWorker(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Prototype)) {
    recordNotPorted("getTypeOfPrototypeProperty");
    return errorType_;
  }
  if (symbol == requireSymbol_) {
    return anyType_;
  }
  ast::Node* declaration = symbol->valueDeclaration();
  TSPP_ASSERT(declaration != nullptr, "Variable/parameter/property symbol missing valueDeclaration");
  if (ast::isSourceFile(declaration) && ast::isJsonSourceFile(declaration->asSourceFile())) {
    auto statements = declaration->statements();
    if (statements.empty()) {
      return emptyObjectType_;
    }
    return getWidenedType(getWidenedLiteralType(checkExpression(statements[0]->expression())));
  }
  if (!pushTypeResolution(symbol, TypeSystemPropertyName::Type)) {
    return reportCircularityError(symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::ModuleExports)) {
    popTypeResolution();
    recordNotPorted("getTypeOfModuleExports");
    return errorType_;
  }
  Type* result = nullptr;
  switch (declaration->kind) {
    case ast::Kind::Parameter:
    case ast::Kind::PropertyDeclaration:
    case ast::Kind::PropertySignature:
    case ast::Kind::VariableDeclaration:
    case ast::Kind::BindingElement:
      result = getWidenedTypeForVariableLikeDeclaration(declaration, true /*reportErrors*/);
      break;
    default:
      recordNotPorted("getTypeOfVariableOrParameterOrPropertyWorker");
      result = errorType_;
      break;
  }
  if (!popTypeResolution()) {
    return reportCircularityError(symbol);
  }
  return result;
}

Type* Checker::getWidenedTypeForVariableLikeDeclaration(ast::Node* declaration, bool reportErrors) {
  return widenTypeForVariableLikeDeclaration(
      getTypeForVariableLikeDeclaration(declaration, true /*includeOptionality*/, CheckMode::Normal), declaration,
      reportErrors);
}

Type* Checker::getTypeForVariableLikeDeclaration(ast::Node* declaration, bool includeOptionality, CheckMode checkMode) {
  if (ast::isVariableDeclaration(declaration)) {
    ast::Node* grandParent = declaration->parent->parent;
    if (grandParent->kind == ast::Kind::ForInStatement || grandParent->kind == ast::Kind::ForOfStatement) {
      recordNotPorted("getTypeForForInOrOfVariable");
      return errorType_;
    }
  } else if (ast::isBindingElement(declaration)) {
    recordNotPorted("getTypeForBindingElement");
    return errorType_;
  }

  bool isProperty = (ast::isPropertyDeclaration(declaration) && !ast::hasAccessorModifier(declaration)) ||
                    ast::isPropertySignatureDeclaration(declaration);
  bool isOptional = includeOptionality && isOptionalDeclaration(declaration);

  Type* declaredType = tryGetTypeFromTypeNode(declaration);
  if (ast::isCatchClauseVariableDeclarationOrBindingElement(declaration)) {
    if (declaredType != nullptr) {
      return core::hasFlag(declaredType->flags, TypeFlags::AnyOrUnknown) ? declaredType : errorType_;
    }
    return useUnknownInCatchVariables_ ? unknownType_ : anyType_;
  }
  if (declaredType != nullptr) {
    return addOptionalityEx(declaredType, isProperty, isOptional);
  }

  if (noImplicitAny_ && ast::isVariableDeclaration(declaration) && !ast::isBindingPattern(declaration->name()) &&
      !core::hasFlag(getCombinedModifierFlagsCached(declaration), ast::ModifierFlags::Export) &&
      !core::hasFlag(declaration->flags, ast::NodeFlags::Ambient)) {
    ast::Node* initializer = declaration->initializer();
    if (!core::hasFlag(getCombinedNodeFlagsCached(declaration), ast::NodeFlags::Constant) &&
        (initializer == nullptr || isNullOrUndefined(initializer))) {
      return autoType_;
    }
    if (initializer != nullptr && isEmptyArrayLiteral(initializer)) {
      return autoArrayType_;
    }
  }

  if (ast::isParameterDeclaration(declaration)) {
    recordNotPorted("getTypeForParameterDeclaration");
    return errorType_;
  }

  if (declaration->initializer() != nullptr) {
    Type* t = widenTypeInferredFromInitializer(declaration, checkDeclarationInitializer(declaration, checkMode));
    return addOptionalityEx(t, isProperty, isOptional);
  }

  if (noImplicitAny_ && ast::isPropertyDeclaration(declaration)) {
    recordNotPorted("getFlowTypeInConstructor");
    return errorType_;
  }

  if (ast::isJsxAttribute(declaration)) {
    return trueType_;
  }

  if (ast::isBindingPattern(declaration->name())) {
    recordNotPorted("getTypeFromBindingPattern");
    return errorType_;
  }

  return nullptr;
}

Type* Checker::checkDeclarationInitializer(ast::Node* declaration, CheckMode checkMode) {
  ast::Node* initializer = declaration->initializer();
  Type* t = getQuickTypeOfExpression(initializer);
  if (t == nullptr) {
    t = checkExpressionCachedEx(initializer, checkMode);
  }
  return t;
}

Type* Checker::widenTypeInferredFromInitializer(ast::Node* declaration, Type* t) {
  Type* widened = getWidenedLiteralTypeForInitializer(declaration, t);
  if (ast::isInJSFile(declaration)) {
    if (core::hasFlag(widened->flags, TypeFlags::Object)) {
      recordNotPorted("widenTypeInferredFromInitializer:jsObject");
    }
  }
  return widened;
}

Type* Checker::getWidenedLiteralTypeForInitializer(ast::Node* declaration, Type* t) {
  if (core::hasFlag(getCombinedNodeFlagsCached(declaration), ast::NodeFlags::Constant) ||
      isDeclarationReadonly(declaration)) {
    return t;
  }
  return getWidenedLiteralType(t);
}

Type* Checker::tryGetTypeFromTypeNode(ast::Node* declaration) {
  if (declaration->type() != nullptr) {
    return getTypeFromTypeNode(declaration->type());
  }
  return nullptr;
}

Type* Checker::getDeclaredTypeOfClassOrInterface(ast::Symbol* symbol) {
  DeclaredTypeLinks* links = declaredTypeLinks_.get(symbol);
  if (links->declaredType == nullptr) {
    ObjectFlags kind =
        core::hasFlag(symbol->flags(), ast::SymbolFlags::Class) ? ObjectFlags::Class : ObjectFlags::Interface;
    Type* t = newObjectType(kind, symbol);
    links->declaredType = t;
    std::vector<Type*> outerTypeParameters = getOuterTypeParametersOfClassOrInterface(symbol);
    std::vector<Type*> typeParameters =
        appendLocalTypeParametersOfClassOrInterfaceOrTypeAlias(outerTypeParameters, symbol);
    if (!typeParameters.empty() || kind == ObjectFlags::Class || !isThislessInterface(symbol)) {
      t->objectFlags |= ObjectFlags::Reference;
      InterfaceType* d = t->asInterfaceType();
      d->thisType = newTypeParameter(symbol);
      d->thisType->asTypeParameter()->isThisType = true;
      d->thisType->asTypeParameter()->constraint = t;
      typeParameters.push_back(d->thisType);
      d->allTypeParameters = arena_.copyArray<Type*>(typeParameters);
      d->outerTypeParameterCount = static_cast<int32_t>(outerTypeParameters.size());
      setResolvedTypeArguments(d, d->typeParameters());
      InstantiationMap& inst = ensureInstantiations(d);
      inst[getTypeListKey(resolvedTypeArguments(d))] = t;
      d->target = t;
    }
  }
  return links->declaredType;
}

bool Checker::isThislessInterface(ast::Symbol* symbol) {
  for (ast::Node* declaration : symbol->declarations()) {
    if (ast::isInterfaceDeclaration(declaration)) {
      if (core::hasFlag(declaration->flags, ast::NodeFlags::ContainsThis)) {
        return false;
      }
      for (ast::Node* node : ast::getExtendsHeritageClauseElements(declaration)) {
        ast::Node* name = ast::getHeritageClauseElementName(node);
        if (ast::isEntityName(name) || ast::isEntityNameExpression(name)) {
          ast::Symbol* baseSymbol = resolveEntityName(name, ast::SymbolFlags::Type, true /*ignoreErrors*/,
                                                      false /*dontResolveAlias*/, nullptr /*location*/);
          if (baseSymbol == nullptr || !core::hasFlag(baseSymbol->flags(), ast::SymbolFlags::Interface) ||
              getDeclaredTypeOfClassOrInterface(baseSymbol)->asInterfaceType()->thisType != nullptr) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

std::span<ast::Symbol*> Checker::getNamedMembers(const ast::SymbolTable* members) {
  if (ast::symbolTableSize(members) == 0) {
    return {};
  }
  std::vector<ast::Symbol*> result;
  result.reserve(members->size());
  for (size_t i = 0; i < members->size(); ++i) {
    std::string_view id = members->keyAt(i);
    ast::Symbol* symbol = members->symbolAt(i);
    if (isNamedMember(symbol, id)) {
      result.push_back(symbol);
    }
  }
  std::ranges::sort(result, [this](ast::Symbol* a, ast::Symbol* b) { return compareSymbols(a, b) < 0; });
  return arena_.copyArray<ast::Symbol*>(result);
}

bool Checker::isNamedMember(ast::Symbol* symbol, std::string_view id) {
  return !isReservedMemberName(id) && symbolIsValue(symbol);
}

bool Checker::symbolIsValue(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Value)) {
    return true;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
    recordNotPorted("getSymbolFlagsEx");
  }
  return false;
}

Type* Checker::getDeclaredTypeOfSymbol(ast::Symbol* symbol) {
  Type* result = tryGetDeclaredTypeOfSymbol(symbol);
  return result != nullptr ? result : errorType_;
}

Type* Checker::tryGetDeclaredTypeOfSymbol(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class | ast::SymbolFlags::Interface)) {
    return getDeclaredTypeOfClassOrInterface(symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeParameter)) {
    return getDeclaredTypeOfTypeParameter(symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeAlias)) {
    recordNotPorted("getDeclaredTypeOfTypeAlias");
    return errorType_;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Enum)) {
    recordNotPorted("getDeclaredTypeOfEnum");
    return errorType_;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::EnumMember)) {
    recordNotPorted("getDeclaredTypeOfEnumMember");
    return errorType_;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
    recordNotPorted("getDeclaredTypeOfAlias");
    return errorType_;
  }
  return nullptr;
}

std::vector<Type*> Checker::getOuterTypeParametersOfClassOrInterface(ast::Symbol* symbol) {
  ast::Node* declaration = getClassOrInterfaceLikeDeclaration(symbol);
  TSPP_ASSERT(declaration != nullptr,
              "Class was missing valueDeclaration -OR- non-class had no interface declarations");
  return getOuterTypeParameters(declaration, false /*includeThisTypes*/);
}

ast::Node* Checker::getClassOrInterfaceLikeDeclaration(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class | ast::SymbolFlags::Function)) {
    return symbol->valueDeclaration();
  }
  for (ast::Node* d : symbol->declarations()) {
    if (ast::isInterfaceDeclaration(d)) {
      return d;
    }
    if (ast::isVariableDeclaration(d)) {
      ast::Node* initializer = d->initializer();
      if (initializer != nullptr && ast::isFunctionExpressionOrArrowFunction(initializer)) {
        return d;
      }
    }
  }
  return nullptr;
}

std::vector<Type*> Checker::getOuterTypeParameters(ast::Node* node, bool includeThisTypes) {
  for (;;) {
    node = node->parent;
    if (node == nullptr) {
      return {};
    }
    ast::Kind kind = node->kind;
    switch (kind) {
      case ast::Kind::ClassDeclaration:
      case ast::Kind::ClassExpression:
      case ast::Kind::InterfaceDeclaration:
      case ast::Kind::CallSignature:
      case ast::Kind::ConstructSignature:
      case ast::Kind::MethodSignature:
      case ast::Kind::FunctionType:
      case ast::Kind::ConstructorType:
      case ast::Kind::FunctionDeclaration:
      case ast::Kind::MethodDeclaration:
      case ast::Kind::FunctionExpression:
      case ast::Kind::ArrowFunction:
      case ast::Kind::TypeAliasDeclaration:
      case ast::Kind::JSTypeAliasDeclaration:
      case ast::Kind::MappedType:
      case ast::Kind::ConditionalType: {
        std::vector<Type*> outerTypeParameters = getOuterTypeParameters(node, includeThisTypes);
        if (kind == ast::Kind::FunctionExpression || kind == ast::Kind::ArrowFunction ||
            ast::isObjectLiteralMethod(node)) {
          recordNotPorted("getOuterTypeParameters:contextSensitive");
        }
        if (kind == ast::Kind::MappedType) {
          outerTypeParameters.push_back(
              getDeclaredTypeOfTypeParameter(getSymbolOfDeclaration(node->asMappedTypeNode()->typeParameter)));
          return outerTypeParameters;
        }
        if (kind == ast::Kind::ConditionalType) {
          recordNotPorted("getInferTypeParameters");
          return outerTypeParameters;
        }
        std::vector<Type*> outerAndOwn = appendTypeParameters(std::move(outerTypeParameters), node->typeParameters());
        if (includeThisTypes && (kind == ast::Kind::ClassDeclaration || kind == ast::Kind::ClassExpression ||
                                 kind == ast::Kind::InterfaceDeclaration)) {
          Type* thisType = getDeclaredTypeOfClassOrInterface(getSymbolOfDeclaration(node))->asInterfaceType()->thisType;
          if (thisType != nullptr) {
            outerAndOwn.push_back(thisType);
          }
        }
        return outerAndOwn;
      }
      default:
        break;
    }
  }
}

std::vector<Type*> Checker::appendLocalTypeParametersOfClassOrInterfaceOrTypeAlias(std::vector<Type*> types,
                                                                                   ast::Symbol* symbol) {
  for (ast::Node* node : symbol->declarations()) {
    if (node->kind == ast::Kind::InterfaceDeclaration || node->kind == ast::Kind::ClassDeclaration ||
        node->kind == ast::Kind::ClassExpression || isTypeAlias(node)) {
      types = appendTypeParameters(std::move(types), node->typeParameters());
    }
  }
  return types;
}

std::vector<Type*> Checker::appendTypeParameters(std::vector<Type*> typeParameters,
                                                 std::span<ast::Node* const> declarations) {
  for (ast::Node* declaration : declarations) {
    Type* tp = getDeclaredTypeOfTypeParameter(getSymbolOfDeclaration(declaration));
    if (std::ranges::find(typeParameters, tp) == typeParameters.end()) {
      typeParameters.push_back(tp);
    }
  }
  return typeParameters;
}

Type* Checker::getDeclaredTypeOfTypeParameter(ast::Symbol* symbol) {
  DeclaredTypeLinks* links = declaredTypeLinks_.get(symbol);
  if (links->declaredType == nullptr) {
    links->declaredType = newTypeParameter(symbol);
  }
  return links->declaredType;
}

Type* Checker::createTypeFromGenericGlobalType(Type* genericGlobalType, std::span<Type* const> typeArguments) {
  if (genericGlobalType != emptyGenericType_) {
    return createTypeReference(genericGlobalType, typeArguments);
  }
  return emptyObjectType_;
}

Type* Checker::getGlobalStrictFunctionType(std::string_view name) {
  if (strictBindCallApply_) {
    return getGlobalType(name, 0, true);
  }
  return globalFunctionType_;
}

Type* Checker::createArrayType(Type* elementType) { return createArrayTypeEx(elementType, false); }

Type* Checker::createArrayTypeEx(Type* elementType, bool readonly) {
  std::array<Type*, 1> args = {elementType};
  return createTypeFromGenericGlobalType(readonly ? globalReadonlyArrayType_ : globalArrayType_, args);
}

bool Checker::isGenericIndexType(Type* t) {
  return core::hasFlag(getGenericObjectFlags(t), ObjectFlags::IsGenericIndexType);
}

ObjectFlags Checker::getGenericObjectFlags(Type* t) {
  ObjectFlags combinedFlags = ObjectFlags::None;
  if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection | TypeFlags::Substitution)) {
    if (!core::hasFlag(t->objectFlags, ObjectFlags::IsGenericTypeComputed)) {
      if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
        for (Type* u : t->types()) {
          combinedFlags |= getGenericObjectFlags(u);
        }
      } else {
        combinedFlags = getGenericObjectFlags(t->asSubstitutionType()->baseType) |
                        getGenericObjectFlags(t->asSubstitutionType()->constraint);
      }
      t->objectFlags |= ObjectFlags::IsGenericTypeComputed | combinedFlags;
    }
    return t->objectFlags & ObjectFlags::IsGenericType;
  }
  if (core::hasFlag(t->flags, TypeFlags::InstantiableNonPrimitive) ||
      (core::hasFlag(t->flags, TypeFlags::Index) &&
       !core::hasFlag(t->asIndexType()->indexFlags, IndexFlags::StringsOnly))) {
    return ObjectFlags::IsGenericIndexType | ObjectFlags::IsGenericObjectType;
  }
  if (core::hasFlag(t->flags, TypeFlags::InstantiablePrimitive)) {
    return isPatternLiteralType(t) ? ObjectFlags::None : ObjectFlags::IsGenericIndexType;
  }
  return ObjectFlags::None;
}

Type* Checker::widenTypeForVariableLikeDeclaration(Type* t, ast::Node* declaration, bool reportErrors) {
  if (t != nullptr) {
    if (reportErrors) {
      reportErrorsFromWidening(declaration, t, WideningKind::Normal);
    }
    if (core::hasFlag(t->flags, TypeFlags::UniqueESSymbol) &&
        (ast::isBindingElement(declaration) || declaration->type() == nullptr) &&
        t->symbol != getSymbolOfDeclaration(declaration)) {
      t = esSymbolType_;
    }
    return getWidenedType(t);
  }
  if (ast::isParameterDeclaration(declaration) && declaration->asParameterDeclaration()->dotDotDotToken != nullptr) {
    t = anyArrayType_;
  } else {
    t = anyType_;
  }
  if (reportErrors) {
    if (!declarationBelongsToPrivateAmbientMember(declaration)) {
      reportImplicitAny(declaration, t, WideningKind::Normal);
    }
  }
  return t;
}

void Checker::reportImplicitAny(ast::Node* declaration, Type* t, WideningKind /*wideningKind*/) {
  if (ast::isInJSFile(declaration) &&
      !ast::isCheckJSEnabledForFile(ast::getSourceFileOfNode(declaration), compilerOptions_)) {
    return;
  }
  std::string typeAsString = typeToString(getWidenedType(t));
  const diagnostics::Message* diagnostic = nullptr;
  switch (declaration->kind) {
    case ast::Kind::BinaryExpression:
    case ast::Kind::PropertyDeclaration:
    case ast::Kind::PropertySignature:
      diagnostic = noImplicitAny_
                       ? &diagnostics::Member_0_implicitly_has_an_1_type
                       : &diagnostics::Member_0_implicitly_has_an_1_type_but_a_better_type_may_be_inferred_from_usage;
      break;
    case ast::Kind::BindingElement:
      if (!noImplicitAny_) {
        return;
      }
      diagnostic = &diagnostics::Binding_element_0_implicitly_has_an_1_type;
      break;
    default:
      diagnostic = noImplicitAny_
                       ? &diagnostics::Variable_0_implicitly_has_an_1_type
                       : &diagnostics::Variable_0_implicitly_has_an_1_type_but_a_better_type_may_be_inferred_from_usage;
      break;
  }
  errorOrSuggestion(
      noImplicitAny_, declaration, *diagnostic,
      {scanner::declarationNameToString(ast::getNameOfDeclaration(declaration)), std::move(typeAsString)});
}

Type* Checker::getWidenedType(Type* t) {
  if (core::hasFlag(t->objectFlags, ObjectFlags::RequiresWidening)) {
    CachedTypeKey key{CachedTypeKind::Widened, t->id};
    if (auto it = cachedTypes_.find(key); it != cachedTypes_.end()) {
      return it->second;
    }
    Type* result = nullptr;
    if (core::hasFlag(t->flags, TypeFlags::Any | TypeFlags::Nullable)) {
      result = anyType_;
    } else if (isObjectLiteralType(t)) {
      recordNotPorted("getWidenedTypeOfObjectLiteral");
      result = t;
    } else if (core::hasFlag(t->flags, TypeFlags::Union)) {
      std::vector<Type*> widenedTypes;
      auto members = t->types();
      widenedTypes.reserve(members.size());
      for (Type* member : members) {
        if (core::hasFlag(member->flags, TypeFlags::Nullable)) {
          widenedTypes.push_back(member);
        } else {
          widenedTypes.push_back(getWidenedType(member));
        }
      }
      bool hasEmptyObj = std::ranges::any_of(widenedTypes, [this](Type* m) { return isEmptyObjectType(m); });
      result = getUnionTypeEx(widenedTypes, hasEmptyObj ? UnionReduction::Subtype : UnionReduction::Literal, nullptr,
                              nullptr);
    } else {
      recordNotPorted("getWidenedType:complex");
      result = t;
    }
    if (result != nullptr) {
      cachedTypes_[key] = result;
      return result;
    }
  }
  return t;
}

Type* Checker::getNonNullableType(Type* t) {
  if (!strictNullChecks_) {
    return t;
  }
  Type* input = core::hasFlag(t->flags, TypeFlags::Unknown) ? unknownUnionType_ : t;
  Type* reduced = getTypeWithFacts(input, TypeFacts::NEUndefinedOrNull);
  if (reduced == unknownUnionType_) {
    reduced = unknownType_;
  }
  return mapType(reduced, [this](Type* m) -> Type* {
    if (!core::hasFlag(m->flags, TypeFlags::Any) && hasTypeFacts(m, TypeFacts::EQUndefinedOrNull)) {
      recordNotPorted("getGlobalNonNullableTypeInstantiation");
    }
    return m;
  });
}

Type* Checker::getOptionalType(Type* t, bool isProperty) {
  TSPP_ASSERT(strictNullChecks_, "getOptionalType requires strictNullChecks");
  if (core::hasFlag(t->flags, TypeFlags::Undefined)) {
    return t;
  }
  Type* optional = isProperty ? undefinedOrMissingType_ : undefinedType_;
  std::array<Type*, 2> parts = {t, optional};
  return getUnionType(parts);
}

Type* Checker::addOptionality(Type* t) { return addOptionalityEx(t, false, true); }

Type* Checker::addOptionalityEx(Type* t, bool isProperty, bool isOptional) {
  return strictNullChecks_ && isOptional ? getOptionalType(t, isProperty) : t;
}

Type* Checker::getNullableType(Type* t, TypeFlags flags) {
  TypeFlags missing = (flags & ~t->flags) & (TypeFlags::Undefined | TypeFlags::Null);
  if (missing == TypeFlags::None) {
    return t;
  }
  std::vector<Type*> parts;
  parts.push_back(t);
  if (core::hasFlag(missing, TypeFlags::Undefined)) {
    parts.push_back(undefinedType_);
  }
  if (core::hasFlag(missing, TypeFlags::Null)) {
    parts.push_back(nullType_);
  }
  return getUnionType(parts);
}

bool Checker::containsUndefinedType(Type* t) { return maybeTypeOfKind(t, TypeFlags::Undefined); }

bool Checker::pushTypeResolution(TypeSystemEntity target, TypeSystemPropertyName propertyName) {
  int cycleStart = findResolutionCycleStartIndex(target, propertyName);
  if (cycleStart >= 0) {
    for (size_t i = static_cast<size_t>(cycleStart); i < typeResolutions_.size(); ++i) {
      typeResolutions_[i].result = false;
    }
    return false;
  }
  typeResolutions_.push_back(TypeResolution{target, propertyName, true});
  return true;
}

bool Checker::popTypeResolution() {
  bool result = typeResolutions_.back().result;
  typeResolutions_.pop_back();
  return result;
}

int Checker::findResolutionCycleStartIndex(TypeSystemEntity target, TypeSystemPropertyName propertyName) {
  for (int i = static_cast<int>(typeResolutions_.size()) - 1; i >= static_cast<int>(resolutionStart_); --i) {
    const TypeResolution& resolution = typeResolutions_[static_cast<size_t>(i)];
    if (typeResolutionHasProperty(resolution)) {
      return -1;
    }
    if (resolution.target == target && resolution.propertyName == propertyName) {
      return i;
    }
  }
  return -1;
}

bool Checker::typeResolutionHasProperty(const TypeResolution& r) {
  switch (r.propertyName) {
    case TypeSystemPropertyName::Type:
      return valueSymbolLinks_.get(std::get<ast::Symbol*>(r.target))->resolvedType != nullptr;
    case TypeSystemPropertyName::DeclaredType:
      return typeAliasLinks_.get(std::get<ast::Symbol*>(r.target))->declaredType != nullptr;
    case TypeSystemPropertyName::ResolvedTypeArguments:
      return !resolvedTypeArguments(std::get<Type*>(r.target)->asTypeReference()).empty();
    case TypeSystemPropertyName::ResolvedBaseTypes:
      return std::get<Type*>(r.target)->asInterfaceType()->baseTypesResolved;
    case TypeSystemPropertyName::ResolvedBaseConstructorType:
      return std::get<Type*>(r.target)->asInterfaceType()->resolvedBaseConstructorType != nullptr;
    case TypeSystemPropertyName::ResolvedReturnType:
      return std::get<Signature*>(r.target)->resolvedReturnType != nullptr;
    case TypeSystemPropertyName::ResolvedBaseConstraint:
      return resolvedBaseConstraint(std::get<Type*>(r.target)->asConstrainedType()) != nullptr;
    case TypeSystemPropertyName::InitializerIsUndefined:
      return core::hasFlag(nodeLinks_.get(std::get<ast::Node*>(r.target))->flags,
                           NodeCheckFlags::InitializerIsUndefinedComputed);
    case TypeSystemPropertyName::WriteType:
      return valueSymbolLinks_.get(std::get<ast::Symbol*>(r.target))->getWriteType() != nullptr;
    case TypeSystemPropertyName::AliasTarget:
      return aliasSymbolLinks_.get(std::get<ast::Symbol*>(r.target))->aliasTarget != nullptr;
  }
  core::fatal("Unhandled case in typeResolutionHasProperty");
}

Type* Checker::reportCircularityError(ast::Symbol* symbol) {
  ast::Node* declaration = symbol->valueDeclaration();
  if (declaration != nullptr) {
    if (declaration->type() != nullptr) {
      error(declaration, diagnostics::X_0_is_referenced_directly_or_indirectly_in_its_own_type_annotation,
            {symbolToString(symbol)});
      return errorType_;
    }
    if (noImplicitAny_ && (!ast::isParameterDeclaration(declaration) || declaration->initializer() != nullptr)) {
      error(
          declaration,
          diagnostics::
              X_0_implicitly_has_type_any_because_it_does_not_have_a_type_annotation_and_is_referenced_directly_or_indirectly_in_its_own_initializer,
          {symbolToString(symbol)});
    }
  } else if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
    recordNotPorted("getDeclarationOfAliasSymbol");
  }
  return anyType_;
}

void Checker::reportErrorsFromWidening(ast::Node* declaration, Type* t, WideningKind wideningKind) {
  if (noImplicitAny_ && core::hasFlag(t->objectFlags, ObjectFlags::ContainsWideningType)) {
    if (wideningKind == WideningKind::Normal) {
      if (core::hasFlag(t->flags, TypeFlags::Object)) {
        recordNotPorted("reportWideningErrorsInType");
      }
      reportImplicitAny(declaration, t, wideningKind);
    } else {
      recordNotPorted("shouldReportErrorsFromWideningWithContextualSignature");
    }
  }
}

}  // namespace tspp::checker

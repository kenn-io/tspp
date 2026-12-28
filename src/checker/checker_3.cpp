// Port of tsc/internal/checker/checker.go (part 3: diagnostics, symbol merging, entity resolution, symbol types,
// declared types, widening, type resolution cycle tracking).
//
// Functions appear in Go's order so subsequent slices slot in cleanly.

#include <algorithm>
#include <array>
#include <ranges>
#include <thread>
#include <utility>

#include "ast/ast.hpp"
#include "binder/binder.hpp"
#include "checker/checker.hpp"
#include "core/compileroptions.hpp"
#include "core/pattern.hpp"
#include "core/tristate.hpp"
#include "diagnostics/messages.gen.hpp"
#include "jsnum/string.hpp"
#include "module/module.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"
#include "tspath/path.hpp"

namespace tspp::checker {

namespace {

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
  ast::Node* root = ast::getRootDeclaration(declaration);
  ast::Node* memberDeclaration = root;
  if (root->kind == ast::Kind::Parameter) {
    memberDeclaration = root->parent;
  }
  return isPrivateWithinAmbient(memberDeclaration);
}

std::span<ast::Node* const> getMembersOfDeclaration(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::InterfaceDeclaration:
    case ast::Kind::ClassDeclaration:
    case ast::Kind::ClassExpression:
    case ast::Kind::TypeLiteral:
      return node->members();
    case ast::Kind::ObjectLiteralExpression:
      return node->properties();
    default:
      return {};
  }
}

bool isLateBindableAST(ast::Node* node) {
  ast::Node* expr = nullptr;
  if (ast::isComputedPropertyName(node)) {
    expr = node->expression();
  } else if (ast::isElementAccessExpression(node)) {
    expr = node->asElementAccessExpression()->argumentExpression;
  }
  return expr != nullptr && ast::isEntityNameExpression(expr);
}

bool isNotReplaceableByMethod(ast::Node* decl) {
  ast::Symbol* sym = decl->declarationData() != nullptr ? decl->declarationData()->symbol : nullptr;
  return sym == nullptr || !core::hasFlag(sym->flags(), ast::SymbolFlags::ReplaceableByMethod);
}

bool isKnownSymbol(const ast::Symbol* symbol) { return symbol->name().starts_with("\xFE@"); }

bool isShorthandAmbientModuleSymbol(ast::Symbol* symbol) {
  ast::Node* decl = symbol->valueDeclaration();
  return decl != nullptr && ast::isModuleDeclaration(decl) && decl->asModuleDeclaration()->body == nullptr &&
         ast::isStringLiteral(decl->asModuleDeclaration()->name());
}

void setValueSymbolContainingType(core::Arena& arena, ValueSymbolLinks* links, Type* t) {
  if (t == nullptr && links->loadExtra() == nullptr) {
    return;
  }
  links->setExtraField(arena, &ValueSymbolExtra::containingType, t);
}

void setValueSymbolWriteType(core::Arena& arena, ValueSymbolLinks* links, Type* t) {
  if (t == nullptr && links->loadExtra() == nullptr) {
    return;
  }
  links->setExtraField(arena, &ValueSymbolExtra::writeType, t);
}

WideningContext* getWideningChildContext(WideningContext* w, std::string_view propertyName) {
  if (auto it = w->childContexts.find(propertyName); it != w->childContexts.end()) {
    return it->second.get();
  }
  auto child = std::make_unique<WideningContext>();
  child->parent = w;
  child->propertyName = propertyName;
  WideningContext* raw = child.get();
  w->childContexts.emplace(propertyName, std::move(child));
  return raw;
}

bool isThislessType(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::AnyKeyword:
    case ast::Kind::UnknownKeyword:
    case ast::Kind::StringKeyword:
    case ast::Kind::NumberKeyword:
    case ast::Kind::BigIntKeyword:
    case ast::Kind::BooleanKeyword:
    case ast::Kind::SymbolKeyword:
    case ast::Kind::VoidKeyword:
    case ast::Kind::UndefinedKeyword:
    case ast::Kind::NullKeyword:
    case ast::Kind::NeverKeyword:
    case ast::Kind::ObjectKeyword:
    case ast::Kind::LiteralType:
      return true;
    case ast::Kind::ArrayType:
      return isThislessType(node->asArrayTypeNode()->elementType);
    case ast::Kind::TypeReference: {
      auto args = node->typeArguments();
      return std::ranges::all_of(args, [](ast::Node* a) { return isThislessType(a); });
    }
    case ast::Kind::UnionType:
    case ast::Kind::IntersectionType: {
      ast::NodeList* typeList =
          node->kind == ast::Kind::UnionType ? node->asUnionTypeNode()->types : node->asIntersectionTypeNode()->types;
      return typeList == nullptr ||
             std::ranges::all_of(typeList->nodes, [](ast::Node* a) { return isThislessType(a); });
    }
    case ast::Kind::ParenthesizedType:
      return isThislessType(node->type());
    default:
      return false;
  }
}

bool isThislessVariableLikeDeclaration(ast::Node* node) {
  ast::Node* typeNode = node->type();
  if (typeNode != nullptr) {
    return isThislessType(typeNode);
  }
  return node->initializer() == nullptr;
}

// A type parameter is thisless if its constraint is thisless, or if it has no constraint.
bool isThislessTypeParameter(ast::Node* node) {
  ast::Node* constraint = node->asTypeParameterDeclaration()->constraint;
  return constraint == nullptr || isThislessType(constraint);
}

bool isThislessFunctionLikeDeclaration(ast::Node* node) {
  ast::Node* returnType = node->type();
  return (ast::isConstructorDeclaration(node) || (returnType != nullptr && isThislessType(returnType))) &&
         std::ranges::all_of(node->parameters(), isThislessVariableLikeDeclaration) &&
         std::ranges::all_of(node->typeParameters(), isThislessTypeParameter);
}

bool isNonInstantiablePrimitiveTypeNode(ast::Node* node) {
  while (node != nullptr && node->kind == ast::Kind::ParenthesizedType) {
    node = node->type();
  }
  if (node == nullptr) {
    return false;
  }
  switch (node->kind) {
    case ast::Kind::AnyKeyword:
    case ast::Kind::UnknownKeyword:
    case ast::Kind::StringKeyword:
    case ast::Kind::NumberKeyword:
    case ast::Kind::BigIntKeyword:
    case ast::Kind::BooleanKeyword:
    case ast::Kind::SymbolKeyword:
    case ast::Kind::VoidKeyword:
    case ast::Kind::UndefinedKeyword:
    case ast::Kind::NullKeyword:
    case ast::Kind::NeverKeyword:
    case ast::Kind::ObjectKeyword:
    case ast::Kind::LiteralType:
      return true;
    default:
      return false;
  }
}

bool isNonInstantiablePrimitiveSymbol(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Transient | ast::SymbolFlags::SetAccessor)) {
    return false;
  }
  auto decls = symbol->declarations();
  if (decls.size() == 1 && decls[0] != nullptr) {
    ast::Node* declaration = decls[0];
    ast::Node* container = declaration->parent;
    // Require a statement-level class/interface container so getConditionalFlowTypeOfType (which stops at statements)
    // can never attach a conditional SubstitutionType to the primitive annotation.
    switch (declaration->kind) {
      case ast::Kind::PropertyDeclaration:
      case ast::Kind::PropertySignature:
        if (container != nullptr && (ast::isInterfaceDeclaration(container) || ast::isClassDeclaration(container))) {
          return isNonInstantiablePrimitiveTypeNode(declaration->type());
        }
        break;
      case ast::Kind::Parameter:
        if (container != nullptr && container->parent != nullptr &&
            (ast::isInterfaceDeclaration(container->parent) || ast::isClassDeclaration(container->parent))) {
          return isNonInstantiablePrimitiveTypeNode(declaration->type());
        }
        break;
      default:
        break;
    }
  }
  return false;
}

bool mapperMapsOnlyTypeParameters(const TypeMapper* m, int depth = 0) {
  if (m == nullptr) {
    return true;
  }
  if (depth >= 8) {
    return false;
  }
  switch (m->kind) {
    case TypeMapperKind::Simple: {
      const auto* s = castTypeMapper<SimpleTypeMapper>(m, TypeMapperKind::Simple);
      return s->source != nullptr && core::hasFlag(s->source->flags, TypeFlags::TypeParameter);
    }
    case TypeMapperKind::Array: {
      const auto* a = castTypeMapper<ArrayTypeMapper>(m, TypeMapperKind::Array);
      return std::ranges::all_of(a->sources, [](const Type* src) {
        return src != nullptr && core::hasFlag(src->flags, TypeFlags::TypeParameter);
      });
    }
    case TypeMapperKind::ArrayToSingle: {
      const auto* a = castTypeMapper<ArrayToSingleTypeMapper>(m, TypeMapperKind::ArrayToSingle);
      return std::ranges::all_of(a->sources, [](const Type* src) {
        return src != nullptr && core::hasFlag(src->flags, TypeFlags::TypeParameter);
      });
    }
    case TypeMapperKind::Composite: {
      const auto* g = castTypeMapper<CompositeTypeMapper>(m, TypeMapperKind::Composite);
      return mapperMapsOnlyTypeParameters(g->m1, depth + 1) && mapperMapsOnlyTypeParameters(g->m2, depth + 1);
    }
    case TypeMapperKind::Merged: {
      const auto* g = castTypeMapper<MergedTypeMapper>(m, TypeMapperKind::Merged);
      return mapperMapsOnlyTypeParameters(g->m1, depth + 1) && mapperMapsOnlyTypeParameters(g->m2, depth + 1);
    }
    default:
      return false;
  }
}

bool isThislessSymbol(ast::Symbol* symbol) {
  auto decls = symbol->declarations();
  if (decls.size() == 1 && decls[0] != nullptr) {
    ast::Node* declaration = decls[0];
    switch (declaration->kind) {
      case ast::Kind::Parameter:
      case ast::Kind::PropertyDeclaration:
      case ast::Kind::PropertySignature:
        return isThislessVariableLikeDeclaration(declaration);
      case ast::Kind::MethodDeclaration:
      case ast::Kind::MethodSignature:
      case ast::Kind::Constructor:
      case ast::Kind::GetAccessor:
      case ast::Kind::SetAccessor:
        return isThislessFunctionLikeDeclaration(declaration);
      default:
        break;
    }
  }
  return false;
}

std::string getPropertyNameForPropertyNameNodeLocal(ast::Node* name) {
  switch (name->kind) {
    case ast::Kind::Identifier:
    case ast::Kind::PrivateIdentifier:
    case ast::Kind::StringLiteral:
    case ast::Kind::NoSubstitutionTemplateLiteral:
    case ast::Kind::NumericLiteral:
    case ast::Kind::BigIntLiteral:
    case ast::Kind::JsxNamespacedName:
      return name->textString();
    case ast::Kind::ComputedPropertyName: {
      ast::Node* nameExpr = name->expression();
      if (ast::isStringOrNumericLiteralLike(nameExpr)) {
        return std::string(nameExpr->text());
      }
      if (ast::isSignedNumericLiteral(nameExpr)) {
        auto* unary = nameExpr->asPrefixUnaryExpression();
        std::string text(unary->operand->text());
        if (unary->operator_ == ast::Kind::MinusToken) {
          return "-" + text;
        }
        return text;
      }
      return std::string(ast::internalSymbolNameMissing);
    }
    default:
      return std::string(ast::internalSymbolNameMissing);
  }
}

}  // namespace

bool isInvalidComputedPropertyName(ast::Node* node) {
  return node->parent != nullptr && node->parent->parent != nullptr &&
         (ast::isTypeLiteralNode(node->parent->parent) || ast::isClassLike(node->parent->parent) ||
          ast::isInterfaceDeclaration(node->parent->parent)) &&
         ast::isBinaryExpression(node->expression()) &&
         node->expression()->asBinaryExpression()->operatorToken->kind == ast::Kind::InKeyword &&
         !ast::isAccessor(node->parent);
}

void setValueSymbolNameType(core::Arena& arena, ValueSymbolLinks* links, Type* t) {
  if (t == nullptr && links->loadExtra() == nullptr) {
    return;
  }
  links->setExtraField(arena, &ValueSymbolExtra::nameType, t);
}

std::vector<ast::DiagnosticPtr> Checker::getDiagnostics(ast::SourceFile* sourceFile) {
  return getDiagnosticsImpl(sourceFile, diagnostics_);
}

std::vector<ast::DiagnosticPtr> Checker::getSuggestionDiagnostics(ast::SourceFile* sourceFile) {
  return getDiagnosticsImpl(sourceFile, suggestionDiagnostics_);
}

std::vector<ast::DiagnosticPtr> Checker::getDiagnosticsImpl(ast::SourceFile* sourceFile,
                                                            ast::DiagnosticsCollection& collection) {
  checkSourceFile(sourceFile, &collection == &suggestionDiagnostics_, nullptr);
  return collection.getDiagnosticsForFile(sourceFile);
}

std::vector<ast::DiagnosticPtr> Checker::getGlobalDiagnostics() {
  produceDeferredDiagnostics();
  return diagnostics_.getGlobalDiagnostics();
}

void Checker::produceDeferredDiagnostics() {
  // Match Go's `for _, cb := range c.deferredDiagnosticCallbacks { cb() }; c.deferredDiagnosticCallbacks = nil`:
  // iterate over the callbacks queued before this pass, then discard any callbacks appended while running them.
  size_t queued = deferredDiagnosticCallbacks_.size();
  for (size_t i = 0; i < queued; ++i) {
    auto cb = deferredDiagnosticCallbacks_[i];
    cb();
  }
  if (deferredDiagnosticCallbacks_.size() != queued) {
    noteOrderDependence();
  }
  deferredDiagnosticCallbacks_.clear();
}

ast::DiagnosticPtr Checker::addDiagnostic(ast::DiagnosticPtr diagnostic) {
  TSPP_ASSERT(diagnostic->category() != diagnostics::Category::Message,
              "Cannot report a Message-category diagnostic as an error.");
  if (serializationLevel_ < maxSerializationLevel) {
#ifdef TSPP_CENSUS
    censusCheckDiagnostic(diagnostic);
#endif
    if (activeTask_ != nullptr) {
      diagnosticFrames_.emit(diagnostic);
      return diagnostic;
    }
    return diagnostics_.add(std::move(diagnostic));
  }
  TSPP_CENSUS_RECORD(SerializationDrop);
  noteOrderDependence();
  return diagnostic;
}

ast::DiagnosticPtr Checker::addSuggestionDiagnostic(ast::DiagnosticPtr diagnostic) {
  if (serializationLevel_ < maxSerializationLevel) {
#ifdef TSPP_CENSUS
    censusCheckDiagnostic(diagnostic);
#endif
    return suggestionDiagnostics_.add(std::move(diagnostic));
  }
  TSPP_CENSUS_RECORD(SerializationDrop);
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

ast::DiagnosticPtr Checker::errorAndMaybeSuggestAwait(ast::Node* location, bool maybeMissingAwait,
                                                      const diagnostics::Message& message,
                                                      std::vector<std::string> args) {
  ast::DiagnosticPtr diagnostic = error(location, message, std::move(args));
  if (maybeMissingAwait) {
    diagnostic->addRelatedInfo(newDiagnosticForNode(location, diagnostics::Did_you_forget_to_use_await));
  }
  return diagnostic;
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

bool Checker::isDeprecatedDeclaration(ast::Node* declaration) {
  return ast::isDeprecatedDeclarationWithCachedFlags(declaration, getCombinedNodeFlagsCached(declaration));
}

ast::DiagnosticPtr Checker::addDeprecatedSuggestion(ast::Node* location, std::span<ast::Node* const> declarations,
                                                    std::string_view deprecatedEntity) {
  ast::DiagnosticPtr diagnostic =
      newDiagnosticForNode(location, diagnostics::X_0_is_deprecated, {std::string(deprecatedEntity)});
  return addDeprecatedSuggestionWorker(declarations, std::move(diagnostic));
}

ast::DiagnosticPtr Checker::addDeprecatedSuggestionWorker(std::span<ast::Node* const> declarations,
                                                          ast::DiagnosticPtr diagnostic) {
  for (ast::Node* declaration : declarations) {
    if (ast::Node* deprecatedTag = ast::getJSDocDeprecatedTag(declaration); deprecatedTag != nullptr) {
      diagnostic->addRelatedInfo(
          newDiagnosticForNode(deprecatedTag, diagnostics::The_declaration_was_marked_as_deprecated_here));
      break;
    }
  }
  return addSuggestionDiagnostic(std::move(diagnostic));
}

bool Checker::isDeprecatedSymbol(ast::Symbol* symbol) {
  ast::Symbol* parentSymbol = getParentOfSymbol(symbol);
  auto deprecated = [this](ast::Node* d) { return isDeprecatedDeclaration(d); };
  if (parentSymbol != nullptr && symbol->declarations().size() > 1) {
    if (core::hasFlag(parentSymbol->flags(), ast::SymbolFlags::Interface)) {
      return std::ranges::any_of(symbol->declarations(), deprecated);
    }
    return std::ranges::all_of(symbol->declarations(), deprecated);
  }
  return (symbol->valueDeclaration() != nullptr && isDeprecatedDeclaration(symbol->valueDeclaration())) ||
         (!symbol->declarations().empty() && std::ranges::all_of(symbol->declarations(), deprecated));
}

bool Checker::hasParseDiagnostics(const ast::SourceFile* sourceFile) const { return !sourceFile->diagnostics.empty(); }

ast::Symbol* Checker::newSymbol(ast::SymbolFlags flags, std::string_view name) {
  symbolCount_++;
  ast::Symbol* result = ast::newSymbol(arena_);
  assignLocalSymbolDenseKey(result);
  result->setFlags(flags | ast::SymbolFlags::Transient);
  result->setName(arena_.copyString(name));
  return result;
}

ast::Symbol* Checker::newSymbolEx(ast::SymbolFlags flags, std::string_view name, ast::CheckFlags checkFlags) {
  ast::Symbol* result = newSymbol(flags, name);
  result->setCheckFlags(checkFlags);
  return result;
}

ast::Symbol* Checker::newParameter(std::string_view name, Type* t) {
  ast::Symbol* symbol = newSymbol(ast::SymbolFlags::FunctionScopedVariable, name);
  valueSymbolLinks_.get(symbol)->resolvedType = t;
  return symbol;
}

ast::Symbol* Checker::newProperty(std::string_view name, Type* t) {
  ast::Symbol* symbol = newSymbol(ast::SymbolFlags::Property, name);
  valueSymbolLinks_.get(symbol)->resolvedType = t;
  return symbol;
}

ast::Symbol* Checker::newSharedDataSymbol(ast::Symbol* source) {
  symbolCount_++;
  ast::Symbol* result = arena_.make<ast::Symbol>();
  assignLocalSymbolDenseKey(result);
  result->setFlags(source->flags() | ast::SymbolFlags::Transient);
  result->setSymbolData(source);
  return result;
}

ast::Symbol* Checker::createSymbolWithType(ast::Symbol* source, Type* t) {
  ast::Symbol* symbol = newSymbolEx(source->flags(), source->name(), source->checkFlags() & ast::CheckFlags::Readonly);
  symbol->setDeclarations(arena_, source->declarations());
  symbol->setParent(source->parent());
  symbol->setValueDeclaration(source->valueDeclaration());
  ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
  links->resolvedType = t;
  links->target = source;
  const ValueSymbolLinks* sourceLinks = valueSymbolLinks_.tryGet(source);
  setValueSymbolNameType(arena_, links, sourceLinks != nullptr ? sourceLinks->getNameType() : nullptr);
  return symbol;
}

ast::SymbolTable* Checker::getExportsOfSymbol(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::LateBindingContainer)) {
    return getResolvedMembersOrExportsOfSymbol(symbol, MembersOrExportsResolutionKind::ResolvedExports);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Module)) {
    return getExportsOfModule(symbol);
  }
  return symbol->exports();
}

ast::SymbolTable* Checker::getMembersOfSymbol(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::LateBindingContainer)) {
    return getResolvedMembersOrExportsOfSymbol(symbol, MembersOrExportsResolutionKind::ResolvedMembers);
  }
  return symbol->members();
}

ast::SymbolTable* Checker::getResolvedMembersOrExportsOfSymbol(ast::Symbol* symbol,
                                                               MembersOrExportsResolutionKind resolutionKind) {
  MembersAndExportsLinks* links = membersAndExportsLinks_.get(symbol);
  size_t idx = static_cast<size_t>(resolutionKind);
  std::atomic<uint8_t>& state = links->state[idx];
  for (;;) {
    uint8_t st = state.load(std::memory_order_acquire);
    if (st == MembersAndExportsLinks::kComplete) {
      return links->tables[idx];
    }
    if (st == MembersAndExportsLinks::kClaimed) {
      if (holdsClaim(&state)) {
        return links->tables[idx];
      }
      if (auto it = privateMemberTables_.find(&state); it != privateMemberTables_.end()) {
        return it->second->tables[idx];
      }
      if (waitForClaim(&state,
                       [&] { return state.load(std::memory_order_acquire) != MembersAndExportsLinks::kClaimed; })) {
        continue;
      }
      // Waiting would never end: resolve the table into links of this task's own, remembered so that this task
      // reads the same table again (and, while resolving it, the early table, as one checker does).
      MembersAndExportsLinks* local = arena_.make<MembersAndExportsLinks>();
      privateMemberTables_[&state] = local;
      resolveMembersOrExportsTable(symbol, local, resolutionKind);
      return local->tables[idx];
    }
    if (state.compare_exchange_weak(st, MembersAndExportsLinks::kClaimed, std::memory_order_acq_rel,
                                    std::memory_order_acquire)) {
      break;
    }
  }
  pushClaim(&state);
  resolveMembersOrExportsTable(symbol, links, resolutionKind);
  popClaim(&state);
  state.store(MembersAndExportsLinks::kComplete, std::memory_order_release);
  return links->tables[idx];
}

void Checker::resolveMembersOrExportsTable(ast::Symbol* symbol, MembersAndExportsLinks* links,
                                           MembersOrExportsResolutionKind resolutionKind) {
  size_t idx = static_cast<size_t>(resolutionKind);
  if (links->tables[idx] == nullptr) {
    TSPP_CENSUS_SYMBOL_MISS(MembersAndExports, symbol);
    bool isStatic = resolutionKind == MembersOrExportsResolutionKind::ResolvedExports;
    ast::SymbolTable* earlySymbols = symbol->exports();
    if (!isStatic) {
      earlySymbols = symbol->members();
    } else if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Module)) {
      earlySymbols = getExportsOfModule(symbol);
    }
    links->tables[idx] = earlySymbols;
    ast::SymbolTable* lateSymbols = nullptr;
    for (ast::Node* decl : symbol->declarations()) {
      for (ast::Node* member : getMembersOfDeclaration(decl)) {
        if (isStatic == ast::hasStaticModifier(member)) {
          if (hasLateBindableName(member)) {
            if (lateSymbols == nullptr) {
              lateSymbols = ast::newSymbolTable(arena_);
            }
            lateBindMember(symbol, earlySymbols, lateSymbols, member);
          } else if (hasLateBindableIndexSignature(member)) {
            if (lateSymbols == nullptr) {
              lateSymbols = ast::newSymbolTable(arena_);
            }
            lateBindIndexSignature(symbol, earlySymbols, lateSymbols, member);
          }
        }
      }
    }
    if (isStatic && symbol->exports() != nullptr) {
      if (ast::Symbol* assignmentSymbol = symbol->exports()->get(ast::internalSymbolNameAssignmentDeclaration);
          assignmentSymbol != nullptr) {
        for (ast::Node* member : assignmentSymbol->declarations()) {
          if (hasLateBindableName(member)) {
            if (lateSymbols == nullptr) {
              lateSymbols = ast::newSymbolTable(arena_);
            }
            lateBindMember(symbol, earlySymbols, lateSymbols, member);
          }
        }
      }
    }
    links->tables[idx] = combineSymbolTables(earlySymbols, lateSymbols);
  }
}

void Checker::lateBindIndexSignature(ast::Symbol* /*parent*/, ast::SymbolTable* earlySymbols,
                                     ast::SymbolTable* lateSymbols, ast::Node* decl) {
  // First, late bind the index symbol itself, if needed
  ast::Symbol* indexSymbol = lateSymbols->get(ast::internalSymbolNameIndex);
  if (indexSymbol == nullptr) {
    ast::Symbol* early = ast::symbolTableGet(earlySymbols, ast::internalSymbolNameIndex);
    if (early == nullptr) {
      indexSymbol = newSymbolEx(ast::SymbolFlags::None, ast::internalSymbolNameIndex, ast::CheckFlags::Late);
    } else {
      indexSymbol = cloneSymbol(early);
      indexSymbol->setCheckFlags(indexSymbol->checkFlags() | ast::CheckFlags::Late);
    }
    lateSymbols->set(arena_, ast::internalSymbolNameIndex, indexSymbol);
  }
  // Then just add the computed name as a late bound declaration
  // (note: unlike `addDeclarationToLateBoundSymbol` we do not set up a `.lateSymbol` on `decl`'s links,
  // since that would point at an index symbol and not a single property symbol, like most consumers would expect)
  if (indexSymbol->declarations().empty() ||
      !core::hasFlag(decl->declarationData()->symbol->flags(), ast::SymbolFlags::ReplaceableByMethod)) {
    std::vector<ast::Node*> declarations(indexSymbol->declarations().begin(), indexSymbol->declarations().end());
    declarations.push_back(decl);
    indexSymbol->setDeclarations(arena_, declarations);
  }
}

ast::Symbol* Checker::lateBindMember(ast::Symbol* parent, ast::SymbolTable* earlySymbols, ast::SymbolTable* lateSymbols,
                                     ast::Node* decl) {
  ast::Symbol* declSym = decl->declarationData() != nullptr ? decl->declarationData()->symbol : nullptr;
  TSPP_ASSERT(declSym != nullptr, "The member is expected to have a symbol.");
  SymbolNodeLinks* links = symbolNodeLinks_.get(decl);
  if (links->resolvedSymbol == nullptr) {
    TSPP_CENSUS_NODE_MISS(ResolvedSymbol, decl);
    links->resolvedSymbol = declSym;
    ast::Node* declName = ast::isBinaryExpression(decl) ? decl->asBinaryExpression()->left : decl->name();
    Type* t = ast::isElementAccessExpression(declName)
                  ? checkExpressionCached(declName->asElementAccessExpression()->argumentExpression)
                  : checkComputedPropertyName(declName);
    if (isTypeUsableAsPropertyName(t)) {
      std::string memberName = getPropertyNameFromType(t);
      ast::SymbolFlags symbolFlags = declSym->flags();
      ast::Symbol* lateSymbol = lateSymbols->get(memberName);
      if (lateSymbol == nullptr) {
        lateSymbol = newSymbolEx(ast::SymbolFlags::None, memberName, ast::CheckFlags::Late);
        lateSymbols->set(arena_, lateSymbol->name(), lateSymbol);
      }
      ast::Symbol* earlySymbol = ast::symbolTableGet(earlySymbols, memberName);
      if (core::hasFlag(lateSymbol->flags(), getExcludedSymbolFlags(symbolFlags))) {
        std::vector<ast::Node*> declarations;
        if (earlySymbol != nullptr) {
          declarations.insert(declarations.end(), earlySymbol->declarations().begin(),
                              earlySymbol->declarations().end());
        }
        declarations.insert(declarations.end(), lateSymbol->declarations().begin(), lateSymbol->declarations().end());
        std::string name = core::hasFlag(t->flags, TypeFlags::UniqueESSymbol)
                               ? scanner::declarationNameToString(declName)
                               : memberName;
        for (ast::Node* d : declarations) {
          ast::Node* errLoc = ast::getNameOfDeclaration(d);
          error(errLoc != nullptr ? errLoc : d, diagnostics::Duplicate_identifier_0, {name});
        }
        error(declName != nullptr ? declName : decl, diagnostics::Duplicate_identifier_0, {name});
        if (core::hasFlag(lateSymbol->flags(), ast::SymbolFlags::Accessor) &&
            (lateSymbol->flags() & ast::SymbolFlags::Accessor) != (symbolFlags & ast::SymbolFlags::Accessor)) {
          lateSymbol->setFlags(lateSymbol->flags() | ast::SymbolFlags::Accessor);
        }
        lateSymbol = newSymbolEx(ast::SymbolFlags::None, memberName, ast::CheckFlags::Late);
      }
      setValueSymbolNameType(arena_, valueSymbolLinks_.get(lateSymbol), t);
      addDeclarationToLateBoundSymbol(lateSymbol, decl, symbolFlags);
      if (lateSymbol->parent() == nullptr) {
        lateSymbol->setParent(parent);
      }
      links->resolvedSymbol = lateSymbol;
    }
  }
  return links->resolvedSymbol;
}

void Checker::addDeclarationToLateBoundSymbol(ast::Symbol* symbol, ast::Node* member, ast::SymbolFlags symbolFlags) {
  TSPP_ASSERT(core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Late), "Expected a late-bound symbol.");
  ast::Symbol* memberSym = member->declarationData() != nullptr ? member->declarationData()->symbol : nullptr;
  if (memberSym != nullptr) {
    storeField(lateBoundLinks_.get(memberSym)->lateSymbol, symbol);
  }
  if (symbol->declarations().empty() ||
      (memberSym != nullptr && !core::hasFlag(memberSym->flags(), ast::SymbolFlags::ReplaceableByMethod))) {
    symbol->setFlags(symbol->flags() | symbolFlags);
    symbol->appendDeclaration(arena_, member);
  } else if (core::hasFlag(symbol->flags(), ast::SymbolFlags::ReplaceableByMethod) && memberSym != nullptr &&
             core::hasFlag(memberSym->flags(), ast::SymbolFlags::Method)) {
    std::vector<ast::Node*> filtered;
    for (ast::Node* d : symbol->declarations()) {
      if (isNotReplaceableByMethod(d)) {
        filtered.push_back(d);
      }
    }
    filtered.push_back(member);
    symbol->setDeclarations(arena_, filtered);
    ast::SymbolFlags oldFlags = symbol->flags();
    symbol->setFlags(ast::SymbolFlags::Transient);
    for (ast::Node* d : filtered) {
      if (d->declarationData() != nullptr && d->declarationData()->symbol != nullptr) {
        symbol->setFlags(symbol->flags() | d->declarationData()->symbol->flags());
      }
    }
    if (core::hasFlag(oldFlags, ast::SymbolFlags::Accessor)) {
      symbol->setFlags(symbol->flags() | ast::SymbolFlags::Accessor);
    }
  }
  if (core::hasFlag(symbolFlags, ast::SymbolFlags::Value)) {
    binder::setValueDeclaration(symbol, member);
  }
}

ast::SymbolTable* Checker::combineSymbolTables(ast::SymbolTable* first, ast::SymbolTable* second) {
  if (ast::symbolTableSize(first) == 0) {
    return second;
  }
  if (ast::symbolTableSize(second) == 0) {
    return first;
  }
  ast::SymbolTable* combined = ast::newSymbolTableWithCapacity(arena_, first->size() + second->size());
  mergeSymbolTable(combined, first, false, nullptr);
  mergeSymbolTable(combined, second, false, nullptr);
  return combined;
}

bool Checker::hasLateBindableName(ast::Node* node) {
  ast::Node* name = ast::getNameOfDeclaration(node);
  return name != nullptr && isLateBindableName(name);
}

bool Checker::isLateBindableName(ast::Node* node) {
  if (!isLateBindableAST(node)) {
    return false;
  }
  if (ast::isComputedPropertyName(node)) {
    return isTypeUsableAsPropertyName(checkComputedPropertyName(node));
  }
  return isTypeUsableAsPropertyName(checkExpressionCached(node->asElementAccessExpression()->argumentExpression));
}

bool Checker::hasLateBindableIndexSignature(ast::Node* node) {
  ast::Node* name = ast::getNameOfDeclaration(node);
  return name != nullptr && isLateBindableIndexSignature(name);
}

bool Checker::isLateBindableIndexSignature(ast::Node* node) {
  if (!isLateBindableAST(node)) {
    return false;
  }
  if (ast::isComputedPropertyName(node)) {
    return isTypeUsableAsIndexSignatureDeclaration(checkComputedPropertyName(node));
  }
  return isTypeUsableAsIndexSignatureDeclaration(
      checkExpressionCached(node->asElementAccessExpression()->argumentExpression));
}

bool Checker::isTypeUsableAsIndexSignatureDeclaration(Type* t) {
  return isTypeAssignableTo(t, stringNumberSymbolType_);
}

Type* Checker::checkComputedPropertyName(ast::Node* node) {
  TypeNodeLinks* links = typeNodeLinks_.get(node);
  if (shareInstantiationMaps_) {
    if (Type* published = loadPublished(links->resolvedType);
        published != nullptr && published != circularConstraintType_) [[likely]] {
      return published;
    }
    // The circularConstraintType_ marker below means "being checked" only to the task that set it; another task would
    // read it as the name's type. One task checks the name under the claim on its links; others wait. If waiting
    // would never end, this task checks the expression for itself, without the marker and without publishing.
    return withClaimOr(
        links->claim, [&] { return checkComputedPropertyNameWorker(node, links); },
        [&] { return getRegularTypeOfLiteralType(checkExpression(node->expression())); });
  }
  return checkComputedPropertyNameWorker(node, links);
}

Type* Checker::checkComputedPropertyNameWorker(ast::Node* node, TypeNodeLinks* links) {
  if (links->resolvedType == nullptr) {
    TSPP_CENSUS_NODE_MISS(ExprType, node);
    storeField(links->resolvedType, circularConstraintType_);
    if (isInvalidComputedPropertyName(node)) {
      storeField(links->resolvedType, errorType_);
      return links->resolvedType;
    }
    storeField(links->resolvedType, getRegularTypeOfLiteralType(checkExpression(node->expression())));
    if (core::hasFlag(links->resolvedType->flags, TypeFlags::Nullable) ||
        (!isTypeAssignableToKind(links->resolvedType,
                                 TypeFlags::StringLike | TypeFlags::NumberLike | TypeFlags::ESSymbolLike) &&
         !isTypeAssignableTo(links->resolvedType, stringNumberSymbolType_))) {
      error(node, diagnostics::A_computed_property_name_must_be_of_type_string_number_symbol_or_any);
    }
  }
  return links->resolvedType;
}

ast::SymbolTable* Checker::getExportsOfModule(ast::Symbol* moduleSymbol) {
  ModuleSymbolLinks* links = moduleSymbolLinks_.get(moduleSymbol);
  if (shareInstantiationMaps_) {
    if (ast::SymbolTable* exports = loadPublished(links->resolvedExports); exports != nullptr) [[likely]] {
      return exports;
    }
    // One task resolves a module's exports; the others wait and read its table. A task that holds the claim further
    // up its stack resolves them again, as one checker does. If waiting would never end, this task resolves them
    // for itself and does not publish them.
    return withClaimOr(
        links->claim,
        [&] {
          if (ast::SymbolTable* exports = loadPublished(links->resolvedExports); exports != nullptr) {
            return exports;
          }
          auto [exports, typeOnlyExportStarMap] = getExportsOfModuleWorker(moduleSymbol);
          if (ast::SymbolTable* published = loadPublished(links->resolvedExports); published != nullptr) {
            return published;
          }
          links->typeOnlyExportStarMap = std::move(typeOnlyExportStarMap);
          std::atomic_ref(links->resolvedExports).store(exports, std::memory_order_release);
          return exports;
        },
        [&] { return getExportsOfModuleWorker(moduleSymbol).first; });
  }
  if (links->resolvedExports == nullptr) {
    auto [exports, typeOnlyExportStarMap] = getExportsOfModuleWorker(moduleSymbol);
    links->resolvedExports = exports;
    links->typeOnlyExportStarMap = std::move(typeOnlyExportStarMap);
  }
  return links->resolvedExports;
}

std::pair<ast::SymbolTable*, ankerl::unordered_dense::map<std::string, ast::Node*>> Checker::getExportsOfModuleWorker(
    ast::Symbol* moduleSymbol) {
  struct ExportCollision {
    std::string specifierText;
    std::vector<ast::Node*> exportsWithDuplicate;
  };
  using ExportCollisionTable = ankerl::unordered_dense::map<std::string, ExportCollision>;

  auto extendExportSymbols = [this](ast::SymbolTable* target, ast::SymbolTable* source,
                                    ExportCollisionTable* lookupTable, ast::Node* exportNode) {
    if (source == nullptr) {
      return;
    }
    for (size_t i = 0; i < source->size(); ++i) {
      ast::Symbol* sourceSymbol = source->symbolAt(i);
      std::string_view id = source->keyAt(i);
      if (id == ast::internalSymbolNameDefault) {
        continue;
      }
      ast::Symbol* targetSymbol = target->get(id);
      if (targetSymbol == nullptr) {
        target->set(arena_, id, sourceSymbol);
        if (lookupTable != nullptr && exportNode != nullptr) {
          ExportCollision col;
          col.specifierText = std::string(scanner::getTextOfNode(exportNode->asExportDeclaration()->moduleSpecifier));
          (*lookupTable)[std::string(id)] = std::move(col);
        }
      } else if (lookupTable != nullptr && exportNode != nullptr &&
                 resolveSymbol(targetSymbol) != resolveSymbol(sourceSymbol)) {
        (*lookupTable)[std::string(id)].exportsWithDuplicate.push_back(exportNode);
      }
    }
  };

  std::vector<ast::Symbol*> visitedSymbols;
  ankerl::unordered_dense::set<std::string> nonTypeOnlyNames;
  ankerl::unordered_dense::map<std::string, ast::Node*> typeOnlyExportStarMap;

  std::function<ast::SymbolTable*(ast::Symbol*, ast::Node*, bool)> visit =
      [&](ast::Symbol* symbol, ast::Node* exportStar, bool isTypeOnly) -> ast::SymbolTable* {
    if (!isTypeOnly && symbol != nullptr && symbol->exports() != nullptr) {
      for (size_t i = 0; i < symbol->exports()->size(); ++i) {
        nonTypeOnlyNames.emplace(symbol->exports()->keyAt(i));
      }
    }
    if (symbol == nullptr || symbol->exports() == nullptr ||
        std::find(visitedSymbols.begin(), visitedSymbols.end(), symbol) != visitedSymbols.end()) {
      return nullptr;
    }
    visitedSymbols.push_back(symbol);
    ast::SymbolTable* symbols = symbol->exports()->clone(arena_);
    ast::Symbol* exportStars = symbol->exports()->get(ast::internalSymbolNameExportStar);
    if (exportStars != nullptr) {
      ast::SymbolTable* nestedSymbols = ast::newSymbolTable(arena_);
      ExportCollisionTable lookupTable;
      for (ast::Node* node : exportStars->declarations()) {
        auto* exportDecl = node->asExportDeclaration();
        ast::Symbol* resolvedModule =
            resolveExternalModuleName(node, exportDecl->moduleSpecifier, false /*ignoreErrors*/,
                                      getTypeFromImportAttributes(ast::getImportAttributes(node)));
        ast::SymbolTable* exportedSymbols = visit(resolvedModule, node, isTypeOnly || exportDecl->isTypeOnly);
        extendExportSymbols(nestedSymbols, exportedSymbols, &lookupTable, node);
      }
      for (const auto& [id, col] : lookupTable) {
        if (id == ast::internalSymbolNameExportEquals || col.exportsWithDuplicate.empty() ||
            symbols->get(id) != nullptr) {
          continue;
        }
        for (ast::Node* node : col.exportsWithDuplicate) {
          addDiagnostic(newDiagnosticForNode(
              node,
              diagnostics::
                  Module_0_has_already_exported_a_member_named_1_Consider_explicitly_re_exporting_to_resolve_the_ambiguity,
              {col.specifierText, id}));
        }
      }
      extendExportSymbols(symbols, nestedSymbols, nullptr, nullptr);
    }
    if (exportStar != nullptr && exportStar->asExportDeclaration()->isTypeOnly) {
      for (size_t i = 0; i < symbols->size(); ++i) {
        typeOnlyExportStarMap[std::string(symbols->keyAt(i))] = exportStar;
      }
    }
    return symbols;
  };

  ast::Symbol* originalModule = nullptr;
  if (moduleSymbol != nullptr &&
      resolveSymbolEx(ast::symbolTableGet(moduleSymbol->exports(), ast::internalSymbolNameExportEquals),
                      false /*dontResolveAlias*/) != nullptr) {
    originalModule = moduleSymbol;
  }
  moduleSymbol = resolveExternalModuleSymbol(moduleSymbol, false /*dontResolveAlias*/);
  ast::SymbolTable* exports = visit(moduleSymbol, nullptr, false);
  if (exports == nullptr) {
    exports = ast::newSymbolTable(arena_);
  }
  if (originalModule != nullptr && originalModule->exports() != nullptr && originalModule->exports()->size() > 1) {
    for (size_t i = 0; i < originalModule->exports()->size(); ++i) {
      ast::Symbol* sym = originalModule->exports()->symbolAt(i);
      if (sym->name() == ast::internalSymbolNameExportEquals || sym->name() == ast::internalSymbolNameExportStar) {
        continue;
      }
      ast::SymbolFlags flags = getSymbolFlags(sym);
      if (core::hasFlag(flags, ast::SymbolFlags::Type | ast::SymbolFlags::Namespace) &&
          !core::hasFlag(flags, ast::SymbolFlags::Value) && exports->get(sym->name()) == nullptr) {
        exports->set(arena_, sym->name(), sym);
      }
    }
  }
  for (const std::string& name : nonTypeOnlyNames) {
    typeOnlyExportStarMap.erase(name);
  }
  return {exports, std::move(typeOnlyExportStarMap)};
}

ast::Symbol* Checker::getParentOfSymbol(ast::Symbol* symbol) {
  if (symbol->parent() != nullptr) {
    return getMergedSymbol(getLateBoundSymbol(symbol->parent()));
  }
  return nullptr;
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
      if (core::hasFlag(merged->flags(), ast::SymbolFlags::Transient) && merged->parent() != mergedParent) {
        if (isPreludeSymbol(merged)) {
          merged = cloneSymbol(merged);
        }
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
    } else if (isPreludeSymbol(target)) {
      target = cloneSymbol(target);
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
    if (const auto* active = activeMergedSymbols_; active != nullptr) [[likely]] {
      if (ast::Symbol** merged = active->tryGet(symbol); merged != nullptr && *merged != nullptr) {
        return *merged;
      }
      return symbol;
    }
    return getMergedSymbolSlow(symbol);
  }
  return nullptr;
}

ast::Symbol* Checker::getMergedSymbolSlow(ast::Symbol* symbol) {
  if (ast::Symbol** merged = mergedSymbols_.tryGet(symbol); merged != nullptr && *merged != nullptr) {
    return *merged;
  }
  if (ast::Symbol** preludeMerged = prelude_->checker().mergedSymbols_.tryGet(symbol);
      preludeMerged != nullptr && *preludeMerged != nullptr) {
    ast::Symbol* p = *preludeMerged;
    if (ast::Symbol** localMerged = mergedSymbols_.tryGet(p); localMerged != nullptr && *localMerged != nullptr) {
      return *localMerged;
    }
    return p;
  }
  return symbol;
}

void Checker::recordMergedSymbol(ast::Symbol* target, ast::Symbol* source) {
  if (prelude_ != nullptr) [[unlikely]] {
    activeMergedSymbols_ = nullptr;
  }
  *mergedSymbols_.get(source) = target;
}

ast::Symbol* Checker::getExportSymbolOfValueSymbolIfExported(ast::Symbol* symbol) {
  if (symbol != nullptr && core::hasFlag(symbol->flags(), ast::SymbolFlags::ExportValue) &&
      symbol->exportSymbol() != nullptr) {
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

ast::Symbol* Checker::getSymbolOfNode(ast::Node* node) {
  ast::DeclarationBase* data = node->declarationData();
  if (data != nullptr && data->symbol != nullptr) {
    return getMergedSymbol(getLateBoundSymbol(data->symbol));
  }
  return nullptr;
}

ast::Symbol* Checker::getLateBoundSymbol(ast::Symbol* symbol) {
  if (!core::hasFlag(symbol->flags(), ast::SymbolFlags::ClassMember) ||
      symbol->name() != ast::internalSymbolNameComputed) {
    return symbol;
  }
  LateBoundLinks* links = lateBoundLinks_.get(symbol);
  ast::Symbol* late = loadField(links->lateSymbol);
  // While a task builds the parent's member table, its late symbols are already on the links but still gain
  // declarations and flags. Another task must have the finished table before it reads one.
  bool mayBeUnfinished = shareInstantiationMaps_ && late != nullptr && late != symbol;
  if (late == nullptr || mayBeUnfinished) {
    bool anyLateBindable = mayBeUnfinished;
    bool anyStatic = false;
    for (ast::Node* d : symbol->declarations()) {
      if (!anyLateBindable && hasLateBindableName(d)) {
        anyLateBindable = true;
      }
      if (ast::hasStaticModifier(d)) {
        anyStatic = true;
      }
    }
    if (anyLateBindable) {
      ast::Symbol* parent = getMergedSymbol(symbol->parent());
      if (anyStatic) {
        getExportsOfSymbol(parent);
      } else {
        getMembersOfSymbol(parent);
      }
    }
  }
  if (loadField(links->lateSymbol) == nullptr) {
    storeField(links->lateSymbol, symbol);
  }
  return loadField(links->lateSymbol);
}

ast::Symbol* Checker::resolveSymbol(ast::Symbol* symbol) { return resolveSymbolEx(symbol, false); }

ast::Symbol* Checker::resolveSymbolEx(ast::Symbol* symbol, bool dontResolveAlias) {
  if (!dontResolveAlias &&
      ast::isNonLocalAlias(symbol, ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace)) {
    return resolveAlias(symbol);
  }
  return symbol;
}

ast::Symbol* Checker::getResolvedTarget(ast::Symbol* symbol) {
  return getMergedSymbol(resolveSymbol(getMergedSymbol(symbol)));
}

ast::Symbol* Checker::getSymbolIfSameReference(ast::Symbol* s1, ast::Symbol* s2) {
  if (getResolvedTarget(s1) == getResolvedTarget(s2)) {
    return s1;
  }
  return nullptr;
}

ast::Symbol* Checker::getTargetOfImportEqualsDeclaration(ast::Node* node) {
  if (ast::isVariableDeclaration(node) ||
      node->asImportEqualsDeclaration()->moduleReference->kind == ast::Kind::ExternalModuleReference) {
    ast::Node* moduleReference = getExternalModuleRequireArgument(node);
    if (moduleReference == nullptr) {
      moduleReference = ast::getExternalModuleImportEqualsDeclarationExpression(node);
    }
    ast::Symbol* immediate =
        resolveExternalModuleName(node, moduleReference, false /*ignoreErrors*/, nullptr /*importAttributesType*/);
    ast::Symbol* resolved = resolveExternalModuleSymbol(immediate, true /*dontResolveAlias*/);
    if (resolved != nullptr && core::ModuleKind::Node20 <= moduleKind_ && moduleKind_ <= core::ModuleKind::NodeNext) {
      ast::Symbol* moduleExports =
          getExportOfModule(resolved, ast::internalSymbolNameModuleExports, node, true /*dontResolveAlias*/);
      if (moduleExports != nullptr) {
        return moduleExports;
      }
    }
    markSymbolOfAliasDeclarationIfTypeOnly(node, nullptr);
    return resolved;
  }
  ast::Symbol* resolved =
      getSymbolOfPartOfRightHandSideOfImportEquals(node->asImportEqualsDeclaration()->moduleReference);
  checkAndReportErrorForResolvingImportAliasToTypeOnlySymbol(node, resolved);
  return resolved;
}

Type* Checker::resolveExternalModuleTypeByLiteral(ast::Node* name) {
  ast::Symbol* moduleSym = resolveExternalModuleName(name, name, false /*ignoreErrors*/, nullptr);
  if (moduleSym != nullptr) {
    ast::Symbol* resolvedModuleSymbol = resolveExternalModuleSymbol(moduleSym, false /*dontResolveAlias*/);
    if (resolvedModuleSymbol != nullptr) {
      return getTypeOfSymbol(resolvedModuleSymbol);
    }
  }
  return anyType_;
}

ast::Symbol* Checker::getSymbolOfPartOfRightHandSideOfImportEquals(ast::Node* entityName) {
  if (entityName->kind == ast::Kind::Identifier && ast::isRightSideOfQualifiedNameOrPropertyAccess(entityName)) {
    entityName = entityName->parent;
  }
  if (entityName->kind == ast::Kind::Identifier ||
      (entityName->parent != nullptr && entityName->parent->kind == ast::Kind::QualifiedName)) {
    return resolveEntityName(entityName, ast::SymbolFlags::Namespace, false /*ignoreErrors*/, true /*dontResolveAlias*/,
                             nullptr /*location*/);
  }
  TSPP_ASSERT(entityName->parent != nullptr && entityName->parent->kind == ast::Kind::ImportEqualsDeclaration,
              "Expected ImportEqualsDeclaration parent");
  return resolveEntityName(entityName, ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace,
                           false /*ignoreErrors*/, true /*dontResolveAlias*/, nullptr /*location*/);
}

void Checker::checkAndReportErrorForResolvingImportAliasToTypeOnlySymbol(ast::Node* node, ast::Symbol* /*resolved*/) {
  auto* decl = node->asImportEqualsDeclaration();
  ast::Node* name = decl->moduleReference;
  for (;;) {
    if (ast::Node* typeOnlyDeclaration = getTypeOnlyDeclarationOfEntityName(name); typeOnlyDeclaration != nullptr) {
      bool isExport = typeOnlyDeclaration->kind == ast::Kind::ExportSpecifier ||
                      typeOnlyDeclaration->kind == ast::Kind::ExportDeclaration;
      const diagnostics::Message& message =
          isExport ? diagnostics::An_import_alias_cannot_reference_a_declaration_that_was_exported_using_export_type
                   : diagnostics::An_import_alias_cannot_reference_a_declaration_that_was_imported_using_import_type;
      const diagnostics::Message& relatedMessage =
          isExport ? diagnostics::X_0_was_exported_here : diagnostics::X_0_was_imported_here;
      std::string targetName = "*";
      if (!ast::isExportDeclaration(typeOnlyDeclaration) && typeOnlyDeclaration->name() != nullptr) {
        targetName = std::string(typeOnlyDeclaration->name()->text());
      }
      error(decl->moduleReference, message)
          ->addRelatedInfo(newDiagnosticForNode(typeOnlyDeclaration, relatedMessage, {std::move(targetName)}));
      break;
    }
    if (ast::isIdentifier(name) || !ast::isQualifiedName(name)) {
      break;
    }
    name = name->asQualifiedName()->left;
  }
}

ast::Node* Checker::getTypeOnlyDeclarationOfEntityName(ast::Node* name) {
  if (ast::Symbol* symbol =
          resolveEntityName(name, ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace,
                            true /*ignoreErrors*/, true /*dontResolveAlias*/, nullptr /*location*/);
      symbol != nullptr) {
    return getTypeOnlyAliasDeclaration(symbol);
  }
  return nullptr;
}

ast::Symbol* Checker::getTargetOfImportClause(ast::Node* node) {
  auto* clause = node->asImportClause();
  if (clause->phaseModifier == ast::Kind::SourceKeyword) {
    ast::Symbol* alias = getSymbolOfDeclaration(node);
    AliasSymbolLinks* links = aliasSymbolLinks_.get(alias);
    if (ast::Symbol* target = loadField(links->immediateTarget)) {
      return target;
    }
    ast::Symbol* symbol = newSymbol(ast::SymbolFlags::FunctionScopedVariable, clause->name()->text());
    symbol->setDeclarations(arena_, alias->declarations());
    valueSymbolLinks_.get(symbol)->resolvedType = getGlobalAbstractModuleSourceType();
    return publishOnce(links->immediateTarget, symbol);
  }
  ast::Symbol* moduleSymbol =
      resolveExternalModuleName(node, getModuleSpecifierFromNode(node->parent), false /*ignoreErrors*/,
                                getTypeFromImportAttributes(ast::getImportAttributes(node->parent)));
  if (moduleSymbol != nullptr) {
    return getTargetOfModuleDefault(moduleSymbol, node, true /*dontResolveAlias*/);
  }
  return nullptr;
}

ast::Symbol* Checker::getTargetOfModuleDefault(ast::Symbol* moduleSymbol, ast::Node* node, bool dontResolveAlias) {
  ast::Node* file = nullptr;
  for (ast::Node* d : moduleSymbol->declarations()) {
    if (ast::isSourceFile(d)) {
      file = d;
      break;
    }
  }
  ast::Node* specifier = getModuleSpecifierForImportOrExport(node);
  ast::Symbol* exportDefaultSymbol = nullptr;
  ast::Symbol* exportModuleDotExportsSymbol = nullptr;
  if (isShorthandAmbientModuleSymbol(moduleSymbol)) {
    // Shorthand ambient module: resolved below via synthetic default.
  } else if (file != nullptr && specifier != nullptr && core::ModuleKind::Node20 <= moduleKind_ &&
             moduleKind_ <= core::ModuleKind::NodeNext &&
             getEmitSyntaxForModuleSpecifierExpression(specifier) == core::ModuleKind::CommonJS &&
             program_.getImpliedNodeFormatForEmit(file->asSourceFile()) == core::ModuleKind::ESNext) {
    exportModuleDotExportsSymbol =
        resolveExportByName(moduleSymbol, ast::internalSymbolNameModuleExports, node, dontResolveAlias);
  }
  if (exportModuleDotExportsSymbol != nullptr) {
    markSymbolOfAliasDeclarationIfTypeOnly(node, nullptr);
    return exportModuleDotExportsSymbol;
  }
  exportDefaultSymbol = resolveExportByName(moduleSymbol, ast::internalSymbolNameDefault, node, dontResolveAlias);
  if (specifier == nullptr) {
    return exportDefaultSymbol;
  }
  ast::Node* attributes = nullptr;
  if (ast::isImportClause(node)) {
    attributes = ast::getImportAttributes(node->parent);
  } else if (ast::isImportSpecifier(node)) {
    attributes = ast::getImportAttributes(node->parent->parent->parent);
  } else if (ast::isExportSpecifier(node)) {
    attributes = ast::getImportAttributes(node->parent->parent);
  }
  bool hasDefaultOnly = isOnlyImportableAsDefault(specifier, moduleSymbol, getTypeFromImportAttributes(attributes));
  bool hasSyntheticDefault = canHaveSyntheticDefault(file, moduleSymbol, dontResolveAlias, specifier);
  if (exportDefaultSymbol == nullptr && !hasSyntheticDefault && !hasDefaultOnly) {
    if (ast::isImportClause(node)) {
      reportNonDefaultExport(moduleSymbol, node);
    } else {
      ast::Node* name = ast::isImportOrExportSpecifier(node) ? node->propertyNameOrName() : node->name();
      errorNoModuleMemberSymbol(moduleSymbol, moduleSymbol, node, name);
    }
  } else if (hasSyntheticDefault || hasDefaultOnly) {
    ast::Symbol* resolved = resolveExternalModuleSymbol(moduleSymbol, dontResolveAlias);
    if (resolved == nullptr) {
      resolved = resolveSymbolEx(moduleSymbol, dontResolveAlias);
    }
    markSymbolOfAliasDeclarationIfTypeOnly(node, nullptr);
    return resolved;
  }
  markSymbolOfAliasDeclarationIfTypeOnly(node, nullptr);
  return exportDefaultSymbol;
}

void Checker::reportNonDefaultExport(ast::Symbol* moduleSymbol, ast::Node* node) {
  ast::Symbol* nodeSym = ast::nodeSymbol(node);
  if (nodeSym != nullptr && ast::symbolTableGet(moduleSymbol->exports(), nodeSym->name()) != nullptr) {
    error(node, diagnostics::Module_0_has_no_default_export_Did_you_mean_to_use_import_1_from_0_instead,
          {symbolToString(moduleSymbol), symbolToString(nodeSym)});
  } else {
    ast::DiagnosticPtr diagnostic =
        error(node->name(), diagnostics::Module_0_has_no_default_export, {symbolToString(moduleSymbol)});
    ast::Symbol* exportStar = ast::symbolTableGet(moduleSymbol->exports(), ast::internalSymbolNameExportStar);
    if (exportStar != nullptr) {
      ast::Node* defaultExport = nullptr;
      for (ast::Node* decl : exportStar->declarations()) {
        if (!ast::isExportDeclaration(decl) || decl->asExportDeclaration()->moduleSpecifier == nullptr) {
          continue;
        }
        ast::Symbol* resolvedExt =
            resolveExternalModuleName(decl, decl->asExportDeclaration()->moduleSpecifier, false /*ignoreErrors*/,
                                      getTypeFromImportAttributes(ast::getImportAttributes(decl)));
        if (resolvedExt != nullptr &&
            ast::symbolTableGet(resolvedExt->exports(), ast::internalSymbolNameDefault) != nullptr) {
          defaultExport = decl;
          break;
        }
      }
      if (defaultExport != nullptr) {
        diagnostic->addRelatedInfo(
            newDiagnosticForNode(defaultExport, diagnostics::X_export_Asterisk_does_not_re_export_a_default));
      }
    }
  }
}

ast::Symbol* Checker::resolveExportByName(ast::Symbol* moduleSymbol, std::string_view name, ast::Node* sourceNode,
                                          bool dontResolveAlias) {
  ast::Symbol* exportValue = ast::symbolTableGet(moduleSymbol->exports(), ast::internalSymbolNameExportEquals);
  ast::Symbol* exportSymbol = nullptr;
  if (exportValue != nullptr) {
    exportSymbol = getPropertyOfTypeEx(getTypeOfSymbol(exportValue), name, true /*skipObjectFunctionPropertyAugment*/,
                                       false /*includeTypeOnlyMembers*/);
  } else {
    exportSymbol = ast::symbolTableGet(moduleSymbol->exports(), name);
  }
  ast::Symbol* resolved = resolveSymbolEx(exportSymbol, dontResolveAlias);
  markSymbolOfAliasDeclarationIfTypeOnly(sourceNode, nullptr);
  return resolved;
}

ast::Symbol* Checker::getTargetOfNamespaceImport(ast::Node* node, bool dontRecursivelyResolve) {
  ast::Node* moduleSpecifier = getModuleSpecifierForImportOrExport(node);
  ast::Symbol* immediate =
      resolveExternalModuleName(node, moduleSpecifier, false /*ignoreErrors*/,
                                getTypeFromImportAttributes(ast::getImportAttributes(node->parent->parent)));
  ast::Symbol* resolved = resolveESModuleSymbol(immediate, node, moduleSpecifier, dontRecursivelyResolve);
  markSymbolOfAliasDeclarationIfTypeOnly(node, nullptr);
  return resolved;
}

ast::Symbol* Checker::getTargetOfNamespaceExport(ast::Node* node, bool dontRecursivelyResolve) {
  ast::Node* moduleSpecifier = getModuleSpecifierForImportOrExport(node);
  if (moduleSpecifier != nullptr) {
    ast::Symbol* immediate =
        resolveExternalModuleName(node, moduleSpecifier, false /*ignoreErrors*/,
                                  getTypeFromImportAttributes(ast::getImportAttributes(node->parent)));
    ast::Symbol* resolved = resolveESModuleSymbol(immediate, node, moduleSpecifier, dontRecursivelyResolve);
    markSymbolOfAliasDeclarationIfTypeOnly(node, nullptr);
    return resolved;
  }
  return nullptr;
}

ast::Symbol* Checker::getTargetOfImportSpecifier(ast::Node* node) {
  ast::Node* name = node->propertyNameOrName();
  if (ast::isImportSpecifier(node) && ast::moduleExportNameIsDefault(name)) {
    ast::Node* specifier = getModuleSpecifierForImportOrExport(node);
    if (specifier != nullptr) {
      ast::Symbol* moduleSymbol = resolveExternalModuleName(
          node, specifier, false /*ignoreErrors*/,
          getTypeFromImportAttributes(ast::getImportAttributes(node->parent->parent->parent)));
      if (moduleSymbol != nullptr) {
        return getTargetOfModuleDefault(moduleSymbol, node, true /*dontResolveAlias*/);
      }
    }
  }
  ast::Node* root = ast::isBindingElement(node) ? ast::getRootDeclaration(node) : node->parent->parent->parent;
  ast::Symbol* resolved = getExternalModuleMember(root, node, true /*dontResolveAlias*/);
  markSymbolOfAliasDeclarationIfTypeOnly(node, nullptr);
  return resolved;
}

ast::Symbol* Checker::getExternalModuleMember(ast::Node* node, ast::Node* specifier, bool dontResolveAlias) {
  ast::Node* moduleSpecifier = getExternalModuleRequireArgument(node);
  if (moduleSpecifier == nullptr) {
    moduleSpecifier = ast::getExternalModuleName(node);
  }
  ast::Node* attributes = ast::hasImportAttributes(node) ? ast::getImportAttributes(node) : nullptr;
  Type* importAttributesType = getTypeFromImportAttributes(attributes);
  ast::Symbol* moduleSymbol =
      resolveExternalModuleName(node, moduleSpecifier, false /*ignoreErrors*/, importAttributesType);
  ast::Node* name = ast::isPropertyAccessExpression(specifier) ? specifier->name() : specifier->propertyNameOrName();
  if (name == nullptr || (!ast::isIdentifier(name) && !ast::isStringLiteral(name))) {
    return nullptr;
  }
  std::string_view nameText = name->text();
  ast::Symbol* targetSymbol =
      resolveESModuleSymbol(moduleSymbol, specifier, moduleSpecifier, false /*dontRecursivelyResolve*/);
  if (targetSymbol != nullptr) {
    if (!nameText.empty() || name->kind == ast::Kind::StringLiteral) {
      if (isShorthandAmbientModuleSymbol(moduleSymbol)) {
        return moduleSymbol;
      }
      ast::Symbol* symbolFromVariable = nullptr;
      bool hasExportEquals =
          moduleSymbol != nullptr &&
          ast::symbolTableGet(moduleSymbol->exports(), ast::internalSymbolNameExportEquals) != nullptr;
      if (hasExportEquals) {
        symbolFromVariable =
            getPropertyOfTypeEx(getTypeOfSymbol(targetSymbol), nameText, true /*skipObjectFunctionPropertyAugment*/,
                                false /*includeTypeOnlyMembers*/);
      } else {
        symbolFromVariable = getPropertyOfVariable(targetSymbol, nameText);
      }
      symbolFromVariable = resolveSymbolEx(symbolFromVariable, dontResolveAlias);
      ast::Symbol* exportContainer = hasExportEquals ? moduleSymbol : targetSymbol;
      ast::Symbol* symbolFromModule = getExportOfModule(exportContainer, nameText, specifier, dontResolveAlias);
      if (symbolFromModule == nullptr && nameText == ast::internalSymbolNameDefault) {
        ast::Node* file = nullptr;
        for (ast::Node* d : moduleSymbol->declarations()) {
          if (ast::isSourceFile(d)) {
            file = d;
            break;
          }
        }
        if (isOnlyImportableAsDefault(moduleSpecifier, moduleSymbol, importAttributesType) ||
            canHaveSyntheticDefault(file, moduleSymbol, dontResolveAlias, moduleSpecifier)) {
          symbolFromModule = resolveExternalModuleSymbol(moduleSymbol, dontResolveAlias);
          if (symbolFromModule == nullptr) {
            symbolFromModule = resolveSymbolEx(moduleSymbol, dontResolveAlias);
          }
        }
      }
      ast::Symbol* symbol = symbolFromVariable;
      if (symbolFromModule != nullptr) {
        symbol = symbolFromModule;
        if (symbolFromVariable != nullptr) {
          symbol = combineValueAndTypeSymbols(symbolFromVariable, symbolFromModule);
        }
      }
      if (ast::isImportOrExportSpecifier(specifier) &&
          isOnlyImportableAsDefault(moduleSpecifier, moduleSymbol, importAttributesType) &&
          nameText != ast::internalSymbolNameDefault) {
        error(name,
              diagnostics::
                  Named_imports_from_a_JSON_file_into_an_ECMAScript_module_are_not_allowed_when_module_is_set_to_0,
              {core::toString(moduleKind_)});
      } else if (symbol == nullptr) {
        errorNoModuleMemberSymbol(moduleSymbol, targetSymbol, node, name);
      }
      return symbol;
    }
  }
  return nullptr;
}

ast::Symbol* Checker::getPropertyOfVariable(ast::Symbol* symbol, std::string_view name) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Variable) && symbol->valueDeclaration() != nullptr) {
    ast::Node* typeAnnotation = symbol->valueDeclaration()->type();
    if (typeAnnotation != nullptr) {
      return resolveSymbol(getPropertyOfType(getTypeFromTypeNode(typeAnnotation), name));
    }
  }
  return nullptr;
}

ast::Symbol* Checker::combineValueAndTypeSymbols(ast::Symbol* valueSymbol, ast::Symbol* typeSymbol) {
  if (valueSymbol == unknownSymbol_ && typeSymbol == unknownSymbol_) {
    return unknownSymbol_;
  }
  if (core::hasFlag(typeSymbol->flags(), ast::SymbolFlags::Value)) {
    return typeSymbol;
  }
  if (core::hasFlag(valueSymbol->flags(), ast::SymbolFlags::Type | ast::SymbolFlags::Namespace)) {
    return valueSymbol;
  }
  ast::Symbol* result = newSymbol(valueSymbol->flags() | typeSymbol->flags(), valueSymbol->name());
  std::vector<ast::Node*> decls;
  decls.reserve(valueSymbol->declarations().size() + typeSymbol->declarations().size());
  for (ast::Node* d : valueSymbol->declarations()) {
    decls.push_back(d);
  }
  for (ast::Node* d : typeSymbol->declarations()) {
    if (decls.empty() || decls.back() != d) {
      decls.push_back(d);
    }
  }
  result->setDeclarations(arena_, decls);
  result->setParent(valueSymbol->parent() != nullptr ? valueSymbol->parent() : typeSymbol->parent());
  result->setValueDeclaration(valueSymbol->valueDeclaration());
  if (typeSymbol->members() != nullptr) {
    result->setMembers(typeSymbol->members()->clone(arena_), arena_);
  }
  if (valueSymbol->exports() != nullptr) {
    result->setExports(valueSymbol->exports()->clone(arena_), arena_);
  }
  return result;
}

ast::Symbol* Checker::getExportOfModule(ast::Symbol* symbol, std::string_view nameText, ast::Node* specifier,
                                        bool dontResolveAlias) {
  if (symbol != nullptr && core::hasFlag(symbol->flags(), ast::SymbolFlags::Module)) {
    ast::Symbol* exportSymbol = ast::symbolTableGet(getExportsOfSymbol(symbol), nameText);
    ast::Symbol* resolved = resolveSymbolEx(exportSymbol, dontResolveAlias);
    ast::Node* exportStarDeclaration = nullptr;
    if (const ModuleSymbolLinks* modLinks = moduleSymbolLinks_.tryGet(symbol);
        modLinks != nullptr && loadField(modLinks->resolvedExports) != nullptr) {
      auto it = modLinks->typeOnlyExportStarMap.find(std::string(nameText));
      if (it != modLinks->typeOnlyExportStarMap.end()) {
        exportStarDeclaration = it->second;
      }
    }
    markSymbolOfAliasDeclarationIfTypeOnly(specifier, exportStarDeclaration);
    return resolved;
  }
  return nullptr;
}

bool Checker::isOnlyImportableAsDefault(ast::Node* usage, ast::Symbol* resolvedModule, Type* importAttributesType) {
  if (core::ModuleKind::Node16 <= moduleKind_ && moduleKind_ <= core::ModuleKind::NodeNext) {
    core::ResolutionMode usageMode = getEmitSyntaxForModuleSpecifierExpression(usage);
    if (usageMode == core::ModuleKind::ESNext) {
      if (resolvedModule == nullptr) {
        resolvedModule = resolveExternalModuleName(usage, usage, true /*ignoreErrors*/, importAttributesType);
      }
      ast::SourceFile* targetFile = resolvedModule != nullptr ? ast::getSourceFileOfModule(resolvedModule) : nullptr;
      return targetFile != nullptr &&
             (ast::isJsonSourceFile(targetFile) || targetFile->fileName().asString().ends_with(".d.json.ts"));
    }
  }
  return false;
}

bool Checker::canHaveSyntheticDefault(ast::Node* file, ast::Symbol* moduleSymbol, bool dontResolveAlias,
                                      ast::Node* usage) {
  core::ResolutionMode usageMode = core::ModuleKind::None;
  if (file != nullptr) {
    usageMode = getEmitSyntaxForModuleSpecifierExpression(usage);
  }
  if (file != nullptr && usageMode != core::ModuleKind::None) {
    ast::SourceFile* sf = file->asSourceFile();
    core::ResolutionMode targetMode = program_.getImpliedNodeFormatForEmit(sf);
    if (usageMode == core::ModuleKind::ESNext && targetMode == core::ModuleKind::CommonJS &&
        core::ModuleKind::Node16 <= moduleKind_ && moduleKind_ <= core::ModuleKind::NodeNext) {
      return true;
    }
    if (usageMode == core::ModuleKind::ESNext && targetMode == core::ModuleKind::ESNext) {
      return false;
    }
    if (targetMode == core::ModuleKind::None && sf->isDeclarationFile) {
      if (program_.getRedirectForResolution(sf) != nullptr ||
          program_.getProjectReferenceFromOutputDts(sf->parseOptions.pathKey) != nullptr) {
        core::ModuleKind targetModuleKind = program_.getEmitModuleFormatOfFile(sf);
        if (usageMode == core::ModuleKind::ESNext && core::ModuleKind::ES2015 <= targetModuleKind &&
            targetModuleKind <= core::ModuleKind::ESNext) {
          return false;
        }
      }
    }
  }
  if (file == nullptr || file->asSourceFile()->isDeclarationFile) {
    ast::Symbol* defaultExportSymbol =
        resolveExportByName(moduleSymbol, ast::internalSymbolNameDefault, nullptr /*sourceNode*/, true);
    if (defaultExportSymbol != nullptr &&
        std::ranges::any_of(defaultExportSymbol->declarations(), [](ast::Node* d) { return isSyntacticDefault(d); })) {
      return false;
    }
    if (resolveExportByName(moduleSymbol, "__esModule", nullptr /*sourceNode*/, dontResolveAlias) != nullptr) {
      return false;
    }
    return true;
  }
  if (!ast::isInJSFile(file)) {
    return hasExportAssignmentSymbol(moduleSymbol);
  }
  ast::SourceFile* sf = file->asSourceFile();
  return (sf->externalModuleIndicator == nullptr || sf->externalModuleIndicator == file) &&
         resolveExportByName(moduleSymbol, "__esModule", nullptr /*sourceNode*/, dontResolveAlias) == nullptr;
}

core::ResolutionMode Checker::getEmitSyntaxForModuleSpecifierExpression(ast::Node* usage) {
  if (usage != nullptr && ast::isStringLiteralLike(usage)) {
    return program_.getEmitSyntaxForUsageLocation(ast::getSourceFileOfNode(usage), usage);
  }
  return core::ModuleKind::None;
}

void Checker::errorNoModuleMemberSymbol(ast::Symbol* moduleSymbol, ast::Symbol* targetSymbol, ast::Node* node,
                                        ast::Node* name) {
  if (core::isTrue(compilerOptions_.noCheck)) {
    return;
  }
  std::string moduleName = getFullyQualifiedName(moduleSymbol, node);
  std::string declarationName = scanner::declarationNameToString(name);
  ast::Symbol* suggestion =
      ast::isIdentifier(name) ? getSuggestedSymbolForNonexistentModule(name, targetSymbol) : nullptr;
  if (suggestion != nullptr) {
    std::string suggestionName = symbolToString(suggestion);
    ast::DiagnosticPtr diag = error(name, diagnostics::X_0_has_no_exported_member_named_1_Did_you_mean_2,
                                    {moduleName, declarationName, suggestionName});
    if (suggestion->valueDeclaration() != nullptr) {
      diag->addRelatedInfo(
          newDiagnosticForNode(suggestion->valueDeclaration(), diagnostics::X_0_is_declared_here, {suggestionName}));
    }
  } else if (ast::symbolTableGet(moduleSymbol->exports(), ast::internalSymbolNameDefault) != nullptr) {
    error(name, diagnostics::Module_0_has_no_exported_member_1_Did_you_mean_to_use_import_1_from_0_instead,
          {moduleName, declarationName});
  } else {
    reportNonExportedMember(name, declarationName, moduleSymbol, moduleName);
  }
}

void Checker::reportNonExportedMember(ast::Node* name, std::string_view declarationName, ast::Symbol* moduleSymbol,
                                      std::string_view moduleName) {
  ast::Symbol* localSymbol = nullptr;
  if (moduleSymbol->valueDeclaration() != nullptr &&
      moduleSymbol->valueDeclaration()->localsContainerData() != nullptr) {
    localSymbol = ast::symbolTableGet(moduleSymbol->valueDeclaration()->localsContainerData()->locals, name->text());
  }
  ast::SymbolTable* exports = moduleSymbol->exports();
  if (localSymbol != nullptr) {
    if (ast::Symbol* exportedEqualsSymbol = ast::symbolTableGet(exports, ast::internalSymbolNameExportEquals);
        exportedEqualsSymbol != nullptr) {
      if (getSymbolIfSameReference(exportedEqualsSymbol, localSymbol) != nullptr) {
        reportInvalidImportEqualsExportMember(name, declarationName, moduleName);
      } else {
        error(name, diagnostics::Module_0_has_no_exported_member_1,
              {std::string(moduleName), std::string(declarationName)});
      }
    } else {
      ast::Symbol* exportedSymbol = nullptr;
      if (exports != nullptr) {
        for (size_t i = 0; i < exports->size(); ++i) {
          ast::Symbol* sym = exports->symbolAt(i);
          if (getSymbolIfSameReference(sym, localSymbol) != nullptr) {
            exportedSymbol = sym;
            break;
          }
        }
      }
      ast::DiagnosticPtr diagnostic;
      if (exportedSymbol != nullptr) {
        diagnostic = error(name, diagnostics::Module_0_declares_1_locally_but_it_is_exported_as_2,
                           {std::string(moduleName), std::string(declarationName), symbolToString(exportedSymbol)});
      } else {
        diagnostic = error(name, diagnostics::Module_0_declares_1_locally_but_it_is_not_exported,
                           {std::string(moduleName), std::string(declarationName)});
      }
      auto decls = localSymbol->declarations();
      for (size_t i = 0; i < decls.size(); ++i) {
        diagnostic->addRelatedInfo(
            newDiagnosticForNode(decls[i], i == 0 ? diagnostics::X_0_is_declared_here : diagnostics::X_and_here,
                                 {std::string(declarationName)}));
      }
    }
  } else {
    error(name, diagnostics::Module_0_has_no_exported_member_1,
          {std::string(moduleName), std::string(declarationName)});
  }
}

void Checker::reportInvalidImportEqualsExportMember(ast::Node* name, std::string_view declarationName,
                                                    std::string_view moduleName) {
  if (moduleKind_ >= core::ModuleKind::ES2015) {
    error(name, diagnostics::X_0_can_only_be_imported_by_using_a_default_import, {std::string(declarationName)});
  } else if (ast::isInJSFile(name)) {
    error(name, diagnostics::X_0_can_only_be_imported_by_using_a_require_call_or_by_using_a_default_import,
          {std::string(declarationName)});
  } else {
    error(name, diagnostics::X_0_can_only_be_imported_by_using_import_1_require_2_or_a_default_import,
          {std::string(declarationName), std::string(declarationName), std::string(moduleName)});
  }
}

ast::Symbol* Checker::getTargetOfExportSpecifier(ast::Node* node, ast::SymbolFlags meaning, bool dontResolveAlias) {
  ast::Node* name = node->propertyNameOrName();
  if (ast::moduleExportNameIsDefault(name)) {
    ast::Node* specifier = getModuleSpecifierForImportOrExport(node);
    if (specifier != nullptr) {
      ast::Symbol* moduleSymbol =
          resolveExternalModuleName(node, specifier, false /*ignoreErrors*/,
                                    getTypeFromImportAttributes(ast::getImportAttributes(node->parent->parent)));
      if (moduleSymbol != nullptr) {
        return getTargetOfModuleDefault(moduleSymbol, node, dontResolveAlias);
      }
    }
  }
  ast::Node* exportDeclaration = node->parent->parent;
  ast::Symbol* resolved = nullptr;
  if (exportDeclaration->asExportDeclaration()->moduleSpecifier != nullptr) {
    resolved = getExternalModuleMember(exportDeclaration, node, dontResolveAlias);
  } else if (ast::isStringLiteral(name)) {
    resolved = nullptr;
  } else {
    resolved = resolveEntityName(name, meaning, false /*ignoreErrors*/, dontResolveAlias, nullptr /*location*/);
  }
  markSymbolOfAliasDeclarationIfTypeOnly(node, nullptr);
  return resolved;
}

ast::Symbol* Checker::getTargetOfExportAssignment(ast::Node* node) {
  if (isContainedByNamespace(node)) {
    return nullptr;
  }
  ast::Symbol* resolved = getTargetOfAliasLikeExpression(node->expression());
  markSymbolOfAliasDeclarationIfTypeOnly(node, nullptr);
  return resolved;
}

ast::Symbol* Checker::getTargetOfBinaryExpression(ast::Node* node) {
  ast::Symbol* resolved = getTargetOfAliasLikeExpression(node->asBinaryExpression()->right);
  markSymbolOfAliasDeclarationIfTypeOnly(node, nullptr);
  return resolved;
}

ast::Symbol* Checker::getTargetOfAliasLikeExpression(ast::Node* expression) {
  if (ast::isClassExpression(expression)) {
    return checkExpressionCached(expression)->symbol;
  }
  if (!ast::isEntityName(expression) && !ast::isEntityNameExpression(expression)) {
    return nullptr;
  }
  ast::Symbol* aliasLike =
      resolveEntityName(expression, ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace,
                        true /*ignoreErrors*/, true /*dontResolveAlias*/, nullptr /*location*/);
  if (aliasLike != nullptr) {
    return aliasLike;
  }
  checkExpressionCached(expression);
  return getResolvedSymbolOrNil(expression);
}

ast::Symbol* Checker::getTargetOfNamespaceExportDeclaration(ast::Node* node) {
  if (node->parent != nullptr && ast::nodeSymbol(node->parent) != nullptr) {
    ast::Symbol* resolved = resolveExternalModuleSymbol(ast::nodeSymbol(node->parent), true /*dontResolveAlias*/);
    markSymbolOfAliasDeclarationIfTypeOnly(node, nullptr);
    return resolved;
  }
  return nullptr;
}

ast::Symbol* Checker::getTargetOfAccessExpression(ast::Node* node) {
  if (node->parent != nullptr && ast::isBinaryExpression(node->parent)) {
    auto* expr = node->parent->asBinaryExpression();
    if (expr->left == node && expr->operatorToken->kind == ast::Kind::EqualsToken) {
      return getTargetOfAliasLikeExpression(expr->right);
    }
  }
  return nullptr;
}

ast::Node* Checker::getModuleSpecifierForImportOrExport(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::ImportClause:
      return getModuleSpecifierFromNode(node->parent);
    case ast::Kind::ImportEqualsDeclaration:
      if (ast::isExternalModuleReference(node->asImportEqualsDeclaration()->moduleReference)) {
        return node->asImportEqualsDeclaration()->moduleReference->expression();
      }
      return nullptr;
    case ast::Kind::NamespaceImport:
      return getModuleSpecifierFromNode(node->parent->parent);
    case ast::Kind::ImportSpecifier:
      return getModuleSpecifierFromNode(node->parent->parent->parent);
    case ast::Kind::NamespaceExport:
      return getModuleSpecifierFromNode(node->parent);
    case ast::Kind::ExportSpecifier:
      return getModuleSpecifierFromNode(node->parent->parent);
    default:
      core::fatal("Unhandled case in getModuleSpecifierForImportOrExport");
  }
}

bool Checker::markSymbolOfAliasDeclarationIfTypeOnly(ast::Node* aliasDeclaration, ast::Node* exportStarDeclaration) {
  if (aliasDeclaration == nullptr || !ast::isDeclarationNode(aliasDeclaration)) {
    return false;
  }
  ast::Symbol* sourceSymbol = getSymbolOfDeclaration(aliasDeclaration);
  if (sourceSymbol == nullptr) {
    return false;
  }
  AliasSymbolLinks* links = aliasSymbolLinks_.get(sourceSymbol);
  if (loadField(links->typeOnlyDeclaration) != nullptr) {
    return true;
  }
  ast::Node* declaration =
      ast::isTypeOnlyImportOrExportDeclaration(aliasDeclaration) ? aliasDeclaration : exportStarDeclaration;
  if (declaration == nullptr) {
    return false;
  }
  publishOnce(links->typeOnlyDeclaration, declaration);
  return true;
}

ast::Symbol* Checker::resolveExternalModuleName(ast::Node* location, ast::Node* moduleReferenceExpression,
                                                bool ignoreErrors, Type* importAttributesType) {
  const diagnostics::Message* errorMessage =
      getCannotResolveModuleNameErrorForSpecificModule(moduleReferenceExpression);
  if (errorMessage == nullptr) {
    errorMessage = &diagnostics::Cannot_find_module_0_or_its_corresponding_type_declarations;
  }
  ignoreErrors = ignoreErrors || core::isTrue(compilerOptions_.noCheck);
  return resolveExternalModuleNameWorker(location, moduleReferenceExpression, ignoreErrors ? nullptr : errorMessage,
                                         ignoreErrors, false /*isForAugmentation*/, importAttributesType);
}

const diagnostics::Message* Checker::getCannotResolveModuleNameErrorForSpecificModule(ast::Node* moduleName) {
  if (moduleName != nullptr && ast::isStringLiteral(moduleName) && core::isNodeCoreModule(moduleName->text())) {
    if (core::usesWildcardTypes(compilerOptions_)) {
      return &diagnostics::
          Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_node_Try_npm_i_save_dev_types_Slashnode;
    }
    return &diagnostics::
        Cannot_find_name_0_Do_you_need_to_install_type_definitions_for_node_Try_npm_i_save_dev_types_Slashnode_and_then_add_node_to_the_types_field_in_your_tsconfig;
  }
  return nullptr;
}

ast::Symbol* Checker::resolveExternalModuleNameWorker(ast::Node* location, ast::Node* moduleReferenceExpression,
                                                      const diagnostics::Message* moduleNotFoundError,
                                                      bool ignoreErrors, bool isForAugmentation,
                                                      Type* importAttributesType) {
  if (moduleReferenceExpression != nullptr && ast::isStringLiteralLike(moduleReferenceExpression)) {
    if (moduleReferenceExpression->parent != nullptr && ast::isSourcePhaseImport(moduleReferenceExpression->parent)) {
      return nullptr;
    }
    return resolveExternalModule(location, moduleReferenceExpression->text(), moduleNotFoundError,
                                 !ignoreErrors ? moduleReferenceExpression : nullptr, isForAugmentation,
                                 importAttributesType);
  }
  return nullptr;
}

ast::SourceFile* Checker::getExternalModuleFileFromDeclaration(ast::Node* declaration) {
  ast::Node* specifier = nullptr;
  if (declaration->kind == ast::Kind::ModuleDeclaration) {
    if (ast::isStringLiteral(declaration->name())) {
      specifier = declaration->name();
    }
  } else {
    specifier = ast::getExternalModuleName(declaration);
  }
  Type* importAttributesType = nullptr;
  if (ast::hasImportAttributes(declaration)) {
    importAttributesType = getTypeFromImportAttributes(ast::getImportAttributes(declaration));
  }
  // Only emit and type printing use this, after checking reported any resolution errors for the specifier, so it
  // resolves ignoring errors rather than add diagnostics (an implicit-any-module suggestion, say).
  ast::Symbol* moduleSymbol =
      resolveExternalModuleNameWorker(specifier, specifier, nullptr /*moduleNotFoundError*/, true /*ignoreErrors*/,
                                      false /*isForAugmentation*/, importAttributesType);
  if (moduleSymbol == nullptr) {
    return nullptr;
  }
  ast::Node* decl = ast::getDeclarationOfKind(moduleSymbol, ast::Kind::SourceFile);
  return decl == nullptr ? nullptr : decl->asSourceFile();
}

ast::Symbol* Checker::resolveExternalModule(ast::Node* location, std::string_view moduleReference,
                                            const diagnostics::Message* moduleNotFoundError, ast::Node* errorNode,
                                            bool isForAugmentation, Type* importAttributesType) {
  if (errorNode != nullptr && moduleReference.starts_with("@types/")) {
    std::string_view withoutAtTypePrefix = moduleReference.substr(7);
    error(errorNode, diagnostics::Cannot_import_type_declaration_files_Consider_importing_0_instead_of_1,
          {std::string(withoutAtTypePrefix), std::string(moduleReference)});
  }
  if (importAttributesType == nullptr) {
    importAttributesType = emptyObjectType_;
  }
  if (ast::Symbol* ambientModule = tryFindAmbientModule(moduleReference, true /*withAugmentations*/);
      ambientModule != nullptr) {
    return tryResolvePatternAmbientModule(ambientModule, moduleReference, importAttributesType);
  }

  ast::SourceFile* importingSourceFile = ast::getSourceFileOfNode(location);
  ast::Node* contextSpecifier = nullptr;
  if (ast::isStringLiteralLike(location) ||
      (location->parent != nullptr && ast::isModuleDeclaration(location->parent) &&
       location->parent->asModuleDeclaration()->name() == location)) {
    contextSpecifier = location;
  } else if (ast::isModuleDeclaration(location)) {
    contextSpecifier = location->asModuleDeclaration()->name();
  } else if (ast::isLiteralImportTypeNode(location)) {
    contextSpecifier = location->asImportTypeNode()->argument->asLiteralTypeNode()->literal;
  } else if (ast::isVariableDeclarationInitializedToBareOrAccessedRequire(location)) {
    contextSpecifier = ast::getModuleSpecifierOfBareOrAccessedRequire(location);
  } else {
    if (ast::Node* ancestor = ast::findAncestor(location, [](ast::Node* n) { return ast::isImportCall(n); });
        ancestor != nullptr && !ancestor->arguments().empty()) {
      contextSpecifier = ancestor->arguments()[0];
    } else if (ast::Node* imp = ast::findAncestor(
                   location, [](ast::Node* n) { return ast::isImportDeclarationOrJSImportDeclaration(n); });
               imp != nullptr) {
      contextSpecifier = imp->asImportDeclaration()->moduleSpecifier;
    } else if (ast::Node* exp = ast::findAncestor(location, [](ast::Node* n) { return ast::isExportDeclaration(n); });
               exp != nullptr) {
      contextSpecifier = exp->asExportDeclaration()->moduleSpecifier;
    } else if (ast::Node* ieq =
                   ast::findAncestor(location, [](ast::Node* n) { return ast::isImportEqualsDeclaration(n); });
               ieq != nullptr) {
      ast::Node* modRef = ieq->asImportEqualsDeclaration()->moduleReference;
      if (modRef->kind == ast::Kind::ExternalModuleReference) {
        contextSpecifier = modRef->expression();
      }
    }
  }

  core::ResolutionMode mode = (contextSpecifier != nullptr && ast::isStringLiteralLike(contextSpecifier))
                                  ? program_.getModeForUsageLocation(importingSourceFile, contextSpecifier)
                                  : program_.getDefaultResolutionModeForFile(importingSourceFile);

  module::ResolvedModulePtr resolvedModule = program_.getResolvedModule(importingSourceFile, moduleReference, mode);

  const diagnostics::Message* resolutionDiagnostic = nullptr;
  if (errorNode != nullptr && resolvedModule != nullptr && resolvedModule->isResolved()) {
    resolutionDiagnostic = module::getResolutionDiagnostic(compilerOptions_, *resolvedModule, *importingSourceFile);
  }

  ast::SourceFile* sourceFile = nullptr;
  if (resolvedModule != nullptr && resolvedModule->isResolved() &&
      (resolutionDiagnostic == nullptr ||
       resolutionDiagnostic == &diagnostics::Module_0_was_resolved_to_1_but_jsx_is_not_set)) {
    sourceFile = program_.getSourceFileForResolvedModule(*resolvedModule);
  }

  auto resolutionExtensionIsTSOrJson = [](std::string_view ext) {
    return tspath::extensionIsTs(ext) || ext == tspath::extensionJson;
  };

  if (sourceFile != nullptr) {
    if (resolutionDiagnostic != nullptr) {
      error(errorNode, *resolutionDiagnostic,
            {std::string(moduleReference), resolvedModule->resolvedFileName.asString()});
    }
    if (errorNode != nullptr) {
      if (resolvedModule->resolvedUsingTsExtension && tspath::isDeclarationFileName(moduleReference)) {
        if (ast::findAncestor(location, [](ast::Node* n) { return ast::isEmittableImport(n); }) != nullptr) {
          std::string_view tsExt = tspath::tryExtractTSExtension(moduleReference);
          TSPP_ASSERT(!tsExt.empty(), "Expected TS extension on declaration file name");
          error(
              errorNode,
              diagnostics::
                  A_declaration_file_cannot_be_imported_without_import_type_Did_you_mean_to_import_an_implementation_file_0_instead,
              {getSuggestedImportSource(moduleReference, tsExt, mode)});
        }
      } else if (resolvedModule->resolvedUsingTsExtension &&
                 !core::allowImportingTsExtensionsFrom(compilerOptions_, importingSourceFile->fileName())) {
        if (ast::findAncestor(location, [](ast::Node* n) { return ast::isEmittableImport(n); }) != nullptr) {
          std::string_view tsExt = tspath::tryExtractTSExtension(moduleReference);
          if (tsExt.empty()) {
            for (std::string_view ext : tspath::supportedTSExtensionsFlat) {
              if (moduleReference.find(ext) != std::string_view::npos) {
                tsExt = ext;
                break;
              }
            }
          }
          TSPP_ASSERT(!tsExt.empty(), "Expected TS extension when resolvedUsingTsExtension is true");
          error(errorNode,
                diagnostics::An_import_path_can_only_end_with_a_0_extension_when_allowImportingTsExtensions_is_enabled,
                {std::string(tsExt)});
        }
      } else if (core::isTrue(compilerOptions_.rewriteRelativeImportExtensions) &&
                 !core::hasFlag(location->flags, ast::NodeFlags::Ambient) &&
                 !tspath::isDeclarationFileName(moduleReference) && !ast::isLiteralImportTypeNode(location) &&
                 !ast::isPartOfTypeOnlyImportOrExportDeclaration(location)) {
        // tspp runs no content mappers: like tsgo without --runExternalCode, it drops them, so no extension
        // rewrites apply and a relative specifier is rewritten exactly when it has a TypeScript extension.
        tspath::CaseSensitivity caseSensitivity = program_.caseSensitivity();
        bool shouldRewrite = tspath::pathIsRelative(moduleReference) &&
                             !tspath::isDeclarationFileName(moduleReference) &&
                             tspath::hasTSFileExtension(moduleReference);
        bool resolvedUsingRewritableExtension = resolvedModule->resolvedUsingTsExtension;
        if (!resolvedUsingRewritableExtension && shouldRewrite) {
          std::string relativeToSourceFile(resolvedModule->resolvedFileName.asString());
          if (tspath::RelativePath relativePath; caseSensitivity.relativePathFromFile(
                  importingSourceFile->fileName(), resolvedModule->resolvedFileName, relativePath)) {
            relativeToSourceFile = std::string(relativePath.asModuleSpecifier().asString());
          }
          error(
              errorNode,
              diagnostics::
                  This_relative_import_path_is_unsafe_to_rewrite_because_it_looks_like_a_file_name_but_actually_resolves_to_0,
              {relativeToSourceFile});
        } else if (resolvedUsingRewritableExtension && !shouldRewrite &&
                   program_.sourceFileMayBeEmitted(sourceFile, false)) {
          std::string extension = tspath::getAnyExtensionFromPath(moduleReference, {}, tspath::caseSensitive);
          error(
              errorNode,
              diagnostics::
                  This_import_uses_a_0_extension_to_resolve_to_an_input_TypeScript_file_but_will_not_be_rewritten_during_emit_because_it_is_not_a_relative_path,
              {extension});
        } else if (resolvedUsingRewritableExtension && shouldRewrite) {
          if (tsoptions::ParsedCommandLine* redirect = program_.getRedirectForResolution(sourceFile);
              redirect != nullptr) {
            tspath::RootedDirectoryPath ownRootDir = program_.commonSourceDirectory();
            tspath::RootedDirectoryPath otherRootDir = redirect->commonSourceDirectory();
            tspath::RelativePath rootDirPath;
            bool rootsCompatible = caseSensitivity.relativePathFromDirectory(
                ownRootDir, tspath::rootedFilePathFromPath(otherRootDir.asPath()), rootDirPath);
            // The output directories default to the root directories.
            tspath::RootedDirectoryPath ownOutDir =
                compilerOptions_.outDir.empty() ? ownRootDir : compilerOptions_.outDir;
            tspath::RootedDirectoryPath otherOutDir =
                redirect->compilerOptions()->outDir.empty() ? otherRootDir : redirect->compilerOptions()->outDir;
            tspath::RelativePath outDirPath;
            bool outDirsCompatible = caseSensitivity.relativePathFromDirectory(
                ownOutDir, tspath::rootedFilePathFromPath(otherOutDir.asPath()), outDirPath);
            if (!rootsCompatible || !outDirsCompatible || rootDirPath != outDirPath) {
              error(
                  errorNode,
                  diagnostics::
                      This_import_path_is_unsafe_to_rewrite_because_it_resolves_to_another_project_and_the_relative_path_between_the_projects_output_files_is_not_the_same_as_the_relative_path_between_its_input_files);
            }
          }
        }
      }
    }

    if (sourceFile->symbol != nullptr) {
      if (errorNode != nullptr) {
        if (resolvedModule->isExternalLibraryImport && !resolutionExtensionIsTSOrJson(resolvedModule->extension)) {
          errorOnImplicitAnyModule(false /*isError*/, errorNode, mode, *resolvedModule, moduleReference);
        }
        if (moduleKind_ == core::ModuleKind::Node16 || moduleKind_ == core::ModuleKind::Node18) {
          bool isSyncImport =
              (program_.getDefaultResolutionModeForFile(importingSourceFile) == core::ModuleKind::CommonJS &&
               ast::findAncestor(location, [](ast::Node* n) { return ast::isImportCall(n); }) == nullptr) ||
              ast::findAncestor(location, [](ast::Node* n) { return ast::isImportEqualsDeclaration(n); }) != nullptr;
          ast::Node* overrideHost =
              ast::findAncestor(location, [](ast::Node* n) { return ast::isResolutionModeOverrideHost(n); });
          if (isSyncImport && program_.getDefaultResolutionModeForFile(sourceFile) == core::ModuleKind::ESNext &&
              !ast::hasResolutionModeOverride(overrideHost)) {
            if (ast::findAncestor(location, [](ast::Node* n) { return ast::isImportEqualsDeclaration(n); }) !=
                nullptr) {
              error(
                  errorNode,
                  diagnostics::
                      Module_0_cannot_be_imported_using_this_construct_The_specifier_only_resolves_to_an_ES_module_which_cannot_be_imported_with_require_Use_an_ECMAScript_import_instead,
                  {std::string(moduleReference)});
            } else {
              ast::DiagnosticPtr diagnosticDetails;
              std::string_view ext = importingSourceFile->fileName().extension();
              if (ext == tspath::extensionTs || ext == tspath::extensionJs || ext == tspath::extensionTsx ||
                  ext == tspath::extensionJsx) {
                diagnosticDetails = createModeMismatchDetails(importingSourceFile, errorNode);
              }
              const diagnostics::Message* message = nullptr;
              if (overrideHost != nullptr && overrideHost->kind == ast::Kind::ImportDeclaration &&
                  overrideHost->asImportDeclaration()->importClause != nullptr &&
                  overrideHost->asImportDeclaration()->importClause->asImportClause()->isTypeOnly()) {
                message =
                    &diagnostics::
                        Type_only_import_of_an_ECMAScript_module_from_a_CommonJS_module_must_have_a_resolution_mode_attribute;
              } else if (overrideHost != nullptr && overrideHost->kind == ast::Kind::ImportType) {
                message =
                    &diagnostics::
                        Type_import_of_an_ECMAScript_module_from_a_CommonJS_module_must_have_a_resolution_mode_attribute;
              } else {
                message =
                    &diagnostics::
                        The_current_file_is_a_CommonJS_module_whose_imports_will_produce_require_calls_however_the_referenced_file_is_an_ECMAScript_module_and_cannot_be_imported_with_require_Consider_writing_a_dynamic_import_0_call_instead;
              }
              addDiagnostic(newDiagnosticChainForNode(std::move(diagnosticDetails), errorNode, *message,
                                                      {std::string(moduleReference)}));
            }
          }
        }
      }
      return tryResolvePatternAmbientModule(getMergedSymbol(sourceFile->symbol), moduleReference, importAttributesType);
    }
    if (!isEmptyObjectType(importAttributesType)) {
      if (ast::Symbol* pat = tryResolvePatternAmbientModule(nullptr, moduleReference, importAttributesType);
          pat != nullptr) {
        return pat;
      }
    }
    if (errorNode != nullptr && moduleNotFoundError != nullptr && !isSideEffectImport(errorNode)) {
      error(errorNode, diagnostics::File_0_is_not_a_module, {resolvedModule->resolvedFileName.asString()});
    }
    return nullptr;
  }

  if (ast::Symbol* pat = tryResolvePatternAmbientModule(nullptr, moduleReference, importAttributesType);
      pat != nullptr) {
    return pat;
  }
  if (errorNode == nullptr) {
    return nullptr;
  }

  if ((resolvedModule != nullptr && resolvedModule->isResolved() &&
       !resolutionExtensionIsTSOrJson(resolvedModule->extension) && resolutionDiagnostic == nullptr) ||
      resolutionDiagnostic ==
          &diagnostics::Could_not_find_a_declaration_file_for_module_0_1_implicitly_has_an_any_type) {
    if (isForAugmentation) {
      error(
          errorNode,
          diagnostics::
              Invalid_module_name_in_augmentation_Module_0_resolves_to_an_untyped_module_at_1_which_cannot_be_augmented,
          {std::string(moduleReference), resolvedModule->resolvedFileName.asString()});
    } else {
      errorOnImplicitAnyModule(noImplicitAny_ && moduleNotFoundError != nullptr, errorNode, mode, *resolvedModule,
                               moduleReference);
    }
    return nullptr;
  }

  if (moduleNotFoundError != nullptr) {
    if (resolvedModule != nullptr && resolvedModule->isResolved()) {
      if (auto* redirect = program_.getProjectReferenceFromSource(resolvedModule->resolvedPath);
          redirect != nullptr && !redirect->outputDts.empty()) {
        error(errorNode, diagnostics::Output_file_0_has_not_been_built_from_source_file_1,
              {redirect->outputDts.asString(), resolvedModule->resolvedFileName.asString()});
        return nullptr;
      }
    }
    if (resolutionDiagnostic != nullptr) {
      error(errorNode, *resolutionDiagnostic,
            {std::string(moduleReference), resolvedModule->resolvedFileName.asString()});
    } else {
      bool isExtensionlessRelative = tspath::pathIsRelative(moduleReference) && !tspath::hasExtension(moduleReference);
      bool resolutionIsNode16OrNext = moduleResolutionKind_ == core::ModuleResolutionKind::Node16 ||
                                      moduleResolutionKind_ == core::ModuleResolutionKind::NodeNext;
      if (!core::getResolveJsonModule(compilerOptions_) &&
          tspath::fileExtensionIs(moduleReference, tspath::extensionJson)) {
        error(errorNode,
              diagnostics::Cannot_find_module_0_Consider_using_resolveJsonModule_to_import_module_with_json_extension,
              {std::string(moduleReference)});
      } else if (mode == core::resolutionModeESM && resolutionIsNode16OrNext && isExtensionlessRelative) {
        std::string_view suggestedExt;
        if (!tspath::hasTrailingDirectorySeparator(moduleReference)) {
          tspath::RootedFilePath absoluteRef = importingSourceFile->fileName().directory().resolveFile(moduleReference);
          suggestedExt = getSuggestedImportExtension(absoluteRef);
        }
        if (!suggestedExt.empty()) {
          error(
              errorNode,
              diagnostics::
                  Relative_import_paths_need_explicit_file_extensions_in_ECMAScript_imports_when_moduleResolution_is_node16_or_nodenext_Did_you_mean_0,
              {std::string(moduleReference) + std::string(suggestedExt)});
        } else {
          error(
              errorNode,
              diagnostics::
                  Relative_import_paths_need_explicit_file_extensions_in_ECMAScript_imports_when_moduleResolution_is_node16_or_nodenext_Consider_adding_an_extension_to_the_import_path);
        }
      } else if (resolvedModule != nullptr && !resolvedModule->alternateResult.empty()) {
        ast::DiagnosticPtr errorInfo =
            createModuleNotFoundChain(*resolvedModule, errorNode, moduleReference, mode, moduleReference);
        addDiagnostic(newDiagnosticChainForNode(std::move(errorInfo), errorNode, *moduleNotFoundError,
                                                {std::string(moduleReference)}));
      } else {
        error(errorNode, *moduleNotFoundError, {std::string(moduleReference)});
      }
    }
  }
  return nullptr;
}

ast::Symbol* Checker::tryResolvePatternAmbientModule(ast::Symbol* resolvedSymbol, std::string_view moduleReference,
                                                     Type* importAttributesType) {
  if (isEmptyObjectType(importAttributesType) && resolvedSymbol != nullptr) {
    return resolvedSymbol;
  }
  if (!patternAmbientModules_.empty()) {
    std::vector<const ast::PatternAmbientModule*> candidates;
    for (const ast::PatternAmbientModule& mod : patternAmbientModules_) {
      Type* moduleAttributesType = getTypeOfModuleImportAttributes(mod.symbol);
      if (mod.pattern.matches(moduleReference) && isTypeAssignableTo(importAttributesType, moduleAttributesType)) {
        candidates.push_back(&mod);
      }
    }
    if (!candidates.empty()) {
      ast::Symbol* augmentation = ast::symbolTableGet(patternAmbientModuleAugmentations_, moduleReference);
      ast::Symbol* augmentationTarget = ast::symbolTableGet(patternAmbientModuleAugmentationTargets_, moduleReference);
      auto applyAugmentation = [&](ast::Symbol* sym) -> ast::Symbol* {
        ast::Symbol* merged = getMergedSymbol(sym);
        if (augmentation != nullptr && augmentationTarget == merged) {
          return getMergedSymbol(augmentation);
        }
        return merged;
      };
      if (candidates.size() == 1) {
        return applyAugmentation(candidates[0]->symbol);
      }
      std::vector<const ast::PatternAmbientModule*> bestTypeCandidates;
      for (size_t i = 0; i < candidates.size(); ++i) {
        Type* candidateType = getTypeOfModuleImportAttributes(candidates[i]->symbol);
        bool dominated = false;
        for (size_t j = 0; j < candidates.size(); ++j) {
          if (i == j) {
            continue;
          }
          Type* otherType = getTypeOfModuleImportAttributes(candidates[j]->symbol);
          if (isTypeStrictSubtypeOf(otherType, candidateType) && !isTypeIdenticalTo(otherType, candidateType)) {
            dominated = true;
            break;
          }
        }
        if (!dominated) {
          bestTypeCandidates.push_back(candidates[i]);
        }
      }
      if (bestTypeCandidates.size() == 1) {
        return applyAugmentation(bestTypeCandidates[0]->symbol);
      }
      std::vector<core::Pattern> patterns;
      patterns.reserve(bestTypeCandidates.size());
      for (const auto* cand : bestTypeCandidates) {
        patterns.push_back(cand->pattern);
      }
      core::Pattern best = core::findBestPatternMatch(patterns, moduleReference);
      for (const auto* cand : bestTypeCandidates) {
        if (cand->pattern.text == best.text && cand->pattern.starIndex == best.starIndex) {
          return applyAugmentation(cand->symbol);
        }
      }
    }
  }
  return resolvedSymbol;
}

std::string Checker::getSuggestedImportSource(std::string_view moduleReference, std::string_view tsExtension,
                                              core::ResolutionMode mode) {
  std::string withoutExt = tspath::removeExtension(moduleReference, tsExtension);
  if (core::isNonNodeESM(moduleKind_) || mode == core::ModuleKind::ESNext) {
    bool preferTs =
        tspath::isDeclarationFileName(moduleReference) && core::getAllowImportingTsExtensions(compilerOptions_);
    std::string_view ext;
    if (tsExtension == tspath::extensionMts || tsExtension == tspath::extensionDmts) {
      ext = preferTs ? ".mts" : ".mjs";
    } else if (tsExtension == tspath::extensionCts || tsExtension == tspath::extensionDcts) {
      ext = preferTs ? ".cts" : ".cjs";
    } else {
      ext = preferTs ? ".ts" : ".js";
    }
    return withoutExt + std::string(ext);
  }
  return withoutExt;
}

std::string_view Checker::getSuggestedImportExtension(const tspath::RootedFilePath& extensionlessImportPath) {
  if (program_.fileExists(extensionlessImportPath.appendSuffix(".mts"))) return ".mjs";
  if (program_.fileExists(extensionlessImportPath.appendSuffix(".ts"))) return ".js";
  if (program_.fileExists(extensionlessImportPath.appendSuffix(".cts"))) return ".cjs";
  if (program_.fileExists(extensionlessImportPath.appendSuffix(".mjs"))) return ".mjs";
  if (program_.fileExists(extensionlessImportPath.appendSuffix(".js"))) return ".js";
  if (program_.fileExists(extensionlessImportPath.appendSuffix(".cjs"))) return ".cjs";
  if (program_.fileExists(extensionlessImportPath.appendSuffix(".tsx"))) {
    return compilerOptions_.jsx == core::JsxEmit::Preserve ? ".jsx" : ".js";
  }
  if (program_.fileExists(extensionlessImportPath.appendSuffix(".jsx"))) return ".jsx";
  if (program_.fileExists(extensionlessImportPath.appendSuffix(".json"))) return ".json";
  return "";
}

void Checker::errorOnImplicitAnyModule(bool isError, ast::Node* errorNode, core::ResolutionMode mode,
                                       const module::ResolvedModule& resolvedModule, std::string_view moduleReference) {
  if (isSideEffectImport(errorNode)) {
    return;
  }
  ast::DiagnosticPtr errorInfo;
  if (!tspath::isExternalModuleNameRelative(moduleReference) && !resolvedModule.packageId.name.empty()) {
    errorInfo =
        createModuleNotFoundChain(resolvedModule, errorNode, moduleReference, mode, resolvedModule.packageId.name);
  }
  addErrorOrSuggestion(isError,
                       newDiagnosticChainForNode(
                           std::move(errorInfo), errorNode,
                           diagnostics::Could_not_find_a_declaration_file_for_module_0_1_implicitly_has_an_any_type,
                           {std::string(moduleReference), resolvedModule.resolvedFileName.asString()}));
}

ast::DiagnosticPtr Checker::createModuleNotFoundChain(const module::ResolvedModule& resolvedModule,
                                                      ast::Node* errorNode, std::string_view moduleReference,
                                                      core::ResolutionMode /*mode*/, std::string_view packageName) {
  if (!resolvedModule.alternateResult.empty()) {
    std::string pkg(packageName);
    if (resolvedModule.alternateResult.containsLowercaseDirectorySequence("/node_modules/@types/")) {
      pkg = "@types/" + module::mangleScopedPackageName(packageName);
    }
    return newDiagnosticForNode(
        errorNode,
        diagnostics::
            There_are_types_at_0_but_this_result_could_not_be_resolved_when_respecting_package_json_exports_The_1_library_may_need_to_update_its_package_json_or_typings,
        {resolvedModule.alternateResult.asString(), std::move(pkg)});
  }
  const auto& packagesMap = program_.getPackagesMap();
  std::string mangled = module::mangleScopedPackageName(packageName);
  std::string typesPkg = "@types/" + mangled;
  if (packagesMap.contains(typesPkg)) {
    return newDiagnosticForNode(
        errorNode,
        diagnostics::
            If_the_0_package_actually_exposes_this_module_consider_sending_a_pull_request_to_amend_https_Colon_Slash_Slashgithub_com_SlashDefinitelyTyped_SlashDefinitelyTyped_Slashtree_Slashmaster_Slashtypes_Slash_1,
        {std::string(packageName), mangled});
  }
  if (auto it = packagesMap.find(std::string(packageName)); it != packagesMap.end() && it->second) {
    return newDiagnosticForNode(
        errorNode,
        diagnostics::
            If_the_0_package_actually_exposes_this_module_try_adding_a_new_declaration_d_ts_file_containing_declare_module_1,
        {std::string(packageName), std::string(moduleReference)});
  }
  return newDiagnosticForNode(
      errorNode,
      diagnostics::
          Try_npm_i_save_dev_types_Slash_1_if_it_exists_or_add_a_new_declaration_d_ts_file_containing_declare_module_0,
      {std::string(moduleReference), mangled});
}

ast::DiagnosticPtr Checker::createModeMismatchDetails(ast::SourceFile* sourceFile, ast::Node* errorNode) {
  std::string_view ext = sourceFile->fileName().extension();
  std::string_view targetExt =
      ext == tspath::extensionTs ? tspath::extensionMts : (ext == tspath::extensionJs ? tspath::extensionMjs : "");
  const ast::SourceFileMetaData& meta = program_.getSourceFileMetaData(sourceFile->parseOptions.pathKey);
  if (!meta.packageJsonDirectory.empty() && meta.packageJsonType.empty()) {
    std::string pkgJson = meta.packageJsonDirectory.resolveFile("package.json").asString();
    if (!targetExt.empty()) {
      return newDiagnosticForNode(
          errorNode,
          diagnostics::
              To_convert_this_file_to_an_ECMAScript_module_change_its_file_extension_to_0_or_add_the_field_type_Colon_module_to_1,
          {std::string(targetExt), std::move(pkgJson)});
    }
    return newDiagnosticForNode(
        errorNode, diagnostics::To_convert_this_file_to_an_ECMAScript_module_add_the_field_type_Colon_module_to_0,
        {std::move(pkgJson)});
  }
  if (!targetExt.empty()) {
    return newDiagnosticForNode(
        errorNode,
        diagnostics::
            To_convert_this_file_to_an_ECMAScript_module_change_its_file_extension_to_0_or_create_a_local_package_json_file_with_type_Colon_module,
        {std::string(targetExt)});
  }
  return newDiagnosticForNode(
      errorNode,
      diagnostics::
          To_convert_this_file_to_an_ECMAScript_module_create_a_local_package_json_file_with_type_Colon_module);
}

ast::Symbol* Checker::tryFindAmbientModule(std::string_view moduleName, bool withAugmentations) {
  if (tspath::isExternalModuleNameRelative(moduleName)) {
    return nullptr;
  }
  std::string quoted;
  quoted.reserve(moduleName.size() + 2);
  quoted.push_back('"');
  quoted.append(moduleName);
  quoted.push_back('"');
  ast::Symbol* symbol = getSymbol(globals_, quoted, ast::SymbolFlags::ValueModule);
  return withAugmentations ? getMergedSymbol(symbol) : symbol;
}

ast::Symbol* Checker::resolveExternalModuleSymbol(ast::Symbol* moduleSymbol, bool dontResolveAlias) {
  if (moduleSymbol != nullptr) {
    ast::Symbol* exportEquals = resolveSymbolEx(
        ast::symbolTableGet(moduleSymbol->exports(), ast::internalSymbolNameExportEquals), dontResolveAlias);
    if (exportEquals != nullptr) {
      return getMergedSymbol(exportEquals);
    }
  }
  return moduleSymbol;
}

ast::Symbol* Checker::resolveESModuleSymbol(ast::Symbol* moduleSymbol, ast::Node* node, ast::Node* moduleSpecifier,
                                            bool dontRecursivelyResolve) {
  ast::Symbol* symbol = resolveExternalModuleSymbol(moduleSymbol, true /*dontResolveAlias*/);
  if (dontRecursivelyResolve) {
    return symbol;
  }
  if (ast::isNonLocalAlias(symbol, ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace)) {
    symbol = getMergedSymbol(resolveIndirectionAlias(getSymbolOfDeclaration(node), symbol));
  }
  if (symbol != nullptr && moduleSpecifier != nullptr && moduleSpecifier->parent != nullptr) {
    ast::Node* referenceParent = moduleSpecifier->parent;
    ast::Node* namespaceImport =
        ast::isImportDeclaration(referenceParent) ? ast::getNamespaceDeclarationNode(referenceParent) : nullptr;
    if (namespaceImport != nullptr || ast::isImportCall(referenceParent)) {
      ast::Node* reference = ast::isImportCall(referenceParent)
                                 ? referenceParent->arguments()[0]
                                 : referenceParent->asImportDeclaration()->moduleSpecifier;
      Type* typ = getTypeOfSymbol(symbol);
      Type* defaultOnlyType = getTypeWithSyntheticDefaultOnly(typ, symbol, moduleSymbol, reference,
                                                              getImportAttributesTypeForModuleSpecifier(reference));
      if (defaultOnlyType != nullptr) {
        return cloneTypeAsModuleType(symbol, defaultOnlyType, referenceParent);
      }
      ast::Node* targetFile = nullptr;
      for (ast::Node* d : moduleSymbol->declarations()) {
        if (ast::isSourceFile(d)) {
          targetFile = d;
          break;
        }
      }
      core::ResolutionMode usageMode = getEmitSyntaxForModuleSpecifierExpression(reference);
      ast::Symbol* exportModuleDotExportsSymbol = nullptr;
      if (namespaceImport != nullptr && targetFile != nullptr && core::ModuleKind::Node20 <= moduleKind_ &&
          moduleKind_ <= core::ModuleKind::NodeNext && usageMode == core::ModuleKind::CommonJS &&
          program_.getImpliedNodeFormatForEmit(targetFile->asSourceFile()) == core::ModuleKind::ESNext) {
        exportModuleDotExportsSymbol =
            getExportOfModule(symbol, ast::internalSymbolNameModuleExports, namespaceImport, true /*dontResolveAlias*/);
      }
      if (exportModuleDotExportsSymbol != nullptr) {
        if (hasSignatures(typ)) {
          return cloneTypeAsModuleType(exportModuleDotExportsSymbol, typ, referenceParent);
        }
        return exportModuleDotExportsSymbol;
      }
      bool isEsmCjsRef = targetFile != nullptr && usageMode == core::ModuleKind::ESNext &&
                         program_.getImpliedNodeFormatForEmit(targetFile->asSourceFile()) == core::ModuleKind::CommonJS;
      if (hasSignatures(typ) ||
          getPropertyOfTypeEx(typ, ast::internalSymbolNameDefault, true /*skipObjectFunctionPropertyAugment*/,
                              false /*includeTypeOnlyMembers*/) != nullptr ||
          isEsmCjsRef) {
        Type* moduleType = nullptr;
        if (core::hasFlag(typ->flags, TypeFlags::StructuredType)) {
          moduleType = getTypeWithSyntheticDefaultImportType(typ, symbol, moduleSymbol, reference);
        } else {
          moduleType = createDefaultPropertyWrapperForModule(symbol, symbol->parent(), nullptr);
        }
        return cloneTypeAsModuleType(symbol, moduleType, referenceParent);
      }
    }
  }
  return symbol;
}

bool Checker::hasSignatures(Type* t) {
  return !getSignaturesOfStructuredType(t, SignatureKind::Call).empty() ||
         !getSignaturesOfStructuredType(t, SignatureKind::Construct).empty();
}

Type* Checker::getTypeWithSyntheticDefaultOnly(Type* t, ast::Symbol* symbol, ast::Symbol* originalSymbol,
                                               ast::Node* moduleSpecifier, Type* importAttributesType) {
  bool hasDefaultOnly = isOnlyImportableAsDefault(moduleSpecifier, nullptr, importAttributesType);
  if (hasDefaultOnly && t != nullptr && !isErrorType(t)) {
    CachedTypeKey key{CachedTypeKind::DefaultOnlyType, t->id};
    if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
      return found;
    }
    Type* result = createDefaultPropertyWrapperForModule(symbol, originalSymbol, nullptr);
    return cacheResult(interns_->cachedTypes_, key, result);
  }
  return nullptr;
}

Type* Checker::getTypeWithSyntheticDefaultImportType(Type* t, ast::Symbol* symbol, ast::Symbol* originalSymbol,
                                                     ast::Node* moduleSpecifier) {
  if (t != nullptr && !isErrorType(t)) {
    CachedTypeKey key{CachedTypeKind::SyntheticType, t->id};
    if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
      return found;
    }
    ast::Node* file = nullptr;
    for (ast::Node* d : originalSymbol->declarations()) {
      if (ast::isSourceFile(d)) {
        file = d;
        break;
      }
    }
    bool hasSyntheticDefault =
        canHaveSyntheticDefault(file, originalSymbol, false /*dontResolveAlias*/, moduleSpecifier);
    Type* syntheticType = t;
    if (hasSyntheticDefault) {
      ast::Symbol* anonymousSymbol = newSymbol(ast::SymbolFlags::TypeLiteral, ast::internalSymbolNameType);
      anonymousSymbol->setDeclarations(arena_, originalSymbol->declarations());
      Type* defaultContainingObject = createDefaultPropertyWrapperForModule(symbol, originalSymbol, anonymousSymbol);
      valueSymbolLinks_.get(anonymousSymbol)->resolvedType = defaultContainingObject;
      if (isValidSpreadType(t)) {
        // Not part of the literal being checked, if any.
        ScopedSpreadOrder noNumbering(*this, nullptr);
        syntheticType =
            getSpreadType(t, defaultContainingObject, anonymousSymbol, ObjectFlags::None, false /*readonly*/);
      } else {
        syntheticType = defaultContainingObject;
      }
    }
    return cacheResult(interns_->cachedTypes_, key, syntheticType);
  }
  return t;
}

bool Checker::isCommonJSRequire(ast::Node* node) {
  if (!ast::isRequireCall(node, true /*requireStringLiteralLikeArgument*/)) {
    return false;
  }
  TSPP_ASSERT(ast::isIdentifier(node->expression()), "Expected identifier for require call");
  ast::Symbol* resolvedRequire = resolveName(node->expression(), node->expression()->text(), ast::SymbolFlags::Value,
                                             nullptr, true /*isUse*/, false /*excludeGlobals*/);
  if (resolvedRequire == requireSymbol_) {
    return true;
  }
  if (resolvedRequire == nullptr || core::hasFlag(resolvedRequire->flags(), ast::SymbolFlags::Alias)) {
    return false;
  }
  ast::Kind targetKind = ast::Kind::Unknown;
  if (core::hasFlag(resolvedRequire->flags(), ast::SymbolFlags::Function)) {
    targetKind = ast::Kind::FunctionDeclaration;
  } else if (core::hasFlag(resolvedRequire->flags(), ast::SymbolFlags::Variable)) {
    targetKind = ast::Kind::VariableDeclaration;
  }
  if (targetKind != ast::Kind::Unknown) {
    ast::Node* decl = ast::getDeclarationOfKind(resolvedRequire, targetKind);
    return decl != nullptr && core::hasFlag(decl->flags, ast::NodeFlags::Ambient);
  }
  return false;
}

Type* Checker::createDefaultPropertyWrapperForModule(ast::Symbol* symbol, ast::Symbol* originalSymbol,
                                                     ast::Symbol* anonymousSymbol) {
  ast::SymbolTable* memberTable = ast::newSymbolTable(arena_);
  ast::Symbol* newSym = newSymbol(ast::SymbolFlags::Alias, ast::internalSymbolNameDefault);
  newSym->setParent(originalSymbol);
  ValueSymbolLinks* vLinks = valueSymbolLinks_.get(newSym);
  vLinks->setExtraField(arena_, &ValueSymbolExtra::nameType, getStringLiteralType("default"));
  aliasSymbolLinks_.get(newSym)->aliasTarget = resolveSymbol(symbol);
  memberTable->set(arena_, ast::internalSymbolNameDefault, newSym);
  if (anonymousSymbol == nullptr && originalSymbol != nullptr) {
    anonymousSymbol = newSymbol(ast::SymbolFlags::ObjectLiteral, ast::internalSymbolNameObject);
    anonymousSymbol->setDeclarations(arena_, originalSymbol->declarations());
  }
  return newAnonymousType(anonymousSymbol, memberTable, {}, {}, {});
}

ast::Symbol* Checker::cloneTypeAsModuleType(ast::Symbol* symbol, Type* moduleType, ast::Node* referenceParent) {
  ast::Symbol* result = newSymbol(symbol->flags(), symbol->name());
  result->setDeclarations(arena_, symbol->declarations());
  result->setValueDeclaration(symbol->valueDeclaration());
  if (symbol->members() != nullptr) {
    result->setMembers(symbol->members()->clone(arena_), arena_);
  }
  if (symbol->exports() != nullptr) {
    result->setExports(symbol->exports()->clone(arena_), arena_);
  }
  result->setParent(symbol->parent());
  ExportTypeLinks* links = exportTypeLinks_.get(result);
  links->target = symbol;
  links->originatingImport = referenceParent;
  StructuredType* resolvedModuleType = resolveStructuredTypeMembers(moduleType);
  valueSymbolLinks_.get(result)->resolvedType = newAnonymousType(result, structuredGetMembers(resolvedModuleType), {},
                                                                 {}, structuredIndexInfos(resolvedModuleType));
  return result;
}

ast::Symbol* Checker::getTargetOfAliasDeclaration(ast::Node* node, bool dontRecursivelyResolve) {
  if (node == nullptr) {
    return nullptr;
  }
  switch (node->kind) {
    case ast::Kind::ImportEqualsDeclaration:
    case ast::Kind::VariableDeclaration:
      return getTargetOfImportEqualsDeclaration(node);
    case ast::Kind::ImportClause:
      return getTargetOfImportClause(node);
    case ast::Kind::NamespaceImport:
      return getTargetOfNamespaceImport(node, dontRecursivelyResolve);
    case ast::Kind::NamespaceExport:
      return getTargetOfNamespaceExport(node, dontRecursivelyResolve);
    case ast::Kind::ImportSpecifier:
    case ast::Kind::BindingElement:
      return getTargetOfImportSpecifier(node);
    case ast::Kind::ExportSpecifier:
      return getTargetOfExportSpecifier(node,
                                        ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace,
                                        true /*dontRecursivelyResolve*/);
    case ast::Kind::ExportAssignment:
      return getTargetOfExportAssignment(node);
    case ast::Kind::BinaryExpression:
      return getTargetOfBinaryExpression(node);
    case ast::Kind::NamespaceExportDeclaration:
      return getTargetOfNamespaceExportDeclaration(node);
    case ast::Kind::ShorthandPropertyAssignment:
      return resolveEntityName(node->asShorthandPropertyAssignment()->name(),
                               ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace,
                               true /*ignoreErrors*/, true /*dontRecursivelyResolve*/, nullptr /*location*/);
    case ast::Kind::PropertyAssignment:
      return getTargetOfAliasLikeExpression(node->initializer());
    case ast::Kind::ElementAccessExpression:
    case ast::Kind::PropertyAccessExpression:
      return getTargetOfAccessExpression(node);
    default:
      core::fatal("Unhandled case in getTargetOfAliasDeclaration");
  }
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
      markSymbolOfAliasDeclarationIfTypeOnly(getAliasDeclarationFromName(name), nullptr);
    }
    while (!core::hasFlag(symbol->flags(), meaning) && !dontResolveAlias &&
           core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
      symbol = resolveAlias(symbol);
    }
  }
  return symbol;
}

ast::Symbol* Checker::resolveQualifiedName(ast::Node* name, ast::Node* left, ast::Node* right, ast::SymbolFlags meaning,
                                           bool ignoreErrors, ast::Node* location) {
  ast::Symbol* ns =
      resolveEntityName(left, ast::SymbolFlags::Namespace, ignoreErrors, false /*dontResolveAlias*/, location);
  if (ns == nullptr || ast::nodeIsMissing(right)) {
    return nullptr;
  }
  if (ns == unknownSymbol_) {
    return ns;
  }
  if (ns->valueDeclaration() != nullptr && ast::isInJSFile(ns->valueDeclaration()) &&
      moduleResolutionKind_ != core::ModuleResolutionKind::Bundler &&
      ast::isVariableDeclaration(ns->valueDeclaration()) && ns->valueDeclaration()->initializer() != nullptr &&
      isCommonJSRequire(ns->valueDeclaration()->initializer())) {
    ast::Node* moduleName = ns->valueDeclaration()->initializer()->asCallExpression()->arguments->nodes[0];
    ast::Symbol* moduleSym = resolveExternalModuleName(moduleName, moduleName, false /*ignoreErrors*/, nullptr);
    if (moduleSym != nullptr) {
      ast::Symbol* resolvedModuleSymbol = resolveExternalModuleSymbol(moduleSym, false /*dontResolveAlias*/);
      if (resolvedModuleSymbol != nullptr) {
        ns = resolvedModuleSymbol;
      }
    }
  }
  std::string_view text = right->text();
  ast::Symbol* symbol = getMergedSymbol(getSymbol(getExportsOfSymbol(ns), text, meaning));
  if (symbol == nullptr && core::hasFlag(ns->flags(), ast::SymbolFlags::Alias)) {
    symbol = getMergedSymbol(getSymbol(getExportsOfSymbol(resolveAlias(ns)), text, meaning));
  }
  if (symbol == nullptr && !ignoreErrors) {
    std::string namespaceName = getFullyQualifiedName(ns, nullptr /*containingLocation*/);
    std::string declarationName = scanner::declarationNameToString(right);
    if (ast::Symbol* suggestion = getSuggestedSymbolForNonexistentModule(right, ns); suggestion != nullptr) {
      error(right, diagnostics::X_0_has_no_exported_member_named_1_Did_you_mean_2,
            {namespaceName, declarationName, symbolToString(suggestion)});
      return nullptr;
    }
    ast::Node* containingQualifiedName = ast::isQualifiedName(name) ? getContainingQualifiedNameNode(name) : nullptr;
    bool canSuggestTypeof =
        globalObjectType_ != nullptr && core::hasFlag(meaning, ast::SymbolFlags::Type) &&
        containingQualifiedName != nullptr &&
        (containingQualifiedName->parent == nullptr || !ast::isTypeOfExpression(containingQualifiedName->parent)) &&
        tryGetQualifiedNameAsValue(containingQualifiedName) != nullptr;
    if (canSuggestTypeof) {
      error(containingQualifiedName,
            diagnostics::X_0_refers_to_a_value_but_is_being_used_as_a_type_here_Did_you_mean_typeof_0,
            {entityNameToString(containingQualifiedName)});
      return nullptr;
    }
    if (core::hasFlag(meaning, ast::SymbolFlags::Namespace) && name->parent != nullptr &&
        ast::isQualifiedName(name->parent)) {
      ast::Symbol* exportedTypeSymbol =
          getMergedSymbol(getSymbol(getExportsOfSymbol(ns), text, ast::SymbolFlags::Type));
      if (exportedTypeSymbol != nullptr) {
        auto* qualified = name->parent->asQualifiedName();
        error(
            qualified->right,
            diagnostics::
                Cannot_access_0_1_because_0_is_a_type_but_not_a_namespace_Did_you_mean_to_retrieve_the_type_of_the_property_1_in_0_with_0_1,
            {symbolToString(exportedTypeSymbol), std::string(qualified->right->text())});
        return nullptr;
      }
    }
    error(right, diagnostics::Namespace_0_has_no_exported_member_1, {namespaceName, declarationName});
  }
  return symbol;
}

ast::Symbol* Checker::tryGetQualifiedNameAsValue(ast::Node* node) {
  ast::Node* id = ast::getFirstIdentifier(node);
  ast::Symbol* symbol =
      resolveName(id, id->text(), ast::SymbolFlags::Value, nullptr, true /*isUse*/, false /*excludeGlobals*/);
  if (symbol == nullptr) {
    return nullptr;
  }
  ast::Node* n = id;
  while (n->parent != nullptr && ast::isQualifiedName(n->parent)) {
    Type* t = getTypeOfSymbol(symbol);
    symbol = getPropertyOfType(t, n->parent->asQualifiedName()->right->text());
    if (symbol == nullptr) {
      return nullptr;
    }
    n = n->parent;
  }
  return symbol;
}

ast::Symbol* Checker::getSuggestedSymbolForNonexistentModule(ast::Node* name, ast::Symbol* targetModule) {
  ast::SymbolTable* exports = getExportsOfModule(targetModule);
  if (exports == nullptr || exports->size() == 0) {
    return nullptr;
  }
  std::vector<ast::Symbol*> vals;
  vals.reserve(exports->size());
  for (size_t i = 0; i < exports->size(); ++i) {
    vals.push_back(exports->symbolAt(i));
  }
  return getSpellingSuggestionForName(name->text(), vals, ast::SymbolFlags::ModuleMember);
}

std::string Checker::getFullyQualifiedName(ast::Symbol* symbol, ast::Node* containingLocation) {
  if (symbol->parent() != nullptr) {
    return getFullyQualifiedName(symbol->parent(), containingLocation) + "." + symbolToString(symbol);
  }
  return symbolToStringEx(symbol, containingLocation, ast::SymbolFlags::All,
                          SymbolFormatFlags::DoNotIncludeSymbolChain | SymbolFormatFlags::AllowAnyNodeKind);
}

ast::Symbol* Checker::resolveAlias(ast::Symbol* symbol) {
  TSPP_ASSERT(core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias), "Should only get alias here");
  if (activeTask_ != nullptr) {
    if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
      if (uint32_t id = activeTask_->read(store_->aliasTargets(), sk.file, sk.key); id != 0) {
        return storeDecodeSymbol(id);
      }
      if (const AliasSymbolLinks* existing = aliasSymbolLinks_.tryGet(symbol);
          existing != nullptr && existing->aliasTarget != nullptr) {
        recordLinkedResult(store_->aliasTargets(), sk.file, sk.key, storeEncodeSymbol(existing->aliasTarget));
        return existing->aliasTarget;
      }
      TSPP_CENSUS_SYMBOL_MISS(AliasTarget, symbol);
      if (!pushTypeResolution(symbol, TypeSystemPropertyName::AliasTarget)) {
        return unknownSymbol_;
      }
      store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
      ast::Node* node = getDeclarationOfAliasSymbol(symbol);
      TSPP_ASSERT(node != nullptr, "Unexpected nil in resolveAlias");
      ast::Symbol* target = getTargetOfAliasDeclaration(node, false /*dontRecursivelyResolve*/);
      if (ast::isNonLocalAlias(target,
                               ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace)) {
        target = resolveIndirectionAlias(symbol, target);
      }
      ast::Symbol* resolved = target != nullptr ? target : unknownSymbol_;
      if (!popTypeResolution()) {
        error(node, diagnostics::Circular_definition_of_import_alias_0, {symbolToString(symbol)});
        resolved = unknownSymbol_;
      }
      if (uint32_t id = activeTask_->read(store_->aliasTargets(), sk.file, sk.key); id != 0) {
        return storeDecodeSymbol(id);
      }
      activeTask_->writeWithPayloads(store_->aliasTargets(), sk.file, sk.key, storeEncodeSymbol(resolved),
                                     frame.peek());
      frame.commitAndDrop();
      return resolved;
    }
  } else if (hasCommittedToStore_) [[unlikely]] {
    if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
      if (uint32_t id = store::cellValue(store_->aliasTargets().load(sk.key)); id != 0) {
        return storeDecodeSymbol(id);
      }
    }
  }
  AliasSymbolLinks* links = aliasSymbolLinks_.get(symbol);
  if (links->aliasTarget == nullptr) {
    TSPP_CENSUS_SYMBOL_MISS(AliasTarget, symbol);
    if (!pushTypeResolution(symbol, TypeSystemPropertyName::AliasTarget)) {
      return unknownSymbol_;
    }
    ast::Node* node = getDeclarationOfAliasSymbol(symbol);
    TSPP_ASSERT(node != nullptr, "Unexpected nil in resolveAlias");
    ast::Symbol* target = getTargetOfAliasDeclaration(node, false /*dontRecursivelyResolve*/);
    if (ast::isNonLocalAlias(target, ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace)) {
      target = resolveIndirectionAlias(symbol, target);
    }
    links->aliasTarget = target != nullptr ? target : unknownSymbol_;
    if (!popTypeResolution()) {
      error(node, diagnostics::Circular_definition_of_import_alias_0, {symbolToString(symbol)});
      links->aliasTarget = unknownSymbol_;
    }
  }
  return links->aliasTarget;
}

ast::Symbol* Checker::resolveIndirectionAlias(ast::Symbol* source, ast::Symbol* target) {
  ast::Symbol* result = getMergedSymbol(resolveAlias(target));
  if (const AliasSymbolLinks* targetLinks = aliasSymbolLinks_.tryGet(target)) {
    if (ast::Node* declaration = loadField(targetLinks->typeOnlyDeclaration)) {
      publishOnce(aliasSymbolLinks_.get(source)->typeOnlyDeclaration, declaration);
    }
  }
  return result;
}

ast::Symbol* Checker::tryResolveAlias(ast::Symbol* symbol) {
  if (tryGetCachedAliasTarget(symbol) != nullptr ||
      findResolutionCycleStartIndex(symbol, TypeSystemPropertyName::AliasTarget) < 0) {
    return resolveAlias(symbol);
  }
  return nullptr;
}

ast::Symbol* Checker::resolveAliasWithDeprecationCheck(ast::Symbol* symbol, ast::Node* location) {
  if (!core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias) || isDeprecatedSymbol(symbol) ||
      getDeclarationOfAliasSymbol(symbol) == nullptr) {
    return symbol;
  }
  ast::Symbol* targetSymbol = resolveAlias(symbol);
  if (targetSymbol == unknownSymbol_) {
    return targetSymbol;
  }
  while (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
    ast::Symbol* target = getImmediateAliasedSymbol(symbol);
    if (target == nullptr || target == targetSymbol) {
      break;
    }
    if (!target->declarations().empty()) {
      if (isDeprecatedSymbol(target)) {
        addDeprecatedSuggestion(location, target->declarations(), target->name());
        break;
      }
      if (symbol == targetSymbol) {
        break;
      }
      symbol = target;
    }
  }
  return targetSymbol;
}

ast::SymbolFlags Checker::getSymbolFlags(ast::Symbol* symbol) {
  return getSymbolFlagsEx(symbol, false /*excludeTypeOnlyMeanings*/, false /*excludeLocalMeanings*/);
}

ast::SymbolFlags Checker::getSymbolFlagsEx(ast::Symbol* symbol, bool excludeTypeOnlyMeanings,
                                           bool excludeLocalMeanings) {
  ankerl::unordered_dense::set<ast::Symbol*> seenSymbols;
  ast::SymbolFlags flags = excludeLocalMeanings ? ast::SymbolFlags::None : symbol->flags();
  while (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
    if (excludeTypeOnlyMeanings && getTypeOnlyAliasDeclaration(symbol) != nullptr) {
      break;
    }
    ast::Symbol* target = getExportSymbolOfValueSymbolIfExported(resolveAlias(symbol));
    if (target == unknownSymbol_) {
      return ast::SymbolFlags::All;
    }
    if (core::hasFlag(target->flags(), ast::SymbolFlags::Alias)) {
      if (target == symbol || seenSymbols.contains(target)) {
        break;
      }
      if (seenSymbols.empty()) {
        seenSymbols.insert(symbol);
      }
      seenSymbols.insert(target);
    }
    flags |= target->flags();
    symbol = target;
  }
  return flags;
}

ast::Node* Checker::getDeclarationOfAliasSymbol(ast::Symbol* symbol) {
  auto decls = symbol->declarations();
  for (size_t i = decls.size(); i > 0; --i) {
    if (ast::isAliasSymbolDeclaration(decls[i - 1])) {
      return decls[i - 1];
    }
  }
  return nullptr;
}

Type* Checker::getTypeOfEnumMember(ast::Symbol* symbol) {
  return cachedValueSymbolType(symbol, [&] { return getDeclaredTypeOfEnumMember(symbol); });
}

Type* Checker::getTypeOfAccessors(ast::Symbol* symbol) {
  auto compute = [&]() -> Type* {
    ast::Node* getter = ast::getDeclarationOfKind(symbol, ast::Kind::GetAccessor);
    ast::Node* setter = ast::getDeclarationOfKind(symbol, ast::Kind::SetAccessor);
    ast::Node* accessor = nullptr;
    for (ast::Node* d : symbol->declarations()) {
      if (ast::isAutoAccessorPropertyDeclaration(d)) {
        accessor = d;
        break;
      }
    }
    // We try to resolve a getter type annotation, a setter type annotation, or a getter function
    // body return type inference, in that order.
    Type* t = getAnnotatedAccessorType(getter);
    if (t == nullptr) {
      t = getAnnotatedAccessorType(setter);
    }
    if (t == nullptr) {
      t = getAnnotatedAccessorType(accessor);
    }
    if (t == nullptr && getter != nullptr) {
      if (getter->body() != nullptr) {
        t = getReturnTypeFromBody(getter, CheckMode::Normal);
      }
    }
    if (t == nullptr && accessor != nullptr) {
      t = getWidenedTypeForVariableLikeDeclaration(accessor, true /*reportErrors*/);
    }
    if (t == nullptr) {
      if (setter != nullptr && !isPrivateWithinAmbient(setter)) {
        errorOrSuggestion(
            noImplicitAny_, setter,
            diagnostics::Property_0_implicitly_has_type_any_because_its_set_accessor_lacks_a_parameter_type_annotation,
            {symbolToString(symbol)});
      } else if (getter != nullptr && !isPrivateWithinAmbient(getter)) {
        errorOrSuggestion(
            noImplicitAny_, getter,
            diagnostics::Property_0_implicitly_has_type_any_because_its_get_accessor_lacks_a_return_type_annotation,
            {symbolToString(symbol)});
      } else if (accessor != nullptr && !isPrivateWithinAmbient(accessor)) {
        errorOrSuggestion(noImplicitAny_, accessor, diagnostics::Member_0_implicitly_has_an_1_type,
                          {symbolToString(symbol), "any"});
      }
      t = anyType_;
    }
    if (!popTypeResolution()) {
      if (getAnnotatedAccessorTypeNode(getter) != nullptr) {
        error(getter, diagnostics::X_0_is_referenced_directly_or_indirectly_in_its_own_type_annotation,
              {symbolToString(symbol)});
      } else if (getAnnotatedAccessorTypeNode(setter) != nullptr) {
        error(setter, diagnostics::X_0_is_referenced_directly_or_indirectly_in_its_own_type_annotation,
              {symbolToString(symbol)});
      } else if (getAnnotatedAccessorTypeNode(accessor) != nullptr) {
        // Go reports this on the setter, which is nil here.
        error(setter, diagnostics::X_0_is_referenced_directly_or_indirectly_in_its_own_type_annotation,
              {symbolToString(symbol)});
      } else if (getter != nullptr && noImplicitAny_) {
        error(
            getter,
            diagnostics::
                X_0_implicitly_has_return_type_any_because_it_does_not_have_a_return_type_annotation_and_is_referenced_directly_or_indirectly_in_one_of_its_return_expressions,
            {symbolToString(symbol)});
      }
      t = anyType_;
    }
    return t;
  };
  if (!isStoreValueSymbolTypeBypassed(symbol)) {
    if (activeTask_ != nullptr) {
      if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
        if (uint32_t id = activeTask_->read(store_->valueSymbolTypes(), sk.file, sk.key); id != 0) {
          return storeTypeById(id);
        }
        if (const ValueSymbolLinks* existing = valueSymbolLinks_.tryGet(symbol); existing != nullptr) {
          if (Type* published = loadField(existing->resolvedType); published != nullptr) {
            recordLinkedResult(store_->valueSymbolTypes(), sk.file, sk.key, published->id);
            return published;
          }
        }
        if (!pushTypeResolution(symbol, TypeSystemPropertyName::Type)) {
          return errorType_;
        }
        store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
        Type* t = compute();
        if (uint32_t id = activeTask_->read(store_->valueSymbolTypes(), sk.file, sk.key); id != 0) {
          return storeTypeById(id);
        }
        TSPP_CENSUS_SYMBOL_MISS(ValueSymbol, symbol);
        activeTask_->writeWithPayloads(store_->valueSymbolTypes(), sk.file, sk.key, t->id, frame.peek());
        frame.commitAndDrop();
        return t;
      }
    } else if (hasCommittedToStore_) [[unlikely]] {
      if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
        if (uint32_t id = store::cellValue(store_->valueSymbolTypes().load(sk.key)); id != 0) {
          return storeTypeById(id);
        }
      }
    }
  }
  ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
  if (links->resolvedType == nullptr) {
    if (!pushTypeResolution(symbol, TypeSystemPropertyName::Type)) {
      return errorType_;
    }
    Type* t = compute();
    if (links->resolvedType == nullptr) {
      TSPP_CENSUS_SYMBOL_MISS(ValueSymbol, symbol);
      links->resolvedType = t;
    }
  }
  return links->resolvedType;
}

Type* Checker::getWriteTypeOfAccessors(ast::Symbol* symbol) {
  ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
  if (links->getWriteType() == nullptr) {
    if (!pushTypeResolution(symbol, TypeSystemPropertyName::WriteType)) {
      return errorType_;
    }
    ast::Node* setter = ast::getDeclarationOfKind(symbol, ast::Kind::SetAccessor);
    if (setter == nullptr) {
      ast::Node* propDeclaration = ast::getDeclarationOfKind(symbol, ast::Kind::PropertyDeclaration);
      if (propDeclaration != nullptr && ast::isAutoAccessorPropertyDeclaration(propDeclaration)) {
        setter = propDeclaration;
      }
    }
    Type* writeType = getAnnotatedAccessorType(setter);
    if (!popTypeResolution()) {
      if (getAnnotatedAccessorTypeNode(setter) != nullptr) {
        error(setter, diagnostics::X_0_is_referenced_directly_or_indirectly_in_its_own_type_annotation,
              {symbolToString(symbol)});
      }
      writeType = anyType_;
    }
    // Absent an explicit setter type annotation we use the read type of the accessor.
    if (links->getWriteType() == nullptr) {
      if (writeType == nullptr) {
        writeType = sharesClaims() ? getTypeOfSymbol(symbol) : getTypeOfAccessors(symbol);
      }
      setValueSymbolWriteType(arena_, links, writeType);
    }
  }
  return links->getWriteType();
}

Type* Checker::getTypeOfAlias(ast::Symbol* symbol) {
  if (!isStoreValueSymbolTypeBypassed(symbol)) {
    if (activeTask_ != nullptr) {
      if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
        if (uint32_t id = activeTask_->read(store_->valueSymbolTypes(), sk.file, sk.key); id != 0) {
          return storeTypeById(id);
        }
        if (const ValueSymbolLinks* existing = valueSymbolLinks_.tryGet(symbol); existing != nullptr) {
          if (Type* published = loadField(existing->resolvedType); published != nullptr) {
            recordLinkedResult(store_->valueSymbolTypes(), sk.file, sk.key, published->id);
            return published;
          }
        }
        if (!pushTypeResolution(symbol, TypeSystemPropertyName::Type)) {
          return errorType_;
        }
        store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
        ast::Symbol* targetSymbol = resolveAlias(symbol);
        ast::Symbol* exportSymbol =
            getTargetOfAliasDeclaration(getDeclarationOfAliasSymbol(symbol), false /*dontRecursivelyResolve*/);
        Type* t = nullptr;
        if (uint32_t id = activeTask_->read(store_->valueSymbolTypes(), sk.file, sk.key); id != 0) {
          t = storeTypeById(id);
        } else if (core::hasFlag(getSymbolFlags(targetSymbol), ast::SymbolFlags::Value)) {
          t = getTypeOfSymbol(targetSymbol);
        } else {
          t = errorType_;
        }
        if (!popTypeResolution()) {
          reportCircularityError(exportSymbol != nullptr ? exportSymbol : symbol);
          if (t == nullptr) {
            t = errorType_;
          }
        }
        if (uint32_t id = activeTask_->read(store_->valueSymbolTypes(), sk.file, sk.key); id != 0) {
          return storeTypeById(id);
        }
        activeTask_->writeWithPayloads(store_->valueSymbolTypes(), sk.file, sk.key, t->id, frame.peek());
        frame.commitAndDrop();
        return t;
      }
    } else if (hasCommittedToStore_) [[unlikely]] {
      if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
        if (uint32_t id = store::cellValue(store_->valueSymbolTypes().load(sk.key)); id != 0) {
          return storeTypeById(id);
        }
      }
    }
  }
  ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
  if (links->resolvedType == nullptr) {
    if (!pushTypeResolution(symbol, TypeSystemPropertyName::Type)) {
      return errorType_;
    }
    ast::Symbol* targetSymbol = resolveAlias(symbol);
    ast::Symbol* exportSymbol =
        getTargetOfAliasDeclaration(getDeclarationOfAliasSymbol(symbol), false /*dontRecursivelyResolve*/);
    if (links->resolvedType == nullptr) {
      if (core::hasFlag(getSymbolFlags(targetSymbol), ast::SymbolFlags::Value)) {
        links->resolvedType = getTypeOfSymbol(targetSymbol);
      } else {
        links->resolvedType = errorType_;
      }
    }
    if (!popTypeResolution()) {
      reportCircularityError(exportSymbol != nullptr ? exportSymbol : symbol);
      if (links->resolvedType == nullptr) {
        links->resolvedType = errorType_;
      }
      return links->resolvedType;
    }
  }
  return links->resolvedType;
}

Type* Checker::getTypeOfSymbol(ast::Symbol* symbol) {
  if (!shareInstantiationMaps_) {
    return getTypeOfSymbolWorker(symbol);
  }
  // Store tasks share every symbol's type: one computes it under the claim on its links and publishes it there;
  // the others read it once complete. If waiting would close a cycle of tasks, this task computes the type itself,
  // without the claim, and does not publish it.
  ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
  std::atomic<uint8_t>& state = links->claim;
  // Some checks clear a published type to have it computed again (contextual parameter types), so a complete state
  // with no type counts as free.
  if (state.load(std::memory_order_acquire) == ValueSymbolLinks::kComplete) [[likely]] {
    if (Type* t = links->resolvedType; t != nullptr) [[likely]] {
      return t;
    }
  }
  if (holdsClaim(&state)) {
    return getTypeOfSymbolWorker(symbol);
  }
  for (;;) {
    uint8_t st = state.load(std::memory_order_acquire);
    if (st == ValueSymbolLinks::kComplete) {
      if (Type* t = links->resolvedType; t != nullptr) {
        return t;
      }
    }
    if (st == ValueSymbolLinks::kClaimed) {
      if (!waitForClaim(&state, [&] { return state.load(std::memory_order_acquire) != ValueSymbolLinks::kClaimed; })) {
        return getTypeOfSymbolWorker(symbol);
      }
      continue;
    }
    if (state.compare_exchange_weak(st, ValueSymbolLinks::kClaimed, std::memory_order_acq_rel,
                                    std::memory_order_acquire)) {
      break;
    }
  }
  pushClaim(&state);
  Type* t = getTypeOfSymbolWorker(symbol);
  popClaim(&state);
  if (links->resolvedType == nullptr && t != nullptr && activeTask_ != nullptr) {
    // The store path keeps the type in the task's table; publish it here too, if the task recorded it (it does not
    // for a context-sensitive parameter).
    if (StoreKey sk = store_->symbolKey(symbol);
        sk.valid() && activeTask_->read(store_->valueSymbolTypes(), sk.file, sk.key) == t->id) {
      // Readers that skip the claim (tryGetCachedValueSymbolType) load it with acquire.
      storeField(links->resolvedType, t);
    }
  }
  state.store(links->resolvedType != nullptr ? ValueSymbolLinks::kComplete : ValueSymbolLinks::kFree,
              std::memory_order_release);
  return t;
}

Type* Checker::getTypeOfSymbolWorker(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::DeferredType)) {
    return getTypeOfSymbolWithDeferredType(symbol);
  }
  if (!core::hasFlag(symbol->checkFlags(),
                     ast::CheckFlags::Instantiated | ast::CheckFlags::Mapped | ast::CheckFlags::ReverseMapped) &&
      core::hasFlag(symbol->flags(), ast::SymbolFlags::Accessor)) {
    return getTypeOfAccessors(symbol);
  }
#ifdef TSPP_CENSUS
  bool censusValueMiss = false;
  if (census::dupEnabled()) {
    ValueSymbolLinks* existing = valueSymbolLinks_.tryGet(symbol);
    censusValueMiss = existing == nullptr || existing->resolvedType == nullptr;
  }
  struct CensusValueScope {
    Checker* c;
    ast::Symbol* sym;
    bool wasMiss;
    ~CensusValueScope() {
      if (wasMiss) {
        ValueSymbolLinks* after = c->valueSymbolLinks_.tryGet(sym);
        if (after != nullptr && after->resolvedType != nullptr) {
          c->censusDup_.recordKeyedMiss(census::Table::ValueSymbol, reinterpret_cast<uintptr_t>(sym),
                                        core::hasFlag(sym->flags(), ast::SymbolFlags::Transient));
        }
      }
    }
  } censusValueScope{this, symbol, censusValueMiss};
#endif
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Instantiated)) {
    ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
    if (links->resolvedType == nullptr) {
      Type* targetType = getTypeOfSymbol(links->target);
      if (links->mapper == nullptr || !core::hasFlag(targetType->flags, TypeFlags::StructuredOrInstantiable)) {
        links->resolvedType = targetType;
      } else {
        links->resolvedType = instantiateType(targetType, links->mapper);
      }
    }
    return links->resolvedType;
  }
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Mapped)) {
    return getTypeOfMappedSymbol(symbol);
  }
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::ReverseMapped)) {
    return getTypeOfReverseMappedSymbol(symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Variable | ast::SymbolFlags::Property)) {
    return getTypeOfVariableOrParameterOrProperty(symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Function | ast::SymbolFlags::Method | ast::SymbolFlags::Class |
                                         ast::SymbolFlags::Enum | ast::SymbolFlags::ValueModule)) {
    return getTypeOfFuncClassEnumModule(symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::EnumMember)) {
    return getTypeOfEnumMember(symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
    return getTypeOfAlias(symbol);
  }
  return errorType_;
}

Type* Checker::getTypeOfParameter(ast::Symbol* symbol) {
  ast::Node* declaration = symbol->valueDeclaration();
  return addOptionalityEx(
      getTypeOfSymbol(symbol), false /*isProperty*/,
      declaration != nullptr && (declaration->initializer() != nullptr || isOptionalDeclaration(declaration)));
}

Type* Checker::getNonMissingTypeOfSymbol(ast::Symbol* symbol) {
  return removeMissingType(getTypeOfSymbol(symbol), core::hasFlag(symbol->flags(), ast::SymbolFlags::Optional));
}

Type* Checker::getTypeOfSymbolWithDeferredType(ast::Symbol* symbol) {
  ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
  if (links->resolvedType == nullptr) {
    TSPP_CENSUS_SYMBOL_MISS(ValueSymbol, symbol);
    const DeferredSymbolLinks* deferred = deferredSymbolLinks_.tryGet(symbol);
    TSPP_ASSERT(deferred != nullptr, "DeferredType symbol must have DeferredSymbolLinks");
    if (core::hasFlag(deferred->parent->flags, TypeFlags::Union)) {
      links->resolvedType = getUnionType(deferred->constituents);
    } else {
      links->resolvedType = getIntersectionType(deferred->constituents);
    }
  }
  return links->resolvedType;
}

Type* Checker::getWriteTypeOfSymbolWithDeferredType(ast::Symbol* symbol) {
  ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
  if (shareInstantiationMaps_ && store_ != nullptr) {
    // A shared union property: its read type goes through getTypeOfSymbol's claim, and its write type, kept in
    // the links' extra record with other fields, is installed under a lock, first one winning.
    {
      std::lock_guard lock(store_->stripe(links));
      if (Type* cached = links->getWriteType(); cached != nullptr) {
        return cached;
      }
    }
    const DeferredSymbolLinks* deferred = deferredSymbolLinks_.tryGet(symbol);
    TSPP_ASSERT(deferred != nullptr, "DeferredType symbol must have DeferredSymbolLinks");
    Type* writeType = nullptr;
    if (!deferred->writeConstituents.empty()) {
      writeType = core::hasFlag(deferred->parent->flags, TypeFlags::Union)
                      ? getUnionType(deferred->writeConstituents)
                      : getIntersectionType(deferred->writeConstituents);
    } else {
      writeType = getTypeOfSymbol(symbol);
    }
    std::lock_guard lock(store_->stripe(links));
    if (Type* cached = links->getWriteType(); cached != nullptr) {
      return cached;
    }
    setValueSymbolWriteType(arena_, links, writeType);
    return writeType;
  }
  if (links->getWriteType() == nullptr) {
    const DeferredSymbolLinks* deferred = deferredSymbolLinks_.tryGet(symbol);
    TSPP_ASSERT(deferred != nullptr, "DeferredType symbol must have DeferredSymbolLinks");
    if (!deferred->writeConstituents.empty()) {
      if (core::hasFlag(deferred->parent->flags, TypeFlags::Union)) {
        setValueSymbolWriteType(arena_, links, getUnionType(deferred->writeConstituents));
      } else {
        setValueSymbolWriteType(arena_, links, getIntersectionType(deferred->writeConstituents));
      }
    } else {
      setValueSymbolWriteType(arena_, links, getTypeOfSymbolWithDeferredType(symbol));
    }
  }
  return links->getWriteType();
}

// Distinct write types come only from set accessors, but synthetic union and intersection
// properties deriving from set accessors will either pre-compute or defer the union or
// intersection of the writeTypes of their constituents.
Type* Checker::getWriteTypeOfSymbol(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::SyntheticProperty)) {
    if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::DeferredType)) {
      return getWriteTypeOfSymbolWithDeferredType(symbol);
    }
    const ValueSymbolLinks* links = valueSymbolLinks_.tryGet(symbol);
    if (links == nullptr) {
      return nullptr;
    }
    return links->getWriteType() != nullptr ? links->getWriteType() : links->resolvedType;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Property)) {
    return removeMissingType(getTypeOfSymbol(symbol), core::hasFlag(symbol->flags(), ast::SymbolFlags::Optional));
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Accessor)) {
    if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Instantiated)) {
      return getWriteTypeOfInstantiatedSymbol(symbol);
    }
    return getWriteTypeOfAccessors(symbol);
  }
  return getTypeOfSymbol(symbol);
}

Type* Checker::getTypeOfSymbolAtLocation(ast::Symbol* symbol, ast::Node* location) {
  symbol = getExportSymbolOfValueSymbolIfExported(symbol);
  if (location != nullptr) {
    // If we have an identifier or a property access at the given location, if the location is an dotted name
    // expression, and if the location is not an assignment target, obtain the type of the expression (which will
    // reflect control flow analysis). If the expression indeed resolved to the given symbol, return the narrowed type.
    if ((ast::isIdentifier(location) || ast::isPrivateIdentifier(location)) &&
        !(ast::isJsxTagName(location) || ast::isJsxAttribute(location->parent) ||
          ast::isJsxNamespacedName(location->parent))) {
      if (ast::isRightSideOfQualifiedNameOrPropertyAccess(location)) {
        location = location->parent;
      }
      if (ast::isExpressionNode(location) && (!ast::isAssignmentTarget(location) || ast::isWriteAccess(location))) {
        Type* t;
        if (ast::isWriteAccess(location) && location->kind == ast::Kind::PropertyAccessExpression) {
          t = checkPropertyAccessExpression(location, CheckMode::Normal, true /*writeOnly*/);
        } else {
          t = getTypeOfExpression(location);
        }
        if (ast::Symbol* resolved = tryGetCachedResolvedSymbol(location);
            resolved != nullptr && getExportSymbolOfValueSymbolIfExported(resolved) == symbol) {
          return removeOptionalTypeMarker(t);
        }
      }
    }
    if (ast::isDeclarationName(location) && ast::isSetAccessorDeclaration(location->parent) &&
        getAnnotatedAccessorTypeNode(location->parent) != nullptr) {
      return getWriteTypeOfAccessors(ast::nodeSymbol(location->parent));
    }
    // The location isn't a reference to the given symbol, meaning we're being asked a hypothetical question of what
    // type the symbol would have if there was a reference to it at the given location. Since we have no control flow
    // information for the hypothetical reference (control flow information is created and attached by the binder),
    // we simply return the declared type of the symbol.
    if (isRightSideOfAccessExpression(location) && ast::isWriteAccess(location->parent)) {
      return getWriteTypeOfSymbol(symbol);
    }
  }
  return getNonMissingTypeOfSymbol(symbol);
}

Type* Checker::removeMissingType(Type* t, bool isOptional) {
  if (exactOptionalPropertyTypes_ && isOptional) {
    return filterType(t, [this](Type* m) { return m != missingType_; });
  }
  return t;
}

Type* Checker::removeMissingOrUndefinedType(Type* t) {
  if (exactOptionalPropertyTypes_) {
    return removeType(t, missingType_);
  }
  return getTypeWithFacts(t, TypeFacts::NEUndefined);
}

Type* Checker::getTypeOfFuncClassEnumModule(ast::Symbol* symbol) {
  return cachedValueSymbolType(symbol, [&] { return getTypeOfFuncClassEnumModuleWorker(symbol); });
}

Type* Checker::getTypeOfFuncClassEnumModuleWorker(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Module) && isShorthandAmbientModuleSymbol(symbol)) {
    return anyType_;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::ValueModule) && symbol->valueDeclaration() != nullptr &&
      ast::isSourceFile(symbol->valueDeclaration()) &&
      symbol->valueDeclaration()->asSourceFile()->commonJSModuleIndicator != nullptr) {
    ast::Symbol* resolvedModule = resolveExternalModuleSymbol(symbol, false /*dontResolveAlias*/);
    if (resolvedModule != symbol) {
      return getTypeOfSymbol(resolvedModule);
    }
  }
  Type* t = newObjectType(ObjectFlags::Anonymous, symbol);
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class)) {
    if (Type* baseTypeVariable = getBaseTypeVariableOfClass(symbol); baseTypeVariable != nullptr) {
      std::array<Type*, 2> types = {t, baseTypeVariable};
      return getIntersectionType(types);
    }
    return t;
  }
  if (strictNullChecks_ && core::hasFlag(symbol->flags(), ast::SymbolFlags::Optional)) {
    return getOptionalType(t, true /*isProperty*/);
  }
  return t;
}

Type* Checker::getBaseTypeVariableOfClass(ast::Symbol* symbol) {
  Type* baseConstructorType = getBaseConstructorTypeOfClass(getDeclaredTypeOfSymbol(symbol));
  if (core::hasFlag(baseConstructorType->flags, TypeFlags::TypeVariable)) {
    return baseConstructorType;
  }
  if (core::hasFlag(baseConstructorType->flags, TypeFlags::Intersection)) {
    for (Type* t : baseConstructorType->types()) {
      if (core::hasFlag(t->flags, TypeFlags::TypeVariable)) {
        return t;
      }
    }
  }
  return nullptr;
}

/**
 * The base constructor of a class can resolve to
 * * undefinedType if the class has no extends clause,
 * * errorType if an error occurred during resolution of the extends expression,
 * * nullType if the extends expression is the null value,
 * * anyType if the extends expression has type any, or
 * * an object type with at least one construct signature.
 */
Type* Checker::getBaseConstructorTypeOfClass(Type* t) {
  InterfaceType* data = t->asInterfaceType();
  if (Type* cached = interfaceResolvedBaseConstructorType(data); cached != nullptr) {
    return cached;
  }
  ast::Node* baseTypeNode = getBaseTypeNodeOfClass(t);
  if (baseTypeNode == nullptr) {
    setInterfaceResolvedBaseConstructorType(data, undefinedType_);
    return undefinedType_;
  }
  if (!pushTypeResolution(t, TypeSystemPropertyName::ResolvedBaseConstructorType)) {
    return errorType_;
  }
  Type* baseConstructorType = checkExpression(baseTypeNode->expression());
  if (core::hasFlag(baseConstructorType->flags, TypeFlags::Object | TypeFlags::Intersection)) {
    // Resolving the members of a class requires us to resolve the base class of that class.
    // We force resolution here such that we catch circularities now.
    resolveStructuredTypeMembers(baseConstructorType);
  }
  if (!popTypeResolution()) {
    error(t->symbol->valueDeclaration(),
          diagnostics::X_0_is_referenced_directly_or_indirectly_in_its_own_base_expression,
          {symbolToString(t->symbol)});
    if (interfaceResolvedBaseConstructorType(data) == nullptr) {
      setInterfaceResolvedBaseConstructorType(data, errorType_);
    }
    return interfaceResolvedBaseConstructorType(data);
  }
  if (!core::hasFlag(baseConstructorType->flags, TypeFlags::Any) && baseConstructorType != nullWideningType_ &&
      !isConstructorType(baseConstructorType)) {
    ast::DiagnosticPtr err = error(baseTypeNode->expression(), diagnostics::Type_0_is_not_a_constructor_function_type,
                                   {typeToString(baseConstructorType)});
    if (core::hasFlag(baseConstructorType->flags, TypeFlags::TypeParameter)) {
      Type* constraint = getConstraintFromTypeParameter(baseConstructorType);
      Type* ctorReturn = unknownType_;
      if (constraint != nullptr) {
        auto ctorSigs = getSignaturesOfType(constraint, SignatureKind::Construct);
        if (!ctorSigs.empty()) {
          ctorReturn = getReturnTypeOfSignature(ctorSigs[0]);
        }
      }
      if (!baseConstructorType->symbol->declarations().empty()) {
        err->addRelatedInfo(
            newDiagnosticForNode(baseConstructorType->symbol->declarations()[0],
                                 diagnostics::Did_you_mean_for_0_to_be_constrained_to_type_new_args_Colon_any_1,
                                 {symbolToString(baseConstructorType->symbol), typeToString(ctorReturn)}));
      }
    }
    if (interfaceResolvedBaseConstructorType(data) == nullptr) {
      setInterfaceResolvedBaseConstructorType(data, errorType_);
    }
    return interfaceResolvedBaseConstructorType(data);
  }
  if (interfaceResolvedBaseConstructorType(data) == nullptr) {
    setInterfaceResolvedBaseConstructorType(data, baseConstructorType);
  }
  return interfaceResolvedBaseConstructorType(data);
}

bool Checker::isFunctionType(Type* t) {
  return core::hasFlag(t->flags, TypeFlags::Object) && !getSignaturesOfType(t, SignatureKind::Call).empty();
}

bool Checker::isConstructorType(Type* t) {
  if (!getSignaturesOfType(t, SignatureKind::Construct).empty()) {
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::TypeVariable)) {
    Type* constraint = getBaseConstraintOfType(t);
    return constraint != nullptr && isMixinConstructorType(constraint);
  }
  return false;
}

// A type is a mixin constructor if it has a single construct signature taking no type parameters and a single
// rest parameter of type any[].
bool Checker::isMixinConstructorType(Type* t) {
  auto signatures = getSignaturesOfType(t, SignatureKind::Construct);
  if (signatures.size() == 1) {
    Signature* s = signatures[0];
    if (signatureTypeParameters(s).empty() && s->parameters.size() == 1 && s->hasRestParameter()) {
      Type* paramType = getTypeOfParameter(s->parameters[0]);
      return isTypeAny(paramType) || getElementTypeOfArrayType(paramType) == anyType_;
    }
  }
  return false;
}

Type* Checker::getWriteTypeOfInstantiatedSymbol(ast::Symbol* symbol) {
  ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
  if (links->getWriteType() == nullptr) {
    setValueSymbolWriteType(arena_, links, instantiateType(getWriteTypeOfSymbol(links->target), links->mapper));
  }
  return links->getWriteType();
}

Type* Checker::getTypeOfVariableOrParameterOrProperty(ast::Symbol* symbol) {
  return getTypeOfVariableOrParameterOrPropertyInStore(symbol);
}

Type* Checker::getTypeOfVariableOrParameterOrPropertyInStore(ast::Symbol* symbol) {
  if (!isStoreValueSymbolTypeBypassed(symbol)) {
    if (activeTask_ != nullptr) {
      if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
        if (uint32_t id = activeTask_->read(store_->valueSymbolTypes(), sk.file, sk.key); id != 0) {
          return storeTypeById(id);
        }
        if (const ValueSymbolLinks* existing = valueSymbolLinks_.tryGet(symbol); existing != nullptr) {
          if (Type* published = loadField(existing->resolvedType); published != nullptr) {
            recordLinkedResult(store_->valueSymbolTypes(), sk.file, sk.key, published->id);
            return published;
          }
        }
        store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
        Type* t = getTypeOfVariableOrParameterOrPropertyWorker(symbol);
        TSPP_ASSERT(t != nullptr, "Unexpected nil type");
        bool isContextSensitiveParam = false;
        ast::Node* decl = symbol->valueDeclaration();
        if (decl != nullptr) {
          if (ast::isBindingElement(decl)) {
            decl = ast::walkUpBindingElementsAndPatterns(decl);
          }
          if (ast::isParameterDeclaration(decl)) {
            isContextSensitiveParam = isContextSensitiveFunctionOrObjectLiteralMethod(decl->parent);
          }
        }
        if (!isContextSensitiveParam && activeTask_->read(store_->valueSymbolTypes(), sk.file, sk.key) == 0) {
          activeTask_->writeWithPayloads(store_->valueSymbolTypes(), sk.file, sk.key, t->id, frame.peek());
          frame.commitAndDrop();
        }
        return t;
      }
    } else if (hasCommittedToStore_) [[unlikely]] {
      if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
        if (uint32_t id = store::cellValue(store_->valueSymbolTypes().load(sk.key)); id != 0) {
          return storeTypeById(id);
        }
      }
    }
  }
  ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
  if (links->resolvedType == nullptr) {
    Type* t = getTypeOfVariableOrParameterOrPropertyWorker(symbol);
    TSPP_ASSERT(t != nullptr, "Unexpected nil type");
    bool isContextSensitiveParam = false;
    ast::Node* decl = symbol->valueDeclaration();
    if (decl != nullptr) {
      if (ast::isBindingElement(decl)) {
        decl = ast::walkUpBindingElementsAndPatterns(decl);
      }
      if (ast::isParameterDeclaration(decl)) {
        isContextSensitiveParam = isContextSensitiveFunctionOrObjectLiteralMethod(decl->parent);
      }
    }
    if (links->resolvedType == nullptr && !isContextSensitiveParam) {
      links->resolvedType = t;
    }
    return t;
  }
  return links->resolvedType;
}

Type* Checker::getTypeOfVariableOrParameterOrPropertyWorker(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Prototype)) {
    return getTypeOfPrototypeProperty(symbol);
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
    // Go returns here without popping the type resolution it pushed.
    if (symbol->name() == "exports") {
      return getTypeOfSymbol(
          resolveExternalModuleSymbol(ast::nodeSymbol(symbol->valueDeclaration()), false /*dontResolveAlias*/));
    }
    return newAnonymousType(symbol, symbol->members(), {}, {}, {});
  }
  bool isContextSensitiveParam = false;
  {
    ast::Node* paramDecl = declaration;
    if (ast::isBindingElement(paramDecl)) {
      paramDecl = ast::walkUpBindingElementsAndPatterns(paramDecl);
    }
    if (ast::isParameterDeclaration(paramDecl)) {
      isContextSensitiveParam = isContextSensitiveFunctionOrObjectLiteralMethod(paramDecl->parent);
    }
  }
  Type* result = nullptr;
  switch (declaration->kind) {
    case ast::Kind::Parameter:
    case ast::Kind::PropertyDeclaration:
    case ast::Kind::PropertySignature:
    case ast::Kind::VariableDeclaration:
    case ast::Kind::BindingElement:
      result = getWidenedTypeForVariableLikeDeclaration(declaration, !isContextSensitiveParam);
      break;
    case ast::Kind::PropertyAssignment:
      result = checkPropertyAssignment(declaration, CheckMode::Normal);
      break;
    case ast::Kind::ShorthandPropertyAssignment:
      result = checkShorthandPropertyAssignment(declaration, true /*inDestructuringPattern*/, CheckMode::Normal);
      break;
    case ast::Kind::MethodDeclaration:
      result = checkObjectLiteralMethod(declaration, CheckMode::Normal);
      break;
    case ast::Kind::ExportAssignment:
      if (declaration->type() != nullptr) {
        result = getTypeFromTypeNode(declaration->type());
      } else {
        result = widenTypeForVariableLikeDeclaration(checkExpressionCached(declaration->expression()), declaration,
                                                     false /*reportErrors*/);
      }
      break;
    case ast::Kind::BinaryExpression:
    case ast::Kind::CallExpression:
      result = getWidenedTypeForAssignmentDeclaration(symbol);
      break;
    case ast::Kind::JsxAttribute:
      result = checkJsxAttribute(declaration, CheckMode::Normal);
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

Type* Checker::checkRightHandSideOfForOf(ast::Node* statement) {
  IterationUse use =
      statement->asForInOrOfStatement()->awaitModifier != nullptr ? IterationUse::ForAwaitOf : IterationUse::ForOf;
  return checkIteratedTypeOrElementType(use, checkNonNullExpression(statement->expression()), undefinedType_,
                                        statement->expression());
}

// Return the inferred type for a binding element
Type* Checker::getTypeForBindingElement(ast::Node* declaration) {
  CheckMode checkMode = hasDotDotDotToken(declaration) ? CheckMode::RestBindingElement : CheckMode::Normal;
  if (Type* parentType = getTypeForBindingElementParent(declaration->parent->parent, checkMode);
      parentType != nullptr) {
    return getBindingElementTypeFromParentType(declaration, parentType, false /*noTupleBoundsCheck*/);
  }
  return nullptr;
}

// Return the type of a binding element parent. We check SymbolLinks first to see if a type has been
// assigned by contextual typing.
Type* Checker::getTypeForBindingElementParent(ast::Node* node, CheckMode checkMode) {
  if (checkMode == CheckMode::Normal) {
    // We can use a cached resolved type if no optionality was included in that type.
    if (ast::Symbol* symbol = getSymbolOfDeclaration(node); symbol != nullptr) {
      if (Type* cached = tryGetCachedValueSymbolType(symbol);
          cached != nullptr && !(strictNullChecks_ && isOptionalDeclaration(node))) {
        return cached;
      }
    }
  }
  return getTypeForVariableLikeDeclaration(node, false /*includeOptionality*/, checkMode);
}

Type* Checker::getBindingElementTypeFromParentType(ast::Node* declaration, Type* parentType, bool noTupleBoundsCheck) {
  // If an any type was inferred for parent, infer that for the binding element
  if (isTypeAny(parentType)) {
    return parentType;
  }
  ast::Node* pattern = declaration->parent;
  // Relax null check on ambient destructuring parameters, since the parameters have no implementation and are just
  // documentation
  if (strictNullChecks_ && core::hasFlag(declaration->flags, ast::NodeFlags::Ambient) &&
      ast::isPartOfParameterDeclaration(declaration)) {
    parentType = getNonNullableType(parentType);
  } else if (strictNullChecks_ && pattern->parent->initializer() != nullptr &&
             !hasTypeFacts(getTypeOfInitializer(pattern->parent->initializer()), TypeFacts::EQUndefined)) {
    parentType = getTypeWithFacts(parentType, TypeFacts::NEUndefined);
  }
  AccessFlags accessFlags =
      AccessFlags::ExpressionPosition |
      (noTupleBoundsCheck || hasDefaultValue(declaration) ? AccessFlags::AllowMissing : AccessFlags::None);
  Type* t = nullptr;
  switch (pattern->kind) {
    case ast::Kind::ObjectBindingPattern:
      if (hasDotDotDotToken(declaration)) {
        parentType = getReducedType(parentType);
        if (core::hasFlag(parentType->flags, TypeFlags::Unknown) || !isValidSpreadType(parentType)) {
          error(declaration, diagnostics::Rest_types_may_only_be_created_from_object_types);
          return errorType_;
        }
        std::vector<ast::Node*> literalMembers;
        for (ast::Node* element : pattern->elements()) {
          if (!hasDotDotDotToken(element)) {
            literalMembers.push_back(element->propertyNameOrName());
          }
        }
        t = getRestType(parentType, literalMembers, ast::nodeSymbol(declaration));
      } else {
        // Use explicitly specified property name ({ p: xxx } form), or otherwise the implied name ({ p } form)
        ast::Node* name = declaration->propertyNameOrName();
        Type* indexType = getLiteralTypeFromPropertyName(name);
        Type* declaredType = getIndexedAccessTypeEx(parentType, indexType, accessFlags, name, nullptr);
        t = getFlowTypeOfDestructuring(declaration, declaredType);
      }
      break;
    case ast::Kind::ArrayBindingPattern: {
      // This elementType will be used if the specific property corresponding to this index is not
      // present (aka the tuple element property). This call also checks that the parentType is in
      // fact an iterable or array (depending on target language).
      Type* elementType = checkIteratedTypeOrElementType(
          IterationUse::Destructuring |
              (hasDotDotDotToken(declaration) ? IterationUse::None : IterationUse::PossiblyOutOfBounds),
          parentType, undefinedType_, pattern);
      auto elements = pattern->elements();
      int32_t index = static_cast<int32_t>(std::ranges::find(elements, declaration) - elements.begin());
      if (hasDotDotDotToken(declaration)) {
        // If the parent is a tuple type, the rest element has a tuple type of the
        // remaining tuple element types. Otherwise, the rest element has an array type with same
        // element type as the parent type.
        Type* baseConstraint = mapType(parentType, [this](Type* m) -> Type* {
          if (core::hasFlag(m->flags, TypeFlags::InstantiableNonPrimitive)) {
            return getBaseConstraintOrType(m);
          }
          return m;
        });
        if (everyType(baseConstraint, [](Type* m) { return isTupleType(m); })) {
          t = mapType(baseConstraint, [&](Type* m) { return sliceTupleType(m, index, 0); });
        } else {
          t = createArrayType(elementType);
        }
      } else if (isArrayLikeType(parentType)) {
        Type* indexType = getNumberLiteralType(jsnum::Number(index));
        Type* declaredType =
            getIndexedAccessTypeOrUndefined(parentType, indexType, accessFlags, declaration->name(), nullptr);
        t = getFlowTypeOfDestructuring(declaration, declaredType != nullptr ? declaredType : errorType_);
      } else {
        t = elementType;
      }
      break;
    }
    default:
      core::fatal("Unhandled case in getBindingElementTypeFromParentType");
  }
  if (declaration->initializer() == nullptr) {
    return t;
  }
  if (ast::walkUpBindingElementsAndPatterns(declaration)->type() != nullptr) {
    // In strict null checking mode, if a default value of a non-undefined type is specified, remove
    // undefined from the final type.
    if (strictNullChecks_ &&
        !hasTypeFacts(checkDeclarationInitializer(declaration, CheckMode::Normal, nullptr), TypeFacts::IsUndefined)) {
      return getNonUndefinedType(t);
    }
    return t;
  }
  std::array<Type*, 2> parts = {getNonUndefinedType(t),
                                checkDeclarationInitializer(declaration, CheckMode::Normal, nullptr)};
  return widenTypeInferredFromInitializer(declaration,
                                          getUnionTypeEx(parts, UnionReduction::Subtype, nullptr, nullptr));
}

Type* Checker::getRestType(Type* source, std::span<ast::Node* const> properties, ast::Symbol* symbol) {
  source = filterType(source, [](Type* t) { return !core::hasFlag(t->flags, TypeFlags::Nullable); });
  if (core::hasFlag(source->flags, TypeFlags::Never)) {
    return emptyObjectType_;
  }
  if (core::hasFlag(source->flags, TypeFlags::Union)) {
    std::vector<ast::Node*> props(properties.begin(), properties.end());
    return mapType(source, [&](Type* t) { return getRestType(t, props, symbol); });
  }
  std::vector<Type*> propertyNameTypes;
  propertyNameTypes.reserve(properties.size());
  for (ast::Node* property : properties) {
    propertyNameTypes.push_back(getLiteralTypeFromPropertyName(property));
  }
  Type* omitKeyType = getUnionType(propertyNameTypes);
  std::vector<ast::Symbol*> spreadableProperties;
  std::vector<Type*> unspreadableToRestKeys;
  for (ast::Symbol* prop : getPropertiesOfType(source)) {
    Type* literalTypeFromProperty =
        getLiteralTypeFromProperty(prop, TypeFlags::StringOrNumberLiteralOrUnique, false /*includeNonPublic*/);
    if (!isTypeAssignableTo(literalTypeFromProperty, omitKeyType) &&
        !core::hasFlag(getDeclarationModifierFlagsFromSymbol(prop),
                       ast::ModifierFlags::Private | ast::ModifierFlags::Protected) &&
        isSpreadableProperty(prop)) {
      spreadableProperties.push_back(prop);
    } else {
      unspreadableToRestKeys.push_back(literalTypeFromProperty);
    }
  }
  if (isGenericObjectType(source) || isGenericIndexType(omitKeyType)) {
    if (!unspreadableToRestKeys.empty()) {
      // If the type we're spreading from has properties that cannot
      // be spread into the rest type (e.g. getters, methods), ensure
      // they are explicitly omitted, as they would in the non-generic case.
      std::vector<Type*> keys;
      keys.reserve(unspreadableToRestKeys.size() + 1);
      keys.push_back(omitKeyType);
      keys.insert(keys.end(), unspreadableToRestKeys.begin(), unspreadableToRestKeys.end());
      omitKeyType = getUnionType(keys);
    }
    if (core::hasFlag(omitKeyType->flags, TypeFlags::Never)) {
      return source;
    }
    ast::Symbol* omitTypeAlias = getGlobalOmitSymbol();
    if (omitTypeAlias == nullptr) {
      return errorType_;
    }
    std::array<Type*, 2> typeArguments = {source, omitKeyType};
    return getTypeAliasInstantiation(omitTypeAlias, typeArguments, nullptr);
  }
  ast::SymbolTable* members = ast::newSymbolTable(arena_);
  for (ast::Symbol* prop : spreadableProperties) {
    members->set(arena_, prop->name(), getSpreadSymbol(prop, false /*readonly*/));
  }
  Type* result = newAnonymousType(symbol, members, {}, {}, getIndexInfosOfType(source));
  result->objectFlags |= ObjectFlags::ObjectRestType;
  return result;
}

// Determine the control flow type associated with a destructuring declaration or assignment. The following
// forms of destructuring are possible:
//
//	let { x } = obj;  // BindingElement
//	let [ x ] = obj;  // BindingElement
//	{ x } = obj;      // ShorthandPropertyAssignment
//	{ x: v } = obj;   // PropertyAssignment
//	[ x ] = obj;      // Expression
//
// We construct a synthetic element access expression corresponding to 'obj.x' such that the control
// flow analyzer doesn't have to handle all the different syntactic forms.
Type* Checker::getFlowTypeOfDestructuring(ast::Node* node, Type* declaredType) {
  if (ast::Node* reference = getSyntheticElementAccess(node); reference != nullptr) {
    return getFlowTypeOfReference(reference, declaredType);
  }
  return declaredType;
}

ast::Node* Checker::getSyntheticElementAccess(ast::Node* node) {
  ast::Node* parentAccess = getParentElementAccess(node);
  if (parentAccess != nullptr && getFlowNodeOfNode(parentAccess) != nullptr) {
    if (std::optional<std::string> propName = getDestructuringPropertyName(node); propName.has_value()) {
      ast::Node* literal = factory_->newStringLiteral(arena_.copyString(*propName), ast::TokenFlags::None);
      literal->loc = node->loc;
      ast::Node* lhsExpr = parentAccess;
      if (!ast::isLeftHandSideExpression(parentAccess)) {
        lhsExpr = factory_->newParenthesizedExpression(parentAccess);
        lhsExpr->loc = node->loc;
      }
      ast::Node* result = factory_->newElementAccessExpression(lhsExpr, nullptr, literal, ast::NodeFlags::None);
      result->loc = node->loc;
      literal->parent = result;
      result->parent = node;
      if (lhsExpr != parentAccess) {
        lhsExpr->parent = result;
      }
      result->flowNodeData()->flowNode = getFlowNodeOfNode(parentAccess);
      return result;
    }
  }
  return nullptr;
}

ast::Node* Checker::getParentElementAccess(ast::Node* node) {
  ast::Node* ancestor = node->parent->parent;
  switch (ancestor->kind) {
    case ast::Kind::BindingElement:
    case ast::Kind::PropertyAssignment:
      return getSyntheticElementAccess(ancestor);
    case ast::Kind::ArrayLiteralExpression:
      return getSyntheticElementAccess(node->parent);
    case ast::Kind::VariableDeclaration:
      return ancestor->initializer();
    case ast::Kind::BinaryExpression:
      return ancestor->asBinaryExpression()->right;
    default:
      return nullptr;
  }
}

// Return the type implied by a binding pattern. This is the type implied purely by the binding pattern itself
// and without regard to its context (i.e. without regard any type annotation or initializer associated with the
// declaration in which the binding pattern is contained). For example, the implied type of [x, y] is [any, any]
// and the implied type of { x, y: z = 1 } is { x: any; y: number; }. The type implied by a binding pattern is
// used as the contextual type of an initializer associated with the binding pattern. Also, for a destructuring
// parameter with no type annotation or initializer, the type implied by the binding pattern becomes the type of
// the parameter.
Type* Checker::getTypeFromBindingPattern(ast::Node* pattern, bool includePatternInType, bool reportErrors) {
  if (includePatternInType) {
    contextualBindingPatterns_.push_back(pattern);
  }
  Type* result = ast::isObjectBindingPattern(pattern)
                     ? getTypeFromObjectBindingPattern(pattern, includePatternInType, reportErrors)
                     : getTypeFromArrayBindingPattern(pattern, includePatternInType, reportErrors);
  if (includePatternInType) {
    contextualBindingPatterns_.pop_back();
  }
  return result;
}

// Return the type implied by an object binding pattern
Type* Checker::getTypeFromObjectBindingPattern(ast::Node* pattern, bool includePatternInType, bool reportErrors) {
  ast::SymbolTable* members = ast::newSymbolTable(arena_);
  IndexInfo* stringIndexInfo = nullptr;
  ObjectFlags objectFlags = ObjectFlags::ObjectLiteral | ObjectFlags::ContainsObjectOrArrayLiteral;
  for (ast::Node* e : pattern->elements()) {
    ast::Node* name = e->propertyNameOrName();
    if (hasDotDotDotToken(e)) {
      stringIndexInfo = newIndexInfo(stringType_, anyType_, false /*isReadonly*/, nullptr, {});
      continue;
    }
    Type* exprType = getLiteralTypeFromPropertyName(name);
    if (!isTypeUsableAsPropertyName(exprType)) {
      // do not include computed properties in the implied type
      objectFlags |= ObjectFlags::ObjectLiteralPatternWithComputedProperties;
      continue;
    }
    std::string text = getPropertyNameFromType(exprType);
    ast::SymbolFlags flags = ast::SymbolFlags::Property |
                             (e->initializer() != nullptr ? ast::SymbolFlags::Optional : ast::SymbolFlags::None);
    ast::Symbol* symbol = newSymbol(flags, text);
    valueSymbolLinks_.get(symbol)->resolvedType = getTypeFromBindingElement(e, includePatternInType, reportErrors);
    members->set(arena_, symbol->name(), symbol);
  }
  std::vector<IndexInfo*> indexInfos;
  if (stringIndexInfo != nullptr) {
    indexInfos.push_back(stringIndexInfo);
  }
  Type* result = newAnonymousType(nullptr, members, {}, {}, arena_.copyArray<IndexInfo*>(indexInfos));
  result->objectFlags |= objectFlags;
  if (includePatternInType) {
    interns_->patternForType_.insert(result, pattern);
    result->objectFlags |= ObjectFlags::ContainsObjectOrArrayLiteral;
  }
  return result;
}

// Return the type implied by an array binding pattern
Type* Checker::getTypeFromArrayBindingPattern(ast::Node* pattern, bool includePatternInType, bool reportErrors) {
  auto elements = pattern->elements();
  ast::Node* lastElement = elements.empty() ? nullptr : elements.back();
  ast::Node* restElement =
      lastElement != nullptr && ast::isBindingElement(lastElement) && hasDotDotDotToken(lastElement) ? lastElement
                                                                                                     : nullptr;
  if (elements.empty() || (elements.size() == 1 && restElement != nullptr)) {
    if (languageVersion_ >= core::ScriptTarget::ES2015) {
      return createIterableType(anyType_);
    }
    return anyArrayType_;
  }
  int32_t minLength = 0;
  for (int32_t i = static_cast<int32_t>(elements.size()) - 1; i >= 0; --i) {
    ast::Node* e = elements[i];
    if (!(e == restElement || e->name() == nullptr || hasDefaultValue(e))) {
      minLength = i + 1;
      break;
    }
  }
  std::vector<Type*> elementTypes(elements.size());
  std::vector<TupleElementInfo> elementInfos(elements.size());
  for (size_t i = 0; i < elements.size(); ++i) {
    ast::Node* e = elements[i];
    Type* t = e->name() == nullptr ? anyType_ : getTypeFromBindingElement(e, includePatternInType, reportErrors);
    ElementFlags flags = ElementFlags::Required;
    if (e == restElement) {
      flags = ElementFlags::Rest;
    } else if (static_cast<int32_t>(i) >= minLength) {
      flags = ElementFlags::Optional;
    }
    elementTypes[i] = t;
    elementInfos[i] = TupleElementInfo{flags, nullptr};
  }
  Type* result = createTupleTypeEx(elementTypes, elementInfos, false);
  if (includePatternInType) {
    result = cloneTypeReference(result);
    interns_->patternForType_.insert(result, pattern);
    result->objectFlags |= ObjectFlags::ContainsObjectOrArrayLiteral;
  }
  return result;
}

// Return the type implied by a binding pattern element. This is the type of the initializer of the element if
// one is present. Otherwise, if the element is itself a binding pattern, it is the type implied by the binding
// pattern. Otherwise, it is the type any.
Type* Checker::getTypeFromBindingElement(ast::Node* element, bool includePatternInType, bool reportErrors) {
  if (element->initializer() != nullptr) {
    // The type implied by a binding pattern is independent of context, so we check the initializer with no
    // contextual type or, if the element itself is a binding pattern, with the type implied by that binding
    // pattern.
    Type* contextualType = unknownType_;
    if (ast::isBindingPattern(element->name())) {
      contextualType =
          getTypeFromBindingPattern(element->name(), true /*includePatternInType*/, false /*reportErrors*/);
    }
    return addOptionality(getWidenedLiteralTypeForInitializer(
        element, checkDeclarationInitializer(element, CheckMode::Normal, contextualType)));
  }
  if (ast::isBindingPattern(element->name())) {
    return getTypeFromBindingPattern(element->name(), includePatternInType, reportErrors);
  }
  if (reportErrors && !declarationBelongsToPrivateAmbientMember(element)) {
    reportImplicitAny(element, anyType_, WideningKind::Normal);
  }
  // When we're including the pattern in the type (an indication we're obtaining a contextual type), we
  // use a non-inferrable any type. Inference will never directly infer this type, but it is possible
  // to infer a type that contains it, e.g. for a binding pattern like [foo] or { foo }. In such cases,
  // widening of the binding pattern type substitutes a regular any for the non-inferrable any.
  if (includePatternInType) {
    return nonInferrableAnyType_;
  }
  return anyType_;
}

Type* Checker::getTypeForVariableLikeDeclaration(ast::Node* declaration, bool includeOptionality, CheckMode checkMode) {
  if (ast::isVariableDeclaration(declaration)) {
    ast::Node* grandParent = declaration->parent->parent;
    if (grandParent->kind == ast::Kind::ForInStatement) {
      Type* indexType =
          getIndexType(getNonNullableTypeIfNeeded(checkExpressionEx(grandParent->expression(), checkMode)));
      if (core::hasFlag(indexType->flags, TypeFlags::TypeParameter | TypeFlags::Index)) {
        return getExtractStringType(indexType);
      }
      return stringType_;
    }
    if (grandParent->kind == ast::Kind::ForOfStatement) {
      // checkRightHandSideOfForOf will return undefined if the for-of expression type was
      // missing properties/signatures required to get its iteratedType (like
      // [Symbol.iterator] or next). This may be because we accessed properties from anyType,
      // or it may have led to an error inside getElementTypeOfIterable.
      return checkRightHandSideOfForOf(grandParent);
    }
  } else if (ast::isBindingElement(declaration)) {
    return getTypeForBindingElement(declaration);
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
    ast::Symbol* paramSym =
        declaration->declarationData() == nullptr ? nullptr : declaration->declarationData()->symbol;
    if (paramSym == nullptr) {
      return nullptr;
    }
    ast::Node* fn = declaration->parent;
    if (ast::isSetAccessorDeclaration(fn) && hasBindableName(fn)) {
      ast::Node* getter =
          ast::getDeclarationOfKind(getSymbolOfDeclaration(declaration->parent), ast::Kind::GetAccessor);
      if (getter != nullptr) {
        Signature* getterSignature = getSignatureFromDeclaration(getter);
        ast::Node* thisParameter = getAccessorThisParameter(fn);
        if (thisParameter != nullptr && declaration == thisParameter) {
          // Use the type from the *getter*
          TSPP_ASSERT(thisParameter->type() == nullptr, "this parameter of a set accessor has a type annotation");
          return getTypeOfSymbol(signatureThisParameter(getterSignature));
        }
        return getReturnTypeOfSignature(getterSignature);
      }
    }
    if (Type* t = getParameterTypeOfFullSignature(fn, declaration); t != nullptr) {
      return t;
    }
    // Use contextual parameter type if one is available
    Type* t = nullptr;
    if (paramSym->name() == ast::internalSymbolNameThis) {
      t = getContextualThisParameterType(fn);
    } else {
      t = getContextuallyTypedParameterType(declaration);
    }
    if (t != nullptr) {
      return addOptionalityEx(t, false /*isProperty*/, isOptional);
    }
  }

  if (declaration->initializer() != nullptr) {
    Type* t = widenTypeInferredFromInitializer(declaration, checkDeclarationInitializer(declaration, checkMode));
    return addOptionalityEx(t, isProperty, isOptional);
  }

  if (noImplicitAny_ && ast::isPropertyDeclaration(declaration)) {
    // We have a property declaration with no type annotation or initializer, in noImplicitAny mode or a .js file.
    // Use control flow analysis of this.xxx assignments in the constructor or static block to determine the type of
    // the property.
    if (!ast::hasStaticModifier(declaration)) {
      ast::Node* constructor = ast::findConstructorDeclaration(declaration->parent);
      Type* t = nullptr;
      if (constructor != nullptr) {
        t = getFlowTypeInConstructor(ast::nodeSymbol(declaration), constructor);
      } else if (core::hasFlag(declaration->modifierFlags(), ast::ModifierFlags::Ambient)) {
        t = getTypeOfPropertyInBaseClass(ast::nodeSymbol(declaration));
      }
      if (t == nullptr) {
        return nullptr;
      }
      return addOptionalityEx(t, true /*isProperty*/, isOptional);
    }
    std::vector<ast::Node*> staticBlocks;
    for (ast::Node* m : declaration->parent->members()) {
      if (ast::isClassStaticBlockDeclaration(m)) {
        staticBlocks.push_back(m);
      }
    }
    Type* t = nullptr;
    if (!staticBlocks.empty()) {
      t = getFlowTypeInStaticBlocks(ast::nodeSymbol(declaration), staticBlocks);
    } else if (core::hasFlag(declaration->modifierFlags(), ast::ModifierFlags::Ambient)) {
      t = getTypeOfPropertyInBaseClass(ast::nodeSymbol(declaration));
    }
    if (t == nullptr) {
      return nullptr;
    }
    return addOptionalityEx(t, true /*isProperty*/, isOptional);
  }

  if (ast::isJsxAttribute(declaration)) {
    return trueType_;
  }

  // If the declaration specifies a binding pattern and is not a parameter of a contextually
  // typed function, use the type implied by the binding pattern
  if (ast::isBindingPattern(declaration->name())) {
    return getTypeFromBindingPattern(declaration->name(), false /*includePatternInType*/, true /*reportErrors*/);
  }
  // No type specified and nothing can be inferred
  return nullptr;
}

Type* Checker::checkDeclarationInitializer(ast::Node* declaration, CheckMode checkMode, Type* contextualType) {
  ast::Node* initializer = declaration->initializer();
  Type* t = getQuickTypeOfExpression(initializer);
  if (t == nullptr) {
    if (contextualType != nullptr) {
      t = checkExpressionWithContextualType(initializer, contextualType, nullptr /*inferenceContext*/, checkMode);
    } else {
      t = checkExpressionCachedEx(initializer, checkMode);
    }
  }
  if (ast::isParameterDeclaration(ast::getRootDeclaration(declaration))) {
    ast::Node* name = declaration->name();
    switch (name->kind) {
      case ast::Kind::ObjectBindingPattern:
        if (isObjectLiteralType(t)) {
          return padObjectLiteralType(t, name);
        }
        break;
      case ast::Kind::ArrayBindingPattern:
        if (isTupleType(t)) {
          return padTupleType(t, name);
        }
        break;
      default:
        break;
    }
  }
  return t;
}

Type* Checker::padObjectLiteralType(Type* t, ast::Node* pattern) {
  std::vector<ast::Node*> missingElements;
  for (ast::Node* e : pattern->elements()) {
    if (e->initializer() != nullptr) {
      std::string name = getPropertyNameFromBindingElement(e);
      if (name != ast::internalSymbolNameMissing && getPropertyOfType(t, name) == nullptr) {
        missingElements.push_back(e);
      }
    }
  }
  if (missingElements.empty()) {
    return t;
  }
  ast::SymbolTable* members = ast::newSymbolTable(arena_);
  for (ast::Symbol* prop : getPropertiesOfObjectType(t)) {
    members->set(arena_, prop->name(), prop);
  }
  for (ast::Node* e : missingElements) {
    ast::Symbol* symbol =
        newSymbol(ast::SymbolFlags::Property | ast::SymbolFlags::Optional, getPropertyNameFromBindingElement(e));
    valueSymbolLinks_.get(symbol)->resolvedType =
        getTypeFromBindingElement(e, false /*includePatternInType*/, false /*reportErrors*/);
    members->set(arena_, symbol->name(), symbol);
  }
  Type* result = newAnonymousType(t->symbol, members, {}, {}, getIndexInfosOfType(t));
  result->objectFlags = typeObjectFlags(t);
  return result;
}

std::string Checker::getPropertyNameFromBindingElement(ast::Node* e) {
  Type* exprType = getLiteralTypeFromPropertyName(e->propertyNameOrName());
  if (isTypeUsableAsPropertyName(exprType)) {
    return getPropertyNameFromType(exprType);
  }
  return std::string(ast::internalSymbolNameMissing);
}

Type* Checker::padTupleType(Type* t, ast::Node* pattern) {
  auto patternElements = pattern->elements();
  if (core::hasFlag(t->targetTupleType()->combinedFlags, ElementFlags::Variable) ||
      static_cast<size_t>(getTypeReferenceArity(t)) >= patternElements.size()) {
    return t;
  }
  auto existingTypes = getElementTypes(t);
  std::vector<Type*> elementTypes(existingTypes.begin(), existingTypes.end());
  auto existingInfos = t->targetTupleType()->elementInfos;
  std::vector<TupleElementInfo> elementInfos(existingInfos.begin(), existingInfos.end());
  for (size_t i = static_cast<size_t>(getTypeReferenceArity(t)); i < patternElements.size(); ++i) {
    ast::Node* e = patternElements[i];
    if (i < patternElements.size() - 1 || !(ast::isBindingElement(e) && hasDotDotDotToken(e))) {
      Type* elementType = anyType_;
      if (!ast::isOmittedExpression(e) && hasDefaultValue(e)) {
        elementType = getTypeFromBindingElement(e, false /*includePatternInType*/, false /*reportErrors*/);
      }
      elementTypes.push_back(elementType);
      elementInfos.push_back(TupleElementInfo{ElementFlags::Optional, nullptr});
      if (!ast::isOmittedExpression(e) && !hasDefaultValue(e)) {
        reportImplicitAny(e, anyType_, WideningKind::Normal);
      }
    }
  }
  return createTupleTypeEx(elementTypes, elementInfos, t->targetTupleType()->readonly);
}

Type* Checker::widenTypeInferredFromInitializer(ast::Node* declaration, Type* t) {
  Type* widened = getWidenedLiteralTypeForInitializer(declaration, t);
  if (ast::isInJSFile(declaration)) {
    if (isEmptyLiteralType(widened)) {
      reportImplicitAny(declaration, anyType_, WideningKind::Normal);
      return anyType_;
    }
    if (isEmptyArrayLiteralType(widened)) {
      reportImplicitAny(declaration, anyArrayType_, WideningKind::Normal);
      return anyArrayType_;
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
  auto finishType = [&](ObjectFlags kind, Type* t) {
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
      inst.insert(getTypeListKey(resolvedTypeArguments(d)), t);
      d->target = t;
    }
  };
  if (activeTask_ != nullptr) {
    if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
      if (uint32_t id = activeTask_->read(store_->declaredTypes(), sk.file, sk.key); id != 0) {
        return storeTypeById(id);
      }
      if (const DeclaredTypeLinks* existing = declaredTypeLinks_.tryGet(symbol); existing != nullptr) {
        if (Type* published = loadField(existing->declaredType); published != nullptr) {
          recordLinkedResult(store_->declaredTypes(), sk.file, sk.key, published->id);
          return published;
        }
      }
      TSPP_CENSUS_SYMBOL_MISS(DeclaredType, symbol);
      store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
      ObjectFlags kind =
          core::hasFlag(symbol->flags(), ast::SymbolFlags::Class) ? ObjectFlags::Class : ObjectFlags::Interface;
      Type* t = newObjectType(kind, symbol);
      activeTask_->writeProvisional(store_->declaredTypes(), sk.file, sk.key, t->id);
      finishType(kind, t);
      if (shareInstantiationMaps_) {
        // The provisional entry is only for this task's recursion. Other tasks need the type parameters,
        // the Reference flag and thisType before they can use the type.
        storeField(declaredTypeLinks_.get(symbol)->declaredType, t);
      }
      activeTask_->writeWithPayloads(store_->declaredTypes(), sk.file, sk.key, t->id, frame.peek());
      frame.commitAndDrop();
      return t;
    }
  } else if (hasCommittedToStore_) [[unlikely]] {
    if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
      if (uint32_t id = store::cellValue(store_->declaredTypes().load(sk.key)); id != 0) {
        return storeTypeById(id);
      }
    }
  }
  DeclaredTypeLinks* links = declaredTypeLinks_.get(symbol);
  if (links->declaredType == nullptr) {
    TSPP_CENSUS_SYMBOL_MISS(DeclaredType, symbol);
    ObjectFlags kind =
        core::hasFlag(symbol->flags(), ast::SymbolFlags::Class) ? ObjectFlags::Class : ObjectFlags::Interface;
    Type* t = newObjectType(kind, symbol);
    links->declaredType = t;
    finishType(kind, t);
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
              interfaceThisType(getDeclaredTypeOfSymbol(baseSymbol)->asInterfaceType()) != nullptr) {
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

bool Checker::symbolIsValue(ast::Symbol* symbol) { return symbolIsValueEx(symbol, false /*includeTypeOnlyMembers*/); }

bool Checker::symbolIsValueEx(ast::Symbol* symbol, bool includeTypeOnlyMembers) {
  return core::hasFlag(symbol->flags(), ast::SymbolFlags::Value) ||
         (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias) &&
          core::hasFlag(getSymbolFlagsEx(symbol, !includeTypeOnlyMembers, false /*excludeLocalMeanings*/),
                        ast::SymbolFlags::Value));
}

Type* Checker::getDeclaredTypeOfSymbol(ast::Symbol* symbol) {
  Type* result = tryGetDeclaredTypeOfSymbol(symbol);
  return result != nullptr ? result : errorType_;
}

Type* Checker::tryGetDeclaredTypeOfSymbol(ast::Symbol* symbol) {
  if (!shareInstantiationMaps_) {
    return tryGetDeclaredTypeOfSymbolWorker(symbol);
  }
  // As getTypeOfSymbol: one task computes a symbol's declared type under the claim; others call the worker again
  // only once it is complete, when it returns the cached type.
  std::atomic<uint8_t>& state = declaredTypeLinks_.get(symbol)->declaredState;
  if (state.load(std::memory_order_acquire) == 2 || holdsClaim(&state)) [[likely]] {
    return tryGetDeclaredTypeOfSymbolWorker(symbol);
  }
  for (;;) {
    uint8_t st = state.load(std::memory_order_acquire);
    if (st == 2) {
      return tryGetDeclaredTypeOfSymbolWorker(symbol);
    }
    if (st == 1) {
      if (waitForClaim(&state, [&] { return state.load(std::memory_order_acquire) != 1; })) {
        continue;
      }
      // The program will recheck this cycle. A recursive base can see the initial class or interface
      // shape, but must not read the object another task is still filling in.
      if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class | ast::SymbolFlags::Interface)) {
        ObjectFlags kind =
            core::hasFlag(symbol->flags(), ast::SymbolFlags::Class) ? ObjectFlags::Class : ObjectFlags::Interface;
        return newObjectType(kind, symbol);
      }
      if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Enum | ast::SymbolFlags::TypeAlias)) {
        // Only the owner may fill an enum's member values or a generic alias's parameter list.
        return errorType_;
      }
      return tryGetDeclaredTypeOfSymbolWorker(symbol);
    }
    if (state.compare_exchange_weak(st, 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
      break;
    }
  }
  pushClaim(&state);
  Type* t = tryGetDeclaredTypeOfSymbolWorker(symbol);
  popClaim(&state);
  state.store(2, std::memory_order_release);
  return t;
}

Type* Checker::tryGetDeclaredTypeOfSymbolWorker(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class | ast::SymbolFlags::Interface)) {
    return getDeclaredTypeOfClassOrInterface(symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeParameter)) {
    return getDeclaredTypeOfTypeParameter(symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeAlias)) {
    return getDeclaredTypeOfTypeAlias(symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Enum)) {
    return getDeclaredTypeOfEnum(symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::EnumMember)) {
    return getDeclaredTypeOfEnumMember(symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
    return getDeclaredTypeOfAlias(symbol);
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

bool Checker::canGetTypeParametersOfClassOrInterface(ast::Symbol* symbol) {
  return getClassOrInterfaceLikeDeclaration(symbol) != nullptr;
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
        if ((kind == ast::Kind::FunctionExpression || kind == ast::Kind::ArrowFunction ||
             ast::isObjectLiteralMethod(node)) &&
            isContextSensitive(node)) {
          auto sigs = getSignaturesOfType(getTypeOfSymbol(getSymbolOfDeclaration(node)), SignatureKind::Call);
          if (!sigs.empty()) {
            std::span<Type* const> sigTypeParams = signatureTypeParameters(sigs[0]);
            if (!sigTypeParams.empty()) {
              outerTypeParameters.insert(outerTypeParameters.end(), sigTypeParams.begin(), sigTypeParams.end());
              return outerTypeParameters;
            }
          }
        }
        if (kind == ast::Kind::MappedType) {
          outerTypeParameters.push_back(
              getDeclaredTypeOfSymbol(getSymbolOfDeclaration(node->asMappedTypeNode()->typeParameter)));
          return outerTypeParameters;
        }
        if (kind == ast::Kind::ConditionalType) {
          std::vector<Type*> inferTypeParameters = getInferTypeParameters(node);
          outerTypeParameters.insert(outerTypeParameters.end(), inferTypeParameters.begin(), inferTypeParameters.end());
          return outerTypeParameters;
        }
        std::vector<Type*> outerAndOwn = appendTypeParameters(std::move(outerTypeParameters), node->typeParameters());
        if (includeThisTypes && (kind == ast::Kind::ClassDeclaration || kind == ast::Kind::ClassExpression ||
                                 kind == ast::Kind::InterfaceDeclaration)) {
          Type* thisType = interfaceThisType(getDeclaredTypeOfSymbol(getSymbolOfDeclaration(node))->asInterfaceType());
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

std::vector<Type*> Checker::getInferTypeParameters(ast::Node* node) {
  std::vector<Type*> result;
  ast::SymbolTable* locals = node->asConditionalTypeNode()->locals;
  for (size_t i = 0; i < ast::symbolTableSize(locals); ++i) {
    ast::Symbol* symbol = locals->symbolAt(i);
    if (core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeParameter)) {
      result.push_back(getDeclaredTypeOfSymbol(symbol));
    }
  }
  std::ranges::sort(result, [this](Type* a, Type* b) { return compareTypes(a, b) < 0; });
  return result;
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
    Type* tp = getDeclaredTypeOfSymbol(getSymbolOfDeclaration(declaration));
    if (std::ranges::find(typeParameters, tp) == typeParameters.end()) {
      typeParameters.push_back(tp);
    }
  }
  return typeParameters;
}

Type* Checker::getDeclaredTypeOfTypeParameter(ast::Symbol* symbol) {
  return cachedDeclaredType(symbol, [&] { return newTypeParameter(symbol); });
}

Type* Checker::createTypeFromGenericGlobalType(Type* genericGlobalType, std::span<Type* const> typeArguments) {
  if (genericGlobalType != emptyGenericType_) {
    return createTypeReference(genericGlobalType, typeArguments);
  }
  return emptyObjectType_;
}

Type* Checker::createIterableType(Type* iteratedType) {
  std::array<Type*, 3> typeArguments = {iteratedType, voidType_, undefinedType_};
  return createTypeFromGenericGlobalType(getGlobalTypeCached("Iterable", 3 /*arity*/, true /*reportErrors*/),
                                         typeArguments);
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

ElementFlags Checker::getTupleElementFlags(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::OptionalType:
      return ElementFlags::Optional;
    case ast::Kind::RestType:
      return getArrayElementTypeNode(node->type()) != nullptr ? ElementFlags::Rest : ElementFlags::Variadic;
    case ast::Kind::NamedTupleMember: {
      auto* named = node->asNamedTupleMember();
      if (named->questionToken != nullptr) {
        return ElementFlags::Optional;
      }
      if (named->dotDotDotToken != nullptr) {
        return getArrayElementTypeNode(named->type) != nullptr ? ElementFlags::Rest : ElementFlags::Variadic;
      }
      return ElementFlags::Required;
    }
    default:
      return ElementFlags::Required;
  }
}

TupleElementInfo Checker::getTupleElementInfo(ast::Node* node) {
  return TupleElementInfo{
      getTupleElementFlags(node),
      (ast::isNamedTupleMember(node) || ast::isParameterDeclaration(node)) ? node : nullptr,
  };
}

Type* Checker::createTupleType(std::span<Type* const> elementTypes) {
  std::vector<TupleElementInfo> elementInfos(elementTypes.size(), TupleElementInfo{ElementFlags::Required, nullptr});
  return createTupleTypeEx(elementTypes, elementInfos, false /*readonly*/);
}

Type* Checker::createTupleTypeEx(std::span<Type* const> elementTypes, std::span<TupleElementInfo const> elementInfos,
                                 bool readonly) {
  Type* tupleTarget = getTupleTargetType(elementInfos, readonly);
  if (tupleTarget == emptyGenericType_) {
    return emptyObjectType_;
  }
  if (!elementTypes.empty()) {
    return createNormalizedTypeReference(tupleTarget, elementTypes);
  }
  return tupleTarget;
}

Type* Checker::getTupleTargetType(std::span<TupleElementInfo const> elementInfos, bool readonly) {
  if (elementInfos.size() == 1 && core::hasFlag(elementInfos[0].flags, ElementFlags::Rest)) {
    // [...X[]] is equivalent to just X[]
    return readonly ? globalReadonlyArrayType_ : globalArrayType_;
  }
  CacheHashKey key = getTupleKey(elementInfos, readonly);
  if (auto found = interns_->tupleTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* t = createTupleTargetType(elementInfos, readonly);
  t = interns_->tupleTypes_.insert(key, t);
  return t;
}

// We represent tuple types as type references to synthesized generic interface types created by
// this function. The types are of the form:
//
//	interface Tuple<T0, T1, T2, ...> extends Array<T0 | T1 | T2 | ...> { 0: T0, 1: T1, 2: T2, ... }
//
// Note that the generic type created by this function has no symbol associated with it. The same
// is true for each of the synthesized type parameters.
Type* Checker::createTupleTargetType(std::span<TupleElementInfo const> elementInfos, bool readonly) {
  size_t arity = elementInfos.size();
  int32_t minLength = static_cast<int32_t>(std::ranges::count_if(elementInfos, [](const TupleElementInfo& e) {
    return core::hasFlag(e.flags, ElementFlags::Required | ElementFlags::Variadic);
  }));
  std::vector<Type*> typeParameters;
  ast::SymbolTable* members = ast::newSymbolTable(arena_);
  ElementFlags combinedFlags = ElementFlags::None;
  ast::CheckFlags readonlyFlag = readonly ? ast::CheckFlags::Readonly : ast::CheckFlags::None;
  typeParameters.reserve(arity + 1);
  for (size_t i = 0; i < arity; ++i) {
    Type* typeParameter = newTypeParameter(nullptr);
    typeParameters.push_back(typeParameter);
    ElementFlags flags = elementInfos[i].flags;
    combinedFlags |= flags;
    if (!core::hasFlag(combinedFlags, ElementFlags::Variable)) {
      ast::Symbol* property = newSymbolEx(
          ast::SymbolFlags::Property |
              (core::hasFlag(flags, ElementFlags::Optional) ? ast::SymbolFlags::Optional : ast::SymbolFlags::None),
          std::to_string(i), readonlyFlag);
      valueSymbolLinks_.get(property)->resolvedType = typeParameter;
      members->set(arena_, property->name(), property);
    }
  }
  int32_t fixedLength = static_cast<int32_t>(members->size());
  ast::Symbol* lengthSymbol = newSymbolEx(ast::SymbolFlags::Property, "length", readonlyFlag);
  if (core::hasFlag(combinedFlags, ElementFlags::Variable)) {
    valueSymbolLinks_.get(lengthSymbol)->resolvedType = numberType_;
  } else {
    std::vector<Type*> literalTypes;
    for (size_t i = static_cast<size_t>(minLength); i <= arity; ++i) {
      literalTypes.push_back(getNumberLiteralType(jsnum::Number(static_cast<double>(i))));
    }
    valueSymbolLinks_.get(lengthSymbol)->resolvedType = getUnionType(literalTypes);
  }
  members->set(arena_, lengthSymbol->name(), lengthSymbol);
  Type* t = newObjectType(ObjectFlags::Tuple | ObjectFlags::Reference, nullptr);
  TupleType* d = t->asTupleType();
  d->thisType = newTypeParameter(nullptr);
  d->thisType->asTypeParameter()->isThisType = true;
  d->thisType->asTypeParameter()->constraint = t;
  typeParameters.push_back(d->thisType);
  d->allTypeParameters = arena_.copyArray<Type*>(typeParameters);
  ensureInstantiations(d).insert(getTypeListKey(d->typeParameters()), t);
  d->target = t;
  setResolvedTypeArguments(d, d->typeParameters());
  d->declaredMembersResolved = true;
  d->declaredMembers = members;
  d->elementInfos = arena_.copyArray<TupleElementInfo>(elementInfos);
  d->minLength = minLength;
  d->fixedLength = fixedLength;
  d->combinedFlags = combinedFlags;
  d->readonly = readonly;
  return t;
}

Type* Checker::getElementTypeOfSliceOfTupleType(Type* t, int32_t index, int32_t endSkipCount, bool writing,
                                                bool noReductions) {
  int32_t length = getTypeReferenceArity(t) - endSkipCount;
  std::span<TupleElementInfo const> elementInfos = t->target()->asTupleType()->elementInfos;
  if (index < length) {
    std::span<Type* const> typeArguments = getTypeArguments(t);
    std::vector<Type*> elementTypes;
    for (int32_t i = index; i < length; ++i) {
      Type* e = typeArguments[static_cast<size_t>(i)];
      if (core::hasFlag(elementInfos[static_cast<size_t>(i)].flags, ElementFlags::Variadic)) {
        e = getIndexedAccessType(e, numberType_);
      }
      elementTypes.push_back(e);
    }
    if (writing) {
      return getIntersectionType(elementTypes);
    }
    return getUnionTypeEx(elementTypes, noReductions ? UnionReduction::None : UnionReduction::Literal,
                          nullptr /*alias*/, nullptr /*origin*/);
  }
  return nullptr;
}

Type* Checker::getRestTypeOfTupleType(Type* t) {
  return getElementTypeOfSliceOfTupleType(t, t->target()->asTupleType()->fixedLength, 0, false, false);
}

Type* Checker::getTupleElementTypeOutOfStartCount(Type* t, jsnum::Number index, Type* undefinedLikeType) {
  return mapType(t, [&](Type* m) -> Type* {
    Type* restType = getRestTypeOfTupleType(m);
    if (restType == nullptr) {
      return undefinedType_;
    }
    if (undefinedLikeType != nullptr &&
        index.value >= static_cast<double>(getTotalFixedElementCount(m->target()->asTupleType()))) {
      std::array<Type*, 2> parts = {restType, undefinedLikeType};
      return getUnionType(parts);
    }
    return restType;
  });
}

bool Checker::isArrayOrTupleOrIntersection(Type* t) {
  return core::hasFlag(t->flags, TypeFlags::Intersection) &&
         std::ranges::all_of(t->types(), [this](Type* m) { return isArrayOrTupleType(m); });
}

Type* Checker::getTupleElementType(Type* t, int32_t index) {
  if (Type* propType = getTypeOfPropertyOfType(t, std::to_string(index)); propType != nullptr) {
    return propType;
  }
  if (everyType(t, [](Type* m) { return isTupleType(m); })) {
    return getTupleElementTypeOutOfStartCount(
        t, jsnum::Number(index), core::isTrue(compilerOptions_.noUncheckedIndexedAccess) ? undefinedType_ : nullptr);
  }
  return nullptr;
}

bool Checker::isGenericType(Type* t) { return getGenericObjectFlags(t) != ObjectFlags::None; }

bool Checker::isGenericObjectType(Type* t) {
  return core::hasFlag(getGenericObjectFlags(t), ObjectFlags::IsGenericObjectType);
}

bool Checker::isGenericReducibleType(Type* t) {
  return (core::hasFlag(t->flags, TypeFlags::Union) &&
          core::hasFlag(t->objectFlags, ObjectFlags::ContainsIntersections) &&
          std::ranges::any_of(t->types(), [this](Type* m) { return isGenericReducibleType(m); })) ||
         (core::hasFlag(t->flags, TypeFlags::Intersection) && isReducibleIntersection(t));
}

bool Checker::isReducibleIntersection(Type* t) {
  IntersectionType* d = t->asIntersectionType();
  Type* filled = intersectionUniqueLiteralFilled(d);
  if (filled == nullptr) {
    filled = instantiateType(t, uniqueLiteralMapper_);
    d = t->asIntersectionType();
    setIntersectionUniqueLiteralFilled(d, filled);
  }
  return getReducedType(filled) != filled;
}

Type* Checker::getUniqueLiteralTypeForTypeParameter(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
    return uniqueLiteralType_;
  }
  return t;
}

bool Checker::isGenericIndexType(Type* t) {
  return core::hasFlag(getGenericObjectFlags(t), ObjectFlags::IsGenericIndexType);
}

ObjectFlags Checker::getGenericObjectFlags(Type* t) {
  ObjectFlags combinedFlags = ObjectFlags::None;
  if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection | TypeFlags::Substitution)) {
    if (!core::hasFlag(typeObjectFlags(t), ObjectFlags::IsGenericTypeComputed)) {
      if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
        for (Type* u : t->types()) {
          combinedFlags |= getGenericObjectFlags(u);
        }
      } else {
        combinedFlags = getGenericObjectFlags(t->asSubstitutionType()->baseType) |
                        getGenericObjectFlags(t->asSubstitutionType()->constraint);
      }
      addTypeObjectFlags(t, ObjectFlags::IsGenericTypeComputed | combinedFlags);
    }
    return typeObjectFlags(t) & ObjectFlags::IsGenericType;
  }
  if (core::hasFlag(t->flags, TypeFlags::InstantiableNonPrimitive) || isGenericMappedType(t) ||
      (isTupleType(t) && core::hasFlag(t->target()->asTupleType()->combinedFlags, ElementFlags::Variadic))) {
    combinedFlags |= ObjectFlags::IsGenericObjectType;
  }
  if (core::hasFlag(t->flags, TypeFlags::InstantiableNonPrimitive | TypeFlags::Index) ||
      (core::hasFlag(t->flags, TypeFlags::TemplateLiteral | TypeFlags::StringMapping) && !isPatternLiteralType(t))) {
    combinedFlags |= ObjectFlags::IsGenericIndexType;
  }
  return combinedFlags;
}

bool Checker::isGenericMappedType(Type* t) {
  if (core::hasFlag(t->objectFlags, ObjectFlags::Mapped)) {
    Type* constraint = getConstraintTypeFromMappedType(t);
    if (isGenericIndexType(constraint)) {
      return true;
    }
    // A mapped type is generic if the 'as' clause references generic types other than the iteration type.
    // To determine this, we substitute the constraint type (that we now know isn't generic) for the iteration
    // type and check whether the resulting type is generic.
    Type* nameType = getNameTypeFromMappedType(t);
    if (nameType != nullptr &&
        isGenericIndexType(
            instantiateType(nameType, newSimpleTypeMapper(arena_, getTypeParameterFromMappedType(t), constraint)))) {
      return true;
    }
  }
  return false;
}

Type* Checker::getTypeOfPrototypeProperty(ast::Symbol* prototype) {
  // TypeScript 1.0 spec (April 2014): 8.4
  // Every class automatically contains a static property member named 'prototype',
  // the type of which is an instantiation of the class type with type Any supplied as a type argument for each type
  // parameter. It is an error to explicitly declare a static property member with the name 'prototype'.
  Type* classType = getDeclaredTypeOfSymbol(getParentOfSymbol(prototype));
  std::span<Type* const> allTypeParameters = classType->asInterfaceType()->allTypeParameters;
  if (allTypeParameters.size() > 1) {
    // InterfaceType.TypeParameters: every type parameter but the trailing this-type.
    std::vector<Type*> typeArguments(allTypeParameters.size() - 1, anyType_);
    return createTypeReference(classType, typeArguments);
  }
  return classType;
}

Type* Checker::getWidenedTypeForAssignmentDeclaration(ast::Symbol* symbol) {
  Type* t = nullptr;
  auto [kind, location] = isConstructorDeclaredThisProperty(symbol);
  switch (kind) {
    case ThisAssignmentDeclarationKind::Typed:
      TSPP_ASSERT(location != nullptr, "location should not be nil when this assignment has a type.");
      t = getTypeFromTypeNode(location);
      break;
    case ThisAssignmentDeclarationKind::Constructor:
      TSPP_ASSERT(location != nullptr, "constructor should not be nil when this assignment is in a constructor.");
      t = getFlowTypeInConstructor(symbol, location);
      break;
    case ThisAssignmentDeclarationKind::Method:
      t = getTypeOfPropertyInBaseClass(symbol);
      break;
    default:
      break;
  }
  if (t == nullptr) {
    std::vector<Type*> types;
    std::span<ast::Node* const> declarations = symbol->declarations();
    for (size_t i = 0; i < declarations.size(); ++i) {
      ast::Node* declaration = declarations[i];
      if (ast::isBinaryExpression(declaration) && declaration->asBinaryExpression()->type != nullptr) {
        t = getTypeFromTypeNode(declaration->asBinaryExpression()->type);
        break;
      }
      if (Type* assignedType = getAssignmentDeclarationInitializerType(declaration); assignedType != nullptr) {
        // We ignore initial assignments of undefined to CommonJS exports when there are multiple assignment
        // declarations
        if (ast::getAssignmentDeclarationKind(declaration) != ast::JSDeclarationKind::ExportsProperty || i != 0 ||
            declarations.size() == 1 || !core::hasFlag(assignedType->flags, TypeFlags::Undefined)) {
          if (std::ranges::find(types, assignedType) == types.end()) {
            types.push_back(assignedType);
          }
        }
      }
    }
    if (kind == ThisAssignmentDeclarationKind::Method && !types.empty()) {
      if (strictNullChecks_ && std::ranges::find(types, undefinedOrMissingType_) == types.end()) {
        types.push_back(undefinedOrMissingType_);
      }
    }
    if (t == nullptr) {
      t = types.empty() ? anyType_ : getUnionType(types);
    }
  }
  t = getWidenedType(t);
  // report an all-nullable or empty union as an implicit any in JS files
  if (symbol->valueDeclaration() != nullptr && ast::isInJSFile(symbol->valueDeclaration()) &&
      filterType(t, [](Type* m) { return core::hasFlag(m->flags, ~TypeFlags::Nullable); }) == neverType_) {
    reportImplicitAny(symbol->valueDeclaration(), anyType_, WideningKind::Normal);
    return anyType_;
  }
  return t;
}

Type* Checker::getAssignmentDeclarationInitializerType(ast::Node* node) {
  if (ast::isBinaryExpression(node)) {
    Type* t = nullptr;
    switch (ast::getAssignmentDeclarationKind(node)) {
      case ast::JSDeclarationKind::ModuleExports:
      case ast::JSDeclarationKind::ExportsProperty:
        t = getRegularTypeOfLiteralType(checkExpressionCached(ast::getRightMostAssignedExpression(node)));
        break;
      case ast::JSDeclarationKind::ThisProperty:
        if (containsSameNamedThisProperty(node->asBinaryExpression()->left, node->asBinaryExpression()->right)) {
          return nullptr;
        }
        t = checkExpressionForMutableLocation(node->asBinaryExpression()->right, CheckMode::Normal);
        break;
      default:
        t = checkExpressionForMutableLocation(node->asBinaryExpression()->right, CheckMode::Normal);
        break;
    }
    if (isEmptyArrayLiteralType(t) && !hasParentWithTypeAnnotation(ast::nodeSymbol(node))) {
      reportImplicitAny(node, anyArrayType_, WideningKind::Normal);
      return anyArrayType_;
    }
    return t;
  }
  if (ast::isCallExpression(node)) {
    return getTypeFromPropertyDescriptor(node->arguments()[2]);
  }
  return nullptr;
}

// Return true if the parent symbol of the given assignment declaration symbol has declaration with a type
// annotation. For example, returns true for the symbol associated with `f.a` below:
//
//	const f: { (): void, a: string[] } = () => {};
//	f.a = [];
bool Checker::hasParentWithTypeAnnotation(ast::Symbol* symbol) {
  if (symbol->parent() != nullptr && symbol->parent()->valueDeclaration() != nullptr &&
      ast::isFunctionExpressionOrArrowFunction(symbol->parent()->valueDeclaration())) {
    if (ast::Symbol* possiblyAnnotatedSymbol = getSymbolOfDeclaration(symbol->parent()->valueDeclaration()->parent);
        possiblyAnnotatedSymbol != nullptr && possiblyAnnotatedSymbol->valueDeclaration() != nullptr) {
      return possiblyAnnotatedSymbol->valueDeclaration()->type() != nullptr;
    }
  }
  return false;
}

bool Checker::containsSameNamedThisProperty(ast::Node* thisProperty, ast::Node* expression) {
  std::function<bool(ast::Node*)> visit = [&](ast::Node* node) -> bool {
    if (isMatchingReference(thisProperty, node)) {
      return true;
    }
    if (ast::isFunctionLike(node)) {
      return false;
    }
    return node->forEachChild(visit);
  };
  return visit(expression);
}

Type* Checker::getTypeFromPropertyDescriptor(ast::Node* node) {
  Type* objectLiteralType = checkExpressionCached(node);
  if (Type* valueType = getTypeOfPropertyOfType(objectLiteralType, "value"); valueType != nullptr) {
    return valueType;
  }
  if (Type* getFunc = getTypeOfPropertyOfType(objectLiteralType, "get"); getFunc != nullptr) {
    if (Signature* getSig = getSingleCallSignature(getFunc); getSig != nullptr) {
      return getReturnTypeOfSignature(getSig);
    }
  }
  if (Type* setFunc = getTypeOfPropertyOfType(objectLiteralType, "set"); setFunc != nullptr) {
    if (Signature* setSig = getSingleCallSignature(setFunc); setSig != nullptr) {
      return getTypeOfFirstParameterOfSignature(setSig);
    }
  }
  return anyType_;
}

// A property is considered a constructor declared property when all declaration sites are this.xxx assignments,
// when no declaration sites have JSDoc type annotations, and when at least one declaration site is in the body of
// a class constructor.
std::pair<ThisAssignmentDeclarationKind, ast::Node*> Checker::isConstructorDeclaredThisProperty(ast::Symbol* symbol) {
  if (symbol->valueDeclaration() == nullptr || !ast::isBinaryExpression(symbol->valueDeclaration())) {
    return {ThisAssignmentDeclarationKind::None, nullptr};
  }
  if (auto it = thisExpandos_.find(symbol); it != thisExpandos_.end()) {
    return it->second;
  }
  bool allThis = true;
  ast::Node* typeAnnotation = nullptr;
  for (ast::Node* declaration : symbol->declarations()) {
    if (!ast::isBinaryExpression(declaration)) {
      allThis = false;
      break;
    }
    ast::BinaryExpression* bin = declaration->asBinaryExpression();
    if (ast::getAssignmentDeclarationKind(declaration) == ast::JSDeclarationKind::ThisProperty &&
        (bin->left->kind != ast::Kind::ElementAccessExpression ||
         ast::isStringOrNumericLiteralLike(bin->left->asElementAccessExpression()->argumentExpression))) {
      if (bin->type != nullptr) {
        typeAnnotation = bin->type;
      }
    } else {
      allThis = false;
      break;
    }
  }
  ast::Node* location = nullptr;
  ThisAssignmentDeclarationKind kind = ThisAssignmentDeclarationKind::None;
  if (allThis) {
    if (typeAnnotation != nullptr) {
      location = typeAnnotation;
      kind = ThisAssignmentDeclarationKind::Typed;
    } else {
      location = getDeclaringConstructor(symbol);
      kind = location == nullptr ? ThisAssignmentDeclarationKind::Method : ThisAssignmentDeclarationKind::Constructor;
    }
  }
  thisExpandos_[symbol] = {kind, location};
  return {kind, location};
}

bool Checker::isGlobalSymbolConstructor(ast::Node* node) {
  ast::Symbol* symbol = getSymbolOfDeclaration(node);
  if (!globalESSymbolConstructorTypeSymbolResolved_) {
    globalESSymbolConstructorTypeSymbolResolved_ = true;
    globalESSymbolConstructorTypeSymbol_ = getGlobalSymbol("SymbolConstructor", ast::SymbolFlags::Type, nullptr);
  }
  return globalESSymbolConstructorTypeSymbol_ != nullptr && symbol == globalESSymbolConstructorTypeSymbol_;
}

Type* Checker::widenTypeForVariableLikeDeclaration(Type* t, ast::Node* declaration, bool reportErrors) {
  if (t != nullptr) {
    // This special case is required for backwards compatibility with libraries that merge a `symbol` property into
    // `SymbolConstructor`.
    if (core::hasFlag(t->flags, TypeFlags::ESSymbol) && isGlobalSymbolConstructor(declaration->parent)) {
      t = getESSymbolLikeTypeForNode(declaration);
    }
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

void Checker::reportImplicitAny(ast::Node* declaration, Type* t, WideningKind wideningKind) {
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
    case ast::Kind::Parameter: {
      auto* param = declaration->asParameterDeclaration();
      if (ast::isIdentifier(param->name())) {
        ast::Kind originalKeywordKind = scanner::stringToToken(param->name()->text());
        ast::Node* parent = declaration->parent;
        if (ast::isCallSignatureDeclaration(parent) || ast::isMethodSignatureDeclaration(parent) ||
            ast::isFunctionTypeNode(parent)) {
          auto params = parent->parameters();
          auto it = std::ranges::find(params, declaration);
          if (it != params.end() && (ast::isTypeNodeKind(originalKeywordKind) ||
                                     resolveName(declaration, param->name()->text(), ast::SymbolFlags::Type, nullptr,
                                                 true /*isUse*/, false /*excludeGlobals*/) != nullptr)) {
            std::string newName = "arg" + std::to_string(std::distance(params.begin(), it));
            std::string typeName =
                scanner::declarationNameToString(param->name()) + (param->dotDotDotToken != nullptr ? "[]" : "");
            errorOrSuggestion(noImplicitAny_, declaration,
                              diagnostics::Parameter_has_a_name_but_no_type_Did_you_mean_0_Colon_1,
                              {std::move(newName), std::move(typeName)});
            return;
          }
        }
      }
      if (param->dotDotDotToken != nullptr) {
        diagnostic = noImplicitAny_
                         ? &diagnostics::Rest_parameter_0_implicitly_has_an_any_type
                         : &diagnostics::
                               Rest_parameter_0_implicitly_has_an_any_type_but_a_better_type_may_be_inferred_from_usage;
      } else if (noImplicitAny_) {
        diagnostic = &diagnostics::Parameter_0_implicitly_has_an_1_type;
      } else {
        diagnostic = &diagnostics::Parameter_0_implicitly_has_an_1_type_but_a_better_type_may_be_inferred_from_usage;
      }
      break;
    }
    case ast::Kind::BindingElement:
      if (!noImplicitAny_) {
        return;
      }
      diagnostic = &diagnostics::Binding_element_0_implicitly_has_an_1_type;
      break;
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::MethodDeclaration:
    case ast::Kind::MethodSignature:
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
    case ast::Kind::FunctionExpression:
    case ast::Kind::ArrowFunction: {
      if (noImplicitAny_ && declaration->name() == nullptr) {
        if (wideningKind == WideningKind::GeneratorYield) {
          error(declaration,
                diagnostics::Generator_implicitly_has_yield_type_0_Consider_supplying_a_return_type_annotation,
                {std::move(typeAsString)});
        } else {
          error(declaration,
                diagnostics::Function_expression_which_lacks_return_type_annotation_implicitly_has_an_0_return_type,
                {std::move(typeAsString)});
        }
        return;
      }
      if (!noImplicitAny_) {
        diagnostic = &diagnostics::X_0_implicitly_has_an_1_return_type_but_a_better_type_may_be_inferred_from_usage;
      } else if (core::hasFlag(declaration->flags, ast::NodeFlags::Reparsed)) {
        std::string name = scanner::declarationNameToString(ast::getNameOfDeclaration(declaration));
        if (!name.empty()) {
          error(declaration, diagnostics::X_0_which_lacks_return_type_annotation_implicitly_has_an_1_return_type,
                {std::move(name), std::move(typeAsString)});
        } else {
          error(declaration,
                diagnostics::This_overload_implicitly_returns_the_type_0_because_it_lacks_a_return_type_annotation,
                {std::move(typeAsString)});
        }
        return;
      } else if (wideningKind == WideningKind::GeneratorYield) {
        diagnostic = &diagnostics::X_0_which_lacks_return_type_annotation_implicitly_has_an_1_yield_type;
      } else {
        diagnostic = &diagnostics::X_0_which_lacks_return_type_annotation_implicitly_has_an_1_return_type;
      }
      break;
    }
    case ast::Kind::MappedType:
      if (noImplicitAny_) {
        error(declaration, diagnostics::Mapped_object_type_implicitly_has_an_any_template_type);
      }
      return;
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

Type* Checker::getWidenedType(Type* t) { return getWidenedTypeWithContext(t, nullptr); }

Type* Checker::getWidenedTypeWithContext(Type* t, WideningContext* context) {
  if (core::hasFlag(t->objectFlags, ObjectFlags::RequiresWidening)) {
    if (context == nullptr) {
      CachedTypeKey key{CachedTypeKind::Widened, t->id};
      if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
        return found;
      }
    }
    Type* result = nullptr;
    if (core::hasFlag(t->flags, TypeFlags::Any | TypeFlags::Nullable)) {
      result = anyType_;
    } else if (isObjectLiteralType(t)) {
      result = getWidenedTypeOfObjectLiteral(t, context);
    } else if (core::hasFlag(t->flags, TypeFlags::Union)) {
      WideningContext ownedContext;
      WideningContext* unionContext = context;
      if (unionContext == nullptr) {
        auto members = t->types();
        ownedContext.siblings.assign(members.begin(), members.end());
        ownedContext.siblingsResolved = true;
        unionContext = &ownedContext;
      }
      auto members = t->types();
      std::vector<Type*> widenedTypes;
      widenedTypes.reserve(members.size());
      for (Type* member : members) {
        if (core::hasFlag(member->flags, TypeFlags::Nullable)) {
          widenedTypes.push_back(member);
        } else {
          widenedTypes.push_back(getWidenedTypeWithContext(member, unionContext));
        }
      }
      bool hasEmptyObj = std::ranges::any_of(widenedTypes, [this](Type* m) { return isEmptyObjectType(m); });
      result = getUnionTypeEx(widenedTypes, hasEmptyObj ? UnionReduction::Subtype : UnionReduction::Literal, nullptr,
                              nullptr);
    } else if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
      std::span<Type* const> types = t->types();
      std::vector<Type*> widened;
      widened.reserve(types.size());
      for (Type* m : types) {
        widened.push_back(getWidenedType(m));
      }
      result = getIntersectionType(widened);
    } else if (isArrayOrTupleType(t)) {
      std::span<Type* const> typeArguments = getTypeArguments(t);
      std::vector<Type*> widened;
      widened.reserve(typeArguments.size());
      for (Type* arg : typeArguments) {
        widened.push_back(getWidenedType(arg));
      }
      result = createTypeReference(t->target(), widened);
    }
    if (result != nullptr && context == nullptr) {
      result = cacheResult(interns_->cachedTypes_, CachedTypeKey{CachedTypeKind::Widened, t->id}, result);
    }
    return result != nullptr ? result : t;
  }
  return t;
}

Type* Checker::getWidenedTypeOfObjectLiteral(Type* t, WideningContext* context) {
  if (context != nullptr) {
    if (auto it = context->widenedTypes.find(t); it != context->widenedTypes.end()) {
      return it->second;
    }
  }
  ast::SymbolTable* members = ast::newSymbolTable(arena_);
  for (ast::Symbol* prop : getPropertiesOfObjectType(t)) {
    members->set(arena_, prop->name(), getWidenedProperty(prop, context));
  }
  if (context != nullptr) {
    for (ast::Symbol* prop : getPropertiesOfContext(context)) {
      if (members->get(prop->name()) == nullptr) {
        members->set(arena_, prop->name(), getUndefinedProperty(prop));
      }
    }
  }
  auto origInfos = getIndexInfosOfType(t);
  std::vector<IndexInfo*> widenedInfos;
  widenedInfos.reserve(origInfos.size());
  for (IndexInfo* info : origInfos) {
    Type* widenedValue = getWidenedType(info->valueType);
    if (widenedValue == info->valueType) {
      widenedInfos.push_back(info);
    } else {
      widenedInfos.push_back(
          newIndexInfo(info->keyType, widenedValue, info->isReadonly, info->declaration, info->components));
    }
  }
  Type* result = newAnonymousType(t->symbol, members, {}, {}, widenedInfos);
  result->objectFlags |= t->objectFlags & (ObjectFlags::JSLiteral | ObjectFlags::NonInferrableType);
  copySpreadOrder(t, result);
  if (context != nullptr && context->parent != nullptr) {
    context->widenedTypes[t] = result;
  }
  return result;
}

ast::Symbol* Checker::getWidenedProperty(ast::Symbol* prop, WideningContext* context) {
  if (!core::hasFlag(prop->flags(), ast::SymbolFlags::Property)) {
    return prop;
  }
  Type* original = getTypeOfSymbol(prop);
  WideningContext* propContext = context != nullptr ? getWideningChildContext(context, prop->name()) : nullptr;
  Type* widened = getWidenedTypeWithContext(original, propContext);
  if (widened == original) {
    return prop;
  }
  return createSymbolWithType(prop, widened);
}

std::span<ast::Symbol* const> Checker::getPropertiesOfContext(WideningContext* context) {
  if (!context->propertiesResolved) {
    context->propertiesResolved = true;
    ast::SymbolTable* names = ast::newSymbolTable(arena_);
    for (Type* t : getSiblingsOfContext(context)) {
      if (isObjectLiteralType(t) && !core::hasFlag(t->objectFlags, ObjectFlags::ContainsSpread)) {
        for (ast::Symbol* prop : getPropertiesOfType(t)) {
          names->set(arena_, prop->name(), prop);
        }
      }
    }
    context->resolvedProperties.reserve(names->size());
    for (size_t i = 0; i < names->size(); ++i) {
      context->resolvedProperties.push_back(names->symbolAt(i));
    }
  }
  return context->resolvedProperties;
}

std::span<Type* const> Checker::getSiblingsOfContext(WideningContext* context) {
  if (!context->siblingsResolved) {
    context->siblingsResolved = true;
    if (context->parent != nullptr) {
      for (Type* t : getSiblingsOfContext(context->parent)) {
        if (isObjectLiteralType(t)) {
          ast::Symbol* prop = getPropertyOfObjectType(t, context->propertyName);
          if (prop != nullptr) {
            Type* slot = nullptr;
            for (Type* dist : getTypeOfSymbol(prop)->distributed(slot)) {
              context->siblings.push_back(dist);
            }
          }
        }
      }
    }
  }
  return context->siblings;
}

ast::Symbol* Checker::getUndefinedProperty(ast::Symbol* prop) {
  if (auto found = interns_->undefinedProperties_.find(prop); found != nullptr) {
    return found;
  }
  ast::Symbol* result = createSymbolWithType(prop, undefinedOrMissingType_);
  result->setFlags(result->flags() | ast::SymbolFlags::Optional);
  result = interns_->undefinedProperties_.insert(prop, result);
  return result;
}

Type* Checker::getDeclaredTypeOfTypeAlias(ast::Symbol* symbol) {
  auto compute = [&]() -> Type* {
    ast::Node* declaration = nullptr;
    for (ast::Node* d : symbol->declarations()) {
      if (ast::isTypeOrJSTypeAliasDeclaration(d)) {
        declaration = d;
        break;
      }
    }
    TSPP_ASSERT(declaration != nullptr, "TypeAlias symbol missing declaration");
    Type* t = getTypeFromTypeNode(declaration->type());
    if (popTypeResolution()) {
      std::vector<Type*> typeParameters = getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(symbol);
      if (!typeParameters.empty()) {
        // Initialize the instantiation cache for generic type aliases. The declared type corresponds to
        // an instantiation of the type alias with the type parameters supplied as type arguments.
        TypeAliasLinks* links = typeAliasLinks_.get(symbol);
        links->typeParameters = arena_.copyArray<Type*>(typeParameters);
        InstantiationMap* instantiations = newInstantiationMap();
        instantiations->insert(getTypeListKey(links->typeParameters), t);
        storeField(links->instantiations, instantiations);
      }
      if (t == intrinsicMarkerType_ && symbol->name() == "BuiltinIteratorReturn") {
        t = strictBuiltinIteratorReturn_ ? undefinedType_ : anyType_;
      }
    } else {
      ast::Node* errorNode = declaration->name() != nullptr ? declaration->name() : declaration;
      error(errorNode, diagnostics::Type_alias_0_circularly_references_itself, {symbolToString(symbol)});
      t = errorType_;
    }
    return t;
  };
  if (activeTask_ != nullptr) {
    if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
      if (uint32_t id = activeTask_->read(store_->typeAliases(), sk.file, sk.key); id != 0) {
        return storeTypeById(id);
      }
      if (TypeAliasLinks* existing = typeAliasLinks_.tryGet(symbol); existing != nullptr) {
        if (Type* published = loadPublished(existing->declaredType); published != nullptr) {
          recordLinkedResult(store_->typeAliases(), sk.file, sk.key, published->id);
          return published;
        }
      }
      TSPP_CENSUS_SYMBOL_MISS(TypeAlias, symbol);
      if (!pushTypeResolution(symbol, TypeSystemPropertyName::DeclaredType)) {
        return errorType_;
      }
      store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
      Type* t = compute();
      if (uint32_t id = activeTask_->read(store_->typeAliases(), sk.file, sk.key); id != 0) {
        return storeTypeById(id);
      }
      activeTask_->writeWithPayloads(store_->typeAliases(), sk.file, sk.key, t->id, frame.peek());
      frame.commitAndDrop();
      // compute() set up the alias's instantiation cache on the shared links; a task that computed the alias again
      // would replace it, and the instantiations already made would have twins. Publish the result so other tasks
      // reuse it.
      return shareInstantiationMaps_ ? publishOnce(typeAliasLinks_.get(symbol)->declaredType, t) : t;
    }
  } else if (hasCommittedToStore_) [[unlikely]] {
    if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
      if (uint32_t id = store::cellValue(store_->typeAliases().load(sk.key)); id != 0) {
        return storeTypeById(id);
      }
    }
  }
  TypeAliasLinks* links = typeAliasLinks_.get(symbol);
  if (links->declaredType == nullptr) {
    TSPP_CENSUS_SYMBOL_MISS(TypeAlias, symbol);
    if (!pushTypeResolution(symbol, TypeSystemPropertyName::DeclaredType)) {
      return errorType_;
    }
    Type* t = compute();
    if (links->declaredType == nullptr) {
      links->declaredType = t;
    }
  }
  return links->declaredType;
}

ast::SymbolTable* Checker::structuredGetMembers(StructuredType* t) {
  ast::SymbolTable* members = structuredMembers(t);
  if (members == nullptr) {
    if (std::span<ast::Symbol* const> properties = structuredGetProperties(t); !properties.empty()) {
      members = ast::newSymbolTableWithCapacity(arena_, properties.size());
      for (ast::Symbol* member : properties) {
        members->set(arena_, member->name(), member);
      }
      setStructuredMembers(t, members);
    }
  }
  return members;
}

ast::Symbol* Checker::structuredGetMember(StructuredType* t, std::string_view name) {
  if (ast::SymbolTable* members = structuredMembers(t); members != nullptr) {
    return members->get(name);
  }
  LazyState* lazy = structuredLazyState(t);
  if (lazy == nullptr) {
    return nullptr;
  }
  int32_t index = lazy->layout->members == nullptr ? -1 : lazy->layout->members->find(name);
  if (index < 0) {
    return nullptr;
  }
  return structuredGetPropertyAt(t, static_cast<size_t>(index));
}

ast::Symbol* Checker::structuredGetPropertyAt(StructuredType* t, size_t index) {
  LazyState* lazy = structuredLazyState(t);
  if (lazy == nullptr) {
    return structuredProperties(t)[index];
  }
  if (shareInstantiationMaps_ && store_ != nullptr && !usesOverlay(t)) {
    return structuredGetPropertyAtShared(t, index, lazy);
  }
  auto props = structuredProperties(t);
  if (props.empty()) {
    size_t n = ast::symbolTableSize(lazy->layout->members);
    props = arena_.makeArray<ast::Symbol*>(n);
    setStructuredProperties(t, props);
  }
  ast::Symbol* member = props[index];
  if (member == nullptr) {
    ast::Symbol* symbol = lazy->layout->members->symbolAt(index);
    int32_t baseIndex = lazy->layout->baseIndex(index);
    if (baseIndex < 0) {
      member = instantiateSymbol(symbol, lazy->mapper);
    } else {
      member = getPropertyOfType(lazy->baseTypes[static_cast<size_t>(baseIndex)], symbol->name());
    }
    ensureMutableStructuredProperties(t)[index] = member;
  }
  return member;
}

// Enumeration hands out an ordinary span. Until then, guard the partial array with the type's stripe and
// compute each missing member outside the lock, since that can recurse into other types.
ast::Symbol* Checker::structuredGetPropertyAtShared(StructuredType* t, size_t index, LazyState* lazy) {
  if (loadField(lazy->propertiesResolved)) {
    return t->properties[index];
  }
  auto& stripe = store_->stripe(t);
  ast::Symbol** slot;
  {
    std::lock_guard lock(stripe);
    if (t->properties.empty()) {
      t->properties = arena_.makeArray<ast::Symbol*>(ast::symbolTableSize(lazy->layout->members));
    }
    // Re-entering member resolution can replace the array. Finish the slot we started with.
    slot = &t->properties[index];
    if (*slot != nullptr) {
      return *slot;
    }
  }
  ast::Symbol* symbol = lazy->layout->members->symbolAt(index);
  int32_t baseIndex = lazy->layout->baseIndex(index);
  ast::Symbol* member = baseIndex < 0
                            ? instantiateSymbol(symbol, lazy->mapper)
                            : getPropertyOfType(lazy->baseTypes[static_cast<size_t>(baseIndex)], symbol->name());
  std::lock_guard lock(stripe);
  if (*slot == nullptr && !loadField(lazy->propertiesResolved)) {
    *slot = member;
  }
  return *slot;
}

std::span<ast::Symbol* const> Checker::structuredGetProperties(StructuredType* t) {
  if (LazyState* lazy = structuredLazyState(t); lazy != nullptr && !loadField(lazy->propertiesResolved)) {
    size_t n = ast::symbolTableSize(lazy->layout->members);
    for (size_t i = 0; i < n; ++i) {
      structuredGetPropertyAt(t, i);
    }
    if (shareInstantiationMaps_ && store_ != nullptr && !usesOverlay(t)) {
      std::lock_guard lock(store_->stripe(t));
      storeField(lazy->propertiesResolved, true);
    } else {
      storeField(ensureMutableStructuredLazyState(t)->propertiesResolved, true);
    }
  }
  auto props = structuredProperties(t);
  return {props.data(), props.size()};
}

std::span<ast::Symbol* const> Checker::getPropertiesOfType(Type* t) {
  t = getReducedApparentType(t);
  if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
    return getPropertiesOfUnionOrIntersectionType(t);
  }
  return getPropertiesOfObjectType(t);
}

std::span<ast::Symbol* const> Checker::getPropertiesOfUnionOrIntersectionType(Type* t) {
  UnionOrIntersectionType* d = t->asUnionOrIntersectionType();
  if (shareInstantiationMaps_ && store_ != nullptr && !usesOverlay(t)) {
    // Tasks on several threads may resolve the properties at once. The list is two words, so it is published by
    // a bit set after it: the first task to finish installs its list under a lock, and the others use that one.
    if ((t->lazyObjectFlags.load(std::memory_order_acquire) & Type::kUnionPropertiesCompleteBit) != 0) [[likely]] {
      return d->resolvedProperties;
    }
    std::span<ast::Symbol* const> resolved = resolvePropertiesOfUnionOrIntersectionType(t);
    std::lock_guard lock(store_->stripe(t));
    if ((t->lazyObjectFlags.load(std::memory_order_acquire) & Type::kUnionPropertiesCompleteBit) != 0) {
      return d->resolvedProperties;
    }
    d->resolvedProperties = resolved;
    t->lazyObjectFlags.fetch_or(Type::kUnionPropertiesCompleteBit, std::memory_order_release);
    return resolved;
  }
  auto resolved = unionResolvedProperties(d);
  if (resolved.data() == nullptr) {
    resolved = resolvePropertiesOfUnionOrIntersectionType(t);
    setUnionResolvedProperties(d, resolved);
  }
  return resolved;
}

std::span<ast::Symbol* const> Checker::resolvePropertiesOfUnionOrIntersectionType(Type* t) {
  UnionOrIntersectionType* d = t->asUnionOrIntersectionType();
  std::span<ast::Symbol* const> resolved;
  {
    ankerl::unordered_dense::set<std::string_view> checked;
    std::vector<ast::Symbol*> props;
    std::span<Type* const> types = d->types;
    Type* smallestTypeStorage = nullptr;
    if (core::hasFlag(t->flags, TypeFlags::Union)) {
      // Find the constituent type of the union with the fewest properties and no index signature. This type will be
      // used as the representative for checking properties of the union, as all properties must be present in all
      // constituent types.
      Type* smallestType = nullptr;
      size_t smallestPropertyCount = 0;
      for (Type* current : d->types) {
        if (getIndexInfosOfType(current).empty()) {
          if (size_t count = getPropertyCountOfType(current);
              smallestType == nullptr || count < smallestPropertyCount) {
            smallestType = current;
            smallestPropertyCount = count;
            if (count == 0) {
              break;
            }
          }
        }
      }
      if (smallestType != nullptr) {
        smallestTypeStorage = smallestType;
        types = std::span<Type* const>(&smallestTypeStorage, 1);
      }
    }
    for (Type* current : types) {
      for (ast::Symbol* prop : getPropertiesOfType(current)) {
        if (checked.insert(prop->name()).second) {
          ast::Symbol* combinedProp = getPropertyOfUnionOrIntersectionType(
              t, prop->name(), core::hasFlag(t->flags, TypeFlags::Intersection) /*skipObjectFunctionPropertyAugment*/);
          if (combinedProp != nullptr) {
            props.push_back(combinedProp);
          }
        }
      }
    }
    std::span<ast::Symbol*> copied = arena_.makeArray<ast::Symbol*>(props.size());
    std::ranges::copy(props, copied.begin());
    // A non-null data pointer marks the properties as resolved, even when empty.
    static ast::Symbol* const kEmptyMarker = nullptr;
    resolved = props.empty() ? std::span<ast::Symbol* const>(&kEmptyMarker, 0)
                             : std::span<ast::Symbol* const>(copied.data(), copied.size());
  }
  return resolved;
}

std::span<ast::Symbol* const> Checker::getPropertiesOfObjectType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Object)) {
    return structuredGetProperties(resolveStructuredTypeMembers(t));
  }
  return {};
}

std::span<ast::Symbol* const> Checker::getLayoutPropertiesOfType(Type* t) {
  t = getReducedApparentType(t);
  LazyState* lazy = getLazyStateOfType(t);
  if (lazy == nullptr) {
    return getPropertiesOfType(t);
  }
  return lazy->layout->properties();
}

size_t Checker::getPropertyCountOfType(Type* t) {
  t = getReducedApparentType(t);
  if (LazyState* lazy = getLazyStateOfType(t); lazy != nullptr) {
    return ast::symbolTableSize(lazy->layout->members);
  }
  return getPropertiesOfType(t).size();
}

LazyState* Checker::getLazyStateOfType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Object)) {
    return structuredLazyState(resolveStructuredTypeMembers(t));
  }
  return nullptr;
}

ast::Symbol* Checker::getPropertyOfType(Type* t, std::string_view name) {
  return getPropertyOfTypeEx(t, name, false /*skipObjectFunctionPropertyAugment*/, false /*includeTypeOnlyMembers*/);
}

ast::Symbol* Checker::getPropertyOfTypeEx(Type* t, std::string_view name, bool skipObjectFunctionPropertyAugment,
                                          bool includeTypeOnlyMembers) {
  t = getReducedApparentType(t);
  if (core::hasFlag(t->flags, TypeFlags::Object)) {
    if (!core::hasFlag(typeObjectFlags(t), ObjectFlags::MembersResolved) && !resolvingObjectTypeStack_.empty()) {
      if (ast::Symbol* symbol = getDeclaredPropertyOfResolvingType(t, name); symbol != nullptr) {
        return symbol;
      }
    }
    StructuredType* resolved = resolveStructuredTypeMembers(t);
    ast::Symbol* symbol = structuredGetMember(resolved, name);
    if (symbol != nullptr) {
      if (!includeTypeOnlyMembers && t->symbol != nullptr &&
          core::hasFlag(t->symbol->flags(), ast::SymbolFlags::ValueModule)) {
        if (const ModuleSymbolLinks* modLinks = moduleSymbolLinks_.tryGet(t->symbol);
            modLinks != nullptr && loadField(modLinks->resolvedExports) != nullptr &&
            modLinks->typeOnlyExportStarMap.contains(std::string(name))) {
          return nullptr;
        }
      }
      if (symbolIsValueEx(symbol, includeTypeOnlyMembers)) {
        return symbol;
      }
    }
    if (skipObjectFunctionPropertyAugment) {
      return nullptr;
    }
    Type* functionType = nullptr;
    if (t == anyFunctionType_) {
      functionType = globalFunctionType_;
    } else if (const StructuredTypeExtra* extra = structuredExtra(resolved); extra != nullptr) {
      if (extra->callSignatureCount != 0) {
        functionType = globalCallableFunctionType_;
      } else if (!extra->signatures.empty()) {
        functionType = globalNewableFunctionType_;
      }
    }
    if (functionType != nullptr) {
      symbol = getPropertyOfObjectType(functionType, name);
      if (symbol != nullptr) {
        return symbol;
      }
    }
    return getPropertyOfObjectType(globalObjectType_, name);
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    if (ast::Symbol* prop = getPropertyOfUnionOrIntersectionType(t, name, true /*skipObjectFunctionPropertyAugment*/);
        prop != nullptr) {
      return prop;
    }
    if (!skipObjectFunctionPropertyAugment) {
      return getPropertyOfUnionOrIntersectionType(t, name, skipObjectFunctionPropertyAugment);
    }
    return nullptr;
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    return getPropertyOfUnionOrIntersectionType(t, name, skipObjectFunctionPropertyAugment);
  }
  return nullptr;
}

ast::Symbol* Checker::getPropertyOfUnionOrIntersectionType(Type* t, std::string_view name,
                                                           bool skipObjectFunctionPropertyAugment) {
  ast::Symbol* prop = getUnionOrIntersectionProperty(t, name, skipObjectFunctionPropertyAugment);
  // We need to filter out partial properties in union types
  if (prop != nullptr && core::hasFlag(prop->checkFlags(), ast::CheckFlags::ReadPartial)) {
    return nullptr;
  }
  return prop;
}

// Return the symbol for a given property in a union or intersection type, or undefined if the property
// does not exist in any constituent type. Note that the returned property may only be present in some
// constituents, in which case the isPartial flag is set when the containing type is union type. We need
// these partial properties when identifying discriminant properties, but otherwise they are filtered out
// and do not appear to be present in the union type.
ast::Symbol* Checker::getUnionOrIntersectionProperty(Type* t, std::string_view name,
                                                     bool skipObjectFunctionPropertyAugment) {
  if (shareInstantiationMaps_ && store_ != nullptr && !usesOverlay(t)) {
    // Tasks share a union's property caches, which are symbol tables: read and add to them under a lock. Two tasks
    // may make the same property at once; both go on with the one added first.
    UnionOrIntersectionType* data = t->asUnionOrIntersectionType();
    {
      std::lock_guard lock(store_->stripe(t));
      if (ast::Symbol* prop = getCachedUnionOrIntersectionProperty(data, name, skipObjectFunctionPropertyAugment);
          prop != nullptr) {
        return prop;
      }
    }
    ast::Symbol* prop = createUnionOrIntersectionProperty(t, name, skipObjectFunctionPropertyAugment);
    if (prop != nullptr) {
      std::lock_guard lock(store_->stripe(t));
      ast::SymbolTable* table = ensureUnionPropertyCache(data, skipObjectFunctionPropertyAugment);
      if (ast::Symbol* existing = table->get(name); existing != nullptr) {
        return existing;
      }
      table->set(arena_, name, prop);
    }
    return prop;
  }
  UnionOrIntersectionType* data = t->asUnionOrIntersectionType();
  if (ast::Symbol* prop = getCachedUnionOrIntersectionProperty(data, name, skipObjectFunctionPropertyAugment);
      prop != nullptr) {
    return prop;
  }
  ast::Symbol* prop = createUnionOrIntersectionProperty(t, name, skipObjectFunctionPropertyAugment);
  if (prop != nullptr) {
    ast::SymbolTable* table = ensureUnionPropertyCache(data, skipObjectFunctionPropertyAugment);
    table->set(arena_, name, prop);
  }
  return prop;
}

ast::Symbol* Checker::getCachedUnionOrIntersectionProperty(UnionOrIntersectionType* data, std::string_view name,
                                                           bool skipObjectFunctionPropertyAugment) {
  if (skipObjectFunctionPropertyAugment) {
    if (ast::Symbol* prop = ast::symbolTableGet(unionPropertyCache(data, true), name); prop != nullptr) {
      return prop;
    }
  } else {
    if (ast::Symbol* prop = ast::symbolTableGet(unionPropertyCache(data, false), name); prop != nullptr) {
      return prop;
    }
    // Complete non-augmented properties are also valid for augmented
    // lookup. Share the entry instead of retaining it in both tables.
    if (ast::Symbol* prop = ast::symbolTableGet(unionPropertyCache(data, true), name);
        prop != nullptr && !core::hasFlag(prop->checkFlags(), ast::CheckFlags::Partial)) {
      return prop;
    }
  }
  return nullptr;
}

std::pair<ast::Symbol*, bool> Checker::getValueMemberOfResolvedObjectType(Type* t, std::string_view name,
                                                                          bool skipObjectFunctionPropertyAugment) {
  if (t->flags != TypeFlags::Object || core::hasFlag(typeObjectFlags(t), ObjectFlags::Mapped) ||
      !membersResolvedForReader(t) ||
      (t->symbol != nullptr && core::hasFlag(t->symbol->flags(), ast::SymbolFlags::ValueModule))) {
    return {nullptr, false};
  }
  ast::Symbol* prop = structuredGetMember(t->asStructuredType(), name);
  if (prop == nullptr) {
    return {nullptr, skipObjectFunctionPropertyAugment};
  }
  return {prop, core::hasFlag(prop->flags(), ast::SymbolFlags::Value)};
}

ast::Symbol* Checker::createUnionOrIntersectionProperty(Type* containingType, std::string_view name,
                                                        bool skipObjectFunctionPropertyAugment) {
  ast::SymbolFlags propFlags = ast::SymbolFlags::None;
  ast::Symbol* singleProp = nullptr;
  std::vector<ast::Symbol*> propSet;
  std::vector<Type*> indexTypes;
  bool isUnion = core::hasFlag(containingType->flags, TypeFlags::Union);
  // Flags we want to propagate to the result if they exist in all source symbols
  ast::CheckFlags checkFlags = isUnion ? ast::CheckFlags::None : ast::CheckFlags::Readonly;
  ast::SymbolFlags optionalFlag = isUnion ? ast::SymbolFlags::None : ast::SymbolFlags::Optional;
  ast::CheckFlags syntheticFlag = ast::CheckFlags::SyntheticMethod;
  bool mergedInstantiations = false;
  auto addToPropSet = [&](ast::Symbol* s) {
    if (std::ranges::find(propSet, s) == propSet.end()) {
      propSet.push_back(s);
    }
  };
  for (Type* current : containingType->types()) {
    Type* t = current;
    ast::Symbol* prop = nullptr;
    if (auto [member, ok] = getValueMemberOfResolvedObjectType(current, name, skipObjectFunctionPropertyAugment); ok) {
      prop = member;
    } else {
      t = getApparentType(current);
      if (isErrorType(t) || core::hasFlag(t->flags, TypeFlags::Never)) {
        continue;
      }
      prop = getPropertyOfTypeEx(t, name, skipObjectFunctionPropertyAugment, false);
    }
    if (prop != nullptr) {
      ast::ModifierFlags modifiers = getDeclarationModifierFlagsFromSymbol(prop);
      ast::ModifierFlags writeModifiers = getDeclarationModifierFlagsFromSymbolEx(prop, true /*isWrite*/);
      if (core::hasFlag(prop->flags(), ast::SymbolFlags::ClassMember)) {
        if (isUnion) {
          optionalFlag |= prop->flags() & ast::SymbolFlags::Optional;
        } else {
          optionalFlag &= prop->flags();
        }
      }
      if (singleProp == nullptr) {
        singleProp = prop;
        propFlags = core::hasFlag(prop->flags(), ast::SymbolFlags::Accessor)
                        ? prop->flags() & ast::SymbolFlags::Accessor
                        : ast::SymbolFlags::Property;
      } else if (prop != singleProp) {
        bool isInstantiation = getTargetSymbol(prop) == getTargetSymbol(singleProp);
        // If the symbols are instances of one another with identical types - consider the symbols
        // equivalent and just use the first one, which thus allows us to avoid eliding private
        // members when intersecting a (this-)instantiations of a class with its raw base or another instance
        if (isInstantiation && compareProperties(singleProp, prop, [](Type* s, Type* tt) {
                                 return s == tt ? Ternary::True : Ternary::False;
                               }) == Ternary::True) {
          // If we merged instantiations of a generic type, we replicate the symbol parent resetting behavior we
          // used to do when we recorded multiple distinct symbols so that we still get, eg, `Array<T>.length`
          // printed back and not `Array<string>.length` when we're looking at a `.length` access on a
          // `string[] | number[]`
          mergedInstantiations = singleProp->parent() != nullptr &&
                                 !getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(singleProp->parent()).empty();
        } else {
          if (propSet.empty()) {
            addToPropSet(singleProp);
          }
          addToPropSet(prop);
        }
        // classes created by mixins are represented as intersections
        // and overriding a property in a derived class redefines it completely at runtime
        // so a get accessor can't be merged with a set accessor in a base class,
        // for that reason the accessor flags are only used when they are the same in all constituents
        if (core::hasFlag(propFlags, ast::SymbolFlags::Accessor) &&
            (prop->flags() & ast::SymbolFlags::Accessor) != (propFlags & ast::SymbolFlags::Accessor)) {
          propFlags = (propFlags & ~ast::SymbolFlags::Accessor) | ast::SymbolFlags::Property;
        }
      }
      if (isUnion && isReadonlySymbol(prop)) {
        checkFlags |= ast::CheckFlags::Readonly;
      } else if (!isUnion && !isReadonlySymbol(prop)) {
        checkFlags &= ~ast::CheckFlags::Readonly;
      }
      if (core::hasFlag(modifiers, ast::ModifierFlags::Protected) &&
          !core::hasFlag(modifiers, ast::ModifierFlags::Public)) {
        checkFlags |= ast::CheckFlags::ContainsProtected;
      } else if (core::hasFlag(modifiers, ast::ModifierFlags::Private) &&
                 !core::hasFlag(modifiers, ast::ModifierFlags::Public)) {
        checkFlags |= ast::CheckFlags::ContainsPrivate;
      } else {
        checkFlags |= ast::CheckFlags::ContainsPublic;
      }
      if (core::hasFlag(writeModifiers, ast::ModifierFlags::Protected) &&
          !core::hasFlag(writeModifiers, ast::ModifierFlags::Public)) {
        checkFlags |= ast::CheckFlags::ContainsWriteProtected;
      } else if (core::hasFlag(writeModifiers, ast::ModifierFlags::Private) &&
                 !core::hasFlag(writeModifiers, ast::ModifierFlags::Public)) {
        checkFlags |= ast::CheckFlags::ContainsWritePrivate;
      } else {
        checkFlags |= ast::CheckFlags::ContainsWritePublic;
      }
      if (core::hasFlag(modifiers, ast::ModifierFlags::Static)) {
        checkFlags |= ast::CheckFlags::ContainsStatic;
      }
      if (!isPrototypeProperty(prop)) {
        syntheticFlag = ast::CheckFlags::SyntheticProperty;
      }
    } else if (isUnion) {
      IndexInfo* indexInfo = !isLateBoundName(name) ? getApplicableIndexInfoForName(t, name) : nullptr;
      if (indexInfo != nullptr) {
        propFlags = (propFlags & ~ast::SymbolFlags::Accessor) | ast::SymbolFlags::Property;
        checkFlags |=
            ast::CheckFlags::WritePartial | (indexInfo->isReadonly ? ast::CheckFlags::Readonly : ast::CheckFlags::None);
        if (isTupleType(t)) {
          Type* indexType = getRestTypeOfTupleType(t);
          indexTypes.push_back(indexType != nullptr ? indexType : undefinedType_);
        } else {
          indexTypes.push_back(indexInfo->valueType);
        }
      } else if (isObjectLiteralType(t) && !core::hasFlag(t->objectFlags, ObjectFlags::ContainsSpread)) {
        checkFlags |= ast::CheckFlags::WritePartial;
        indexTypes.push_back(undefinedType_);
      } else {
        checkFlags |= ast::CheckFlags::ReadPartial;
      }
    }
  }
  if (singleProp == nullptr) {
    // No property was found
    return nullptr;
  }
  if (isUnion && (!propSet.empty() || core::hasFlag(checkFlags, ast::CheckFlags::Partial)) &&
      core::hasFlag(checkFlags, ast::CheckFlags::ContainsPrivate | ast::CheckFlags::ContainsProtected |
                                    ast::CheckFlags::ContainsWritePrivate | ast::CheckFlags::ContainsWriteProtected) &&
      !(!propSet.empty() && hasCommonDeclaration(propSet))) {
    // A property in a union has a private or protected declaration in one constituent, but is missing
    // or has a different declaration in another constituent. If the private or protected declaration is
    // for reading, we don't create a property.
    if (core::hasFlag(checkFlags, ast::CheckFlags::ContainsPrivate | ast::CheckFlags::ContainsProtected)) {
      return nullptr;
    }
    // Otherwise, if the private or protected declaration is for writing, reduce accessibility to that of
    // the most restricted constituent.
    if (core::hasFlag(checkFlags, ast::CheckFlags::ContainsWritePrivate)) {
      checkFlags &= ~(ast::CheckFlags::ContainsWritePublic | ast::CheckFlags::ContainsWriteProtected);
    } else if (core::hasFlag(checkFlags, ast::CheckFlags::ContainsWriteProtected)) {
      checkFlags &= ~ast::CheckFlags::ContainsWritePublic;
    }
  }
  if (propSet.empty() && !core::hasFlag(checkFlags, ast::CheckFlags::ReadPartial) && indexTypes.empty()) {
    if (!mergedInstantiations) {
      return singleProp;
    }
    // No symbol from a union/intersection should have a `.parent` set (since unions/intersections don't act as
    // symbol parents) Unless that parent is "reconstituted" from the "first value declaration" on the symbol (which
    // is likely different than its instantiated parent!) They also have a `.containingType` set, which affects some
    // services endpoints behavior, like `getRootSymbol`
    Type* singlePropType = nullptr;
    TypeMapper* singlePropMapper = nullptr;
    if (core::hasFlag(singleProp->flags(), ast::SymbolFlags::Transient)) {
      ValueSymbolLinks* links = valueSymbolLinks_.get(singleProp);
      singlePropType = links->resolvedType;
      singlePropMapper = links->mapper;
    }
    ast::Symbol* clone = createSymbolWithType(singleProp, singlePropType);
    if (singleProp->valueDeclaration() != nullptr) {
      clone->setParent(singleProp->valueDeclaration()->declarationData()->symbol->parent());
    }
    ValueSymbolLinks* links = valueSymbolLinks_.get(clone);
    setValueSymbolContainingType(arena_, links, containingType);
    links->mapper = singlePropMapper;
    setValueSymbolWriteType(arena_, links, getWriteTypeOfSymbol(singleProp));
    return clone;
  }
  if (propSet.empty()) {
    addToPropSet(singleProp);
  }
  std::vector<ast::Node*> declarations;
  Type* firstType = nullptr;
  Type* nameType = nullptr;
  std::vector<Type*> propTypes;
  std::vector<Type*> writeTypes;
  bool hasWriteTypes = false;
  ast::Node* firstValueDeclaration = nullptr;
  bool hasNonUniformValueDeclaration = false;
  for (ast::Symbol* prop : propSet) {
    if (firstValueDeclaration == nullptr) {
      firstValueDeclaration = prop->valueDeclaration();
    } else if (prop->valueDeclaration() != nullptr && prop->valueDeclaration() != firstValueDeclaration) {
      hasNonUniformValueDeclaration = true;
    }
    for (ast::Node* declaration : prop->declarations()) {
      if (std::ranges::find(declarations, declaration) == declarations.end()) {
        declarations.push_back(declaration);
      }
    }
    Type* t = getTypeOfSymbol(prop);
    if (firstType == nullptr) {
      firstType = t;
      const ValueSymbolLinks* propLinks = valueSymbolLinks_.tryGet(prop);
      nameType = propLinks != nullptr ? propLinks->getNameType() : nullptr;
    }
    Type* writeType = getWriteTypeOfSymbol(prop);
    if (hasWriteTypes || writeType != t) {
      if (!hasWriteTypes) {
        writeTypes = propTypes;
        hasWriteTypes = true;
      }
      writeTypes.push_back(writeType);
    }
    if (t != firstType) {
      checkFlags |= ast::CheckFlags::HasNonUniformType;
    }
    if (isLiteralType(t) || isPatternLiteralType(t)) {
      checkFlags |= ast::CheckFlags::HasLiteralType;
    }
    if (core::hasFlag(t->flags, TypeFlags::Never) && t != uniqueLiteralType_) {
      checkFlags |= ast::CheckFlags::HasNeverType;
    }
    propTypes.push_back(t);
  }
  propTypes.insert(propTypes.end(), indexTypes.begin(), indexTypes.end());
  ast::Symbol* result = newSymbolEx(propFlags | optionalFlag, name, checkFlags | syntheticFlag);
  result->setDeclarations(arena_, declarations);
  if (!hasNonUniformValueDeclaration && firstValueDeclaration != nullptr) {
    result->setValueDeclaration(firstValueDeclaration);
    // Inherit information about parent type.
    result->setParent(firstValueDeclaration->declarationData()->symbol->parent());
  }
  ValueSymbolLinks* links = valueSymbolLinks_.get(result);
  setValueSymbolContainingType(arena_, links, containingType);
  setValueSymbolNameType(arena_, links, nameType);
  if (propTypes.size() > 2) {
    // When `propTypes` has the potential to explode in size when normalized, defer normalization until absolutely
    // needed
    result->setCheckFlags(result->checkFlags() | ast::CheckFlags::DeferredType);
    DeferredSymbolLinks* deferred = deferredSymbolLinks_.get(result);
    deferred->parent = containingType;
    deferred->constituents = arena_.copyArray<Type*>(propTypes);
    if (hasWriteTypes) {
      deferred->writeConstituents = arena_.copyArray<Type*>(writeTypes);
    }
    return result;
  }
  if (isUnion) {
    links->resolvedType = getUnionType(propTypes);
  } else {
    links->resolvedType = getIntersectionType(propTypes);
  }
  if (hasWriteTypes) {
    setValueSymbolWriteType(arena_, links, isUnion ? getUnionType(writeTypes) : getIntersectionType(writeTypes));
  }
  return result;
}

bool Checker::hasCommonDeclaration(std::span<ast::Symbol* const> symbols) {
  std::vector<ast::Node*> commonDeclarations;
  bool initialized = false;
  for (ast::Symbol* symbol : symbols) {
    if (symbol->declarations().empty()) {
      return false;
    }
    if (!initialized) {
      commonDeclarations.assign(symbol->declarations().begin(), symbol->declarations().end());
      initialized = true;
      continue;
    }
    std::erase_if(commonDeclarations, [&](ast::Node* d) {
      return std::ranges::find(symbol->declarations(), d) == symbol->declarations().end();
    });
    if (commonDeclarations.empty()) {
      return false;
    }
  }
  return !commonDeclarations.empty();
}

ast::Symbol* Checker::getPropertyOfObjectType(Type* t, std::string_view name) {
  if (core::hasFlag(t->flags, TypeFlags::Object)) {
    StructuredType* resolved = resolveStructuredTypeMembers(t);
    ast::Symbol* symbol = structuredGetMember(resolved, name);
    if (symbol != nullptr && symbolIsValue(symbol)) {
      return symbol;
    }
  }
  return nullptr;
}

ast::Symbol* Checker::getDeclaredPropertyOfResolvingType(Type* t, std::string_view name) {
  for (size_t i = resolvingObjectTypeStack_.size(); i > 0; --i) {
    size_t idx = i - 1;
    if (resolvingObjectTypeStack_[idx].t == t) {
      ast::Symbol* resolved = ast::symbolTableGet(resolvingObjectTypeStack_[idx].resolvedMembers, name);
      if (resolved == nullptr) {
        InterfaceType* decl = resolveDeclaredMembers(getTargetType(t));
        if (ast::Symbol* symbol = ast::symbolTableGet(interfaceDeclaredMembers(decl), name);
            symbol != nullptr && isNamedMember(symbol, name)) {
          resolved = instantiateSymbol(symbol, resolvingObjectTypeStack_[idx].mapper);
        } else {
          // Copy the arena-backed span before recursive lookup, which may push onto
          // resolvingObjectTypeStack_ and reallocate its buffer.
          auto baseTypes = resolvingObjectTypeStack_[idx].baseTypes;
          for (Type* baseType : baseTypes) {
            if (ast::Symbol* baseSymbol = getPropertyOfTypeEx(baseType, name, true, false);
                baseSymbol != nullptr && !isStaticPrivateIdentifierProperty(baseSymbol)) {
              resolved = baseSymbol;
              break;
            }
          }
        }
        if (resolved != nullptr) {
          ResolvingObjectType& entry = resolvingObjectTypeStack_[idx];
          if (entry.resolvedMembers == nullptr) {
            entry.resolvedMembers = ast::newSymbolTableWithCapacity(arena_, 1);
          }
          entry.resolvedMembers->set(arena_, name, resolved);
        }
      }
      return resolved;
    }
  }
  return nullptr;
}

Type* Checker::getTypeOfPropertyOfType(Type* t, std::string_view name) {
  ast::Symbol* prop = getPropertyOfType(t, name);
  return prop != nullptr ? getTypeOfSymbol(prop) : nullptr;
}

std::span<Signature* const> Checker::getSignaturesOfType(Type* t, SignatureKind kind) {
  return getSignaturesOfStructuredType(getReducedApparentType(t), kind);
}

std::span<Signature* const> Checker::getSignaturesOfStructuredType(Type* t, SignatureKind kind) {
  if (!core::hasFlag(t->flags, TypeFlags::StructuredType) ||
      core::hasFlag(t->objectFlags, ObjectFlags::Mapped | ObjectFlags::ReverseMapped)) {
    return {};
  }
  StructuredType* resolved = resolveStructuredTypeMembers(t);
  return kind == SignatureKind::Call ? structuredCallSignatures(resolved) : structuredConstructSignatures(resolved);
}

Signature* Checker::getSingleCallSignature(Type* t) { return getSingleSignature(t, SignatureKind::Call, false); }

Signature* Checker::getSingleCallOrConstructSignature(Type* t) {
  if (Signature* callSig = getSingleSignature(t, SignatureKind::Call, false /*allowMembers*/); callSig != nullptr) {
    return callSig;
  }
  return getSingleSignature(t, SignatureKind::Construct, false /*allowMembers*/);
}

Signature* Checker::getSingleSignature(Type* t, SignatureKind kind, bool allowMembers) {
  if (core::hasFlag(t->flags, TypeFlags::Object)) {
    StructuredType* resolved = resolveStructuredTypeMembers(t);
    const StructuredTypeExtra* extra = structuredExtra(resolved);
    if (extra != nullptr && (allowMembers || (!structuredHasProperties(resolved) && extra->indexInfos.empty()))) {
      auto callSigs = extra->signatures.subspan(0, static_cast<size_t>(extra->callSignatureCount));
      auto constructSigs = extra->signatures.subspan(static_cast<size_t>(extra->callSignatureCount));
      if (kind == SignatureKind::Call && callSigs.size() == 1 && constructSigs.empty()) {
        return callSigs[0];
      }
      if (kind == SignatureKind::Construct && constructSigs.size() == 1 && callSigs.empty()) {
        return constructSigs[0];
      }
    }
  }
  return nullptr;
}

std::span<IndexInfo* const> Checker::getIndexInfosOfType(Type* t) {
  return getIndexInfosOfStructuredType(getReducedApparentType(t));
}

std::span<IndexInfo* const> Checker::getIndexInfosOfStructuredType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::StructuredType)) {
    return structuredIndexInfos(resolveStructuredTypeMembers(t));
  }
  return {};
}

IndexInfo* Checker::getIndexInfoOfType(Type* t, Type* keyType) {
  return findIndexInfo(getIndexInfosOfType(t), keyType);
}

Type* Checker::getIndexTypeOfType(Type* t, Type* keyType) {
  IndexInfo* info = getIndexInfoOfType(t, keyType);
  return info != nullptr ? info->valueType : nullptr;
}

Type* Checker::getIndexTypeOfTypeEx(Type* t, Type* keyType, Type* defaultType) {
  Type* result = getIndexTypeOfType(t, keyType);
  return result != nullptr ? result : defaultType;
}

IndexInfo* Checker::getApplicableIndexInfo(Type* t, Type* keyType) {
  return findApplicableIndexInfo(getIndexInfosOfType(t), keyType);
}

IndexInfo* Checker::getApplicableIndexInfoForName(Type* t, std::string_view name) {
  auto indexInfos = getIndexInfosOfType(t);
  if (indexInfos.empty()) {
    return nullptr;
  }
  if (isLateBoundName(name)) {
    return findApplicableIndexInfo(indexInfos, esSymbolType_);
  }
  return findApplicableIndexInfo(indexInfos, getStringLiteralType(name));
}

ast::Symbol* Checker::getSymbolAtLocation(ast::Node* node) {
  // set ignoreErrors: true because any lookups invoked by the API shouldn't cause any new errors
  return getSymbolAtLocation(ast::getReparsedNodeForNode(node), true /*ignoreErrors*/);
}

// Returns the symbol associated with a given AST node. Do *not* use this function in the checker itself! It should be
// used only by the language service and external tools. The semantics of the function are deliberately "fuzzy" and
// aim to just return *some* symbol for the node.
ast::Symbol* Checker::getSymbolAtLocation(ast::Node* node, bool ignoreErrors) {
  if (ast::isSourceFile(node)) {
    if (ast::isExternalOrCommonJSModule(node->asSourceFile())) {
      return getMergedSymbol(ast::nodeSymbol(node));
    }
    return nullptr;
  }
  ast::Node* parent = node->parent;
  ast::Node* grandParent = parent->parent;
  if (core::hasFlag(node->flags, ast::NodeFlags::InWithStatement)) {
    // We cannot answer semantic questions within a with block, do not proceed any further
    return nullptr;
  }
  if (ast::isDeclarationNameOrImportPropertyName(node)) {
    // This is a declaration, call getSymbolOfNode
    ast::Symbol* parentSymbol = getSymbolOfDeclaration(parent);
    if (ast::isImportOrExportSpecifier(parent) && parent->propertyName() == node) {
      return getImmediateAliasedSymbol(parentSymbol);
    }
    return parentSymbol;
  }
  if (ast::isLiteralComputedPropertyDeclarationName(node)) {
    return getSymbolOfDeclaration(grandParent);
  }
  if (ast::isIdentifier(node)) {
    if (isInRightSideOfImportOrExportAssignment(node)) {
      return getSymbolOfNameOrPropertyAccessExpression(node);
    }
    if (ast::isBindingElement(parent) && ast::isObjectBindingPattern(grandParent) && node == parent->propertyName()) {
      Type* typeOfPattern = getTypeOfNode(grandParent);
      if (ast::Symbol* propertyDeclaration = getPropertyOfType(typeOfPattern, node->text());
          propertyDeclaration != nullptr) {
        return propertyDeclaration;
      }
    } else if (ast::isMetaProperty(parent) && parent->name() == node) {
      auto* metaProp = parent->asMetaProperty();
      if (metaProp->keywordToken == ast::Kind::NewKeyword && node->text() == "target") {
        // `target` in `new.target`
        return checkNewTargetMetaProperty(parent)->symbol;
      }
      if (metaProp->keywordToken == ast::Kind::ImportKeyword && node->text() == "meta") {
        recordNotPorted("getSymbolAtLocation:importMeta");
        return nullptr;
      }
      // no other meta properties are valid syntax, thus no others should have symbols
      return nullptr;
    } else if (ast::isJSDocParameterTag(parent) && parent->name() == node) {
      recordNotPorted("getSymbolAtLocation:jsdocParameterTag");
      return nullptr;
    }
  }
  switch (node->kind) {
    case ast::Kind::Identifier:
    case ast::Kind::PrivateIdentifier:
    case ast::Kind::PropertyAccessExpression:
    case ast::Kind::QualifiedName:
      if (!ast::isThisInTypeQuery(node)) {
        return getSymbolOfNameOrPropertyAccessExpression(node);
      }
      [[fallthrough]];
    case ast::Kind::ThisKeyword: {
      ast::Node* container =
          ast::getThisContainer(node, false /*includeArrowFunctions*/, false /*includeClassComputedPropertyName*/);
      if (ast::isFunctionLike(container)) {
        Signature* sig = getSignatureFromDeclaration(container);
        if (ast::Symbol* thisParam = signatureThisParameter(sig); thisParam != nullptr) {
          return thisParam;
        }
      }
      if (ast::isInExpressionContext(node)) {
        return checkExpression(node)->symbol;
      }
      [[fallthrough]];
    }
    case ast::Kind::ThisType:
      return getTypeFromThisTypeNode(node)->symbol;
    case ast::Kind::SuperKeyword:
      return checkExpression(node)->symbol;
    case ast::Kind::ConstructorKeyword:
      // constructor keyword for an overload, should take us to the definition if it exist
      if (parent != nullptr && parent->kind == ast::Kind::Constructor) {
        return ast::nodeSymbol(parent->parent);
      }
      return nullptr;
    case ast::Kind::StringLiteral:
    case ast::Kind::NoSubstitutionTemplateLiteral:
      // 1). import x = require("./mo/*gotToDefinitionHere*/d")
      // 2). External module name in an import declaration
      // 3). Require in Javascript
      // 4). type A = import("./f/*gotToDefinitionHere*/oo")
      if ((ast::isExternalModuleImportEqualsDeclaration(grandParent) &&
           ast::getExternalModuleImportEqualsDeclarationExpression(grandParent) == node) ||
          ((parent->kind == ast::Kind::ImportDeclaration || parent->kind == ast::Kind::JSImportDeclaration ||
            parent->kind == ast::Kind::ExportDeclaration) &&
           ast::getExternalModuleName(parent) == node) ||
          ast::isVariableDeclarationInitializedToRequire(grandParent) || ast::isImportCall(parent) ||
          (ast::isLiteralTypeNode(parent) && ast::isLiteralImportTypeNode(grandParent) &&
           grandParent->asImportTypeNode()->argument == parent)) {
        return resolveExternalModuleName(node, node, ignoreErrors, getImportAttributesTypeForModuleSpecifier(node));
      }
      if (ast::isCallExpression(parent) && ast::isBindableObjectDefinePropertyCall(parent) &&
          parent->arguments()[1] == node) {
        return getSymbolOfDeclaration(parent);
      }
      [[fallthrough]];
    case ast::Kind::NumericLiteral: {
      // index access
      Type* objectType = nullptr;
      if (ast::isElementAccessExpression(parent)) {
        if (parent->asElementAccessExpression()->argumentExpression == node) {
          objectType = getTypeOfExpression(parent->expression());
        }
      } else if (ast::isLiteralTypeNode(parent) && ast::isIndexedAccessTypeNode(grandParent)) {
        objectType = getTypeFromTypeNode(grandParent->asIndexedAccessTypeNode()->objectType);
      }
      if (objectType != nullptr) {
        return getPropertyOfType(objectType, node->text());
      }
      return nullptr;
    }
    case ast::Kind::DefaultKeyword:
    case ast::Kind::FunctionKeyword:
    case ast::Kind::EqualsGreaterThanToken:
    case ast::Kind::ClassKeyword:
      return getSymbolOfNode(node->parent);
    case ast::Kind::ImportType:
      if (ast::isLiteralImportTypeNode(node)) {
        return getSymbolAtLocation(node->asImportTypeNode()->argument->asLiteralTypeNode()->literal, ignoreErrors);
      }
      return nullptr;
    case ast::Kind::ExportKeyword:
      if (ast::isExportAssignment(parent)) {
        TSPP_ASSERT(ast::nodeSymbol(parent) != nullptr, "Symbol should be defined");
        return ast::nodeSymbol(parent);
      }
      return nullptr;
    case ast::Kind::ImportKeyword:
      if (ast::isImportPhaseMetaProperty(node->parent)) {
        return nullptr;
      }
      [[fallthrough]];
    case ast::Kind::NewKeyword:
      if (ast::isMetaProperty(parent)) {
        return checkMetaPropertyKeyword(parent)->symbol;
      }
      return nullptr;
    case ast::Kind::InstanceOfKeyword:
      if (ast::isBinaryExpression(parent)) {
        Type* t = getTypeOfExpression(parent->asBinaryExpression()->right);
        Type* hasInstanceMethodType = getSymbolHasInstanceMethodOfObjectType(t);
        if (hasInstanceMethodType != nullptr && hasInstanceMethodType->symbol != nullptr) {
          return hasInstanceMethodType->symbol;
        }
        return t->symbol;
      }
      return nullptr;
    case ast::Kind::MetaProperty:
      return checkExpression(node)->symbol;
    case ast::Kind::JsxNamespacedName:
      if (ast::isJsxTagName(node) && isJsxIntrinsicTagName(node)) {
        ast::Symbol* symbol = getIntrinsicTagSymbol(node->parent);
        return symbol == unknownSymbol_ ? nullptr : symbol;
      }
      [[fallthrough]];
    default:
      return nullptr;
  }
}

std::vector<ast::Node*> Checker::getIndexSignaturesAtLocation(ast::Node* node) {
  std::vector<ast::Node*> signatures;
  if (ast::isIdentifier(node) && ast::isPropertyAccessExpression(node->parent) && node->parent->name() == node) {
    Type* keyType = getLiteralTypeFromPropertyName(node);
    Type* objectType = getTypeOfExpression(node->parent->expression());
    Type* singleSlot = nullptr;
    for (Type* t : objectType->distributed(singleSlot)) {
      for (IndexInfo* info : getApplicableIndexInfos(t, keyType)) {
        if (info->declaration != nullptr && std::ranges::find(signatures, info->declaration) == signatures.end()) {
          signatures.push_back(info->declaration);
        }
      }
    }
  }
  return signatures;
}

ast::Symbol* Checker::getSymbolOfNameOrPropertyAccessExpression(ast::Node* name) {
  if (ast::isDeclarationName(name)) {
    return getSymbolOfNode(name->parent);
  }
  if (name->parent->kind == ast::Kind::ExportAssignment && ast::isEntityNameExpression(name)) {
    // Even an entity name expression that doesn't resolve as an entityname may still typecheck as a property access
    // expression
    ast::Symbol* success = resolveEntityName(
        name, ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace | ast::SymbolFlags::Alias,
        true /*ignoreErrors*/, false /*dontResolveAlias*/, nullptr /*location*/);
    if (success != nullptr && success != unknownSymbol_) {
      return success;
    }
  } else if (ast::isEntityName(name) && isInRightSideOfImportOrExportAssignment(name)) {
    // Since we already checked for ExportAssignment, this really could only be an Import
    TSPP_ASSERT(ast::findAncestor(name, [](ast::Node* n) { return ast::isImportEqualsDeclaration(n); }) != nullptr,
                "ImportEqualsDeclaration should be defined");
    return getSymbolOfPartOfRightHandSideOfImportEquals(name);
  }
  if (ast::isEntityName(name)) {
    if (ast::Node* possibleImportNode = isImportTypeQualifierPart(name); possibleImportNode != nullptr) {
      getTypeFromTypeNode(possibleImportNode);
      ast::Symbol* sym = getResolvedSymbolOrNil(name);
      return sym == unknownSymbol_ ? nullptr : sym;
    }
  }
  while (ast::isRightSideOfQualifiedNameOrPropertyAccess(name)) {
    name = name->parent;
  }
  if (isInNameOfExpressionWithTypeArgumentsOrHeritageTypeReference(name)) {
    ast::SymbolFlags meaning = ast::SymbolFlags::None;
    if (name->parent->kind == ast::Kind::ExpressionWithTypeArguments ||
        name->parent->kind == ast::Kind::TypeReference) {
      // A heritage element name may appear in type space, value space, or both; ensure the meaning matches its
      // context.
      meaning = ast::isPartOfTypeNode(name) ? ast::SymbolFlags::Type : ast::SymbolFlags::Value;
      // In a class 'extends' clause we are also looking for a value.
      if (ast::isExpressionWithTypeArgumentsInClassExtendsClause(name->parent)) {
        meaning = meaning | ast::SymbolFlags::Value;
      }
    } else {
      meaning = ast::SymbolFlags::Namespace;
    }
    meaning = meaning | ast::SymbolFlags::Alias;
    ast::Symbol* entityNameSymbol = nullptr;
    if (ast::isEntityNameExpression(name)) {
      entityNameSymbol =
          resolveEntityName(name, meaning, true /*ignoreErrors*/, false /*dontResolveAlias*/, nullptr /*location*/);
    }
    if (entityNameSymbol != nullptr) {
      return entityNameSymbol;
    }
  }
  if (ast::isExpressionNode(name)) {
    if (ast::nodeIsMissing(name)) {
      // Missing entity name.
      return nullptr;
    }
    bool isJSDoc = ast::isJSDocNameReferenceContext(name);
    if (ast::isIdentifier(name)) {
      if (ast::isJsxTagName(name) && isJsxIntrinsicTagName(name)) {
        ast::Symbol* symbol = getIntrinsicTagSymbol(name->parent);
        return symbol == unknownSymbol_ ? nullptr : symbol;
      }
      ast::SymbolFlags meaning = isJSDoc
                                     ? ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace
                                     : ast::SymbolFlags::Value;
      ast::Node* location = isJSDoc ? ast::getHostSignatureFromJSDoc(name) : nullptr;
      ast::Symbol* result =
          resolveEntityName(name, meaning, true /*ignoreErrors*/, true /*dontResolveAlias*/, location);
      if (result == nullptr && isJSDoc) {
        if (ast::Node* container = ast::findAncestor(
                name, [](ast::Node* n) { return ast::isClassLike(n) || ast::isInterfaceDeclaration(n); });
            container != nullptr) {
          ast::Symbol* symbol = getSymbolOfDeclaration(container);
          // Handle unqualified references to class static members and class or interface instance members
          result = getMergedSymbol(getSymbol(getExportsOfSymbol(symbol), name->text(), meaning));
          if (result == nullptr) {
            result = getPropertyOfType(getDeclaredTypeOfSymbol(symbol), name->text());
          }
        }
      }
      return result;
    }
    if (ast::isPrivateIdentifier(name)) {
      return getSymbolForPrivateIdentifierExpression(name);
    }
    if (ast::isPropertyAccessExpression(name) || ast::isQualifiedName(name)) {
      if (ast::Symbol* cached = tryGetCachedResolvedSymbol(name); cached != nullptr) {
        return cached;
      }
      if (ast::isPropertyAccessExpression(name)) {
        checkPropertyAccessExpression(name, CheckMode::Normal, false /*writeOnly*/);
        if (tryGetCachedResolvedSymbol(name) == nullptr && !ast::isPrivateIdentifier(name->name())) {
          ast::Symbol* indexSymbol = getApplicableIndexSymbol(checkExpressionCached(name->expression()),
                                                              getLiteralTypeFromPropertyName(name->name()));
          if (indexSymbol != nullptr) {
            TSPP_CENSUS_NODE_MISS(ResolvedSymbol, name);
            symbolNodeLinks_.get(name)->resolvedSymbol = indexSymbol;
          }
        }
      } else {
        checkQualifiedName(name, CheckMode::Normal);
      }
      ast::Symbol* resolved = tryGetCachedResolvedSymbol(name);
      if (resolved == nullptr && isJSDoc && ast::isQualifiedName(name)) {
        return resolveJSDocMemberName(name);
      }
      return resolved;
    }
  } else if (ast::isEntityName(name) && isTypeReferenceIdentifier(name)) {
    ast::SymbolFlags meaning =
        name->parent->kind == ast::Kind::TypeReference ? ast::SymbolFlags::Type : ast::SymbolFlags::Namespace;
    ast::Symbol* symbol =
        resolveEntityName(name, meaning, true /*ignoreErrors*/, true /*dontResolveAlias*/, nullptr /*location*/);
    if (symbol != nullptr && symbol != unknownSymbol_) {
      return symbol;
    }
    if (ast::isNameOfHeritageClauseTypeReference(name)) {
      return nullptr;
    }
    return getUnresolvedSymbolForEntityName(name);
  }
  if (name->parent->kind == ast::Kind::TypePredicate) {
    return resolveEntityName(name, ast::SymbolFlags::FunctionScopedVariable, true /*ignoreErrors*/,
                             false /*dontResolveAlias*/, nullptr /*location*/);
  }
  return nullptr;
}

Type* Checker::getTypeOfNode(ast::Node* node) {
  if (ast::isSourceFile(node) && !ast::isExternalOrCommonJSModule(node->asSourceFile())) {
    return errorType_;
  }
  if (core::hasFlag(node->flags, ast::NodeFlags::InWithStatement)) {
    // We cannot answer semantic questions within a with block, do not proceed any further
    return errorType_;
  }
  bool isImplements = false;
  ast::Node* classDecl = ast::tryGetClassImplementingOrExtendingHeritageClauseElement(node, isImplements);
  Type* classType = classDecl != nullptr ? getDeclaredTypeOfSymbol(getSymbolOfDeclaration(classDecl)) : nullptr;
  if (ast::isPartOfTypeNode(node)) {
    Type* typeFromTypeNode = getTypeFromTypeNode(node);
    if (classType != nullptr) {
      return getTypeWithThisArgument(typeFromTypeNode, interfaceThisType(classType->asInterfaceType()),
                                     false /*needApparentType*/);
    }
    return typeFromTypeNode;
  }
  if (ast::isExpressionNode(node)) {
    return getRegularTypeOfExpression(node);
  }
  if (classType != nullptr && !isImplements) {
    // A SyntaxKind.ExpressionWithTypeArguments is considered a type node, except when it occurs in the extends clause
    // of a class. We handle that case here.
    std::span<Type* const> baseTypes = getBaseTypes(classType);
    if (!baseTypes.empty()) {
      return getTypeWithThisArgument(baseTypes[0], interfaceThisType(classType->asInterfaceType()),
                                     false /*needApparentType*/);
    }
    return errorType_;
  }
  if (ast::isTypeDeclaration(node)) {
    // In this case, we call getSymbolOfDeclaration instead of getSymbolAtLocation because it is a declaration
    return getDeclaredTypeOfSymbol(getSymbolOfDeclaration(node));
  }
  if (ast::isTypeDeclarationName(node)) {
    if (ast::Symbol* symbol = getSymbolAtLocation(node, false /*ignoreErrors*/); symbol != nullptr) {
      return getDeclaredTypeOfSymbol(symbol);
    }
    return errorType_;
  }
  if (ast::isBindingElement(node)) {
    Type* t = getTypeForVariableLikeDeclaration(node, true /*includeOptionality*/, CheckMode::Normal);
    return t != nullptr ? t : errorType_;
  }
  if (ast::isDeclaration(node)) {
    // In this case, we call getSymbolOfDeclaration instead of getSymbolLAtocation because it is a declaration
    if (ast::Symbol* symbol = getSymbolOfDeclaration(node); symbol != nullptr) {
      return getTypeOfSymbol(symbol);
    }
    return errorType_;
  }
  if (ast::isDeclarationNameOrImportPropertyName(node)) {
    if (ast::Symbol* symbol = getSymbolAtLocation(node, false /*ignoreErrors*/); symbol != nullptr) {
      return getTypeOfSymbol(symbol);
    }
    return errorType_;
  }
  if (ast::isBindingPattern(node)) {
    Type* t = getTypeForVariableLikeDeclaration(node->parent, true /*includeOptionality*/, CheckMode::Normal);
    return t != nullptr ? t : errorType_;
  }
  if (isInRightSideOfImportOrExportAssignment(node)) {
    if (ast::Symbol* symbol = getSymbolAtLocation(node, false /*ignoreErrors*/); symbol != nullptr) {
      Type* declaredType = getDeclaredTypeOfSymbol(symbol);
      if (!isErrorType(declaredType)) {
        return declaredType;
      }
      return getTypeOfSymbol(symbol);
    }
  }
  if (ast::isMetaProperty(node->parent) && node->parent->asMetaProperty()->keywordToken == node->kind) {
    return checkMetaPropertyKeyword(node->parent);
  }
  if (ast::isImportAttributes(node)) {
    return checkImportAttributesExpression(node);
  }
  return errorType_;
}

Type* Checker::getThisTypeOfObjectLiteralFromContextualType(ast::Node* containingLiteral, Type* contextualType) {
  ast::Node* literal = containingLiteral;
  Type* t = contextualType;
  while (t != nullptr) {
    Type* thisType = getThisTypeFromContextualType(t);
    if (thisType != nullptr) {
      return thisType;
    }
    if (literal->parent->kind != ast::Kind::PropertyAssignment) {
      break;
    }
    literal = literal->parent->parent;
    t = getApparentTypeOfContextualType(literal, ContextFlags::None);
  }
  return nullptr;
}

Type* Checker::getThisTypeFromContextualType(Type* t) {
  return mapType(t, [this](Type* u) -> Type* {
    if (core::hasFlag(u->flags, TypeFlags::Intersection)) {
      for (Type* member : u->asIntersectionType()->types) {
        if (Type* typeArg = getThisTypeArgument(member); typeArg != nullptr) {
          return typeArg;
        }
      }
      return nullptr;
    }
    return getThisTypeArgument(u);
  });
}

Type* Checker::getThisTypeArgument(Type* t) {
  if (core::hasFlag(t->objectFlags, ObjectFlags::Reference) && t->asTypeReference()->target == globalThisType_) {
    return getTypeArguments(t)[0];
  }
  return nullptr;
}

std::vector<IndexInfo*> Checker::getApplicableIndexInfos(Type* t, Type* keyType) {
  std::vector<IndexInfo*> result;
  for (IndexInfo* info : getIndexInfosOfType(t)) {
    if (isApplicableIndexType(keyType, info->keyType)) {
      result.push_back(info);
    }
  }
  return result;
}

ast::Symbol* Checker::getApplicableIndexSymbol(Type* t, Type* keyType) {
  IndexInfo* info = getApplicableIndexInfo(t, keyType);
  if (info == nullptr || info == anyBaseTypeIndexInfo_) {
    return nullptr;
  }
  bool isPreludeInfo = prelude_ != nullptr && prelude_->ownsIndexInfo(info);
  ast::Symbol* cached = loadPublished(info->indexSymbol);
  if (cached == nullptr && isPreludeInfo) {
    if (auto it = preludeIndexInfoSymbols_.find(info); it != preludeIndexInfoSymbols_.end()) {
      cached = it->second;
    }
  }
  if (cached == nullptr) {
    std::vector<ast::Node*> declarations;
    if (info->declaration != nullptr) {
      declarations.push_back(info->declaration);
    } else {
      for (IndexInfo* other : getIndexInfosOfType(t)) {
        if (other->declaration != nullptr && isApplicableIndexType(keyType, other->keyType)) {
          declarations.push_back(other->declaration);
        }
      }
    }
    if (!declarations.empty()) {
      ast::Symbol* symbol = newSymbol(ast::SymbolFlags::Property, ast::internalSymbolNameIndex);
      symbol->setCheckFlags(symbol->checkFlags() | ast::CheckFlags::IndexSymbol);
      symbol->setDeclarations(arena_, declarations);
      symbol->setValueDeclaration(declarations[0]);
      symbol->setParent(t->symbol);
      valueSymbolLinks_.get(symbol)->resolvedType = info->valueType;
      if (isPreludeInfo) {
        preludeIndexInfoSymbols_[info] = symbol;
        return symbol;
      }
      // Different JSX tags in different files can reach the same string index
      // signature. All tasks must use the same fully initialized symbol.
      return publishOnce(info->indexSymbol, symbol);
    }
  }
  return cached;
}

Type* Checker::getRegularTypeOfExpression(ast::Node* expr) {
  if (ast::isRightSideOfQualifiedNameOrPropertyAccess(expr)) {
    expr = expr->parent;
  }
  return getRegularTypeOfLiteralType(getTypeOfExpression(expr));
}

Type* Checker::getTypeAtLocation(ast::Node* node) { return getTypeOfNode(ast::getReparsedNodeForNode(node)); }

bool Checker::containsArgumentsReference(ast::Node* node) {
  if (node->body() == nullptr) {
    return false;
  }
  if (auto it = cachedArgumentsReferenced_.find(node); it != cachedArgumentsReferenced_.end()) {
    return it->second;
  }
  std::function<bool(ast::Node*)> visit = [&](ast::Node* n) -> bool {
    if (n == nullptr) {
      return false;
    }
    switch (n->kind) {
      case ast::Kind::Identifier:
        return n->text() == argumentsSymbol_->name() && getResolvedSymbol(n) == argumentsSymbol_;
      case ast::Kind::PropertyDeclaration:
      case ast::Kind::MethodDeclaration:
      case ast::Kind::GetAccessor:
      case ast::Kind::SetAccessor:
        if (ast::isComputedPropertyName(n->name())) {
          return visit(n->name());
        }
        break;
      case ast::Kind::PropertyAccessExpression:
      case ast::Kind::ElementAccessExpression:
        return visit(n->expression());
      case ast::Kind::PropertyAssignment:
        return visit(n->initializer());
      default:
        break;
    }
    if (nodeStartsNewLexicalEnvironment(n) || ast::isPartOfTypeNode(n)) {
      return false;
    }
    return n->forEachChild(visit);
  };
  bool containsArguments = visit(node->body());
  cachedArgumentsReferenced_[node] = containsArguments;
  return containsArguments;
}

IndexInfo* Checker::findApplicableIndexInfo(std::span<IndexInfo* const> indexInfos, Type* keyType) {
  IndexInfo* stringIndexInfo = nullptr;
  IndexInfo* applicableInfo = nullptr;
  std::vector<Type*> applicableTypes;
  bool isReadonly = true;
  for (IndexInfo* info : indexInfos) {
    if (info->keyType == stringType_) {
      stringIndexInfo = info;
    } else if (isApplicableIndexType(keyType, info->keyType)) {
      if (applicableInfo == nullptr) {
        applicableInfo = info;
      } else {
        if (applicableTypes.empty()) {
          applicableTypes.reserve(indexInfos.size());
          applicableTypes.push_back(applicableInfo->valueType);
        }
        applicableTypes.push_back(info->valueType);
      }
      if (!info->isReadonly) {
        isReadonly = false;
      }
    }
  }
  if (applicableInfo == nullptr) {
    if (stringIndexInfo != nullptr && isApplicableIndexType(keyType, stringType_)) {
      return stringIndexInfo;
    }
    return nullptr;
  }
  if (applicableTypes.empty()) {
    return applicableInfo;
  }
  // When more than one index signature is applicable we create a synthetic IndexInfo. Instead of computing
  // the intersected key type, we just use unknownType for the key type as nothing actually depends on the
  // keyType property of the returned IndexInfo.
  return newIndexInfo(unknownType_, getIntersectionType(applicableTypes), isReadonly, nullptr, {});
}

bool Checker::isApplicableIndexType(Type* source, Type* target) {
  return isTypeAssignableTo(source, target) || (target == stringType_ && isTypeAssignableTo(source, numberType_)) ||
         (target == numberType_ &&
          (source == numericStringType_ || (core::hasFlag(source->flags, TypeFlags::StringLiteral) &&
                                            jsnum::isNumericLiteralName(getStringLiteralValue(source)))));
}

StructuredType* Checker::resolveStructuredTypeMembers(Type* t) {
  if (usesOverlay(t)) [[unlikely]] {
    // A frozen prelude type, or one this task privatized, resolves into this checker's overlay, which no other thread
    // reads.
    if (!core::hasFlag(typeObjectFlags(t), ObjectFlags::MembersResolved)) {
      resolveStructuredTypeMembersWorker(t);
    }
    return t->asStructuredType();
  }
  constexpr uint16_t completeBit = lazyObjectFlagBits(ObjectFlags::MembersComplete);
  if ((t->lazyObjectFlags.load(std::memory_order_acquire) & completeBit) != 0) [[likely]] {
    return t->asStructuredType();
  }
  resolveClaimedStructuredTypeMembers(t);
  return t->asStructuredType();
}

// The members of t, which no task has completed: claim them, or wait for the task that has, or, while this task
// holds the claim (it is resolving t further up its stack), resolve or read them as one checker does.
void Checker::resolveClaimedStructuredTypeMembers(Type* t) {
  const uint16_t claimedBit = lazyObjectFlagBits(ObjectFlags::MembersClaimed);
  const uint16_t completeBit = lazyObjectFlagBits(ObjectFlags::MembersComplete);
  for (;;) {
    uint16_t lazy = t->lazyObjectFlags.load(std::memory_order_acquire);
    if ((lazy & completeBit) != 0) {
      return;
    }
    if ((lazy & claimedBit) != 0) {
      if (holdsClaim(t)) {
        if (!core::hasFlag(typeObjectFlags(t), ObjectFlags::MembersResolved)) {
          resolveStructuredTypeMembersWorker(t);
        }
        return;
      }
      if (waitForClaim(t, [&] { return (t->lazyObjectFlags.load(std::memory_order_acquire) & claimedBit) == 0; })) {
        continue;
      }
      privatizeTypeMembers(t);
      resolveStructuredTypeMembersWorker(t);
      return;
    }
    if (!t->lazyObjectFlags.compare_exchange_weak(lazy, lazy | claimedBit, std::memory_order_acq_rel,
                                                  std::memory_order_acquire)) {
      continue;
    }
    pushClaim(t);
    if (!core::hasFlag(typeObjectFlags(t), ObjectFlags::MembersResolved)) {
      resolveStructuredTypeMembersWorker(t);
    }
    popClaim(t);
    // getBaseTypes may have cleared MembersResolved meanwhile to have the members resolved again; then the claim is
    // released without completing, and the next caller resolves them, as one checker would.
    releaseTypeGroup(t, claimedBit,
                     core::hasFlag(typeObjectFlags(t), ObjectFlags::MembersResolved) ? completeBit : uint16_t{0});
    return;
  }
}

void Checker::pushClaim(const void* key) {
  if (!sharesClaims()) {
    return;
  }
  size_t depth = claimCount_.load(std::memory_order_relaxed);
  size_t chunk = depth >> kClaimChunkBits;
  TSPP_ASSERT(chunk < kMaxClaimChunks, "lazy resolution claims nest too deeply");
  if (claimChunks_[chunk].load(std::memory_order_relaxed) == nullptr) {
    claimChunkStorage_.push_back(std::make_unique<ClaimChunk>(kClaimChunk));
    claimChunks_[chunk].store(claimChunkStorage_.back().get(), std::memory_order_release);
  }
  claimSlot(depth).store(key, std::memory_order_release);
  claimCount_.store(depth + 1, std::memory_order_release);
}

void Checker::popClaim(const void* key) {
  if (!sharesClaims()) {
    return;
  }
  size_t depth = claimCount_.load(std::memory_order_relaxed);
  TSPP_ASSERT(depth > 0 && claimSlot(depth - 1).load(std::memory_order_relaxed) == key,
              "lazy resolution claims unbalanced");
  claimSlot(depth - 1).store(nullptr, std::memory_order_relaxed);
  claimCount_.store(depth - 1, std::memory_order_release);
}

bool Checker::holdsClaim(const void* key) const {
  if (!sharesClaims()) {
    // Nothing else can have claimed this checker's groups.
    return true;
  }
  size_t depth = claimCount_.load(std::memory_order_relaxed);
  for (size_t i = depth; i > 0; --i) {
    if (claimSlot(i - 1).load(std::memory_order_relaxed) == key) {
      return true;
    }
  }
  return false;
}

// Whether waiting for key would never end: the task holding it waits, directly or through other tasks, for a group
// this task holds.
bool Checker::claimWouldDeadlock(const void* key) const {
  if (store_ == nullptr) {
    return true;
  }
  auto holderOf = [this](const void* k) -> const Checker* {
    for (const auto& [uid, task] : store_->tasks()) {
      size_t depth = task->claimCount_.load(std::memory_order_acquire);
      for (size_t i = 0; i < depth; ++i) {
        if (task->claimSlot(i).load(std::memory_order_acquire) == k) {
          return task;
        }
      }
    }
    return nullptr;
  };
  const void* awaited = key;
  for (size_t hops = 0; hops <= store_->tasks().size(); ++hops) {
    const Checker* holder = holderOf(awaited);
    if (holder == nullptr) {
      return false;
    }
    if (holder == this) {
      return true;
    }
    awaited = holder->waitingFor_.load(std::memory_order_seq_cst);
    if (awaited == nullptr) {
      return false;
    }
  }
  return false;
}

void Checker::resolveStructuredTypeMembersWorker(Type* t) {
  {
    TSPP_CENSUS_TYPE_MISS(StructuredMembers);
    if (core::hasFlag(t->flags, TypeFlags::Object)) {
      if (core::hasFlag(t->objectFlags, ObjectFlags::ClassOrInterface | ObjectFlags::Reference)) {
        resolveObjectTypeMembers(t);
      } else if (core::hasFlag(t->objectFlags, ObjectFlags::ReverseMapped)) {
        resolveReverseMappedTypeMembers(t);
      } else if (core::hasFlag(t->objectFlags, ObjectFlags::Anonymous)) {
        resolveAnonymousTypeMembers(t);
      } else if (core::hasFlag(t->objectFlags, ObjectFlags::Mapped)) {
        resolveMappedTypeMembers(t);
      } else {
        core::fatal("Unhandled case in resolveStructuredTypeMembers");
      }
    } else if (core::hasFlag(t->flags, TypeFlags::Union)) {
      resolveUnionTypeMembers(t);
    } else if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
      resolveIntersectionTypeMembers(t);
    } else {
      core::fatal("Unhandled case in resolveStructuredTypeMembers");
    }
  }
}

void Checker::resolveUnionTypeMembers(Type* t) {
  // The members and properties collections are empty for union types. To get all properties of a union
  // type use getPropertiesOfType (only the language service uses this).
  std::vector<std::span<Signature* const>> callLists;
  std::vector<std::span<Signature* const>> constructLists;
  for (Type* m : t->types()) {
    callLists.push_back(m == globalFunctionType_
                            ? arena_.copyArray<Signature*>(std::vector<Signature*>{unknownSignature_})
                            : getSignaturesOfType(m, SignatureKind::Call));
  }
  std::vector<Signature*> callSignatures = getUnionSignatures(callLists);
  if (callSignatures.empty()) {
    callSignatures = getArrayMemberCallSignatures(t);
  }
  for (Type* m : t->types()) {
    constructLists.push_back(getSignaturesOfType(m, SignatureKind::Construct));
  }
  std::vector<Signature*> constructSignatures = getUnionSignatures(constructLists);
  std::vector<IndexInfo*> indexInfos = getUnionIndexInfos(t->types());
  setStructuredTypeMembers(t, nullptr, callSignatures, constructSignatures, indexInfos);
}

std::vector<Signature*> Checker::getArrayMemberCallSignatures(Type* t) {
  // Check if union is exclusively instantiations of a member of the global Array or ReadonlyArray type.
  std::string_view memberName;
  std::span<Type* const> types = t->types();
  for (size_t i = 0; i < types.size(); ++i) {
    Type* m = types[i];
    if (!core::hasFlag(m->objectFlags, ObjectFlags::Instantiated) || m->symbol == nullptr ||
        m->symbol->parent() == nullptr || !isArrayOrTupleSymbol(m->symbol->parent())) {
      return {};
    }
    if (i == 0) {
      memberName = m->symbol->name();
    } else if (memberName != m->symbol->name()) {
      return {};
    }
  }
  // Transform the type from `(A[] | B[])["member"]` to `(A | B)[]["member"]` (since we pretend array is covariant
  // anyway).
  Type* arrayArg = mapType(t, [this](Type* m) {
    Type* arrayType = isReadonlyArraySymbol(m->symbol->parent()) ? globalReadonlyArrayType_ : globalArrayType_;
    return getMappedType(*this, arrayType->asInterfaceType()->typeParameters()[0], m->mapper());
  });
  Type* arrayType =
      createArrayTypeEx(arrayArg, someType(t, [this](Type* m) { return isReadonlyArraySymbol(m->symbol->parent()); }));
  auto signatures = getSignaturesOfType(getTypeOfPropertyOfType(arrayType, memberName), SignatureKind::Call);
  return {signatures.begin(), signatures.end()};
}

bool Checker::isArrayOrTupleSymbol(ast::Symbol* symbol) {
  if (symbol == nullptr || globalArrayType_->symbol == nullptr || globalReadonlyArrayType_->symbol == nullptr) {
    return false;
  }
  return getSymbolIfSameReference(symbol, globalArrayType_->symbol) != nullptr ||
         getSymbolIfSameReference(symbol, globalReadonlyArrayType_->symbol) != nullptr;
}

bool Checker::isReadonlyArraySymbol(ast::Symbol* symbol) {
  if (symbol == nullptr || globalReadonlyArrayType_->symbol == nullptr) {
    return false;
  }
  return getSymbolIfSameReference(symbol, globalReadonlyArrayType_->symbol) != nullptr;
}

std::vector<Signature*> Checker::getUnionSignatures(std::span<const std::span<Signature* const>> signatureLists) {
  std::vector<Signature*> result;
  size_t indexWithLengthOverOne = 0;
  int32_t countLengthOverOne = 0;
  for (size_t i = 0; i < signatureLists.size(); ++i) {
    if (signatureLists[i].empty()) {
      return {};
    }
    if (signatureLists[i].size() > 1) {
      indexWithLengthOverOne = i;
      countLengthOverOne++;
    }
    for (Signature* signature : signatureLists[i]) {
      // Only process signatures with parameter lists that aren't already in the result list
      if (result.empty() || findMatchingSignature(result, signature, false /*partialMatch*/, false /*ignoreThisTypes*/,
                                                  true /*ignoreReturnTypes*/) == nullptr) {
        std::vector<Signature*> unionSignatures = findMatchingSignatures(signatureLists, signature, i);
        if (!unionSignatures.empty()) {
          Signature* s = signature;
          // Union the result types when more than one signature matches
          if (unionSignatures.size() > 1) {
            ast::Symbol* thisParameter = signatureThisParameter(signature);
            ast::Symbol* firstThisParameterOfUnionSignatures = nullptr;
            std::vector<Type*> thisTypes;
            for (Signature* sig : unionSignatures) {
              if (ast::Symbol* sigThis = signatureThisParameter(sig); sigThis != nullptr) {
                if (firstThisParameterOfUnionSignatures == nullptr) {
                  firstThisParameterOfUnionSignatures = sigThis;
                }
                thisTypes.push_back(getTypeOfSymbol(sigThis));
              }
            }
            if (firstThisParameterOfUnionSignatures != nullptr) {
              Type* thisType = getIntersectionType(thisTypes);
              thisParameter = createSymbolWithType(firstThisParameterOfUnionSignatures, thisType);
            }
            s = createUnionSignature(signature, unionSignatures);
            setSignatureThisParameter(s, thisParameter);
          }
          result.push_back(s);
        }
      }
    }
  }
  if (result.empty() && countLengthOverOne <= 1) {
    // No sufficiently similar signature existed to subsume all the other signatures in the union - time to see if we
    // can make a single signature that handles all of them. We only do this when there are overloads in only one
    // constituent. (Overloads are conditional in nature and having overloads in multiple constituents would
    // necessitate making a power set of signatures from the type, whose ordering would be non-obvious)
    std::span<Signature* const> masterList = signatureLists[indexWithLengthOverOne];
    std::vector<Signature*> results(masterList.begin(), masterList.end());
    for (std::span<Signature* const> signatures : signatureLists) {
      if (signatures.data() != masterList.data() || signatures.size() != masterList.size()) {
        Signature* signature = signatures[0];
        TSPP_ASSERT(
            signature != nullptr,
            "getUnionSignatures bails early on empty signature lists and should not have empty lists on second pass");
        std::span<Type* const> sigTypeParams = signatureTypeParameters(signature);
        if (!sigTypeParams.empty() && std::ranges::any_of(results, [&](Signature* s) {
              std::span<Type* const> sTypeParams = signatureTypeParameters(s);
              return !sTypeParams.empty() && !compareTypeParametersIdentical(sigTypeParams, sTypeParams);
            })) {
          results.clear();
        } else {
          for (Signature*& sig : results) {
            sig = combineUnionOrIntersectionMemberSignatures(sig, signature, true /*isUnion*/);
          }
        }
        if (results.empty()) {
          break;
        }
      }
    }
    result = std::move(results);
  }
  return result;
}

Signature* Checker::combineUnionOrIntersectionMemberSignatures(Signature* left, Signature* right, bool isUnion) {
  std::span<Type* const> leftTypeParams = signatureTypeParameters(left);
  std::span<Type* const> rightTypeParams = signatureTypeParameters(right);
  std::span<Type* const> typeParams = !leftTypeParams.empty() ? leftTypeParams : rightTypeParams;
  TypeMapper* paramMapper = nullptr;
  if (!leftTypeParams.empty() && !rightTypeParams.empty()) {
    // We just use the type parameter defaults from the first signature
    paramMapper = newTypeMapper(arena_, rightTypeParams, leftTypeParams);
  }
  SignatureFlags flags =
      (left->flags | right->flags) & (SignatureFlags::PropagatingFlags & ~SignatureFlags::HasRestParameter);
  ast::Node* declaration = left->declaration;
  std::vector<ast::Symbol*> params = combineUnionOrIntersectionParameters(left, right, paramMapper, isUnion);
  if (!params.empty() && core::hasFlag(params.back()->checkFlags(), ast::CheckFlags::RestParameter)) {
    flags |= SignatureFlags::HasRestParameter;
  }
  ast::Symbol* thisParam = combineUnionOrIntersectionThisParam(signatureThisParameter(left),
                                                               signatureThisParameter(right), paramMapper, isUnion);
  int32_t minArgCount = std::max(left->minArgumentCount, right->minArgumentCount);
  Signature* result = newSignature(flags, declaration, typeParams, thisParam, arena_.copyArray<ast::Symbol*>(params),
                                   nullptr, nullptr, minArgCount);
  CompositeSignature* leftComposite = signatureComposite(left);
  std::vector<Signature*> signatures;
  if (leftComposite != nullptr && leftComposite->isUnion) {
    signatures.assign(leftComposite->signatures.begin(), leftComposite->signatures.end());
  } else {
    signatures.push_back(left);
  }
  signatures.push_back(right);
  CompositeSignature* composite = arena_.make<CompositeSignature>();
  composite->isUnion = isUnion;
  composite->signatures = arena_.copyArray<Signature*>(signatures);
  ensureSignatureExtra(result)->composite = composite;
  if (paramMapper != nullptr) {
    if (leftComposite != nullptr && leftComposite->isUnion == isUnion && left->mapper != nullptr) {
      result->mapper = combineTypeMappers(left->mapper, paramMapper);
    } else {
      result->mapper = paramMapper;
    }
  } else if (leftComposite != nullptr && leftComposite->isUnion == isUnion) {
    result->mapper = left->mapper;
  }
  return result;
}

std::vector<ast::Symbol*> Checker::combineUnionOrIntersectionParameters(Signature* left, Signature* right,
                                                                        TypeMapper* mapper, bool isUnion) {
  int32_t leftCount = getParameterCount(left);
  int32_t rightCount = getParameterCount(right);
  int32_t longestCount = leftCount >= rightCount ? leftCount : rightCount;
  Signature* longest = leftCount >= rightCount ? left : right;
  Signature* shorter = leftCount >= rightCount ? right : left;
  bool eitherHasEffectiveRest = hasEffectiveRestParameter(left) || hasEffectiveRestParameter(right);
  bool needsExtraRestElement = eitherHasEffectiveRest && !hasEffectiveRestParameter(longest);
  std::vector<ast::Symbol*> params(static_cast<size_t>(longestCount + (needsExtraRestElement ? 1 : 0)));
  for (int32_t i = 0; i < longestCount; ++i) {
    Type* longestParamType = tryGetTypeAtPosition(longest, i);
    if (longest == right) {
      longestParamType = instantiateType(longestParamType, mapper);
    }
    Type* shorterParamType = tryGetTypeAtPosition(shorter, i);
    if (shorterParamType == nullptr) {
      shorterParamType = unknownType_;
    }
    if (shorter == right) {
      shorterParamType = instantiateType(shorterParamType, mapper);
    }
    std::array<Type*, 2> pair{longestParamType, shorterParamType};
    Type* combinedParamType = getUnionOrIntersectionType(pair, !isUnion, UnionReduction::Literal);
    bool isRestParam = eitherHasEffectiveRest && !needsExtraRestElement && i == (longestCount - 1);
    bool isOptional = i >= getMinArgumentCount(longest) && i >= getMinArgumentCount(shorter);
    std::string leftName = i < leftCount ? getParameterNameAtPosition(left, i) : std::string();
    std::string rightName = i < rightCount ? getParameterNameAtPosition(right, i) : std::string();
    std::string paramName;
    if (leftName == rightName) {
      paramName = leftName;
    } else if (leftName.empty()) {
      paramName = rightName;
    } else if (rightName.empty()) {
      paramName = leftName;
    }
    if (paramName.empty()) {
      paramName = "arg" + std::to_string(i);
    }
    ast::Symbol* paramSymbol =
        newSymbolEx(ast::SymbolFlags::FunctionScopedVariable |
                        (isOptional && !isRestParam ? ast::SymbolFlags::Optional : ast::SymbolFlags::None),
                    paramName,
                    isRestParam ? ast::CheckFlags::RestParameter
                                : (isOptional ? ast::CheckFlags::OptionalParameter : ast::CheckFlags::None));
    valueSymbolLinks_.get(paramSymbol)->resolvedType =
        isRestParam ? createArrayType(combinedParamType) : combinedParamType;
    params[static_cast<size_t>(i)] = paramSymbol;
  }
  if (needsExtraRestElement) {
    ast::Symbol* restParamSymbol =
        newSymbolEx(ast::SymbolFlags::FunctionScopedVariable, "args", ast::CheckFlags::RestParameter);
    ValueSymbolLinks* links = valueSymbolLinks_.get(restParamSymbol);
    links->resolvedType = createArrayType(getTypeAtPosition(shorter, longestCount));
    if (shorter == right) {
      links->resolvedType = instantiateType(links->resolvedType, mapper);
    }
    params[static_cast<size_t>(longestCount)] = restParamSymbol;
  }
  return params;
}

ast::Symbol* Checker::combineUnionOrIntersectionThisParam(ast::Symbol* left, ast::Symbol* right, TypeMapper* mapper,
                                                          bool isUnion) {
  if (left == nullptr) {
    return right;
  }
  if (right == nullptr) {
    return left;
  }
  // A signature `this` type might be a read or a write position... It's very possible that it should be invariant
  // and we should refuse to merge signatures if there are `this` types and they do not match. However, so as to be
  // permissive when calling, for now, we'll intersect the `this` types just like we do for param types in union
  // signatures.
  std::array<Type*, 2> pair{getTypeOfSymbol(left), instantiateType(getTypeOfSymbol(right), mapper)};
  Type* thisType = getUnionOrIntersectionType(pair, !isUnion, UnionReduction::Literal);
  return createSymbolWithType(left, thisType);
}

void Checker::resolveIntersectionTypeMembers(Type* t) {
  // The members and properties collections are empty for intersection types. To get all properties of an
  // intersection type use getPropertiesOfType (only the language service uses this).
  std::vector<Signature*> callSignatures;
  std::vector<Signature*> constructSignatures;
  std::vector<IndexInfo*> indexInfos;
  std::span<Type* const> types = t->types();
  auto [mixinFlags, mixinCount] = findMixins(types);
  for (size_t i = 0; i < types.size(); ++i) {
    Type* m = types[i];
    // When an intersection type contains mixin constructor types, the construct signatures from
    // those types are discarded and their return types are mixed into the return types of all
    // other construct signatures in the intersection type. For example, the intersection type
    // '{ new(...args: any[]) => A } & { new(s: string) => B }' has a single construct signature
    // 'new(s: string) => A & B'.
    if (!mixinFlags[i]) {
      std::span<Signature* const> signatures = getSignaturesOfType(m, SignatureKind::Construct);
      std::vector<Signature*> adjusted(signatures.begin(), signatures.end());
      if (!signatures.empty() && mixinCount > 0) {
        for (Signature*& s : adjusted) {
          Signature* clone = cloneSignature(s);
          clone->resolvedReturnType = includeMixinType(getReturnTypeOfSignature(s), types, mixinFlags, i);
          s = clone;
        }
      }
      appendSignatures(constructSignatures, adjusted);
    }
    appendSignatures(callSignatures, getSignaturesOfType(m, SignatureKind::Call));
    for (IndexInfo* info : getIndexInfosOfType(m)) {
      appendIndexInfo(indexInfos, info, false /*union*/);
    }
  }
  setStructuredTypeMembers(t, nullptr, arena_.copyArray<Signature*>(callSignatures),
                           arena_.copyArray<Signature*>(constructSignatures), arena_.copyArray<IndexInfo*>(indexInfos));
}

void Checker::appendSignatures(std::vector<Signature*>& signatures, std::span<Signature* const> newSignatures) {
  for (Signature* sig : newSignatures) {
    if (signatures.empty() || std::ranges::all_of(signatures, [&](Signature* s) {
          return compareSignaturesIdentical(
                     s, sig, false /*partialMatch*/, false /*ignoreThisTypes*/, false /*ignoreReturnTypes*/,
                     [this](Type* a, Type* b) { return compareTypesIdentical(a, b); }) == Ternary::False;
        })) {
      signatures.push_back(sig);
    }
  }
}

void Checker::appendIndexInfo(std::vector<IndexInfo*>& indexInfos, IndexInfo* newInfo, bool isUnion) {
  for (IndexInfo*& info : indexInfos) {
    if (info->keyType == newInfo->keyType) {
      Type* valueType = nullptr;
      bool isReadonly = false;
      std::array<Type*, 2> parts = {info->valueType, newInfo->valueType};
      if (isUnion) {
        valueType = getUnionType(parts);
        isReadonly = info->isReadonly || newInfo->isReadonly;
      } else {
        valueType = getIntersectionType(parts);
        isReadonly = info->isReadonly && newInfo->isReadonly;
      }
      info = newIndexInfo(info->keyType, valueType, isReadonly, nullptr, {});
      return;
    }
  }
  indexInfos.push_back(newInfo);
}

std::pair<std::vector<bool>, int32_t> Checker::findMixins(std::span<Type* const> types) {
  std::vector<bool> mixinFlags;
  mixinFlags.reserve(types.size());
  for (Type* t : types) {
    mixinFlags.push_back(isMixinConstructorType(t));
  }
  int32_t constructorTypeCount = 0;
  int32_t mixinCount = 0;
  int32_t firstMixinIndex = -1;
  for (size_t i = 0; i < types.size(); ++i) {
    if (!getSignaturesOfType(types[i], SignatureKind::Construct).empty()) {
      constructorTypeCount++;
    }
    if (mixinFlags[i]) {
      if (firstMixinIndex < 0) {
        firstMixinIndex = static_cast<int32_t>(i);
      }
      mixinCount++;
    }
  }
  if (constructorTypeCount > 0 && constructorTypeCount == mixinCount) {
    mixinFlags[static_cast<size_t>(firstMixinIndex)] = false;
    mixinCount--;
  }
  return {std::move(mixinFlags), mixinCount};
}

Type* Checker::includeMixinType(Type* t, std::span<Type* const> types, const std::vector<bool>& mixinFlags,
                                size_t index) {
  std::vector<Type*> mixedTypes;
  for (size_t i = 0; i < types.size(); ++i) {
    if (i == index) {
      mixedTypes.push_back(t);
    } else if (mixinFlags[i]) {
      mixedTypes.push_back(getReturnTypeOfSignature(getSignaturesOfType(types[i], SignatureKind::Construct)[0]));
    }
  }
  return getIntersectionType(mixedTypes);
}

std::vector<IndexInfo*> Checker::getUnionIndexInfos(std::span<Type* const> types) {
  if (types.empty()) {
    return {};
  }
  auto sourceInfos = getIndexInfosOfType(types[0]);
  std::vector<IndexInfo*> result;
  for (IndexInfo* info : sourceInfos) {
    Type* indexType = info->keyType;
    bool allHave = true;
    for (Type* member : types) {
      if (getIndexInfoOfType(member, indexType) == nullptr) {
        allHave = false;
        break;
      }
    }
    if (allHave) {
      std::vector<Type*> valueTypes;
      valueTypes.reserve(types.size());
      bool isReadonly = false;
      for (Type* member : types) {
        valueTypes.push_back(getIndexTypeOfType(member, indexType));
        if (getIndexInfoOfType(member, indexType)->isReadonly) {
          isReadonly = true;
        }
      }
      Type* valueType = getUnionType(valueTypes);
      result.push_back(newIndexInfo(indexType, valueType, isReadonly, nullptr, {}));
    }
  }
  return result;
}

void Checker::resolveObjectTypeMembers(Type* t) {
  TypeMapper* mapper = nullptr;
  std::span<Type* const> typeParameters;
  std::span<Type* const> typeArguments;
  std::vector<Signature*> callSignatures;
  std::vector<Signature*> constructSignatures;
  std::vector<IndexInfo*> indexInfos;

  Type* source = getTargetType(t);
  if (core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {
    typeParameters = source->asInterfaceType()->allTypeParameters;
    typeArguments = getTypeArguments(t);
    if (typeArguments.size() + 1 == typeParameters.size()) {
      // Keep the reference's arguments intact. Only the member mapper needs the implicit this argument.
      auto withThis = arena_.makeArray<Type*>(typeParameters.size());
      std::ranges::copy(typeArguments, withThis.begin());
      withThis.back() = t;
      typeArguments = withThis;
    }
  }
  InterfaceType* resolved = resolveDeclaredMembers(source);
  auto declCalls = interfaceDeclaredCallSignatures(resolved);
  auto declConstructs = interfaceDeclaredConstructSignatures(resolved);
  auto declIndexInfos = interfaceDeclaredIndexInfos(resolved);
  if (std::ranges::equal(typeParameters, typeArguments)) {
    callSignatures.assign(declCalls.begin(), declCalls.end());
    constructSignatures.assign(declConstructs.begin(), declConstructs.end());
    indexInfos.assign(declIndexInfos.begin(), declIndexInfos.end());
  } else {
    mapper = newTypeMapper(arena_, typeParameters, typeArguments, MapperStorage::BorrowBoth);
    auto calls = instantiateSignatures(declCalls, mapper);
    callSignatures.assign(calls.begin(), calls.end());
    auto constructs = instantiateSignatures(declConstructs, mapper);
    constructSignatures.assign(constructs.begin(), constructs.end());
    auto infos = instantiateIndexInfos(declIndexInfos, mapper);
    indexInfos.assign(infos.begin(), infos.end());
  }
  auto baseTypes = getBaseTypes(source);
  resolvingObjectTypeStack_.push_back(ResolvingObjectType{t, mapper, {}, nullptr});
  std::vector<Type*> instantiatedBaseTypes(baseTypes.begin(), baseTypes.end());
  Type* thisArgument = typeArguments.empty() ? nullptr : typeArguments.back();
  if (!baseTypes.empty() && thisArgument != nullptr) {
    for (size_t i = 0; i < baseTypes.size(); ++i) {
      Type* base = baseTypes[i];
      instantiatedBaseTypes[i] =
          getTypeWithThisArgument(instantiateType(base, mapper), thisArgument, false /*needsApparentType*/);
    }
  }
  std::span<Type* const> instBasesSpan = arena_.copyArray<Type*>(instantiatedBaseTypes);
  resolvingObjectTypeStack_.back().baseTypes = instBasesSpan;
  MemberLayout* layout = getMemberLayout(t, instBasesSpan);
  for (Type* instantiatedBaseType : instBasesSpan) {
    auto baseCalls = getSignaturesOfType(instantiatedBaseType, SignatureKind::Call);
    callSignatures.insert(callSignatures.end(), baseCalls.begin(), baseCalls.end());
    auto baseConstructs = getSignaturesOfType(instantiatedBaseType, SignatureKind::Construct);
    constructSignatures.insert(constructSignatures.end(), baseConstructs.begin(), baseConstructs.end());
    std::span<IndexInfo* const> inheritedIndexInfos;
    if (instantiatedBaseType != anyType_) {
      inheritedIndexInfos = getIndexInfosOfType(instantiatedBaseType);
    } else {
      inheritedIndexInfos = {&anyBaseTypeIndexInfo_, 1};
    }
    for (IndexInfo* info : inheritedIndexInfos) {
      if (findIndexInfo(indexInfos, info->keyType) == nullptr) {
        indexInfos.push_back(info);
      }
    }
  }
  setStructuredTypeMembers(t, nullptr, callSignatures, constructSignatures, indexInfos);
  LazyState* lazyState = arena_.make<LazyState>();
  lazyState->layout = layout;
  lazyState->mapper = mapper;
  lazyState->baseTypes = instBasesSpan;
  setTypeRefLazy(t->asTypeReference(), lazyState);
  propagateResolvedDeclaredMembers();
  resolvingObjectTypeStack_.pop_back();
}

void Checker::propagateResolvedDeclaredMembers() {
  ResolvingObjectType& r = resolvingObjectTypeStack_.back();
  TypeReference* s = r.t->asTypeReference();
  LazyState* lazy = typeRefLazy(s);
  if (r.resolvedMembers != nullptr && lazy != nullptr && lazy->layout != nullptr && lazy->layout->members != nullptr) {
    for (size_t i = 0; i < r.resolvedMembers->size(); ++i) {
      ast::Symbol* symbol = r.resolvedMembers->symbolAt(i);
      int32_t index = lazy->layout->members->find(symbol->name());
      if (index >= 0) {
        auto props = ensureMutableStructuredProperties(s);
        if (props.empty()) {
          props = arena_.makeArray<ast::Symbol*>(lazy->layout->members->size());
          setStructuredProperties(s, props);
        }
        props[static_cast<size_t>(index)] = symbol;
      }
    }
  }
  r.resolvedMembers = nullptr;
}

MemberLayout* Checker::getMemberLayout(Type* t, std::span<Type* const> baseTypes) {
  if (!core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {
    return createMemberLayout(t, baseTypes);
  }
  Type* source = getTargetType(t);
  CacheHashKey key = getMemberLayoutKey(source, baseTypes);
  if (auto found = interns_->memberLayoutCache_.find(key); found != nullptr) {
    return found;
  }
  MemberLayout* layout = createMemberLayout(source, baseTypes);
  layout = interns_->memberLayoutCache_.insert(key, layout);
  return layout;
}

CacheHashKey Checker::getMemberLayoutKey(Type* t, std::span<Type* const> baseTypes) {
  KeyBuilder b;
  b.writeType(t);
  b.writeInt(static_cast<int64_t>(ast::symbolTableSize(interfaceDeclaredMembers(t->asInterfaceType()))));
  b.writeInt(static_cast<int64_t>(baseTypes.size()));
  for (Type* baseType : baseTypes) {
    if (core::hasFlag(baseType->objectFlags, ObjectFlags::Reference)) {
      resolveStructuredTypeMembers(baseType);
      b.writeByte('+');
      b.writeUint32(typeRefLazy(baseType->asTypeReference())->layout->id);
    } else {
      b.writeByte('-');
      b.writeType(baseType);
    }
  }
  return b.hash();
}

MemberLayout* Checker::createMemberLayout(Type* t, std::span<Type* const> baseTypes) {
  ast::SymbolTable* layoutMembers = nullptr;
  std::vector<int32_t> layoutBaseIndices;
  auto addMember = [&](ast::Symbol* symbol, int32_t baseIndex) {
    if (layoutMembers == nullptr) {
      // A base can itself need a layout. Keep this table out of the pool until its clone is complete.
      if (freeLayoutMembers_.empty()) {
        layoutMembers = ast::newSymbolTable(arena_);
      } else {
        layoutMembers = freeLayoutMembers_.back();
        freeLayoutMembers_.pop_back();
      }
    }
    if (layoutMembers->addIfAbsent(arena_, symbol->name(), symbol) && baseIndex >= 0 && baseTypes.size() > 1) {
      layoutBaseIndices.push_back(baseIndex);
    }
  };
  ast::SymbolTable* declared = interfaceDeclaredMembers(t->asInterfaceType());
  if (declared != nullptr) {
    for (size_t i = 0; i < declared->size(); ++i) {
      std::string_view id = declared->keyAt(i);
      ast::Symbol* symbol = declared->symbolAt(i);
      if (isNamedMember(symbol, id)) {
        addMember(symbol, -1);
      }
    }
  }
  const size_t declaredCount = ast::symbolTableSize(layoutMembers);
  for (size_t baseIndex = 0; baseIndex < baseTypes.size(); ++baseIndex) {
    Type* baseType = baseTypes[baseIndex];
    if (core::hasFlag(baseType->objectFlags, ObjectFlags::Reference | ObjectFlags::ClassOrInterface)) {
      resolveStructuredTypeMembers(baseType);
      const ast::SymbolTable* baseLayoutMembers = typeRefLazy(baseType->asTypeReference())->layout->members;
      if (baseLayoutMembers != nullptr) {
        for (size_t i = 0; i < baseLayoutMembers->size(); ++i) {
          ast::Symbol* symbol = baseLayoutMembers->symbolAt(i);
          if (!isStaticPrivateIdentifierProperty(symbol)) {
            addMember(symbol, static_cast<int32_t>(baseIndex));
          }
        }
      }
    } else {
      for (ast::Symbol* symbol : getPropertiesOfType(baseType)) {
        if (!isStaticPrivateIdentifierProperty(symbol)) {
          addMember(symbol, static_cast<int32_t>(baseIndex));
        }
      }
    }
  }
  MemberLayout* layout = arena_.make<MemberLayout>();
  layout->id = interns_->memberLayoutCount_.fetch_add(1, std::memory_order_relaxed);
  if (layoutMembers != nullptr) {
    layout->declaredCount = static_cast<uint32_t>(declaredCount);
    layout->members = layoutMembers->clone(arena_);
    layout->baseIndices = arena_.copyArray<int32_t>(layoutBaseIndices);
    layoutMembers->clear();
    freeLayoutMembers_.push_back(layoutMembers);
  }
  return layout;
}

std::span<Type* const> Checker::getBaseTypes(Type* t) {
  if (!core::hasFlag(t->objectFlags, ObjectFlags::ClassOrInterface | ObjectFlags::Tuple)) {
    return {};
  }
  if (!shareInstantiationMaps_ || usesOverlay(t)) {
    return getBaseTypesWorker(t);
  }
  uint16_t lazy = t->lazyObjectFlags.load(std::memory_order_acquire);
  if ((lazy & Type::kBaseTypesCompleteBit) != 0) [[likely]] {
    return t->asInterfaceType()->resolvedBaseTypes;
  }
  // As getTypeArguments: one task resolves the base types, others wait; the resolving task that reaches the type
  // again runs the worker, which finds the circularity as one checker does. If waiting would never end, this task
  // resolves them into an overlay of its own.
  const void* key = reinterpret_cast<const char*>(t) + 1;
  if ((lazy & Type::kBaseTypesClaimedBit) != 0 && holdsClaim(key)) {
    return getBaseTypesWorker(t);
  }
  std::span<Type* const> result;
  resolveTypeGroup(
      t, key, Type::kBaseTypesClaimedBit, Type::kBaseTypesCompleteBit, [&] { result = getBaseTypesWorker(t); },
      [&] {
        PreludeTypeOverlay* ov = privatizeType(t);
        ov->baseTypesResolved = false;
        ov->resolvedBaseTypes = {};
        result = getBaseTypesWorker(t);
      });
  if (!usesOverlay(t)) {
    return t->asInterfaceType()->resolvedBaseTypes;
  }
  return result;
}

std::span<Type* const> Checker::getBaseTypesWorker(Type* t) {
  InterfaceType* data = t->asInterfaceType();
  if (!interfaceBaseTypesResolved(data)) {
    if (!pushTypeResolution(t, TypeSystemPropertyName::ResolvedBaseTypes)) {
      return interfaceResolvedBaseTypes(data);
    }
    if (core::hasFlag(t->objectFlags, ObjectFlags::Tuple)) {
      setInterfaceResolvedBaseTypes(data, arena_.copyArray<Type*>(std::array<Type*, 1>{getTupleBaseType(t)}));
    } else if (core::hasFlag(t->symbol->flags(), ast::SymbolFlags::Class | ast::SymbolFlags::Interface)) {
      if (core::hasFlag(t->symbol->flags(), ast::SymbolFlags::Class)) {
        resolveBaseTypesOfClass(t);
      }
      if (core::hasFlag(t->symbol->flags(), ast::SymbolFlags::Interface)) {
        resolveBaseTypesOfInterface(t);
      }
    } else {
      core::fatal("Unhandled case in getBaseTypes");
    }
    if (!popTypeResolution()) {
      for (ast::Node* declaration : t->symbol->declarations()) {
        if (ast::isClassDeclaration(declaration) || ast::isInterfaceDeclaration(declaration)) {
          reportCircularBaseType(declaration, t);
        }
      }
    }
    clearTypeObjectFlags(t, ObjectFlags::MembersResolved);
    setInterfaceBaseTypesResolved(data, true);
  }
  return interfaceResolvedBaseTypes(data);
}

Type* Checker::getTupleBaseType(Type* t) {
  TupleType* d = t->asTupleType();
  std::span<Type* const> typeParameters = d->typeParameters();
  std::vector<Type*> elementTypes(typeParameters.size());
  for (size_t i = 0; i < typeParameters.size(); ++i) {
    if (core::hasFlag(d->elementInfos[i].flags, ElementFlags::Variadic)) {
      elementTypes[i] = getIndexedAccessType(typeParameters[i], numberType_);
    } else {
      elementTypes[i] = typeParameters[i];
    }
  }
  return createArrayTypeEx(getUnionType(elementTypes), d->readonly);
}

void Checker::resolveBaseTypesOfClass(Type* t) {
  Type* baseConstructorType = getApparentType(getBaseConstructorTypeOfClass(t));
  if (!core::hasFlag(baseConstructorType->flags, TypeFlags::Object | TypeFlags::Intersection | TypeFlags::Any)) {
    return;
  }
  ast::Node* baseTypeNode = getBaseTypeNodeOfClass(t);
  Type* baseType = nullptr;
  Type* originalBaseType = nullptr;
  if (baseConstructorType->symbol != nullptr) {
    originalBaseType = getDeclaredTypeOfSymbol(baseConstructorType->symbol);
  }
  if (baseConstructorType->symbol != nullptr &&
      core::hasFlag(baseConstructorType->symbol->flags(), ast::SymbolFlags::Class) &&
      areAllOuterTypeParametersApplied(originalBaseType)) {
    // When base constructor type is a class with no captured type arguments we know that the constructors all have
    // the same type parameters as the class and all return the instance type of the class. There is no need for
    // further checks and we can apply the type arguments in the same manner as a type reference to get the same
    // error reporting experience.
    baseType = getTypeFromClassOrInterfaceReference(baseTypeNode, baseConstructorType->symbol);
  } else if (core::hasFlag(baseConstructorType->flags, TypeFlags::Any)) {
    baseType = baseConstructorType;
  } else {
    // The class derives from a "class-like" constructor function, check that we have at least one construct
    // signature with a matching number of type parameters and use the return type of the first instantiated
    // signature. Elsewhere we check that all instantiated signatures return the same type.
    std::vector<Signature*> constructors =
        getInstantiatedConstructorsForTypeArguments(baseConstructorType, baseTypeNode->typeArguments(), baseTypeNode);
    if (constructors.empty()) {
      error(baseTypeNode->expression(), diagnostics::No_base_constructor_has_the_specified_number_of_type_arguments);
      return;
    }
    baseType = getReturnTypeOfSignature(constructors[0]);
  }
  if (isErrorType(baseType)) {
    return;
  }
  Type* reducedBaseType = getReducedType(baseType);
  if (!isValidBaseType(reducedBaseType)) {
    ast::Node* errorNode = baseTypeNode->expression();
    ast::DiagnosticPtr diagnostic = elaborateNeverIntersection(nullptr, errorNode, baseType);
    diagnostic = newDiagnosticChainForNode(
        diagnostic, errorNode,
        diagnostics::
            Base_constructor_return_type_0_is_not_an_object_type_or_intersection_of_object_types_with_statically_known_members,
        {typeToString(reducedBaseType)});
    addDiagnostic(diagnostic);
    return;
  }
  if (t == reducedBaseType || hasBaseType(reducedBaseType, t)) {
    error(t->symbol->valueDeclaration(), diagnostics::Type_0_recursively_references_itself_as_a_base_type,
          {typeToString(t)});
    return;
  }
  setInterfaceResolvedBaseTypes(t->asInterfaceType(), arena_.copyArray<Type*>(std::vector<Type*>{reducedBaseType}));
}

ast::Node* getBaseTypeNodeOfClass(Type* t) {
  ast::Node* decl = ast::getClassLikeDeclarationOfSymbol(t->symbol);
  if (decl != nullptr) {
    return ast::getClassExtendsHeritageElement(decl);
  }
  return nullptr;
}

std::vector<Signature*> Checker::getInstantiatedConstructorsForTypeArguments(
    Type* t, std::span<ast::Node* const> typeArgumentNodes, ast::Node* location) {
  std::vector<Signature*> signatures = getConstructorsForTypeArguments(t, typeArgumentNodes, location);
  std::vector<Type*> typeArguments;
  for (ast::Node* typeArgumentNode : typeArgumentNodes) {
    typeArguments.push_back(getTypeFromTypeNode(typeArgumentNode));
  }
  for (Signature*& sig : signatures) {
    if (!signatureTypeParameters(sig).empty()) {
      sig = getSignatureInstantiation(sig, typeArguments, ast::isInJSFile(location), {});
    }
  }
  return signatures;
}

std::vector<Signature*> Checker::getConstructorsForTypeArguments(Type* t, std::span<ast::Node* const> typeArgumentNodes,
                                                                 ast::Node* /*location*/) {
  size_t typeArgCount = typeArgumentNodes.size();
  std::vector<Signature*> result;
  for (Signature* sig : getSignaturesOfType(t, SignatureKind::Construct)) {
    std::span<Type* const> sigTypeParams = signatureTypeParameters(sig);
    if (typeArgCount >= static_cast<size_t>(getMinTypeArgumentCount(sigTypeParams)) &&
        typeArgCount <= sigTypeParams.size()) {
      result.push_back(sig);
    }
  }
  return result;
}

Signature* Checker::getSignatureInstantiation(Signature* sig, std::span<Type* const> typeArguments, bool isJavaScript,
                                              std::span<Type* const> inferredTypeParameters) {
  std::span<Type* const> sigTypeParams = signatureTypeParameters(sig);
  Signature* instantiatedSignature = getSignatureInstantiationWithoutFillingInTypeArguments(
      sig,
      fillMissingTypeArguments(typeArguments, sigTypeParams, getMinTypeArgumentCount(sigTypeParams), isJavaScript));
  if (!inferredTypeParameters.empty()) {
    Signature* returnSignature = getSingleCallOrConstructSignature(getReturnTypeOfSignature(instantiatedSignature));
    if (returnSignature != nullptr) {
      Signature* newReturnSignature = cloneSignature(returnSignature);
      ensureSignatureExtra(newReturnSignature)->typeParameters = arena_.copyArray<Type*>(inferredTypeParameters);
      Type* newReturnType = getOrCreateTypeFromSignature(newReturnSignature);
      newReturnType->asObjectType()->mapper = instantiatedSignature->mapper;
      Signature* newInstantiatedSignature = cloneSignature(instantiatedSignature);
      newInstantiatedSignature->resolvedReturnType = newReturnType;
      return newInstantiatedSignature;
    }
  }
  return instantiatedSignature;
}

Signature* Checker::getSignatureInstantiationWithoutFillingInTypeArguments(Signature* sig,
                                                                           std::span<Type* const> typeArguments) {
  SignatureInstantiationKey key{sig, getTypeListKey(typeArguments)};
  if (Signature* found = interns_->signatureInstantiations_.find(key); found != nullptr) {
    return found;
  }
  Signature* instantiation = createSignatureInstantiation(sig, typeArguments);
  instantiation = interns_->signatureInstantiations_.insert(key, instantiation);
  return instantiation;
}

Signature* Checker::createSignatureInstantiation(Signature* sig, std::span<Type* const> typeArguments) {
  return instantiateSignatureEx(sig, createSignatureTypeMapper(sig, typeArguments), true /*eraseTypeParameters*/);
}

TypeMapper* Checker::createSignatureTypeMapper(Signature* sig, std::span<Type* const> typeArguments) {
  return newTypeMapper(arena_, getTypeParametersForMapper(sig), typeArguments);
}

std::span<Type* const> Checker::getTypeParametersForMapper(Signature* sig) {
  std::span<Type* const> typeParameters = signatureTypeParameters(sig);
  std::vector<Type*> mapped;
  bool changed = false;
  for (Type* tp : typeParameters) {
    Type* m = instantiateType(tp, tp->asTypeParameter()->mapper);
    changed = changed || m != tp;
    mapped.push_back(m);
  }
  // Go core.SameMap: the input slice when nothing changed.
  return changed ? std::span<Type* const>(arena_.copyArray<Type*>(mapped)) : typeParameters;
}

void Checker::resolveBaseTypesOfInterface(Type* t) {
  InterfaceType* data = t->asInterfaceType();
  auto existingBases = interfaceResolvedBaseTypes(data);
  std::vector<Type*> bases(existingBases.begin(), existingBases.end());
  for (ast::Node* declaration : t->symbol->declarations()) {
    if (ast::isInterfaceDeclaration(declaration)) {
      for (ast::Node* node : ast::getExtendsHeritageClauseElements(declaration)) {
        Type* baseType = getReducedType(getTypeFromTypeNode(node));
        if (!isErrorType(baseType)) {
          if (isValidBaseType(baseType)) {
            if (t != baseType && !hasBaseType(baseType, t)) {
              bases.push_back(baseType);
            } else {
              reportCircularBaseType(declaration, t);
            }
          } else {
            error(
                node,
                diagnostics::
                    An_interface_can_only_extend_an_object_type_or_intersection_of_object_types_with_statically_known_members);
          }
        }
      }
    }
  }
  setInterfaceResolvedBaseTypes(data, arena_.copyArray<Type*>(bases));
}

void Checker::reportCircularBaseType(ast::Node* node, Type* t) {
  error(node, diagnostics::Type_0_recursively_references_itself_as_a_base_type,
        {typeToStringEx(t, nullptr, TypeFormatFlags::WriteArrayAsGenericType)});
}

bool Checker::isValidBaseType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
    if (Type* constraint = getBaseConstraintOfType(t); constraint != nullptr) {
      return isValidBaseType(constraint);
    }
  }
  // TODO: Given that we allow type parameters here now, is this `!isGenericMappedType(type)` check really needed?
  // There's no reason a `T` should be allowed while a `Readonly<T>` should not.
  return (core::hasFlag(t->flags, TypeFlags::Object | TypeFlags::NonPrimitive | TypeFlags::Any) &&
          !isGenericMappedType(t)) ||
         (core::hasFlag(t->flags, TypeFlags::Intersection) &&
          std::ranges::all_of(t->types(), [this](Type* m) { return isValidBaseType(m); }));
}

bool Checker::areAllOuterTypeParametersApplied(Type* t) {
  // An unapplied type parameter has its symbol still the same as the matching argument symbol.
  // Since parameters are applied outer-to-inner, only the last outer parameter needs to be checked.
  std::span<Type* const> outerTypeParameters = t->asInterfaceType()->outerTypeParameters();
  if (!outerTypeParameters.empty()) {
    size_t last = outerTypeParameters.size() - 1;
    std::span<Type* const> typeArguments = getTypeArguments(t);
    return outerTypeParameters[last]->symbol != typeArguments[last]->symbol;
  }
  return true;
}

bool Checker::hasBaseType(Type* t, Type* checkBase) {
  ankerl::unordered_dense::set<Type*> visited;
  std::function<bool(Type*)> check = [&](Type* cur) -> bool {
    if (core::hasFlag(cur->objectFlags, ObjectFlags::ClassOrInterface | ObjectFlags::Reference)) {
      Type* target = getTargetType(cur);
      if (target == checkBase) {
        return true;
      }
      auto baseTypes = getBaseTypes(target);
      if (baseTypes.size() >= 2 && !visited.insert(target).second) {
        return false;
      }
      return std::ranges::any_of(baseTypes, check);
    }
    if (core::hasFlag(cur->flags, TypeFlags::Intersection)) {
      if (!visited.insert(cur).second) {
        return false;
      }
      return std::ranges::any_of(cur->types(), check);
    }
    return false;
  };
  return check(t);
}

Type* Checker::getTypeWithThisArgument(Type* t, Type* thisArgument, bool needApparentType) {
  if (core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {
    Type* target = t->target();
    auto typeArguments = getTypeArguments(t);
    if (target->asInterfaceType()->typeParameters().size() == typeArguments.size()) {
      if (thisArgument == nullptr) {
        thisArgument = interfaceThisType(target->asInterfaceType());
      }
      std::vector<Type*> args(typeArguments.begin(), typeArguments.end());
      args.push_back(thisArgument);
      return createTypeReference(target, args);
    }
    return t;
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    std::span<Type* const> types = t->types();
    std::vector<Type*> newTypes;
    newTypes.reserve(types.size());
    bool changed = false;
    for (Type* m : types) {
      Type* n = getTypeWithThisArgument(m, thisArgument, needApparentType);
      changed = changed || n != m;
      newTypes.push_back(n);
    }
    if (!changed) {
      return t;
    }
    return getIntersectionType(newTypes);
  }
  if (needApparentType) {
    return getApparentType(t);
  }
  return t;
}

InterfaceType* Checker::resolveDeclaredMembers(Type* t) {
  InterfaceType* d = t->asInterfaceType();
  if (!shareInstantiationMaps_ || usesOverlay(t)) {
    resolveDeclaredMembersWorker(t);
    return d;
  }
  // As a type's members: one task resolves them under the claim; others read them once complete; a task whose wait
  // would never end resolves them into an overlay of its own.
  std::atomic<uint8_t>& state = d->declaredMembersState;
  if (state.load(std::memory_order_acquire) == 2) [[likely]] {
    return d;
  }
  if (holdsClaim(&state)) {
    resolveDeclaredMembersWorker(t);
    return d;
  }
  for (;;) {
    uint8_t st = state.load(std::memory_order_acquire);
    if (st == 2) {
      return d;
    }
    if (st == 1) {
      if (waitForClaim(&state, [&] { return state.load(std::memory_order_acquire) != 1; })) {
        continue;
      }
      PreludeTypeOverlay* ov = privatizeType(t);
      ov->declaredMembersResolved = false;
      ov->declaredMembers = nullptr;
      ov->declaredCallSignatures = {};
      ov->declaredConstructSignatures = {};
      ov->declaredIndexInfos = {};
      resolveDeclaredMembersWorker(t);
      return d;
    }
    if (state.compare_exchange_weak(st, 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
      break;
    }
  }
  pushClaim(&state);
  resolveDeclaredMembersWorker(t);
  popClaim(&state);
  state.store(2, std::memory_order_release);
  return d;
}

void Checker::resolveDeclaredMembersWorker(Type* t) {
  InterfaceType* d = t->asInterfaceType();
  if (!interfaceDeclaredMembersResolved(d)) {
    ast::SymbolTable* members = getMembersOfSymbol(t->symbol);
    setInterfaceDeclaredMembersResolved(d, true);
    setInterfaceDeclaredMembers(d, members);
    setInterfaceDeclaredCallSignatures(
        d, getSignaturesOfSymbol(ast::symbolTableGet(members, ast::internalSymbolNameCall)));
    setInterfaceDeclaredConstructSignatures(
        d, getSignaturesOfSymbol(ast::symbolTableGet(members, ast::internalSymbolNameNew)));
    setInterfaceDeclaredIndexInfos(d, getIndexInfosOfSymbol(t->symbol));
  }
}

std::span<IndexInfo* const> Checker::getIndexInfosOfSymbol(ast::Symbol* symbol) {
  ast::Symbol* indexSymbol = getIndexSymbol(symbol);
  if (indexSymbol != nullptr) {
    std::vector<ast::Symbol*> siblingSymbols;
    if (ast::SymbolTable* members = getMembersOfSymbol(symbol); members != nullptr) {
      for (size_t i = 0; i < members->size(); ++i) {
        siblingSymbols.push_back(members->symbolAt(i));
      }
    }
    return getIndexInfosOfIndexSymbol(indexSymbol, siblingSymbols);
  }
  return {};
}

// note intentional similarities to index signature building in `checkObjectLiteral` for parity
std::span<IndexInfo* const> Checker::getIndexInfosOfIndexSymbol(ast::Symbol* indexSymbol,
                                                                std::span<ast::Symbol* const> siblingSymbols) {
  std::vector<IndexInfo*> indexInfos;
  bool hasComputedStringProperty = false;
  bool hasComputedNumberProperty = false;
  bool hasComputedSymbolProperty = false;
  bool readonlyComputedStringProperty = true;
  bool readonlyComputedNumberProperty = true;
  bool readonlyComputedSymbolProperty = true;
  std::vector<ast::Symbol*> propertySymbols;
  for (ast::Node* declaration : indexSymbol->declarations()) {
    if (ast::isIndexSignatureDeclaration(declaration)) {
      auto parameters = declaration->parameters();
      ast::Node* returnTypeNode = declaration->type();
      if (parameters.size() == 1) {
        ast::Node* typeNode = parameters[0]->type();
        if (typeNode != nullptr) {
          Type* valueType = returnTypeNode != nullptr ? getTypeFromTypeNode(returnTypeNode) : anyType_;
          Type* slot = nullptr;
          for (Type* keyType : getTypeFromTypeNode(typeNode)->distributed(slot)) {
            if (isValidIndexKeyType(keyType) && findIndexInfo(indexInfos, keyType) == nullptr) {
              indexInfos.push_back(newIndexInfo(
                  keyType, valueType, ast::hasModifier(declaration, ast::ModifierFlags::Readonly), declaration, {}));
            }
          }
        }
      }
    } else if (hasLateBindableIndexSignature(declaration)) {
      ast::Node* declName =
          ast::isBinaryExpression(declaration) ? declaration->asBinaryExpression()->left : declaration->name();
      Type* keyType = ast::isElementAccessExpression(declName)
                          ? checkExpressionCached(declName->asElementAccessExpression()->argumentExpression)
                          : checkComputedPropertyName(declName);
      if (findIndexInfo(indexInfos, keyType) != nullptr) {
        // Explicit index for key type takes priority
        continue;
      }
      if (isTypeAssignableTo(keyType, stringNumberSymbolType_)) {
        if (isTypeAssignableTo(keyType, numberType_)) {
          hasComputedNumberProperty = true;
          if (!hasReadonlyModifier(declaration)) {
            readonlyComputedNumberProperty = false;
          }
        } else if (isTypeAssignableTo(keyType, esSymbolType_)) {
          hasComputedSymbolProperty = true;
          if (!hasReadonlyModifier(declaration)) {
            readonlyComputedSymbolProperty = false;
          }
        } else {
          hasComputedStringProperty = true;
          if (!hasReadonlyModifier(declaration)) {
            readonlyComputedStringProperty = false;
          }
        }
        propertySymbols.push_back(declaration->declarationData()->symbol);
      }
    }
  }
  if (hasComputedStringProperty || hasComputedNumberProperty || hasComputedSymbolProperty) {
    for (ast::Symbol* sym : siblingSymbols) {
      if (sym != indexSymbol) {
        propertySymbols.push_back(sym);
      }
    }
    // aggregate similar index infos implied to be the same key to the same combined index info
    if (hasComputedStringProperty && findIndexInfo(indexInfos, stringType_) == nullptr) {
      indexInfos.push_back(getObjectLiteralIndexInfo(readonlyComputedStringProperty, propertySymbols, stringType_));
    }
    if (hasComputedNumberProperty && findIndexInfo(indexInfos, numberType_) == nullptr) {
      indexInfos.push_back(getObjectLiteralIndexInfo(readonlyComputedNumberProperty, propertySymbols, numberType_));
    }
    if (hasComputedSymbolProperty && findIndexInfo(indexInfos, esSymbolType_) == nullptr) {
      indexInfos.push_back(getObjectLiteralIndexInfo(readonlyComputedSymbolProperty, propertySymbols, esSymbolType_));
    }
  }
  return arena_.copyArray<IndexInfo*>(indexInfos);
}

IndexInfo* Checker::getObjectLiteralIndexInfo(bool isReadonly, std::span<ast::Symbol* const> properties,
                                              Type* keyType) {
  std::vector<Type*> propTypes;
  std::vector<ast::Node*> components;
  for (ast::Symbol* prop : properties) {
    if ((keyType == stringType_ && !isSymbolWithSymbolName(prop)) ||
        (keyType == numberType_ && isSymbolWithNumericName(prop)) ||
        (keyType == esSymbolType_ && isSymbolWithSymbolName(prop))) {
      propTypes.push_back(getTypeOfSymbol(prop));
      if (isSymbolWithComputedName(prop)) {
        components.push_back(prop->declarations()[0]);
      }
    }
  }
  Type* unionType = undefinedType_;
  if (!propTypes.empty()) {
    unionType = getUnionTypeEx(propTypes, UnionReduction::Subtype, nullptr, nullptr);
  }
  return newIndexInfo(keyType, unionType, isReadonly, nullptr /*declaration*/,
                      arena_.copyArray<ast::Node*>(components));
}

bool Checker::isSymbolWithSymbolName(ast::Symbol* symbol) {
  if (isLateBoundName(symbol->name())) {
    return true;
  }
  if (!symbol->declarations().empty()) {
    ast::Node* name = symbol->declarations()[0]->name();
    return name != nullptr && ast::isComputedPropertyName(name) &&
           isTypeAssignableToKind(checkComputedPropertyName(name), TypeFlags::ESSymbol);
  }
  return false;
}

bool Checker::isSymbolWithNumericName(ast::Symbol* symbol) {
  if (jsnum::isNumericLiteralName(symbol->name())) {
    return true;
  }
  if (!symbol->declarations().empty()) {
    ast::Node* name = symbol->declarations()[0]->name();
    return name != nullptr && isNumericName(name);
  }
  return false;
}

bool Checker::isSymbolWithComputedName(ast::Symbol* symbol) {
  if (!symbol->declarations().empty()) {
    ast::Node* name = symbol->declarations()[0]->name();
    return name != nullptr && ast::isComputedPropertyName(name);
  }
  return false;
}

bool Checker::isNumericName(ast::Node* name) {
  switch (name->kind) {
    case ast::Kind::ComputedPropertyName:
      return isNumericComputedName(name);
    case ast::Kind::Identifier:
    case ast::Kind::NumericLiteral:
    case ast::Kind::StringLiteral:
      return jsnum::isNumericLiteralName(name->text());
    default:
      return false;
  }
}

bool Checker::isNumericComputedName(ast::Node* name) {
  // It seems odd to consider an expression of type Any to result in a numeric name,
  // but this behavior is consistent with checkIndexedAccess
  return isTypeAssignableToKind(checkComputedPropertyName(name), TypeFlags::NumberLike);
}

bool Checker::isValidIndexKeyType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::String | TypeFlags::Number | TypeFlags::ESSymbol) || isPatternLiteralType(t)) {
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    if (getGenericObjectFlags(t) != ObjectFlags::None) {
      return false;
    }
    return std::ranges::any_of(t->types(), [this](Type* m) { return isValidIndexKeyType(m); });
  }
  return false;
}

ast::Symbol* Checker::getIndexSymbol(ast::Symbol* symbol) {
  return ast::symbolTableGet(getMembersOfSymbol(symbol), ast::internalSymbolNameIndex);
}

std::span<Signature* const> Checker::getSignaturesOfSymbol(ast::Symbol* symbol) {
  if (symbol == nullptr) {
    return {};
  }
  std::vector<Signature*> result;
  auto decls = symbol->declarations();
  for (size_t i = 0; i < decls.size(); ++i) {
    ast::Node* decl = decls[i];
    if (!ast::isFunctionLike(decl)) {
      continue;
    }
    if (i > 0 && decl->body() != nullptr) {
      ast::Node* previous = decls[i - 1];
      if (decl->parent == previous->parent && decl->kind == previous->kind &&
          (decl->pos() == previous->end() || core::hasFlag(previous->flags, ast::NodeFlags::Reparsed))) {
        continue;
      }
    }
    Signature* signature = getSignatureOfFullSignatureType(decl);
    result.push_back(signature != nullptr ? signature : getSignatureFromDeclaration(decl));
  }
  return arena_.copyArray<Signature*>(result);
}

Signature* Checker::getSignatureFromDeclaration(ast::Node* declaration) {
  auto compute = [&]() -> Signature* {
    std::vector<ast::Symbol*> parameters;
    SignatureFlags flags = SignatureFlags::None;
    ast::Symbol* thisParameter = nullptr;
    int32_t minArgumentCount = 0;
    ast::Node* iife = ast::getImmediatelyInvokedFunctionExpression(declaration);
    auto declParams = declaration->parameters();
    bool isUntypedSignatureInJSFile =
        iife == nullptr && ast::isInJSFile(declaration) &&
        (ast::isFunctionExpression(declaration) || ast::isArrowFunction(declaration) ||
         ast::isMethodOrAccessor(declaration) || ast::isFunctionDeclaration(declaration) ||
         ast::isConstructorDeclaration(declaration)) &&
        std::ranges::all_of(declParams, [](ast::Node* p) { return p->type() == nullptr; }) &&
        getContextualType(declaration, ContextFlags::Signature) == nullptr;
    if (isUntypedSignatureInJSFile) {
      flags |= SignatureFlags::IsUntypedSignatureInJSFile;
    }
    for (size_t i = 0; i < declParams.size(); ++i) {
      ast::Node* param = declParams[i];
      ast::Symbol* paramSymbol = param->declarationData() == nullptr ? nullptr : param->declarationData()->symbol;
      ast::Node* typeNode = param->type();
      if (paramSymbol != nullptr && core::hasFlag(paramSymbol->flags(), ast::SymbolFlags::Property) &&
          !ast::isBindingPattern(param->name())) {
        paramSymbol = resolveName(param, paramSymbol->name(), ast::SymbolFlags::Value, nullptr, false /*isUse*/,
                                  false /*excludeGlobals*/);
      }
      if (i == 0 && paramSymbol != nullptr && paramSymbol->name() == ast::internalSymbolNameThis) {
        thisParameter = param->declarationData()->symbol;
      } else {
        parameters.push_back(paramSymbol);
      }
      if (typeNode != nullptr && typeNode->kind == ast::Kind::LiteralType) {
        flags |= SignatureFlags::HasLiteralTypes;
      }
      bool isOptionalParameter =
          isOptionalDeclaration(param) || param->initializer() != nullptr || isRestParameter(param) ||
          (iife != nullptr && parameters.size() > iife->arguments().size() && typeNode == nullptr);
      if (!isOptionalParameter) {
        minArgumentCount = static_cast<int32_t>(parameters.size());
      }
    }
    // If only one accessor includes a this-type annotation, the other behaves as if it had the same type annotation
    if ((ast::isGetAccessorDeclaration(declaration) || ast::isSetAccessorDeclaration(declaration)) &&
        hasBindableName(declaration) && thisParameter == nullptr) {
      ast::Kind otherKind =
          ast::isGetAccessorDeclaration(declaration) ? ast::Kind::SetAccessor : ast::Kind::GetAccessor;
      ast::Node* other = ast::getDeclarationOfKind(getSymbolOfDeclaration(declaration), otherKind);
      if (other != nullptr) {
        thisParameter = getAnnotatedAccessorThisParameter(other);
      }
    }
    std::vector<Type*> typeParameters;
    if (ast::isConstructorDeclaration(declaration)) {
      Type* classType = getDeclaredTypeOfSymbol(getMergedSymbol(declaration->parent->declarationData()->symbol));
      auto localTps = classType->asInterfaceType()->localTypeParameters();
      typeParameters.assign(localTps.begin(), localTps.end());
    } else {
      typeParameters = getTypeParametersFromDeclaration(declaration);
    }
    if (hasRestParameter(declaration)) {
      flags |= SignatureFlags::HasRestParameter;
    }
    if (ast::isConstructorTypeNode(declaration) || ast::isConstructorDeclaration(declaration) ||
        ast::isConstructSignatureDeclaration(declaration)) {
      flags |= SignatureFlags::Construct;
    }
    if ((ast::isConstructorTypeNode(declaration) &&
         ast::hasSyntacticModifier(declaration, ast::ModifierFlags::Abstract)) ||
        (ast::isConstructorDeclaration(declaration) &&
         ast::hasSyntacticModifier(declaration->parent, ast::ModifierFlags::Abstract))) {
      flags |= SignatureFlags::Abstract;
    }
    return newSignature(flags, declaration, typeParameters, thisParameter, parameters, nullptr /*resolvedReturnType*/,
                        nullptr /*resolvedTypePredicate*/, minArgumentCount);
  };
  if (activeTask_ != nullptr) {
    if (StoreKey sk = store_->nodeKey(declaration); sk.valid()) {
      if (uint32_t id = activeTask_->read(store_->declarationSignatures(), sk.file, sk.key); id != 0) {
        return storeSignatureById(id);
      }
      if (SignatureLinks* existing = signatureLinks_.tryGet(declaration); existing != nullptr) {
        if (Signature* published = loadPublished(existing->resolvedSignature); published != nullptr) {
          recordLinkedResult(store_->declarationSignatures(), sk.file, sk.key, published->id);
          return published;
        }
      }
      store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
      Signature* sig = compute();
      if (uint32_t id = activeTask_->read(store_->declarationSignatures(), sk.file, sk.key); id != 0) {
        return storeSignatureById(id);
      }
      if (shareInstantiationMaps_) {
        // Two tasks may make a declaration's signature at once; all go on with the first one published.
        sig = publishOnce(signatureLinks_.get(declaration)->resolvedSignature, sig);
      }
      activeTask_->writeWithPayloads(store_->declarationSignatures(), sk.file, sk.key, sig->id, frame.peek());
      frame.commitAndDrop();
      return sig;
    }
  } else if (hasCommittedToStore_) [[unlikely]] {
    if (StoreKey sk = store_->nodeKey(declaration); sk.valid()) {
      if (uint32_t id = store::cellValue(store_->declarationSignatures().load(sk.key)); id != 0) {
        return storeSignatureById(id);
      }
    }
  }
  SignatureLinks* links = signatureLinks_.get(declaration);
  if (links->resolvedSignature != nullptr) {
    return links->resolvedSignature;
  }
  links->resolvedSignature = compute();
  return links->resolvedSignature;
}

std::vector<Type*> Checker::getTypeParametersFromDeclaration(ast::Node* declaration) {
  if (Signature* sig = getSignatureOfFullSignatureType(declaration); sig != nullptr) {
    std::span<Type* const> sigTypeParams = signatureTypeParameters(sig);
    return std::vector<Type*>(sigTypeParams.begin(), sigTypeParams.end());
  }
  std::vector<Type*> result;
  for (ast::Node* node : declaration->typeParameters()) {
    Type* tp = getDeclaredTypeOfSymbol(node->declarationData()->symbol);
    if (std::ranges::find(result, tp) == result.end()) {
      result.push_back(tp);
    }
  }
  return result;
}

ast::Symbol* Checker::getAnnotatedAccessorThisParameter(ast::Node* accessor) {
  ast::Node* parameter = getAccessorThisParameter(accessor);
  if (parameter != nullptr) {
    return parameter->declarationData()->symbol;
  }
  return nullptr;
}

ast::Node* Checker::getAccessorThisParameter(ast::Node* accessor) {
  if (accessor->parameters().size() == (ast::isGetAccessorDeclaration(accessor) ? 1U : 2U)) {
    return ast::getThisParameter(accessor);
  }
  return nullptr;
}

bool Checker::hasBindableName(ast::Node* node) { return !ast::hasDynamicName(node) || hasLateBindableName(node); }

Type* Checker::getReturnTypeOfSignature(Signature* sig) {
  if (!shareInstantiationMaps_ || isPreludeSignature(sig)) {
    return getReturnTypeOfSignatureWorker(sig);
  }
  // One task resolves a signature's return type. A cycle between tasks gets the same provisional error
  // as a cycle on this task's resolution stack. The program will recheck it.
  std::atomic<uint8_t>& state = sig->returnTypeState;
  constexpr uint8_t kFree = 0;
  constexpr uint8_t kClaimed = 1;
  constexpr uint8_t kComplete = 2;
  if (state.load(std::memory_order_acquire) == kComplete) [[likely]] {
    return signatureResolvedReturnType(sig);
  }
  if (holdsClaim(&state)) {
    return getReturnTypeOfSignatureWorker(sig);
  }
  for (;;) {
    uint8_t st = state.load(std::memory_order_acquire);
    if (st == kComplete) {
      return signatureResolvedReturnType(sig);
    }
    if (st == kClaimed) {
      if (!waitForClaim(&state, [&] { return state.load(std::memory_order_acquire) != kClaimed; })) {
        return errorType_;
      }
      continue;
    }
    if (state.compare_exchange_weak(st, kClaimed, std::memory_order_acq_rel, std::memory_order_acquire)) {
      break;
    }
  }
  pushClaim(&state);
  Type* t = getReturnTypeOfSignatureWorker(sig);
  popClaim(&state);
  state.store(signatureResolvedReturnType(sig) != nullptr ? kComplete : kFree, std::memory_order_release);
  return t;
}

Type* Checker::getReturnTypeOfSignatureWorker(Signature* sig) {
  if (Type* cached = signatureResolvedReturnType(sig); cached != nullptr) {
    return cached;
  }
  if (!pushTypeResolution(sig, TypeSystemPropertyName::ResolvedReturnType)) {
    return errorType_;
  }
  Type* t = nullptr;
  if (sig->target != nullptr) {
    t = instantiateType(getReturnTypeOfSignature(sig->target), sig->mapper);
  } else if (CompositeSignature* composite = signatureComposite(sig); composite != nullptr) {
    std::vector<Type*> returnTypes;
    for (Signature* s : composite->signatures) {
      returnTypes.push_back(getReturnTypeOfSignature(s));
    }
    t = instantiateType(getUnionOrIntersectionType(returnTypes, composite->isUnion, UnionReduction::Subtype),
                        sig->mapper);
  } else {
    t = getReturnTypeFromAnnotation(sig->declaration);
    if (t == nullptr) {
      if (sig->declaration != nullptr && !ast::nodeIsMissing(sig->declaration->body())) {
        t = getReturnTypeFromBody(sig->declaration, CheckMode::Normal);
      } else {
        t = anyType_;
      }
    }
  }
  if (core::hasFlag(sig->flags, SignatureFlags::IsInnerCallChain)) {
    t = addOptionalTypeMarker(t);
  } else if (core::hasFlag(sig->flags, SignatureFlags::IsOuterCallChain)) {
    t = getOptionalType(t, false /*isProperty*/);
  }
  if (!popTypeResolution()) {
    if (sig->declaration != nullptr) {
      ast::Node* typeNode = sig->declaration->type();
      if (typeNode != nullptr) {
        error(typeNode, diagnostics::Return_type_annotation_circularly_references_itself);
      } else if (noImplicitAny_) {
        ast::Node* name = ast::getNameOfDeclaration(sig->declaration);
        if (name != nullptr) {
          error(
              name,
              diagnostics::
                  X_0_implicitly_has_return_type_any_because_it_does_not_have_a_return_type_annotation_and_is_referenced_directly_or_indirectly_in_one_of_its_return_expressions,
              {scanner::declarationNameToString(name)});
        } else {
          error(
              sig->declaration,
              diagnostics::
                  Function_implicitly_has_return_type_any_because_it_does_not_have_a_return_type_annotation_and_is_referenced_directly_or_indirectly_in_one_of_its_return_expressions);
        }
      }
    }
    t = anyType_;
  }
  if (signatureResolvedReturnType(sig) == nullptr) {
    setSignatureResolvedReturnType(sig, t);
  }
  return signatureResolvedReturnType(sig);
}

Type* Checker::getNonCircularReturnTypeOfSignature(Signature* sig) {
  if (isResolvingReturnTypeOfSignature(sig)) {
    return anyType_;
  }
  return getReturnTypeOfSignature(sig);
}

Type* Checker::getReturnTypeFromAnnotation(ast::Node* declaration) {
  if (declaration == nullptr) {
    return nullptr;
  }
  if (ast::isConstructorDeclaration(declaration)) {
    return getDeclaredTypeOfSymbol(getMergedSymbol(declaration->parent->declarationData()->symbol));
  }
  ast::Node* returnType = declaration->type();
  if (returnType != nullptr) {
    return getTypeFromTypeNode(returnType);
  }
  if (ast::isGetAccessorDeclaration(declaration) && hasBindableName(declaration)) {
    return getAnnotatedAccessorType(
        ast::getDeclarationOfKind(getSymbolOfDeclaration(declaration), ast::Kind::SetAccessor));
  }
  return getReturnTypeOfFullSignature(declaration);
}

Signature* Checker::getSignatureOfFullSignatureType(ast::Node* node) {
  if (ast::isInJSFile(node) &&
      (ast::isFunctionDeclaration(node) || ast::isMethodDeclaration(node) ||
       ast::isFunctionExpressionOrArrowFunction(node)) &&
      node->functionLikeData()->fullSignature != nullptr) {
    return getSingleCallSignature(getTypeFromTypeNode(node->functionLikeData()->fullSignature));
  }
  return nullptr;
}

Type* Checker::getParameterTypeOfFullSignature(ast::Node* node, ast::Node* parameter) {
  if (Signature* signature = getSignatureOfFullSignatureType(node); signature != nullptr) {
    auto params = node->parameters();
    auto pos = static_cast<int32_t>(std::ranges::find(params, parameter) - params.begin());
    if (parameter->asParameterDeclaration()->dotDotDotToken != nullptr) {
      return getRestTypeAtPosition(signature, pos, false /*readonly*/);
    }
    return getTypeAtPosition(signature, pos);
  }
  return nullptr;
}

Type* Checker::getReturnTypeOfFullSignature(ast::Node* node) {
  if (Signature* signature = getSignatureOfFullSignatureType(node); signature != nullptr) {
    return getReturnTypeOfSignature(signature);
  }
  return nullptr;
}

Type* Checker::getAnnotatedAccessorType(ast::Node* accessor) {
  ast::Node* node = getAnnotatedAccessorTypeNode(accessor);
  if (node != nullptr) {
    return getTypeFromTypeNode(node);
  }
  return nullptr;
}

ast::Node* Checker::getAnnotatedAccessorTypeNode(ast::Node* accessor) {
  if (accessor != nullptr) {
    switch (accessor->kind) {
      case ast::Kind::GetAccessor:
      case ast::Kind::PropertyDeclaration:
        return accessor->type();
      case ast::Kind::SetAccessor:
        return getEffectiveSetAccessorTypeAnnotationNode(accessor);
      default:
        break;
    }
  }
  return nullptr;
}

ast::Node* getEffectiveSetAccessorTypeAnnotationNode(ast::Node* node) {
  ast::Node* param = getSetAccessorValueParameter(node);
  if (param != nullptr) {
    return param->type();
  }
  return nullptr;
}

Type* Checker::getReturnTypeFromBody(ast::Node* fn, CheckMode checkMode) {
  ast::Node* body = fn->body();
  if (body == nullptr) {
    return errorType_;
  }
  ast::FunctionFlags functionFlags = ast::getFunctionFlags(fn);
  bool isAsync = core::hasFlag(functionFlags, ast::FunctionFlags::Async);
  bool isGenerator = core::hasFlag(functionFlags, ast::FunctionFlags::Generator);
  Type* returnType = nullptr;
  Type* yieldType = nullptr;
  Type* nextType = nullptr;
  Type* fallbackReturnType = voidType_;
  if (!ast::isBlock(body)) {
    returnType = checkExpressionCachedEx(body, checkMode & ~CheckMode::SkipGenericFunctions);
    if (isConstContext(body)) {
      returnType = getRegularTypeOfLiteralType(returnType);
    }
    if (isAsync) {
      // From within an async function you can return either a non-promise value or a promise. Any
      // Promise/A+ compatible implementation will always assimilate any foreign promise, so the
      // return type of the body should be unwrapped to its awaited type, which we will wrap in
      // the native Promise<T> type later in this function.
      returnType = unwrapAwaitedType(checkAwaitedType(
          returnType, false /*withAlias*/, fn /*errorNode*/,
          &diagnostics::
              The_return_type_of_an_async_function_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member));
    }
  } else if (isGenerator) {
    auto [returnTypes, isNeverReturning] = checkAndAggregateReturnExpressionTypes(fn, checkMode);
    if (isNeverReturning) {
      fallbackReturnType = neverType_;
    } else if (!returnTypes.empty()) {
      returnType = getUnionTypeEx(returnTypes, UnionReduction::Subtype, nullptr, nullptr);
    }
    auto [yieldTypes, nextTypes] = checkAndAggregateYieldOperandTypes(fn, checkMode);
    if (!yieldTypes.empty()) {
      yieldType = getUnionTypeEx(yieldTypes, UnionReduction::Subtype, nullptr, nullptr);
    }
    if (!nextTypes.empty()) {
      nextType = getIntersectionType(nextTypes);
    }
  } else {
    auto [types, isNeverReturning] = checkAndAggregateReturnExpressionTypes(fn, checkMode);
    if (isNeverReturning) {
      // For an async function, the return type will not be never, but rather a Promise for never.
      if (isAsync) {
        return createPromiseReturnType(fn, neverType_);
      }
      // Normal function
      return neverType_;
    }
    if (types.empty()) {
      // For an async function, the return type will not be void/undefined, but rather a Promise for void/undefined.
      Type* contextualReturnType = getContextualReturnType(fn, ContextFlags::None);
      Type* emptyReturnType = voidType_;
      if (contextualReturnType != nullptr) {
        Type* unwrapped = unwrapReturnType(contextualReturnType, functionFlags);
        if (someType(unwrapped != nullptr ? unwrapped : voidType_,
                     [](Type* t) { return core::hasFlag(t->flags, TypeFlags::Undefined); })) {
          emptyReturnType = undefinedType_;
        }
      }
      if (isAsync) {
        return createPromiseReturnType(fn, emptyReturnType);
      }
      // Normal function
      return emptyReturnType;
    }
    // Return a union of the return expression types.
    returnType = getUnionTypeEx(types, UnionReduction::Subtype, nullptr, nullptr);
  }
  if (returnType != nullptr || yieldType != nullptr || nextType != nullptr) {
    if (yieldType != nullptr) {
      reportErrorsFromWidening(fn, yieldType, WideningKind::GeneratorYield);
    }
    if (returnType != nullptr) {
      reportErrorsFromWidening(fn, returnType, WideningKind::FunctionReturn);
    }
    if (nextType != nullptr) {
      reportErrorsFromWidening(fn, nextType, WideningKind::GeneratorNext);
    }
    if ((returnType != nullptr && isUnitType(returnType)) || (yieldType != nullptr && isUnitType(yieldType)) ||
        (nextType != nullptr && isUnitType(nextType))) {
      Signature* contextualSignature = getContextualSignatureForFunctionLikeDeclaration(fn);
      Type* contextualType = nullptr;
      if (contextualSignature == nullptr) {
        // No contextual type
      } else if (contextualSignature == getSignatureFromDeclaration(fn)) {
        if (!isGenerator) {
          contextualType = returnType;
        }
      } else {
        contextualType =
            instantiateContextualType(getReturnTypeOfSignature(contextualSignature), fn, ContextFlags::None);
      }
      if (isGenerator) {
        yieldType = getWidenedLiteralLikeTypeForContextualIterationTypeIfNeeded(yieldType, contextualType,
                                                                                IterationTypeKind::Yield, isAsync);
        returnType = getWidenedLiteralLikeTypeForContextualIterationTypeIfNeeded(returnType, contextualType,
                                                                                 IterationTypeKind::Return, isAsync);
        nextType = getWidenedLiteralLikeTypeForContextualIterationTypeIfNeeded(nextType, contextualType,
                                                                               IterationTypeKind::Next, isAsync);
      } else {
        returnType = getWidenedLiteralLikeTypeForContextualReturnTypeIfNeeded(returnType, contextualType, isAsync);
      }
    }
    if (yieldType != nullptr) {
      yieldType = getWidenedType(yieldType);
    }
    if (returnType != nullptr) {
      returnType = getWidenedType(returnType);
    }
    if (nextType != nullptr) {
      nextType = getWidenedType(nextType);
    }
  }
  if (returnType == nullptr) {
    returnType = fallbackReturnType;
  }
  if (isGenerator) {
    if (yieldType == nullptr) {
      yieldType = neverType_;
    }
    if (nextType == nullptr) {
      nextType = getContextualIterationType(IterationTypeKind::Next, fn);
      if (nextType == nullptr) {
        nextType = unknownType_;
      }
    }
    return createGeneratorType(yieldType, returnType, nextType, isAsync);
  }
  // From within an async function you can return either a non-promise value or a promise. Any
  // Promise/A+ compatible implementation will always assimilate any foreign promise, so the
  // return type of the body is awaited type of the body, wrapped in a native Promise<T> type.
  if (isAsync) {
    return createPromiseType(returnType);
  }
  return returnType;
}

std::pair<std::vector<Type*>, bool> Checker::checkAndAggregateReturnExpressionTypes(ast::Node* fn,
                                                                                    CheckMode checkMode) {
  ast::FunctionFlags functionFlags = ast::getFunctionFlags(fn);
  std::vector<Type*> aggregatedTypes;
  bool hasReturnWithNoExpression = functionHasImplicitReturn(fn);
  bool hasReturnOfTypeNever = false;
  ast::forEachReturnStatement(fn->body(), [&](ast::Node* returnStatement) -> bool {
    ast::Node* expr = returnStatement->expression();
    if (expr == nullptr) {
      hasReturnWithNoExpression = true;
      return false;
    }
    expr = ast::skipParentheses(expr);
    // Bare calls to this same function don't contribute to inference
    // and `return await` is also safe to unwrap here
    if (core::hasFlag(functionFlags, ast::FunctionFlags::Async) && ast::isAwaitExpression(expr)) {
      expr = ast::skipParentheses(expr->expression());
    }
    ast::Symbol* fnSym = ast::nodeSymbol(fn);
    if (ast::isCallExpression(expr) && ast::isIdentifier(expr->expression()) &&
        checkExpressionCached(expr->expression())->symbol == getMergedSymbol(fnSym) &&
        (!ast::isFunctionExpressionOrArrowFunction(fnSym->valueDeclaration()) ||
         isConstantReference(expr->expression()))) {
      hasReturnOfTypeNever = true;
      return false;
    }
    Type* t = checkExpressionCachedEx(expr, checkMode & ~CheckMode::SkipGenericFunctions);
    if (core::hasFlag(functionFlags, ast::FunctionFlags::Async)) {
      // From within an async function you can return either a non-promise value or a promise. Any
      // Promise/A+ compatible implementation will always assimilate any foreign promise, so the
      // return type of the body should be unwrapped to its awaited type, which should be wrapped in
      // the native Promise<T> type by the caller.
      t = unwrapAwaitedType(checkAwaitedType(
          t, false /*withAlias*/, fn,
          &diagnostics::
              The_return_type_of_an_async_function_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member));
    }
    if (core::hasFlag(t->flags, TypeFlags::Never)) {
      hasReturnOfTypeNever = true;
    }
    if (isConstContext(expr)) {
      t = getRegularTypeOfLiteralType(t);
    }
    if (std::ranges::find(aggregatedTypes, t) == aggregatedTypes.end()) {
      aggregatedTypes.push_back(t);
    }
    return false;
  });
  if (aggregatedTypes.empty() && !hasReturnWithNoExpression && (hasReturnOfTypeNever || mayReturnNever(fn))) {
    return {{}, true};
  }
  if (strictNullChecks_ && !aggregatedTypes.empty() && hasReturnWithNoExpression) {
    if (std::ranges::find(aggregatedTypes, undefinedType_) == aggregatedTypes.end()) {
      aggregatedTypes.push_back(undefinedType_);
    }
  }
  return {std::move(aggregatedTypes), false};
}

bool Checker::functionHasImplicitReturn(ast::Node* fn) {
  ast::BodyBase* bd = fn->bodyData();
  ast::FlowNode* endFlowNode = bd == nullptr ? nullptr : bd->endFlowNode;
  return endFlowNode != nullptr && isReachableFlowNode(endFlowNode);
}

std::pair<std::vector<Type*>, std::vector<Type*>> Checker::checkAndAggregateYieldOperandTypes(ast::Node* fn,
                                                                                              CheckMode checkMode) {
  std::vector<Type*> yieldTypes;
  std::vector<Type*> nextTypes;
  bool isAsync = core::hasFlag(ast::getFunctionFlags(fn), ast::FunctionFlags::Async);
  forEachYieldExpression(fn->body(), [&](ast::Node* yieldExpr) {
    Type* yieldExprType = undefinedWideningType_;
    if (yieldExpr->expression() != nullptr) {
      yieldExprType = checkExpressionEx(yieldExpr->expression(), checkMode & ~CheckMode::SkipGenericFunctions);
    }
    if (yieldExpr->expression() != nullptr && isConstContext(yieldExpr->expression())) {
      yieldExprType = getRegularTypeOfLiteralType(yieldExprType);
    }
    if (Type* yieldedType = getYieldedTypeOfYieldExpression(yieldExpr, yieldExprType, anyType_, isAsync);
        yieldedType != nullptr && std::ranges::find(yieldTypes, yieldedType) == yieldTypes.end()) {
      yieldTypes.push_back(yieldedType);
    }
    Type* nextType = nullptr;
    if (yieldExpr->asYieldExpression()->asteriskToken != nullptr) {
      IterationTypes iterationTypes = getIterationTypesOfIterable(
          yieldExprType, isAsync ? IterationUse::AsyncYieldStar : IterationUse::YieldStar, yieldExpr->expression());
      nextType = iterationTypes.nextType;
    } else {
      nextType = getContextualType(yieldExpr, ContextFlags::None);
    }
    if (nextType != nullptr && std::ranges::find(nextTypes, nextType) == nextTypes.end()) {
      nextTypes.push_back(nextType);
    }
    return false;
  });
  return {std::move(yieldTypes), std::move(nextTypes)};
}

Type* Checker::createPromiseType(Type* promisedType) {
  // creates a `Promise<T>` type where `T` is the promisedType argument
  Type* globalPromiseType = getGlobalTypeCached("Promise", 1, true);
  if (globalPromiseType != emptyGenericType_) {
    // if the promised type is itself a promise, get the underlying type; otherwise, fallback to the promised type
    // Unwrap an `Awaited<T>` to `T` to improve inference.
    Type* awaited = getAwaitedTypeNoAlias(unwrapAwaitedType(promisedType));
    Type* args[] = {awaited != nullptr ? awaited : unknownType_};
    return createTypeReference(globalPromiseType, args);
  }
  return unknownType_;
}

Type* Checker::createPromiseLikeType(Type* promisedType) {
  // creates a `PromiseLike<T>` type where `T` is the promisedType argument
  Type* globalPromiseLikeType = getGlobalTypeCached("PromiseLike", 1, true);
  if (globalPromiseLikeType != emptyGenericType_) {
    // if the promised type is itself a promise, get the underlying type; otherwise, fallback to the promised type
    // Unwrap an `Awaited<T>` to `T` to improve inference.
    Type* awaited = getAwaitedTypeNoAlias(unwrapAwaitedType(promisedType));
    Type* args[] = {awaited != nullptr ? awaited : unknownType_};
    return createTypeReference(globalPromiseLikeType, args);
  }
  return unknownType_;
}

Type* Checker::createPromiseReturnType(ast::Node* fn, Type* promisedType) {
  Type* promiseType = createPromiseType(promisedType);
  if (promiseType == unknownType_) {
    error(
        fn,
        ast::isImportCall(fn)
            ? diagnostics::
                  A_dynamic_import_call_returns_a_Promise_Make_sure_you_have_a_declaration_for_Promise_or_include_ES2015_in_your_lib_option
            : diagnostics::
                  An_async_function_or_method_must_return_a_Promise_Make_sure_you_have_a_declaration_for_Promise_or_include_ES2015_in_your_lib_option);
    return errorType_;
  }
  if (getGlobalPromiseConstructorSymbol() == nullptr) {
    error(
        fn,
        ast::isImportCall(fn)
            ? diagnostics::
                  A_dynamic_import_call_in_ES5_requires_the_Promise_constructor_Make_sure_you_have_a_declaration_for_the_Promise_constructor_or_include_ES2015_in_your_lib_option
            : diagnostics::
                  An_async_function_or_method_in_ES5_requires_the_Promise_constructor_Make_sure_you_have_a_declaration_for_the_Promise_constructor_or_include_ES2015_in_your_lib_option);
  }
  return promiseType;
}

Type* Checker::unwrapReturnType(Type* returnType, ast::FunctionFlags functionFlags) {
  bool isGenerator = core::hasFlag(functionFlags, ast::FunctionFlags::Generator);
  bool isAsync = core::hasFlag(functionFlags, ast::FunctionFlags::Async);
  if (isGenerator) {
    Type* returnIterationType =
        getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Return, returnType, isAsync);
    if (returnIterationType == nullptr) {
      return errorType_;
    }
    if (isAsync) {
      return getAwaitedTypeNoAlias(unwrapAwaitedType(returnIterationType));
    }
    return returnIterationType;
  }
  if (isAsync) {
    Type* awaited = getAwaitedTypeNoAlias(returnType);
    return awaited != nullptr ? awaited : errorType_;
  }
  return returnType;
}

void Checker::resolveAnonymousTypeMembers(Type* t) {
  ObjectType* d = t->asObjectType();
  if (d->target != nullptr) {
    setStructuredTypeMembers(t, nullptr, {}, {}, {});
    ast::SymbolTable* members = createInstantiatedSymbolTable(getPropertiesOfObjectType(d->target), d->mapper);
    auto callSignatures = instantiateSignatures(getSignaturesOfType(d->target, SignatureKind::Call), d->mapper);
    auto constructSignatures =
        instantiateSignatures(getSignaturesOfType(d->target, SignatureKind::Construct), d->mapper);
    auto indexInfos = instantiateIndexInfos(getIndexInfosOfType(d->target), d->mapper);
    setStructuredTypeMembers(t, members, callSignatures, constructSignatures, indexInfos);
    return;
  }
  ast::Symbol* symbol = getMergedSymbol(t->symbol);
  if (symbol == nullptr) {
    setStructuredTypeMembers(t, nullptr, {}, {}, {});
    return;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeLiteral)) {
    setStructuredTypeMembers(t, nullptr, {}, {}, {});
    ast::SymbolTable* members = getMembersOfSymbol(symbol);
    auto callSignatures = getSignaturesOfSymbol(ast::symbolTableGet(members, ast::internalSymbolNameCall));
    auto constructSignatures = getSignaturesOfSymbol(ast::symbolTableGet(members, ast::internalSymbolNameNew));
    auto indexInfos = getIndexInfosOfSymbol(symbol);
    setStructuredTypeMembers(t, members, callSignatures, constructSignatures, indexInfos);
    return;
  }
  ast::SymbolTable* members = getExportsOfSymbol(symbol);
  if (symbol == globalThisSymbol_ && members != nullptr) {
    ast::SymbolTable* varsOnly = ast::newSymbolTable(arena_);
    for (size_t i = 0; i < members->size(); ++i) {
      ast::Symbol* p = members->symbolAt(i);
      bool isAmbientModuleOnly =
          core::hasFlag(p->flags(), ast::SymbolFlags::ValueModule) && !p->declarations().empty() &&
          std::ranges::all_of(p->declarations(), [](ast::Node* decl) { return ast::isAmbientModule(decl); });
      if (!core::hasFlag(p->flags(), ast::SymbolFlags::BlockScoped) && !isAmbientModuleOnly) {
        varsOnly->set(arena_, p->name(), p);
      }
    }
    members = varsOnly;
  }
  IndexInfo* baseConstructorIndexInfo = nullptr;
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class)) {
    Type* classType = getDeclaredTypeOfSymbol(symbol);
    Type* baseConstructorType = getBaseConstructorTypeOfClass(classType);
    if (core::hasFlag(baseConstructorType->flags,
                      TypeFlags::Object | TypeFlags::Intersection | TypeFlags::TypeVariable)) {
      // Base static members are usually all shadowed (e.g. 'prototype'), in which case
      // the exports table can be used as is.
      auto baseProps = getPropertiesOfType(baseConstructorType);
      auto it = std::ranges::find_if(baseProps, [&](ast::Symbol* base) { return isInheritedMember(members, base); });
      if (it != baseProps.end()) {
        members = members != nullptr ? members->clone(arena_) : nullptr;
        members = addInheritedMembers(members, std::span<ast::Symbol* const>(it, baseProps.end()));
      }
    } else if (baseConstructorType == anyType_) {
      baseConstructorIndexInfo = anyBaseTypeIndexInfo_;
    }
  }
  setStructuredTypeMembers(t, members, {}, {}, {});
  std::vector<IndexInfo*> indexInfos;
  if (ast::Symbol* indexSymbol = ast::symbolTableGet(members, ast::internalSymbolNameIndex); indexSymbol != nullptr) {
    std::vector<ast::Symbol*> siblingSymbols;
    for (size_t i = 0; i < members->size(); ++i) {
      siblingSymbols.push_back(members->symbolAt(i));
    }
    auto infos = getIndexInfosOfIndexSymbol(indexSymbol, siblingSymbols);
    indexInfos.assign(infos.begin(), infos.end());
  } else {
    if (baseConstructorIndexInfo != nullptr) {
      indexInfos.push_back(baseConstructorIndexInfo);
    }
    if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Enum)) {
      bool hasNumeric = core::hasFlag(getDeclaredTypeOfSymbol(symbol)->flags, TypeFlags::Enum);
      if (!hasNumeric) {
        for (ast::Symbol* prop : structuredGetProperties(d)) {
          if (core::hasFlag(getTypeOfSymbol(prop)->flags, TypeFlags::NumberLike)) {
            hasNumeric = true;
            break;
          }
        }
      }
      if (hasNumeric) {
        indexInfos.push_back(enumNumberIndexInfo_);
      }
    }
  }
  if (!indexInfos.empty()) {
    ensureStructuredExtra(d)->indexInfos = arena_.copyArray<IndexInfo*>(indexInfos);
  }
  // We resolve the members before computing the signatures because a signature may use
  // typeof with a qualified name expression that circularly references the type we are
  // in the process of resolving (see issue #6072). The temporarily empty signature list
  // will never be observed because a qualified name can't reference signatures.
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Function | ast::SymbolFlags::Method)) {
    auto signatures = getSignaturesOfSymbol(symbol);
    if (!signatures.empty()) {
      StructuredTypeExtra* extra = ensureStructuredExtra(d);
      extra->signatures = signatures;
      extra->callSignatureCount = static_cast<int32_t>(signatures.size());
    }
  }
  // And likewise for construct signatures for classes
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class)) {
    Type* classType = getDeclaredTypeOfSymbol(symbol);
    std::span<Signature* const> constructSignatures =
        getSignaturesOfSymbol(ast::symbolTableGet(symbol->members(), ast::internalSymbolNameConstructor));
    std::vector<Signature*> defaults;
    if (constructSignatures.empty()) {
      defaults = getDefaultConstructSignatures(classType);
      constructSignatures = defaults;
    }
    if (!constructSignatures.empty()) {
      StructuredTypeExtra* extra = ensureStructuredExtra(d);
      std::vector<Signature*> all(extra->signatures.begin(), extra->signatures.end());
      all.insert(all.end(), constructSignatures.begin(), constructSignatures.end());
      extra->signatures = arena_.copyArray<Signature*>(all);
    }
  }
}

void Checker::resolveMappedTypeMembers(Type* t) {
  ast::SymbolTable* members = ast::newSymbolTable(arena_);
  std::vector<IndexInfo*> indexInfos;
  // Resolve upfront such that recursive references see an empty object type.
  setStructuredTypeMembers(t, nullptr, {}, {}, {});
  // In { [P in K]: T }, we refer to P as the type parameter type, K as the constraint type,
  // and T as the template type.
  Type* typeParameter = getTypeParameterFromMappedType(t);
  Type* constraintType = getConstraintTypeFromMappedType(t);
  Type* mappedType = t->asMappedType()->target != nullptr ? t->asMappedType()->target : t;
  Type* nameType = getNameTypeFromMappedType(mappedType);
  bool shouldLinkPropDeclarations = getMappedTypeNameTypeKind(mappedType) != MappedTypeNameTypeKind::Remapping;
  Type* templateType = getTemplateTypeFromMappedType(mappedType);
  Type* modifiersType = getApparentType(getModifiersTypeFromMappedType(t));
  // The 'T' in 'keyof T'
  MappedTypeModifiers templateModifiers = getMappedTypeModifiers(t);
  TypeFlags include = TypeFlags::StringOrNumberLiteralOrUnique;
  auto addMemberForKeyTypeWorker = [&](Type* keyType, Type* propNameType) {
    // If the current iteration type constituent is a string literal type, create a property.
    // Otherwise, for type string create a string index signature.
    if (isTypeUsableAsPropertyName(propNameType)) {
      std::string propName = getPropertyNameFromType(propNameType);
      // String enum members from separate enums with identical values
      // are distinct types with the same property name. Make the resulting
      // property symbol's name type be the union of those enum member types.
      if (ast::Symbol* existingProp = ast::symbolTableGet(members, propName); existingProp != nullptr) {
        ValueSymbolLinks* valueLinks = valueSymbolLinks_.get(existingProp);
        std::array<Type*, 2> nameParts = {valueLinks->getNameType(), propNameType};
        setValueSymbolNameType(arena_, valueLinks, getUnionType(nameParts));
        MappedSymbolLinks* mappedLinks = mappedSymbolLinks_.get(existingProp);
        std::array<Type*, 2> keyParts = {mappedLinks->keyType, keyType};
        Type* combinedKey = getUnionType(keyParts);
        mappedLinks->keyType = combinedKey;
      } else {
        ast::Symbol* modifiersProp = nullptr;
        if (isTypeUsableAsPropertyName(keyType)) {
          modifiersProp = getPropertyOfType(modifiersType, getPropertyNameFromType(keyType));
        }
        bool isOptional =
            core::hasFlag(templateModifiers, MappedTypeModifiers::IncludeOptional) ||
            (!core::hasFlag(templateModifiers, MappedTypeModifiers::ExcludeOptional) && modifiersProp != nullptr &&
             core::hasFlag(modifiersProp->flags(), ast::SymbolFlags::Optional));
        bool isReadonly = core::hasFlag(templateModifiers, MappedTypeModifiers::IncludeReadonly) ||
                          (!core::hasFlag(templateModifiers, MappedTypeModifiers::ExcludeReadonly) &&
                           modifiersProp != nullptr && isReadonlySymbol(modifiersProp));
        bool stripOptional = strictNullChecks_ && !isOptional && modifiersProp != nullptr &&
                             core::hasFlag(modifiersProp->flags(), ast::SymbolFlags::Optional);
        ast::CheckFlags lateFlag =
            modifiersProp != nullptr ? modifiersProp->checkFlags() & ast::CheckFlags::Late : ast::CheckFlags::None;
        ast::Symbol* prop = newSymbol(
            ast::SymbolFlags::Property | (isOptional ? ast::SymbolFlags::Optional : ast::SymbolFlags::None), propName);
        prop->setCheckFlags(lateFlag | ast::CheckFlags::Mapped |
                            (isReadonly ? ast::CheckFlags::Readonly : ast::CheckFlags::None) |
                            (stripOptional ? ast::CheckFlags::StripOptional : ast::CheckFlags::None));
        setValueSymbolContainingType(arena_, valueSymbolLinks_.get(prop), t);
        setValueSymbolNameType(arena_, valueSymbolLinks_.get(prop), propNameType);
        MappedSymbolLinks* mappedLinks = mappedSymbolLinks_.get(prop);
        mappedLinks->keyType = keyType;
        if (modifiersProp != nullptr) {
          mappedLinks->syntheticOrigin = modifiersProp;
          if (shouldLinkPropDeclarations) {
            prop->setDeclarations(arena_, modifiersProp->declarations());
          }
        }
        members->set(arena_, prop->name(), prop);
      }
    } else if (isValidIndexKeyType(propNameType) ||
               core::hasFlag(propNameType->flags, TypeFlags::Any | TypeFlags::Enum)) {
      Type* indexKeyType = propNameType;
      if (core::hasFlag(propNameType->flags, TypeFlags::Any | TypeFlags::String)) {
        indexKeyType = stringType_;
      } else if (core::hasFlag(propNameType->flags, TypeFlags::Number | TypeFlags::Enum)) {
        indexKeyType = numberType_;
      }
      Type* propType =
          instantiateType(templateType, appendTypeMapping(arena_, t->asMappedType()->mapper, typeParameter, keyType));
      IndexInfo* modifiersIndexInfo = getApplicableIndexInfo(modifiersType, propNameType);
      bool isReadonly = core::hasFlag(templateModifiers, MappedTypeModifiers::IncludeReadonly) ||
                        (!core::hasFlag(templateModifiers, MappedTypeModifiers::ExcludeReadonly) &&
                         modifiersIndexInfo != nullptr && modifiersIndexInfo->isReadonly);
      IndexInfo* indexInfo = newIndexInfo(indexKeyType, propType, isReadonly, nullptr, {});
      appendIndexInfo(indexInfos, indexInfo, true /*union*/);
    }
  };
  auto addMemberForKeyType = [&](Type* keyType) {
    Type* propNameType = keyType;
    if (nameType != nullptr) {
      propNameType =
          instantiateType(nameType, appendTypeMapping(arena_, t->asMappedType()->mapper, typeParameter, keyType));
    }
    Type* slot = nullptr;
    for (Type* m : propNameType->distributed(slot)) {
      addMemberForKeyTypeWorker(keyType, m);
    }
  };
  if (isMappedTypeWithKeyofConstraintDeclaration(t)) {
    // We have a { [P in keyof T]: X }
    forEachMappedTypePropertyKeyTypeAndIndexSignatureKeyType(modifiersType, include, false /*stringsOnly*/,
                                                             addMemberForKeyType);
  } else {
    // Go's forEachType visits a non-union once, even never. A key remapping
    // like [K in T as string] can still produce a string index in that case.
    Type* lowerBound = getLowerBoundOfKeyType(constraintType);
    if (lowerBound->isUnion()) {
      for (Type* key : lowerBound->types()) {
        addMemberForKeyType(key);
      }
    } else {
      addMemberForKeyType(lowerBound);
    }
  }
  setStructuredTypeMembers(t, members, {}, {}, arena_.copyArray<IndexInfo*>(indexInfos));
}

Type* Checker::getTypeOfMappedSymbol(ast::Symbol* symbol) {
  ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
  if (loadField(links->resolvedType) == nullptr) {
    Type* mappedType = links->getContainingType();
    if (!pushTypeResolution(symbol, TypeSystemPropertyName::Type)) {
      setMappedContainsError(mappedType->asMappedType(), true);
      return errorType_;
    }
    Type* target = mappedType->asMappedType()->target != nullptr ? mappedType->asMappedType()->target : mappedType;
    Type* templateType = getTemplateTypeFromMappedType(target);
    const MappedSymbolLinks* mappedLinks = mappedSymbolLinks_.tryGet(symbol);
    TypeMapper* mapper =
        appendTypeMapping(arena_, mappedType->asMappedType()->mapper, getTypeParameterFromMappedType(mappedType),
                          mappedLinks != nullptr ? mappedLinks->keyType : nullptr);
    Type* propType = instantiateType(templateType, mapper);
    // When creating an optional property in strictNullChecks mode, if 'undefined' isn't assignable to the
    // type, we include 'undefined' in the type. Similarly, when creating a non-optional property in strictNullChecks
    // mode, if the underlying property is optional we remove 'undefined' from the type.
    if (strictNullChecks_ && core::hasFlag(symbol->flags(), ast::SymbolFlags::Optional) &&
        !maybeTypeOfKind(propType, TypeFlags::Undefined | TypeFlags::Void)) {
      propType = getOptionalType(propType, true /*isProperty*/);
    } else if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::StripOptional)) {
      propType = removeMissingOrUndefinedType(propType);
    }
    if (popTypeResolution()) {
      return publishOnce(links->resolvedType, propType);
    }
    publishOnce(links->resolvedType, errorType_);
    error(currentNode_, diagnostics::Type_of_property_0_circularly_references_itself_in_mapped_type_1,
          {symbolToString(symbol), typeToString(mappedType)});
  }
  return loadField(links->resolvedType);
}

// Return the lower bound of the key type in a mapped type. Intuitively, the lower
// bound includes those keys that are known to always be present, for example because
// because of constraints on type parameters (e.g. 'keyof T' for a constrained T).
Type* Checker::getLowerBoundOfKeyType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Index)) {
    Type* apparent = getApparentType(t->asIndexType()->target);
    if (isGenericTupleType(apparent)) {
      return getKnownKeysOfTupleType(apparent);
    }
    return getIndexType(apparent);
  }
  if (core::hasFlag(t->flags, TypeFlags::Conditional)) {
    if (t->asConditionalType()->root->isDistributive) {
      Type* checkType = t->asConditionalType()->checkType;
      Type* constraint = getLowerBoundOfKeyType(checkType);
      if (constraint != checkType) {
        return getConditionalTypeInstantiation(t,
                                               prependTypeMapping(arena_, t->asConditionalType()->root->checkType,
                                                                  constraint, t->asConditionalType()->mapper),
                                               false /*forConstraint*/, nullptr);
      }
    }
    return t;
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    return mapTypeEx(t, [this](Type* m) { return getLowerBoundOfKeyType(m); }, true /*noReductions*/);
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    // Similarly to getTypeFromIntersectionTypeNode, we preserve the special string & {}, number & {},
    // and bigint & {} intersections that are used to prevent subtype reduction in union types.
    auto types = t->types();
    if (types.size() == 2 &&
        core::hasFlag(types[0]->flags, TypeFlags::String | TypeFlags::Number | TypeFlags::BigInt) &&
        types[1] == emptyTypeLiteralType_) {
      return t;
    }
    std::vector<Type*> mapped;
    bool changed = false;
    for (Type* m : types) {
      Type* lb = getLowerBoundOfKeyType(m);
      changed = changed || lb != m;
      mapped.push_back(lb);
    }
    return getIntersectionType(changed ? std::span<Type* const>(mapped) : types);
  }
  return t;
}

ast::SymbolTable* Checker::addInheritedMembers(ast::SymbolTable* symbols, std::span<ast::Symbol* const> baseSymbols) {
  for (ast::Symbol* base : baseSymbols) {
    if (isInheritedMember(symbols, base)) {
      if (symbols == nullptr) {
        symbols = ast::newSymbolTable(arena_);
      }
      symbols->set(arena_, base->name(), base);
    }
  }
  return symbols;
}

// Reports whether addInheritedMembers would add the base symbol to the given symbols.
bool isInheritedMember(const ast::SymbolTable* symbols, ast::Symbol* base) {
  if (isStaticPrivateIdentifierProperty(base)) {
    return false;
  }
  ast::Symbol* s = ast::symbolTableGet(symbols, base->name());
  return s == nullptr || !core::hasFlag(s->flags(), ast::SymbolFlags::Value);
}

Type* Checker::createNormalizedTypeReference(Type* target, std::span<Type* const> typeArguments) {
  if (core::hasFlag(target->objectFlags, ObjectFlags::Tuple)) {
    return createNormalizedTupleType(target, typeArguments);
  }
  return createTypeReference(target, typeArguments);
}

Type* Checker::createNormalizedTupleTypeEx(Type* target, std::span<Type* const> elementTypes, ObjectFlags objectFlags) {
  TupleType* d = target->asTupleType();
  if (!core::hasFlag(d->combinedFlags, ElementFlags::NonRequired)) {
    // No need to normalize when we only have regular required elements
    return createTypeReferenceEx(target, elementTypes, objectFlags);
  }
  if (core::hasFlag(d->combinedFlags, ElementFlags::Variadic)) {
    for (size_t i = 0; i < elementTypes.size(); ++i) {
      Type* e = elementTypes[i];
      if (i < d->elementInfos.size() && core::hasFlag(d->elementInfos[i].flags, ElementFlags::Variadic) &&
          core::hasFlag(e->flags, TypeFlags::Never | TypeFlags::Union)) {
        // Transform [A, ...(X | Y | Z)] into [A, ...X] | [A, ...Y] | [A, ...Z]
        std::vector<Type*> checkTypes(elementTypes.size());
        for (size_t j = 0; j < elementTypes.size(); ++j) {
          checkTypes[j] = j < d->elementInfos.size() && core::hasFlag(d->elementInfos[j].flags, ElementFlags::Variadic)
                              ? elementTypes[j]
                              : unknownType_;
        }
        if (checkCrossProductUnion(checkTypes)) {
          return mapType(e, [&](Type* t) -> Type* {
            std::vector<Type*> replaced(elementTypes.begin(), elementTypes.end());
            replaced[i] = t;
            return createNormalizedTupleTypeEx(target, replaced, objectFlags);
          });
        }
      }
    }
  }
  // We have optional, rest, or variadic elements that may need normalizing. Normalization ensures that all variadic
  // elements are generic and that the tuple type has one of the following layouts, disregarding variadic elements:
  // (1) Zero or more required elements, followed by zero or more optional elements, followed by zero or one rest
  // element. (2) Zero or more required elements, followed by a rest element, followed by zero or more required
  // elements. In either layout, zero or more generic variadic elements may be present at any location. Note that the
  // element types may contain an extra 'this' type argument that we want to ignore during normalization and then just
  // append to the normalized element types.
  TupleNormalizer n;
  if (!n.normalize(this, elementTypes.subspan(0, d->elementInfos.size()), d->elementInfos)) {
    return errorType_;
  }
  if (elementTypes.size() > d->elementInfos.size()) {
    n.types.push_back(elementTypes[d->elementInfos.size()]);
  }
  Type* tupleTarget = getTupleTargetType(n.infos, d->readonly);
  if (tupleTarget == emptyGenericType_) {
    return emptyObjectType_;
  }
  if (!n.types.empty()) {
    return createTypeReferenceEx(tupleTarget, n.types, objectFlags);
  }
  return tupleTarget;
}

Type* Checker::createNormalizedTupleType(Type* target, std::span<Type* const> elementTypes) {
  return createNormalizedTupleTypeEx(target, elementTypes, ObjectFlags::None);
}

bool TupleNormalizer::normalize(Checker* c, std::span<Type* const> elementTypes,
                                std::span<TupleElementInfo const> elementInfos) {
  c_ = c;
  lastRequiredIndex = -1;
  firstRestIndex = -1;
  lastOptionalOrRestIndex = -1;
  for (size_t i = 0; i < elementTypes.size(); ++i) {
    Type* t = elementTypes[i];
    const TupleElementInfo& info = elementInfos[i];
    if (core::hasFlag(info.flags, ElementFlags::Variadic)) {
      if (core::hasFlag(t->flags, TypeFlags::Any)) {
        add(t, TupleElementInfo{ElementFlags::Rest, info.labeledDeclaration});
      } else if (someContainedType(t, [c](Type* m) {
                   return core::hasFlag(m->flags, TypeFlags::InstantiableNonPrimitive) || c->isGenericMappedType(m);
                 })) {
        // Generic variadic elements stay as they are.
        add(t, info);
      } else if (isTupleType(t)) {
        std::span<Type* const> spreadTypes = c->getElementTypes(t);
        if (spreadTypes.size() + types.size() >= 10'000) {
          // currentNode is null when declaration emit resolves a type through the emit
          // resolver. There is no location to report against, and a diagnostic raised
          // during emit would never be shown on the command line or in the editor.
#ifdef TSPP_CENSUS
          ::tspp::checker::census::record(::tspp::checker::census::Event::TypeTooLarge, c->censusProgramId(),
                                          c->censusFile_);
#endif
          if (c->currentNode_ != nullptr) {
            c->error(c->currentNode_,
                     ast::isPartOfTypeNode(c->currentNode_)
                         ? diagnostics::Type_produces_a_tuple_type_that_is_too_large_to_represent
                         : diagnostics::Expression_produces_a_tuple_type_that_is_too_large_to_represent);
          }
          return false;
        }
        // Spread variadic elements with tuple types into the resulting tuple.
        std::span<TupleElementInfo const> spreadInfos = t->target()->asTupleType()->elementInfos;
        for (size_t j = 0; j < spreadTypes.size(); ++j) {
          add(spreadTypes[j], spreadInfos[j]);
        }
      } else {
        // Treat everything else as an array type and create a rest element.
        Type* s = nullptr;
        if (c->isArrayLikeType(t)) {
          s = c->getIndexTypeOfType(t, c->numberType_);
        }
        if (s == nullptr) {
          s = c->errorType_;
        }
        add(s, TupleElementInfo{ElementFlags::Rest, info.labeledDeclaration});
      }
    } else {
      // Copy other element kinds with no change.
      add(t, info);
    }
  }
  // Turn optional elements preceding the last required element into required elements
  for (int32_t i = 0; i < lastRequiredIndex; ++i) {
    if (core::hasFlag(infos[static_cast<size_t>(i)].flags, ElementFlags::Optional)) {
      infos[static_cast<size_t>(i)].flags = ElementFlags::Required;
    }
  }
  if (firstRestIndex >= 0 && firstRestIndex < lastOptionalOrRestIndex) {
    // Turn elements between first rest and last optional/rest into a single rest element
    std::vector<Type*> restTypes;
    for (int32_t i = firstRestIndex; i <= lastOptionalOrRestIndex; ++i) {
      Type* t = types[static_cast<size_t>(i)];
      if (core::hasFlag(infos[static_cast<size_t>(i)].flags, ElementFlags::Variadic)) {
        t = c->getIndexedAccessType(t, c->numberType_);
      }
      restTypes.push_back(t);
    }
    types[static_cast<size_t>(firstRestIndex)] = c->getUnionType(restTypes);
    types.erase(types.begin() + firstRestIndex + 1, types.begin() + lastOptionalOrRestIndex + 1);
    infos.erase(infos.begin() + firstRestIndex + 1, infos.begin() + lastOptionalOrRestIndex + 1);
  }
  return true;
}

void TupleNormalizer::add(Type* t, TupleElementInfo info) {
  if (core::hasFlag(info.flags, ElementFlags::Required)) {
    lastRequiredIndex = static_cast<int32_t>(types.size());
  }
  if (core::hasFlag(info.flags, ElementFlags::Rest) && firstRestIndex < 0) {
    firstRestIndex = static_cast<int32_t>(types.size());
  }
  if (core::hasFlag(info.flags, ElementFlags::Optional | ElementFlags::Rest)) {
    lastOptionalOrRestIndex = static_cast<int32_t>(types.size());
  }
  types.push_back(c_->addOptionalityEx(t, true /*isProperty*/, core::hasFlag(info.flags, ElementFlags::Optional)));
  infos.push_back(info);
}

// Return count of starting consecutive tuple elements of the given kind(s)
int32_t getStartElementCount(const TupleType* t, ElementFlags flags) {
  for (size_t i = 0; i < t->elementInfos.size(); ++i) {
    if (!core::hasFlag(t->elementInfos[i].flags, flags)) {
      return static_cast<int32_t>(i);
    }
  }
  return static_cast<int32_t>(t->elementInfos.size());
}

// Return count of ending consecutive tuple elements of the given kind(s)
int32_t getEndElementCount(const TupleType* t, ElementFlags flags) {
  for (size_t i = t->elementInfos.size(); i > 0; --i) {
    if (!core::hasFlag(t->elementInfos[i - 1].flags, flags)) {
      return static_cast<int32_t>(t->elementInfos.size() - i);
    }
  }
  return static_cast<int32_t>(t->elementInfos.size());
}

int32_t getTotalFixedElementCount(const TupleType* t) {
  return t->fixedLength + getEndElementCount(t, ElementFlags::Fixed);
}

std::span<Type* const> Checker::getElementTypes(Type* t) {
  std::span<Type* const> typeArguments = getTypeArguments(t);
  size_t arity = static_cast<size_t>(getTypeReferenceArity(t));
  if (typeArguments.size() == arity) {
    return typeArguments;
  }
  return typeArguments.subspan(0, arity);
}

int32_t Checker::getTypeReferenceArity(Type* t) {
  return static_cast<int32_t>(t->target()->asInterfaceType()->typeParameters().size());
}

Type* Checker::getElementTypeOfArrayType(Type* t) {
  if (isArrayType(t)) {
    return getTypeArguments(t)[0];
  }
  return nullptr;
}

bool Checker::isArrayLikeType(Type* t) {
  // A type is array-like if it is a reference to the global Array or global ReadonlyArray type,
  // or if it is not the undefined or null type and if it is assignable to ReadonlyArray<any>
  return isArrayType(t) ||
         (!core::hasFlag(t->flags, TypeFlags::Nullable) && isTypeAssignableTo(t, anyReadonlyArrayType_));
}

bool Checker::isEmptyArrayLiteralType(Type* t) {
  Type* elementType = getElementTypeOfArrayType(t);
  return elementType != nullptr && isEmptyLiteralType(elementType);
}

bool Checker::isEmptyLiteralType(Type* t) {
  if (strictNullChecks_) {
    return t == implicitNeverType_;
  }
  return t == undefinedWideningType_;
}

bool Checker::isTupleLikeType(Type* t) {
  if (isTupleType(t) || getPropertyOfType(t, "0") != nullptr) {
    return true;
  }
  if (isArrayLikeType(t)) {
    if (Type* lengthType = getTypeOfPropertyOfType(t, "length"); lengthType != nullptr) {
      return everyType(lengthType, [](Type* m) { return core::hasFlag(m->flags, TypeFlags::NumberLiteral); });
    }
  }
  return false;
}

bool Checker::isArrayOrTupleLikeType(Type* t) { return isArrayLikeType(t) || isTupleLikeType(t); }

bool Checker::isMutableArrayOrTuple(Type* t) {
  return (isArrayType(t) && !isReadonlyArrayType(t)) || (isTupleType(t) && !t->target()->asTupleType()->readonly);
}

bool Checker::isMutableArrayLikeType(Type* t) {
  // A type is mutable-array-like if it is a reference to the global Array type, or if it is not the
  // any, undefined, null or never type and if it is assignable to Array<any>
  return isMutableArrayOrTuple(t) ||
         (!core::hasFlag(t->flags, TypeFlags::Any | TypeFlags::Nullable | TypeFlags::Never) &&
          isTypeAssignableTo(t, anyArrayType_));
}

bool Checker::isConstTypeVariable(Type* t, int depth) {
  if (depth >= 5 || t == nullptr) {
    return false;
  }
  if (core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
    return t->symbol != nullptr && std::ranges::any_of(t->symbol->declarations(), [](ast::Node* d) {
             return ast::hasSyntacticModifier(d, ast::ModifierFlags::Const);
           });
  }
  if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
    return std::ranges::any_of(t->types(), [&](Type* s) { return isConstTypeVariable(s, depth); });
  }
  if (core::hasFlag(t->flags, TypeFlags::IndexedAccess)) {
    return isConstTypeVariable(t->asIndexedAccessType()->objectType, depth + 1);
  }
  if (core::hasFlag(t->flags, TypeFlags::Conditional)) {
    return isConstTypeVariable(getConstraintOfConditionalType(t), depth + 1);
  }
  if (core::hasFlag(t->flags, TypeFlags::Substitution)) {
    return isConstTypeVariable(t->asSubstitutionType()->baseType, depth);
  }
  if (core::hasFlag(t->objectFlags, ObjectFlags::Mapped)) {
    Type* typeVariable = getHomomorphicTypeVariable(t);
    return typeVariable != nullptr && isConstTypeVariable(typeVariable, depth);
  }
  if (isGenericTupleType(t)) {
    std::span<Type* const> elementTypes = getElementTypes(t);
    std::span<TupleElementInfo const> elementInfos = t->target()->asTupleType()->elementInfos;
    for (size_t i = 0; i < elementTypes.size(); ++i) {
      if (core::hasFlag(elementInfos[i].flags, ElementFlags::Variadic) && isConstTypeVariable(elementTypes[i], depth)) {
        return true;
      }
    }
  }
  return false;
}

bool Checker::isNoInferType(Type* t) {
  // A NoInfer<T> type is represented as a substitution type with a TypeFlags.Unknown constraint.
  return core::hasFlag(t->flags, TypeFlags::Substitution) &&
         core::hasFlag(t->asSubstitutionType()->constraint->flags, TypeFlags::Unknown);
}

ast::DiagnosticPtr Checker::elaborateNeverIntersection(ast::DiagnosticPtr chain, ast::Node* node, Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Intersection) &&
      core::hasFlag(typeObjectFlags(t), ObjectFlags::IsNeverIntersection)) {
    std::span<ast::Symbol* const> props = getPropertiesOfUnionOrIntersectionType(t);
    auto neverProp = std::ranges::find_if(props, [this](ast::Symbol* p) { return isDiscriminantWithNeverType(p); });
    if (neverProp != props.end()) {
      return newDiagnosticChainForNode(
          std::move(chain), node,
          diagnostics::
              The_intersection_0_was_reduced_to_never_because_property_1_has_conflicting_types_in_some_constituents,
          {typeToStringEx(t, nullptr, TypeFormatFlags::NoTypeReduction), symbolToString(*neverProp)});
    }
    auto privateProp = std::ranges::find_if(props, [](ast::Symbol* p) { return isConflictingPrivateProperty(p); });
    if (privateProp != props.end()) {
      return newDiagnosticChainForNode(
          std::move(chain), node,
          diagnostics::
              The_intersection_0_was_reduced_to_never_because_property_1_exists_in_multiple_constituents_and_is_private_in_some,
          {typeToStringEx(t, nullptr, TypeFormatFlags::NoTypeReduction), symbolToString(*privateProp)});
    }
  }
  return chain;
}

int32_t Checker::getMinTypeArgumentCount(std::span<Type* const> typeParameters) {
  int32_t minTypeArgumentCount = 0;
  for (size_t i = 0; i < typeParameters.size(); ++i) {
    if (!hasTypeParameterDefault(typeParameters[i])) {
      minTypeArgumentCount = static_cast<int32_t>(i) + 1;
    }
  }
  return minTypeArgumentCount;
}

bool Checker::hasTypeParameterDefault(Type* t) {
  return t->symbol != nullptr && std::ranges::any_of(t->symbol->declarations(), [](ast::Node* d) {
           return ast::isTypeParameterDeclaration(d) && d->asTypeParameterDeclaration()->defaultType != nullptr;
         });
}

std::vector<Type*> Checker::fillMissingTypeArguments(std::span<Type* const> typeArguments,
                                                     std::span<Type* const> typeParameters,
                                                     int32_t /*minTypeArgumentCount*/, bool isJavaScriptImplicitAny) {
  size_t numTypeParameters = typeParameters.size();
  if (numTypeParameters == 0) {
    return {};
  }
  size_t numTypeArguments = typeArguments.size();
  if (isJavaScriptImplicitAny || numTypeArguments < numTypeParameters) {
    // Go's mapper shares the result slice, so defaults instantiated later see the arguments filled in before them.
    std::span<Type*> result = arena_.makeArray<Type*>(numTypeParameters);
    std::copy_n(typeArguments.begin(), std::min(numTypeArguments, numTypeParameters), result.begin());
    // Map invalid forward references in default types to the error type
    for (size_t i = numTypeArguments; i < numTypeParameters; ++i) {
      result[i] = errorType_;
    }
    Type* baseDefaultType = getDefaultTypeArgumentType(isJavaScriptImplicitAny);
    for (size_t i = numTypeArguments; i < numTypeParameters; ++i) {
      Type* defaultType = getDefaultFromTypeParameter(typeParameters[i]);
      if (isJavaScriptImplicitAny && defaultType != nullptr &&
          (isTypeIdenticalTo(defaultType, unknownType_) || isTypeIdenticalTo(defaultType, emptyObjectType_))) {
        defaultType = anyType_;
      }
      if (defaultType != nullptr) {
        result[i] = instantiateType(defaultType, newTypeMapper(arena_, typeParameters, result));
      } else {
        result[i] = baseDefaultType;
      }
    }
    return {result.begin(), result.end()};
  }
  return {typeArguments.begin(), typeArguments.end()};
}

Type* Checker::getDefaultTypeArgumentType(bool isInJavaScriptFile) {
  if (isInJavaScriptFile) {
    return anyType_;
  }
  return unknownType_;
}

Type* Checker::getDefaultFromTypeParameter(Type* t) {
  if (!core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
    return nullptr;
  }
  Type* defaultType = getResolvedTypeParameterDefault(t);
  if (defaultType != noConstraintType_ && defaultType != circularConstraintType_) {
    return defaultType;
  }
  return nullptr;
}

Type* Checker::getResolvedTypeParameterDefault(Type* t) {
  TypeParameter* d = t->asTypeParameter();
  Type* resolved = typeParameterResolvedDefaultType(d);
  if (resolved == nullptr && d->target == nullptr && shareInstantiationMaps_ && !usesOverlay(t)) {
    return resolveTypeParameterDefaultShared(t);
  }
  if (resolved == nullptr) {
    if (d->target != nullptr) {
      Type* targetDefault = getResolvedTypeParameterDefault(d->target);
      if (targetDefault != nullptr) {
        resolved = instantiateType(targetDefault, d->mapper);
      } else {
        resolved = noConstraintType_;
      }
      setTypeParameterResolvedDefaultType(d, resolved);
    } else {
      // To block recursion, set the initial value to the resolvingDefaultType.
      setTypeParameterResolvedDefaultType(d, resolvingDefaultType_);
      Type* defaultType = noConstraintType_;
      if (t->symbol != nullptr) {
        ast::Node* defaultDeclaration = nullptr;
        for (ast::Node* decl : t->symbol->declarations()) {
          if (ast::isTypeParameterDeclaration(decl) && decl->asTypeParameterDeclaration()->defaultType != nullptr) {
            defaultDeclaration = decl->asTypeParameterDeclaration()->defaultType;
            break;
          }
        }
        if (defaultDeclaration != nullptr) {
          defaultType = getTypeFromTypeNode(defaultDeclaration);
        }
      }
      if (typeParameterResolvedDefaultType(d) == resolvingDefaultType_) {
        // If we have not been called recursively, set the correct default type.
        setTypeParameterResolvedDefaultType(d, defaultType);
      }
    }
  } else if (resolved == resolvingDefaultType_) {
    TSPP_CENSUS_RECORD(DefaultTypeCycle);
    noteOrderDependence();
    // If we are called recursively for this type parameter, mark the default as circular.
    setTypeParameterResolvedDefaultType(d, circularConstraintType_);
  }
  return typeParameterResolvedDefaultType(d);
}

// Store tasks share the type parameter, so the resolvingDefaultType marker that blocks recursion would read as a
// circular default to another task resolving it at the same time. The marker lives on this task's stack instead, and
// the type parameter gets only the result, the first one published.
Type* Checker::resolveTypeParameterDefaultShared(Type* t) {
  for (std::pair<Type*, bool>& resolving : resolvingTypeParameterDefaults_) {
    if (resolving.first == t) {
      TSPP_CENSUS_RECORD(DefaultTypeCycle);
      noteOrderDependence();
      resolving.second = true;
      return circularConstraintType_;
    }
  }
  resolvingTypeParameterDefaults_.emplace_back(t, false);
  Type* defaultType = noConstraintType_;
  if (t->symbol != nullptr) {
    for (ast::Node* decl : t->symbol->declarations()) {
      if (ast::isTypeParameterDeclaration(decl) && decl->asTypeParameterDeclaration()->defaultType != nullptr) {
        defaultType = getTypeFromTypeNode(decl->asTypeParameterDeclaration()->defaultType);
        break;
      }
    }
  }
  bool circular = resolvingTypeParameterDefaults_.back().second;
  resolvingTypeParameterDefaults_.pop_back();
  return publishOnce(t->asTypeParameter()->resolvedDefaultType, circular ? circularConstraintType_ : defaultType);
}

Type* Checker::getDefaultOrUnknownFromTypeParameter(Type* t) {
  Type* result = getDefaultFromTypeParameter(t);
  return result != nullptr ? result : unknownType_;
}

std::vector<Type*> Checker::getTypeArgumentsFromNode(ast::Node* node) {
  std::vector<Type*> result;
  for (ast::Node* typeArgument : node->typeArguments()) {
    result.push_back(getTypeFromTypeNode(typeArgument));
  }
  return result;
}

std::vector<Signature*> Checker::getDefaultConstructSignatures(Type* classType) {
  Type* baseConstructorType = getBaseConstructorTypeOfClass(classType);
  auto baseSignatures = getSignaturesOfType(baseConstructorType, SignatureKind::Construct);
  ast::Node* declaration = ast::getClassLikeDeclarationOfSymbol(classType->symbol);
  bool isAbstract = declaration != nullptr && ast::hasSyntacticModifier(declaration, ast::ModifierFlags::Abstract);
  if (baseSignatures.empty()) {
    SignatureFlags flags =
        isAbstract ? SignatureFlags::Construct | SignatureFlags::Abstract : SignatureFlags::Construct;
    return {newSignature(flags, nullptr, classType->asInterfaceType()->localTypeParameters(), nullptr, {}, classType,
                         nullptr, 0)};
  }
  ast::Node* baseTypeNode = getBaseTypeNodeOfClass(classType);
  bool isJavaScript = declaration != nullptr && ast::isInJSFile(declaration);
  std::vector<Type*> typeArguments = getTypeArgumentsFromNode(baseTypeNode);
  size_t typeArgCount = typeArguments.size();
  std::vector<Signature*> result;
  for (Signature* baseSig : baseSignatures) {
    std::span<Type* const> baseTypeParams = signatureTypeParameters(baseSig);
    size_t minTypeArgumentCount = static_cast<size_t>(getMinTypeArgumentCount(baseTypeParams));
    size_t typeParamCount = baseTypeParams.size();
    if (isJavaScript || (typeArgCount >= minTypeArgumentCount && typeArgCount <= typeParamCount)) {
      Signature* sig = nullptr;
      if (typeParamCount != 0) {
        sig = createSignatureInstantiation(
            baseSig, fillMissingTypeArguments(typeArguments, baseTypeParams, static_cast<int32_t>(minTypeArgumentCount),
                                              isJavaScript));
      } else {
        sig = cloneSignature(baseSig);
      }
      setSignatureTypeParameters(sig, classType->asInterfaceType()->localTypeParameters());
      sig->resolvedReturnType = classType;
      if (isAbstract) {
        sig->flags |= SignatureFlags::Abstract;
      } else {
        sig->flags &= ~SignatureFlags::Abstract;
      }
      result.push_back(sig);
    }
  }
  return result;
}

ast::Symbol* Checker::instantiateSymbol(ast::Symbol* symbol, TypeMapper* m) {
  if (symbol == nullptr || m == nullptr) {
    return symbol;
  }
  if (m->mapsThisOnly() && isThislessSymbol(symbol)) {
    return symbol;
  }
  const ValueSymbolLinks* links = valueSymbolLinks_.tryGet(symbol);
  // In store mode, avoid the cache-dependent resolvedType shortcut so whether a member keeps its
  // CheckFlags::Instantiated wrapper never varies with whether an unrelated query resolved symbol's primitive type
  // first; use a pure syntactic primitive-annotation check when m only substitutes type parameters.
  if (orderLayout_ != nullptr) {
    if (isNonInstantiablePrimitiveSymbol(symbol) && mapperMapsOnlyTypeParameters(m)) {
      return symbol;
    }
  } else if (Type* resolvedType = tryGetCachedValueSymbolType(symbol);
             resolvedType != nullptr && !core::hasFlag(resolvedType->flags, TypeFlags::StructuredOrInstantiable)) {
    if (!core::hasFlag(symbol->flags(), ast::SymbolFlags::SetAccessor)) {
      return symbol;
    }
    if (links != nullptr && links->getWriteType() != nullptr &&
        !core::hasFlag(links->getWriteType()->flags, TypeFlags::StructuredOrInstantiable)) {
      return symbol;
    }
  }
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Instantiated)) {
    TSPP_ASSERT(links != nullptr, "Instantiated symbol must have ValueSymbolLinks");
    symbol = links->target;
    m = newCompositeTypeMapper(arena_, links->mapper, m);
  }
  ast::Symbol* result = newSharedDataSymbol(symbol);
  result->setCheckFlags(ast::CheckFlags::Instantiated |
                        (symbol->checkFlags() & (ast::CheckFlags::Readonly | ast::CheckFlags::Late |
                                                 ast::CheckFlags::OptionalParameter | ast::CheckFlags::RestParameter)));
  ValueSymbolLinks* resultLinks = valueSymbolLinks_.get(result);
  resultLinks->target = symbol;
  resultLinks->mapper = m;
  if (links != nullptr) {
    setValueSymbolNameType(arena_, resultLinks, links->getNameType());
  }
  return result;
}

Type* Checker::getOrCreateTypeFromSignature(Signature* sig) {
  // There are two ways to declare a construct signature, one is by declaring a class constructor
  // using the constructor keyword, and the other is declaring a bare construct signature in an
  // object type literal or interface (using the new keyword). Each way of declaring a constructor
  // will result in a different declaration kind.
  if (const SignatureExtra* extra = signatureExtra(sig);
      extra != nullptr && loadField(extra->isolatedSignatureType) != nullptr) {
    return loadField(extra->isolatedSignatureType);
  }
  ast::Kind kind = sig->declaration != nullptr ? sig->declaration->kind : ast::Kind::Unknown;
  // If declaration is undefined, it is likely to be the signature of the default constructor.
  bool isConstructor = kind == ast::Kind::Unknown || kind == ast::Kind::Constructor ||
                       kind == ast::Kind::ConstructSignature || kind == ast::Kind::ConstructorType;
  ast::Symbol* symbol = sig->declaration != nullptr ? sig->declaration->declarationData()->symbol : nullptr;
  Type* t = newObjectType(ObjectFlags::Anonymous | ObjectFlags::SingleSignatureType, symbol);
  std::array<Signature*, 1> one = {sig};
  if (isConstructor) {
    setStructuredTypeMembers(t, nullptr, {}, arena_.copyArray<Signature*>(one), {});
  } else {
    setStructuredTypeMembers(t, nullptr, arena_.copyArray<Signature*>(one), {}, {});
  }
  if (shareInstantiationMaps_ && !isPreludeSignature(sig)) {
    // Tasks that reach one interned signature at once go on with the first type published.
    return publishOnce(ensureSignatureExtra(sig)->isolatedSignatureType, t);
  }
  ensureSignatureExtra(sig)->isolatedSignatureType = t;
  return t;
}

Signature* Checker::getErasedSignature(Signature* signature) {
  std::span<Type* const> sigTypeParams = signatureTypeParameters(signature);
  if (sigTypeParams.empty()) {
    return signature;
  }
  CachedSignatureKey key{signature, SignatureKeyKind::Erased};
  if (auto found = interns_->cachedSignatures_.find(key); found != nullptr) {
    return found;
  }
  Signature* erased = instantiateSignatureEx(signature, newArrayToSingleTypeMapper(arena_, sigTypeParams, anyType_),
                                             true /*eraseTypeParameters*/);
  return cacheResult(interns_->cachedSignatures_, key, erased);
}

Signature* Checker::getCanonicalSignature(Signature* signature) {
  if (signatureTypeParameters(signature).empty()) {
    return signature;
  }
  CachedSignatureKey key{signature, SignatureKeyKind::Canonical};
  if (auto found = interns_->cachedSignatures_.find(key); found != nullptr) {
    return found;
  }
  Signature* canonical = createCanonicalSignature(signature);
  return cacheResult(interns_->cachedSignatures_, key, canonical);
}

Signature* Checker::createCanonicalSignature(Signature* signature) {
  // Create an instantiation of the signature where each unconstrained type parameter is replaced with
  // its original. When a generic class or interface is instantiated, each generic method in the class or
  // interface is instantiated with a fresh set of cloned type parameters (which we need to handle scenarios
  // where different generations of the same type parameter are in scope). This leads to a lot of new type
  // identities, and potentially a lot of work comparing those identities, so here we create an instantiation
  // that uses the original type identities for all unconstrained type parameters.
  std::vector<Type*> typeArguments;
  for (Type* tp : signatureTypeParameters(signature)) {
    Type* target = tp->target();
    typeArguments.push_back(target != nullptr && getConstraintOfTypeParameter(target) == nullptr ? target : tp);
  }
  return getSignatureInstantiation(signature, typeArguments, ast::isInJSFile(signature->declaration),
                                   {} /*inferredTypeParameters*/);
}

Signature* Checker::getBaseSignature(Signature* signature) {
  std::span<Type* const> typeParameters = signatureTypeParameters(signature);
  if (typeParameters.empty()) {
    return signature;
  }
  CachedSignatureKey key{signature, SignatureKeyKind::Base};
  if (auto found = interns_->cachedSignatures_.find(key); found != nullptr) {
    return found;
  }
  std::vector<Type*> constraints;
  for (Type* tp : typeParameters) {
    Type* constraint = getConstraintOfTypeParameter(tp);
    constraints.push_back(constraint != nullptr ? constraint : unknownType_);
  }
  TypeMapper* baseConstraintMapper = newTypeMapper(arena_, typeParameters, constraints);
  std::vector<Type*> baseConstraintsVector;
  for (Type* tp : typeParameters) {
    baseConstraintsVector.push_back(instantiateType(tp, baseConstraintMapper));
  }
  std::span<Type* const> baseConstraints = arena_.copyArray<Type*>(baseConstraintsVector);
  // Run the immediate constraint mapper N-1 times so non-circular interdependent type parameters
  // resolve to their external dependencies without adding an extra expansion step for self-recursive constraints.
  for (size_t i = 0; i + 1 < typeParameters.size(); ++i) {
    baseConstraints = instantiateTypes(baseConstraints, baseConstraintMapper);
  }
  // and then apply a type eraser to remove any remaining circularly dependent type parameters
  baseConstraints = instantiateTypes(baseConstraints, newArrayToSingleTypeMapper(arena_, typeParameters, anyType_));
  Signature* result = instantiateSignatureEx(signature, newTypeMapper(arena_, typeParameters, baseConstraints),
                                             true /*eraseTypeParameters*/);
  return cacheResult(interns_->cachedSignatures_, key, result);
}

Signature* Checker::instantiateSignatureInContextOf(Signature* signature, Signature* contextualSignature,
                                                    InferenceContext* inferenceContext, TypeComparer compareTypes) {
  InferenceContext* context = newInferenceContext(getTypeParametersForMapper(signature), signature,
                                                  InferenceFlags::None, std::move(compareTypes));
  ScopedInferenceContext scope(*this, context);
  // We clone the inferenceContext to avoid fixing. For example, when the source signature is <T>(x: T) => T[] and
  // the contextual signature is (...args: A) => B, we want to infer the element type of A's constraint (say 'any')
  // for T but leave it possible to later infer '[any]' back to A.
  Type* restType = getEffectiveRestType(contextualSignature);
  TypeMapper* mapper = nullptr;
  if (inferenceContext != nullptr) {
    mapper = restType != nullptr && core::hasFlag(restType->flags, TypeFlags::TypeParameter)
                 ? inferenceContext->nonFixingMapper
                 : inferenceContext->mapper;
  }
  Signature* sourceSignature =
      mapper != nullptr ? instantiateSignature(contextualSignature, mapper) : contextualSignature;
  applyToParameterTypes(sourceSignature, signature, [&](Type* source, Type* target) {
    // Type parameters from outer context referenced by source type are fixed by instantiation of the source type
    inferTypes(context->inferences, source, target, InferencePriorityNone, false);
  });
  if (inferenceContext == nullptr) {
    applyToReturnTypes(contextualSignature, signature, [&](Type* source, Type* target) {
      inferTypes(context->inferences, source, target, InferencePriorityReturnType, false);
    });
  }
  return getSignatureInstantiation(signature, getInferredTypes(context),
                                   ast::isInJSFile(contextualSignature->declaration), {} /*inferredTypeParameters*/);
}

Signature* Checker::cloneSignature(Signature* sig) {
  Signature* result =
      newSignature(sig->flags & SignatureFlags::PropagatingFlags, sig->declaration, signatureTypeParameters(sig),
                   signatureThisParameter(sig), sig->parameters, nullptr, nullptr, sig->minArgumentCount);
  result->target = sig->target;
  result->mapper = sig->mapper;
  if (CompositeSignature* composite = signatureComposite(sig); composite != nullptr) {
    ensureSignatureExtra(result)->composite = composite;
  }
  return result;
}

Type* Checker::getApparentTypeOfIntersectionType(Type* t, Type* thisArgument) {
  if (t == thisArgument) {
    IntersectionType* d = t->asIntersectionType();
    Type* resolved = intersectionResolvedApparentType(d);
    if (resolved == nullptr) {
      resolved = getTypeWithThisArgument(t, thisArgument, true /*needApparentType*/);
      setIntersectionResolvedApparentType(d, resolved);
    }
    return resolved;
  }
  CachedTypeKey key{CachedTypeKind::ApparentType, thisArgument->id};
  if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* result = getTypeWithThisArgument(t, thisArgument, true /*needApparentType*/);
  return cacheResult(interns_->cachedTypes_, key, result);
}

Type* Checker::getApparentTypeOfMappedType(Type* t) {
  MappedType* m = t->asMappedType();
  Type* resolved = mappedResolvedApparentType(m);
  if (resolved == nullptr) {
    resolved = getResolvedApparentTypeOfMappedType(t);
    setMappedResolvedApparentType(m, resolved);
  }
  return resolved;
}

Type* Checker::getResolvedApparentTypeOfMappedType(Type* t) {
  Type* target = t->asMappedType()->target != nullptr ? t->asMappedType()->target : t;
  Type* typeVariable = getHomomorphicTypeVariable(target);
  if (typeVariable != nullptr && target->asMappedType()->declaration->asMappedTypeNode()->nameType == nullptr) {
    // We have a homomorphic mapped type or an instantiation of a homomorphic mapped type, i.e. a type
    // of the form { [P in keyof T]: X }. Obtain the modifiers type (the T of the keyof T), and if it is
    // another generic mapped type, recursively obtain its apparent type. Otherwise, obtain its base
    // constraint. Then, if every constituent of the base constraint is an array or tuple type, apply
    // this mapped type to the base constraint. It is safe to recurse when the modifiers type is a
    // mapped type because we protect again circular constraints in getTypeFromMappedTypeNode.
    Type* modifiersType = getModifiersTypeFromMappedType(t);
    Type* baseConstraint = isGenericMappedType(modifiersType) ? getApparentTypeOfMappedType(modifiersType)
                                                              : getBaseConstraintOfType(modifiersType);
    if (baseConstraint != nullptr && everyType(baseConstraint, [this](Type* m) {
          return isArrayOrTupleType(m) || isArrayOrTupleOrIntersection(m);
        })) {
      return instantiateType(target,
                             prependTypeMapping(arena_, typeVariable, baseConstraint, t->asMappedType()->mapper));
    }
  }
  return t;
}

Type* Checker::getApparentType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Object) && !core::hasFlag(t->objectFlags, ObjectFlags::Mapped)) {
    return t;
  }
  return getApparentTypeWorker(t);
}

Type* Checker::getApparentTypeWorker(Type* t) {
  Type* originalType = t;
  if (core::hasFlag(t->flags, TypeFlags::Instantiable)) {
    t = getBaseConstraintOfType(t);
    if (t == nullptr) {
      t = unknownType_;
    }
  }
  if (core::hasFlag(t->objectFlags, ObjectFlags::Mapped)) {
    return getApparentTypeOfMappedType(t);
  }
  if (core::hasFlag(t->objectFlags, ObjectFlags::Reference) && t != originalType) {
    return getTypeWithThisArgument(t, originalType, false /*needApparentType*/);
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    return getApparentTypeOfIntersectionType(t, originalType);
  }
  if (core::hasFlag(t->flags, TypeFlags::StringLike)) {
    return globalStringType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::NumberLike)) {
    return globalNumberType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::BigIntLike)) {
    return getGlobalBigIntType();
  }
  if (core::hasFlag(t->flags, TypeFlags::BooleanLike)) {
    return globalBooleanType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::ESSymbolLike)) {
    return getGlobalESSymbolType();
  }
  if (core::hasFlag(t->flags, TypeFlags::NonPrimitive)) {
    return emptyObjectType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::Index)) {
    return stringNumberSymbolType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::Unknown) && !strictNullChecks_) {
    return emptyObjectType_;
  }
  return t;
}

Type* Checker::getReducedType(Type* t) {
  if (!core::hasFlag(t->flags, TypeFlags::Union | TypeFlags::Intersection)) {
    return t;
  }
  return getReducedTypeWorker(t);
}

Type* Checker::getReducedTypeWorker(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    if (core::hasFlag(t->objectFlags, ObjectFlags::ContainsIntersections)) {
      if (Type* reducedType = unionReducedType(t->asUnionType()); reducedType != nullptr) {
        return reducedType;
      }
      Type* reducedType = getReducedUnionType(t);
      setUnionReducedType(t->asUnionType(), reducedType);
      return reducedType;
    }
  } else if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    if (!core::hasFlag(typeObjectFlags(t), ObjectFlags::IsNeverIntersectionComputed)) {
      if (shareInstantiationMaps_ && !usesOverlay(t)) {
        // The Computed flag set before computing stops recursion, but on shared types another task would read it as
        // the answer. This task's own stack stops its recursion; the type gets both flags at once when done.
        if (std::ranges::find(reducingIntersections_, t) != reducingIntersections_.end()) {
          return t;
        }
        reducingIntersections_.push_back(t);
        bool never = !isMappingOfSameObjectType(t->types()) && somePropertyReducesToNever(t);
        reducingIntersections_.pop_back();
        addTypeObjectFlags(t, never ? ObjectFlags::IsNeverIntersectionComputed | ObjectFlags::IsNeverIntersection
                                    : ObjectFlags::IsNeverIntersectionComputed);
      } else {
        addTypeObjectFlags(t, ObjectFlags::IsNeverIntersectionComputed);
        if (!isMappingOfSameObjectType(t->types()) && somePropertyReducesToNever(t)) {
          addTypeObjectFlags(t, ObjectFlags::IsNeverIntersection);
        }
      }
    }
    if (core::hasFlag(typeObjectFlags(t), ObjectFlags::IsNeverIntersection)) {
      return neverType_;
    }
  }
  return t;
}

bool Checker::isMappingOfSameObjectType(std::span<Type* const> types) {
  if (!types.empty() && core::hasFlag(types[0]->objectFlags, ObjectFlags::Mapped)) {
    if (Type* firstType = getModifiersTypeFromMappedType(types[0]);
        core::hasFlag(firstType->flags, TypeFlags::Object)) {
      for (size_t i = 1; i < types.size(); ++i) {
        if (!core::hasFlag(types[i]->objectFlags, ObjectFlags::Mapped) ||
            getModifiersTypeFromMappedType(types[i]) != firstType) {
          return false;
        }
      }
      return true;
    }
  }
  return false;
}

bool Checker::somePropertyReducesToNever(Type* t) {
  // Collect declaration counts for each property across all constituent types of the intersection.
  std::vector<std::pair<std::string_view, int32_t>> counts;
  ankerl::unordered_dense::map<std::string_view, size_t> indexByName;
  auto add = [&](std::string_view name) {
    auto [it, inserted] = indexByName.try_emplace(name, counts.size());
    if (inserted) {
      counts.emplace_back(name, 1);
    } else {
      counts[it->second].second++;
    }
  };
  std::span<Type* const> types = t->types();
  for (Type* m : types) {
    for (ast::Symbol* prop : getLayoutPropertiesOfType(m)) {
      add(prop->name());
    }
  }
  // Check if any property appears in more than one constituent type and reduces to 'never'.
  // Go in the order the properties were found so the combined properties are created in the same order every time.
  for (const auto& [name, count] : counts) {
    if (count > 1) {
      if (ast::Symbol* prop = getPropertyOfUnionOrIntersectionType(t, name, true /*skipObjectFunctionPropertyAugment*/);
          prop != nullptr && isNeverReducedProperty(prop)) {
        return true;
      }
    }
  }
  return false;
}

Type* Checker::getReducedUnionType(Type* unionType) {
  std::span<Type* const> types = unionType->types();
  std::vector<Type*> reducedTypes;
  reducedTypes.reserve(types.size());
  bool changed = false;
  for (Type* m : types) {
    Type* r = getReducedType(m);
    changed = changed || r != m;
    reducedTypes.push_back(r);
  }
  if (!changed) {
    return unionType;
  }
  Type* reduced = getUnionType(reducedTypes);
  if (core::hasFlag(reduced->flags, TypeFlags::Union)) {
    setUnionReducedType(reduced->asUnionType(), reduced);
  }
  return reduced;
}

bool Checker::isNeverReducedProperty(ast::Symbol* prop) {
  return isDiscriminantWithNeverType(prop) || isConflictingPrivateProperty(prop);
}

bool Checker::isDiscriminantWithNeverType(ast::Symbol* prop) {
  // Return true for a synthetic non-optional property with non-uniform types, where at least one is
  // a literal type and none is never, that reduces to never.
  return !core::hasFlag(prop->flags(), ast::SymbolFlags::Optional) &&
         (prop->checkFlags() & (ast::CheckFlags::NonUniformAndLiteral | ast::CheckFlags::HasNeverType)) ==
             ast::CheckFlags::NonUniformAndLiteral &&
         core::hasFlag(getTypeOfSymbol(prop)->flags, TypeFlags::Never);
}

bool isConflictingPrivateProperty(ast::Symbol* prop) {
  // Return true for a synthetic property with multiple declarations, at least one of which is private.
  return prop->valueDeclaration() == nullptr && core::hasFlag(prop->checkFlags(), ast::CheckFlags::ContainsPrivate);
}

Type* Checker::getReducedApparentType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Object) && !core::hasFlag(t->objectFlags, ObjectFlags::Mapped)) {
    return t;
  }
  return getReducedType(getApparentType(getReducedType(t)));
}

Type* Checker::getGlobalBigIntType() {
  if (globalBigIntType_ == nullptr) {
    globalBigIntType_ = getGlobalType("BigInt", 0, false);
  }
  return globalBigIntType_;
}

ast::Symbol* Checker::getGlobalESSymbolConstructorSymbolOrNil() {
  if (!globalESSymbolConstructorSymbolResolved_) {
    globalESSymbolConstructorSymbol_ = getGlobalSymbol("Symbol", ast::SymbolFlags::Value, nullptr);
    globalESSymbolConstructorSymbolResolved_ = true;
  }
  return globalESSymbolConstructorSymbol_;
}

Type* Checker::getGlobalESSymbolType() {
  if (globalESSymbolType_ == nullptr) {
    globalESSymbolType_ = getGlobalType("Symbol", 0, false);
  }
  return globalESSymbolType_;
}

bool Checker::typeHasCallOrConstructSignatures(Type* t) {
  return core::hasFlag(t->flags, TypeFlags::StructuredType) &&
         !structuredSignatures(resolveStructuredTypeMembers(t)).empty();
}

Type* Checker::getLiteralTypeFromPropertyName(ast::Node* name) {
  if (ast::isPrivateIdentifier(name)) {
    return neverType_;
  }
  if (ast::isNumericLiteral(name)) {
    return getRegularTypeOfLiteralType(checkExpression(name));
  }
  if (ast::isComputedPropertyName(name)) {
    return getRegularTypeOfLiteralType(checkComputedPropertyName(name));
  }
  std::string propertyName = getPropertyNameForPropertyNameNodeLocal(name);
  if (propertyName != ast::internalSymbolNameMissing) {
    return getStringLiteralType(propertyName);
  }
  if (ast::isExpressionNode(name)) {
    return getRegularTypeOfLiteralType(checkExpression(name));
  }
  return neverType_;
}

bool Checker::isKeyTypeIncluded(Type* keyType, TypeFlags include) {
  return core::hasFlag(keyType->flags, include) ||
         (core::hasFlag(keyType->flags, TypeFlags::Intersection) &&
          std::ranges::any_of(keyType->types(), [&](Type* t) { return isKeyTypeIncluded(t, include); }));
}

Type* Checker::getSubstitutionIntersection(Type* t) {
  if (isNoInferType(t)) {
    return t->asSubstitutionType()->baseType;
  }
  std::array<Type*, 2> parts = {t->asSubstitutionType()->constraint, t->asSubstitutionType()->baseType};
  return getIntersectionType(parts);
}

bool Checker::shouldDeferIndexType(Type* t, IndexFlags indexFlags) {
  if (core::hasFlag(t->flags, TypeFlags::InstantiableNonPrimitive) || isGenericTupleType(t)) {
    return true;
  }
  if (isGenericMappedType(t) && getNameTypeFromMappedType(t) != nullptr) {
    return true;
  }
  return (core::hasFlag(t->flags, TypeFlags::Union) && !core::hasFlag(indexFlags, IndexFlags::NoReducibleCheck) &&
          isGenericReducibleType(t)) ||
         (core::hasFlag(t->flags, TypeFlags::Intersection) && maybeTypeOfKind(t, TypeFlags::Instantiable) &&
          std::ranges::any_of(t->types(), [this](Type* m) { return isEmptyAnonymousObjectType(m); }));
}

MappedTypeNameTypeKind Checker::getMappedTypeNameTypeKind(Type* t) {
  Type* nameType = getNameTypeFromMappedType(t);
  if (nameType == nullptr) {
    return MappedTypeNameTypeKind::None;
  }
  if (isTypeAssignableTo(nameType, getTypeParameterFromMappedType(t))) {
    return MappedTypeNameTypeKind::Filtering;
  }
  return MappedTypeNameTypeKind::Remapping;
}

Type* Checker::getIndexTypeForGenericType(Type* t, IndexFlags indexFlags) {
  CachedTypeKey key{
      core::hasFlag(indexFlags, IndexFlags::StringsOnly) ? CachedTypeKind::StringIndexType : CachedTypeKind::IndexType,
      t->id};
  if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* indexType = newIndexType(t, indexFlags & IndexFlags::StringsOnly);
  return cacheResult(interns_->cachedTypes_, key, indexType);
}

Type* Checker::getIndexTypeForMappedType(Type* t, IndexFlags indexFlags) {
  Type* typeParameter = getTypeParameterFromMappedType(t);
  Type* constraintType = getConstraintTypeFromMappedType(t);
  Type* nameType = getNameTypeFromMappedType(t->asMappedType()->target != nullptr ? t->asMappedType()->target : t);
  if (nameType == nullptr && !core::hasFlag(indexFlags, IndexFlags::NoIndexSignatures)) {
    // no mapping and no filtering required, just quickly bail to returning the constraint in the common case
    return constraintType;
  }
  std::vector<Type*> keyTypes;
  auto addMemberForKeyType = [&](Type* keyType) {
    Type* propNameType = keyType;
    if (nameType != nullptr) {
      propNameType =
          instantiateType(nameType, appendTypeMapping(arena_, t->asMappedType()->mapper, typeParameter, keyType));
    }
    // `keyof` currently always returns `string | number` for concrete `string` index signatures - the below ternary
    // keeps that behavior for mapped types. See `getLiteralTypeFromProperties` where there's a similar ternary to
    // cause the same behavior.
    keyTypes.push_back(propNameType == stringType_ ? stringOrNumberType_ : propNameType);
  };
  auto forEachKey = [&](Type* keys) {
    Type* slot = nullptr;
    std::vector<Type*> members;
    for (Type* m : keys->distributed(slot)) {
      members.push_back(m);
    }
    for (Type* m : members) {
      addMemberForKeyType(m);
    }
  };
  // Calling getApparentType on the `T` of a `keyof T` in the constraint type of a generic mapped type can
  // trigger a circularity. For example, `T extends { [P in keyof T & string as Captitalize<P>]: any }` is
  // a circular definition. For this reason, we only eagerly manifest the keys if the constraint is non-generic.
  if (isGenericIndexType(constraintType)) {
    if (isMappedTypeWithKeyofConstraintDeclaration(t)) {
      // We have a generic index and a homomorphic mapping and a key remapping - we need to defer
      // the whole `keyof whatever` for later since it's not safe to resolve the shape of modifier type.
      return getIndexTypeForGenericType(t, indexFlags);
    }
    // Include the generic component in the resulting type.
    forEachKey(constraintType);
  } else if (isMappedTypeWithKeyofConstraintDeclaration(t)) {
    Type* modifiersType = getApparentType(getModifiersTypeFromMappedType(t));
    // The 'T' in 'keyof T'
    forEachMappedTypePropertyKeyTypeAndIndexSignatureKeyType(modifiersType, TypeFlags::StringOrNumberLiteralOrUnique,
                                                             core::hasFlag(indexFlags, IndexFlags::StringsOnly),
                                                             addMemberForKeyType);
  } else {
    forEachKey(getLowerBoundOfKeyType(constraintType));
  }
  // We had to pick apart the constraintType to potentially map/filter it - compare the final resulting list with the
  // original constraintType, so we can return the union that preserves aliases/origin data if possible.
  Type* result = nullptr;
  if (core::hasFlag(indexFlags, IndexFlags::NoIndexSignatures)) {
    result = filterType(getUnionType(keyTypes),
                        [](Type* m) { return !core::hasFlag(m->flags, TypeFlags::Any | TypeFlags::String); });
  } else {
    result = getUnionType(keyTypes);
  }
  if (core::hasFlag(result->flags, TypeFlags::Union) && core::hasFlag(constraintType->flags, TypeFlags::Union) &&
      getTypeListKey(result->types()) == getTypeListKey(constraintType->types())) {
    return constraintType;
  }
  return result;
}

Type* Checker::getIndexType(Type* t) { return getIndexTypeEx(t, IndexFlags::None); }

Type* Checker::getIndexTypeEx(Type* t, IndexFlags indexFlags) {
  t = getReducedType(t);
  if (isNoInferType(t)) {
    return getNoInferType(getIndexTypeEx(t->asSubstitutionType()->baseType, indexFlags));
  }
  if (shouldDeferIndexType(t, indexFlags)) {
    return getIndexTypeForGenericType(t, indexFlags);
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    std::vector<Type*> types;
    for (Type* m : t->types()) {
      types.push_back(getIndexTypeEx(m, indexFlags));
    }
    return getIntersectionType(types);
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    std::vector<Type*> types;
    for (Type* m : t->types()) {
      types.push_back(getIndexTypeEx(m, indexFlags));
    }
    return getUnionType(types);
  }
  if (core::hasFlag(t->objectFlags, ObjectFlags::Mapped)) {
    return getIndexTypeForMappedType(t, indexFlags);
  }
  if (t == wildcardType_) {
    return wildcardType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::Unknown)) {
    return neverType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::Any | TypeFlags::Never)) {
    return stringNumberSymbolType_;
  }
  TypeFlags include =
      (core::hasFlag(indexFlags, IndexFlags::NoIndexSignatures) ? TypeFlags::StringLiteral : TypeFlags::StringLike) |
      (core::hasFlag(indexFlags, IndexFlags::StringsOnly) ? TypeFlags::None
                                                          : TypeFlags::NumberLike | TypeFlags::ESSymbolLike);
  return getLiteralTypeFromProperties(t, include, indexFlags == IndexFlags::None);
}

Type* Checker::getExtractStringType(Type* t) {
  if (ast::Symbol* extractTypeAlias = getGlobalExtractSymbol(); extractTypeAlias != nullptr) {
    std::array<Type*, 2> typeArguments = {t, stringType_};
    return getTypeAliasInstantiation(extractTypeAlias, typeArguments, nullptr);
  }
  return stringType_;
}

Type* Checker::getLiteralTypeFromProperties(Type* t, TypeFlags include, bool includeOrigin) {
  PropertiesTypesKey key{t->id, include, includeOrigin};
  if (auto found = interns_->propertiesTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* origin = nullptr;
  if ((includeOrigin && core::hasFlag(t->objectFlags, ObjectFlags::ClassOrInterface | ObjectFlags::Reference)) ||
      t->alias != nullptr) {
    origin = newIndexType(t, IndexFlags::None);
  }
  auto props = getLayoutPropertiesOfType(t);
  auto indexInfos = getIndexInfosOfType(t);
  std::vector<Type*> types;
  types.reserve(props.size() + indexInfos.size());
  for (ast::Symbol* prop : props) {
    types.push_back(getLiteralTypeFromProperty(prop, include, false));
  }
  for (IndexInfo* info : indexInfos) {
    if (info != enumNumberIndexInfo_ && isKeyTypeIncluded(info->keyType, include)) {
      if (info->keyType == stringType_ && core::hasFlag(include, TypeFlags::Number)) {
        types.push_back(stringOrNumberType_);
      } else {
        types.push_back(info->keyType);
      }
    }
  }
  Type* result = getUnionTypeEx(types, UnionReduction::Literal, nullptr, origin);
  return cacheResult(interns_->propertiesTypes_, key, result);
}

Type* Checker::getLiteralTypeFromProperty(ast::Symbol* prop, TypeFlags include, bool includeNonPublic) {
  if (includeNonPublic ||
      !core::hasFlag(getDeclarationModifierFlagsFromSymbol(prop), ast::ModifierFlags::NonPublicAccessibilityModifier)) {
    const ValueSymbolLinks* propLinks = valueSymbolLinks_.tryGet(getLateBoundSymbol(prop));
    Type* t = propLinks != nullptr ? propLinks->getNameType() : nullptr;
    if (t == nullptr) {
      if (prop->name() == ast::internalSymbolNameDefault) {
        t = getStringLiteralType("default");
      } else {
        ast::Node* name = ast::getNameOfDeclaration(prop->valueDeclaration());
        if (name != nullptr) {
          t = getLiteralTypeFromPropertyName(name);
        }
        if (t == nullptr && !isKnownSymbol(prop)) {
          t = getStringLiteralType(ast::symbolName(prop));
        }
      }
    }
    if (t != nullptr && core::hasFlag(t->flags, include)) {
      return t;
    }
  }
  return neverType_;
}

std::span<Type* const> Checker::getTypeArguments(Type* t) {
  TypeReference* d = t->asTypeReference();
  if (d->node == nullptr) {
    return resolvedTypeArguments(d);
  }
  if (usesOverlay(t)) [[unlikely]] {
    return getTypeArgumentsWorker(t);
  }
  uint16_t lazy = t->lazyObjectFlags.load(std::memory_order_acquire);
  if ((lazy & Type::kTypeArgumentsCompleteBit) != 0) [[likely]] {
    return d->resolvedTypeArguments;
  }
  // One task resolves a deferred reference's arguments; others wait for them. The task resolving them that reaches
  // the reference again resolves them again, as one checker does (and finds the circularity). If waiting would never
  // end, this task resolves them into an overlay of its own.
  const void* key = reinterpret_cast<const char*>(t) + 1;
  if ((lazy & Type::kTypeArgumentsClaimedBit) != 0 && holdsClaim(key)) {
    return getTypeArgumentsWorker(t);
  }
  std::span<Type* const> result;
  resolveTypeGroup(
      t, key, Type::kTypeArgumentsClaimedBit, Type::kTypeArgumentsCompleteBit,
      [&] { result = getTypeArgumentsWorker(t); },
      [&] {
        privatizeType(t)->resolvedTypeArguments = {};
        result = getTypeArgumentsWorker(t);
      });
  if (!usesOverlay(t)) {
    return d->resolvedTypeArguments;
  }
  return result;
}

std::span<Type* const> Checker::getTypeArgumentsWorker(Type* t) {
  TypeReference* d = t->asTypeReference();
  // Read the field this task writes, complete or not.
  auto own = [&] { return usesOverlay(t) ? preludeResolvedTypeArgumentsSlow(d) : d->resolvedTypeArguments; };
  if (own().empty()) {
    // Only deferred type references (which have a node) resolve their arguments lazily; the others were created with
    // their arguments, so an empty list is their resolved value.
    InterfaceType* n = d->target->asInterfaceType();
    auto errorArguments = [&]() {
      std::span<Type*> errors = arena_.makeArray<Type*>(n->typeParameters().size());
      std::ranges::fill(errors, errorType_);
      return std::span<Type* const>(errors);
    };
    if (!pushTypeResolution(t, TypeSystemPropertyName::ResolvedTypeArguments)) {
      return errorArguments();
    }
    std::vector<Type*> typeArguments;
    ast::Node* node = d->node;
    switch (node->kind) {
      case ast::Kind::TypeReference: {
        typeArguments.assign(n->outerTypeParameters().begin(), n->outerTypeParameters().end());
        std::vector<Type*> effective = getEffectiveTypeArguments(node, n->localTypeParameters());
        typeArguments.insert(typeArguments.end(), effective.begin(), effective.end());
        break;
      }
      case ast::Kind::ArrayType:
        typeArguments.push_back(getTypeFromTypeNode(node->asArrayTypeNode()->elementType));
        break;
      case ast::Kind::TupleType:
        for (ast::Node* element : node->elements()) {
          typeArguments.push_back(getTypeFromTypeNode(element));
        }
        break;
      default:
        core::fatal("Unhandled case in getTypeArguments");
    }
    if (popTypeResolution()) {
      if (own().empty()) {
        setResolvedTypeArguments(d, instantiateTypes(arena_.copyArray<Type*>(typeArguments), d->mapper));
      }
    } else {
      if (own().empty()) {
        setResolvedTypeArguments(d, errorArguments());
      }
      ast::Node* errorNode = node != nullptr ? node : currentNode_;
      if (d->target->symbol != nullptr) {
        error(errorNode, diagnostics::Type_arguments_for_0_circularly_reference_themselves,
              {symbolToString(d->target->symbol)});
      } else {
        error(errorNode, diagnostics::Tuple_type_arguments_circularly_reference_themselves);
      }
    }
  }
  return own();
}

std::vector<Type*> Checker::getEffectiveTypeArguments(ast::Node* node, std::span<Type* const> typeParameters) {
  std::vector<Type*> typeArguments;
  for (ast::Node* typeArgument : node->typeArguments()) {
    typeArguments.push_back(getTypeFromTypeNode(typeArgument));
  }
  return fillMissingTypeArguments(typeArguments, typeParameters, getMinTypeArgumentCount(typeParameters),
                                  ast::isInJSFile(node));
}

Type* Checker::getNonNullableType(Type* t) {
  if (strictNullChecks_) {
    return getAdjustedTypeWithFacts(t, TypeFacts::NEUndefinedOrNull);
  }
  return t;
}

bool Checker::isNullableType(Type* t) { return hasTypeFacts(t, TypeFacts::IsUndefinedOrNull); }

Type* Checker::getOptionalType(Type* t, bool isProperty) {
  TSPP_ASSERT(strictNullChecks_, "getOptionalType requires strictNullChecks");
  if (core::hasFlag(t->flags, TypeFlags::Undefined)) {
    return t;
  }
  Type* optional = isProperty ? undefinedOrMissingType_ : undefinedType_;
  std::array<Type*, 2> parts = {t, optional};
  return getUnionType(parts);
}

Type* Checker::getNonNullableTypeIfNeeded(Type* t) {
  if (isNullableType(t)) {
    return getNonNullableType(t);
  }
  return t;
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

bool Checker::containsUndefinedType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    t = t->types()[0];
  }
  return core::hasFlag(t->flags, TypeFlags::Undefined);
}

// Every entry in a closed walk caches the circular constraint, regardless of
// which one we reach first. Only follow edges computeBaseConstraint must take.
// Resolving another constraint here could itself change the resolution stack.
bool Checker::isClosedBaseConstraintCycle(std::span<const TypeResolution> cycle) {
  Type* next = std::get<Type*>(cycle.front().target);
  if (cycle.size() == 1) {
    if (next->kind == TypeKind::IndexedAccess) {
      return true;
    }
    if (next->kind == TypeKind::TypeParameter) {
      if (next->symbol == nullptr || next->symbol->declarations().size() != 1 ||
          getConstraintDeclaration(next) != nullptr) {
        return false;
      }
      auto* infer = next->symbol->declarations().front()->parent;
      if (infer == nullptr || !ast::isInferTypeNode(infer)) {
        return false;
      }
      // Even a bare 'infer U' can inherit a constraint in F<infer U>.
      // While forming F<U>, one task can encounter a cycle before another
      // instantiates the constraint. Check the corresponding alias parameter.
      auto* ref = ast::walkUpParenthesizedTypes(infer->parent);
      if (ref == nullptr || !ast::isTypeReferenceNode(ref)) {
        return false;
      }
      auto* symbol = getResolvedSymbolOrNil(ref);
      if (symbol == nullptr || !core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeAlias)) {
        return false;
      }
      auto parameters = cachedTypeAliasParameters(symbol);
      auto arguments = ref->typeArguments();
      for (size_t i = 0; i < std::min(parameters.size(), arguments.size()); ++i) {
        if (ast::skipTypeParentheses(arguments[i]) == infer) {
          return getConstraintDeclaration(parameters[i]) == nullptr;
        }
      }
      return false;
    }
  }
  for (const auto& step : std::views::reverse(cycle)) {
    if (step.propertyName != TypeSystemPropertyName::ResolvedBaseConstraint) {
      return false;
    }
    Type* t = std::get<Type*>(step.target);
    if (t->flags == TypeFlags::Union) {
      if (std::ranges::find(t->types(), next) == t->types().end()) {
        return false;
      }
    } else if (t->kind == TypeKind::Conditional &&
               interns_->cachedTypes_.find(CachedTypeKey{CachedTypeKind::SimplifiedConditionalTypeForReading, t->id}) ==
                   t) {
      auto* conditional = t->asConditionalType();
      Type* constraint = conditionalResolvedConstraintOfDistributive(conditional);
      if (constraint == noConstraintType_) {
        constraint = conditionalResolvedDefaultConstraint(conditional);
      }
      if (constraint != next) {
        return false;
      }
    } else {
      return false;
    }
    next = t;
  }
  return true;
}

bool Checker::pushTypeResolution(TypeSystemEntity target, TypeSystemPropertyName propertyName) {
  int cycleStart = findResolutionCycleStartIndex(target, propertyName);
  if (cycleStart >= 0) {
    auto cycle = std::span(typeResolutions_).subspan(static_cast<size_t>(cycleStart));
    if (store_ != nullptr &&
        (propertyName != TypeSystemPropertyName::ResolvedBaseConstraint || !isClosedBaseConstraintCycle(cycle))) {
      noteOrderDependence();
    }
    for (auto& step : cycle) {
      step.result = false;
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
      TSPP_CENSUS_RECORD(ResolutionCycle);
      return i;
    }
  }
  return -1;
}

bool Checker::typeResolutionHasProperty(const TypeResolution& r) {
  switch (r.propertyName) {
    case TypeSystemPropertyName::Type: {
      return tryGetCachedValueSymbolType(std::get<ast::Symbol*>(r.target)) != nullptr;
    }
    case TypeSystemPropertyName::DeclaredType: {
      return tryGetCachedTypeAliasType(std::get<ast::Symbol*>(r.target)) != nullptr;
    }
    case TypeSystemPropertyName::ResolvedTypeArguments:
      return !resolvedTypeArguments(std::get<Type*>(r.target)->asTypeReference()).empty();
    case TypeSystemPropertyName::ResolvedBaseTypes:
      return interfaceBaseTypesResolved(std::get<Type*>(r.target)->asInterfaceType());
    case TypeSystemPropertyName::ResolvedBaseConstructorType:
      return interfaceResolvedBaseConstructorType(std::get<Type*>(r.target)->asInterfaceType()) != nullptr;
    case TypeSystemPropertyName::ResolvedReturnType:
      return signatureResolvedReturnType(std::get<Signature*>(r.target)) != nullptr;
    case TypeSystemPropertyName::ResolvedBaseConstraint:
      return resolvedBaseConstraint(std::get<Type*>(r.target)->asConstrainedType()) != nullptr;
    case TypeSystemPropertyName::InitializerIsUndefined: {
      const NodeLinks* links = nodeLinks_.tryGet(std::get<ast::Node*>(r.target));
      return links != nullptr && core::hasFlag(links->flags, NodeCheckFlags::InitializerIsUndefinedComputed);
    }
    case TypeSystemPropertyName::WriteType: {
      const ValueSymbolLinks* links = valueSymbolLinks_.tryGet(std::get<ast::Symbol*>(r.target));
      return links != nullptr && links->getWriteType() != nullptr;
    }
    case TypeSystemPropertyName::AliasTarget: {
      return tryGetCachedAliasTarget(std::get<ast::Symbol*>(r.target)) != nullptr;
    }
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
    ast::Node* node = getDeclarationOfAliasSymbol(symbol);
    if (node != nullptr) {
      error(node, diagnostics::Circular_definition_of_import_alias_0, {symbolToString(symbol)});
    }
  }
  return anyType_;
}

void Checker::reportErrorsFromWidening(ast::Node* declaration, Type* t, WideningKind wideningKind) {
  if (noImplicitAny_ && core::hasFlag(t->objectFlags, ObjectFlags::ContainsWideningType)) {
    bool shouldReport = wideningKind == WideningKind::Normal ||
                        (ast::isFunctionLikeDeclaration(declaration) &&
                         shouldReportErrorsFromWideningWithContextualSignature(declaration, wideningKind));
    if (shouldReport) {
      std::function<bool(Type*)> reportInType = [&](Type* cur) -> bool {
        bool errorReported = false;
        if (core::hasFlag(cur->objectFlags, ObjectFlags::ContainsWideningType)) {
          if (core::hasFlag(cur->flags, TypeFlags::Union)) {
            if (std::ranges::any_of(cur->types(), [this](Type* m) { return isEmptyObjectType(m); })) {
              errorReported = true;
            } else {
              for (Type* s : cur->types()) {
                errorReported = errorReported || reportInType(s);
              }
            }
          } else if (isObjectLiteralType(cur)) {
            for (ast::Symbol* p : getPropertiesOfObjectType(cur)) {
              Type* s = getTypeOfSymbol(p);
              if (core::hasFlag(s->objectFlags, ObjectFlags::ContainsWideningType)) {
                errorReported = reportInType(s);
                if (!errorReported) {
                  ast::Node* valueDecl = nullptr;
                  for (ast::Node* d : p->declarations()) {
                    ast::Symbol* dSym = d->declarationData() == nullptr ? nullptr : d->declarationData()->symbol;
                    ast::Node* vd = dSym == nullptr ? nullptr : dSym->valueDeclaration();
                    if (vd != nullptr && cur->symbol != nullptr && vd->parent == cur->symbol->valueDeclaration()) {
                      valueDecl = vd;
                      break;
                    }
                  }
                  if (valueDecl != nullptr) {
                    error(valueDecl, diagnostics::Object_literal_s_property_0_implicitly_has_an_1_type,
                          {symbolToString(p), typeToString(getWidenedType(s))});
                    errorReported = true;
                  }
                }
              }
            }
          }
        }
        return errorReported;
      };
      if (!reportInType(t)) {
        reportImplicitAny(declaration, t, wideningKind);
      }
    }
  }
}

bool Checker::shouldReportErrorsFromWideningWithContextualSignature(ast::Node* declaration, WideningKind wideningKind) {
  Signature* signature = getContextualSignatureForFunctionLikeDeclaration(declaration);
  if (signature == nullptr) {
    return true;
  }
  Type* returnType = getReturnTypeOfSignature(signature);
  ast::FunctionFlags flags = ast::getFunctionFlags(declaration);
  bool isAsync = core::hasFlag(flags, ast::FunctionFlags::Async);
  switch (wideningKind) {
    case WideningKind::FunctionReturn:
      if (core::hasFlag(flags, ast::FunctionFlags::Generator)) {
        if (Type* t = getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Return, returnType, isAsync);
            t != nullptr) {
          returnType = t;
        }
      } else if (isAsync) {
        if (Type* t = getAwaitedTypeNoAlias(returnType); t != nullptr) {
          returnType = t;
        }
      }
      return isGenericType(returnType);
    case WideningKind::GeneratorYield: {
      Type* yieldType = getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Yield, returnType, isAsync);
      return yieldType != nullptr && isGenericType(yieldType);
    }
    case WideningKind::GeneratorNext: {
      Type* nextType = getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Next, returnType, isAsync);
      return nextType != nullptr && isGenericType(nextType);
    }
    default:
      return false;
  }
}

}  // namespace tspp::checker

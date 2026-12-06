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
#include "jsnum/string.hpp"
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

bool isInvalidComputedPropertyName(ast::Node* node) {
  return node->parent != nullptr && node->parent->parent != nullptr &&
         (ast::isTypeLiteralNode(node->parent->parent) || ast::isClassLike(node->parent->parent) ||
          ast::isInterfaceDeclaration(node->parent->parent)) &&
         ast::isBinaryExpression(node->expression()) &&
         node->expression()->asBinaryExpression()->operatorToken->kind == ast::Kind::InKeyword &&
         !ast::isAccessor(node->parent);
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

void setValueSymbolNameType(core::Arena& arena, ValueSymbolLinks* links, Type* t) {
  if (t == nullptr && links->extra == nullptr) {
    return;
  }
  if (links->extra == nullptr) {
    links->extra = arena.make<ValueSymbolExtra>();
  }
  links->extra->nameType = t;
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

bool isThislessFunctionLikeDeclaration(ast::Node* node) {
  ast::Node* typeNode = node->type();
  if (typeNode == nullptr || !isThislessType(typeNode)) {
    return false;
  }
  for (ast::Node* param : node->parameters()) {
    if (!isThislessVariableLikeDeclaration(param)) {
      return false;
    }
  }
  return true;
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
      return std::string(name->text());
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

TypeMapper* newMapperForTypes(core::Arena& arena, std::span<Type* const> sources, std::span<Type* const> targets) {
  if (sources.size() == 1) {
    return newSimpleTypeMapper(arena, sources[0], targets[0]);
  }
  return newArrayTypeMapper(arena, arena.copyArray(sources), arena.copyArray(targets));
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

ast::Symbol* Checker::newSharedDataSymbol(ast::Symbol* source) {
  symbolCount_++;
  ast::Symbol* result = arena_.make<ast::Symbol>();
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
  setValueSymbolNameType(arena_, links, valueSymbolLinks_.get(source)->getNameType());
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
  if (links->tables[idx] == nullptr) {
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
            recordNotPorted("lateBindIndexSignature");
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
  return links->tables[idx];
}

ast::Symbol* Checker::lateBindMember(ast::Symbol* parent, ast::SymbolTable* earlySymbols, ast::SymbolTable* lateSymbols,
                                     ast::Node* decl) {
  ast::Symbol* declSym = decl->declarationData() != nullptr ? decl->declarationData()->symbol : nullptr;
  TSPP_ASSERT(declSym != nullptr, "The member is expected to have a symbol.");
  SymbolNodeLinks* links = symbolNodeLinks_.get(decl);
  if (links->resolvedSymbol == nullptr) {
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
    lateBoundLinks_.get(memberSym)->lateSymbol = symbol;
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
  if (links->resolvedType == nullptr) {
    links->resolvedType = circularConstraintType_;
    if (isInvalidComputedPropertyName(node)) {
      links->resolvedType = errorType_;
      return links->resolvedType;
    }
    links->resolvedType = getRegularTypeOfLiteralType(checkExpression(node->expression()));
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
  if (links->resolvedExports == nullptr) {
    if (moduleSymbol != nullptr && moduleSymbol->exports() != nullptr) {
      if (moduleSymbol->exports()->get(ast::internalSymbolNameExportEquals) != nullptr) {
        recordNotPorted("getExportsOfModule:exportEquals");
        links->resolvedExports = moduleSymbol->exports();
        return links->resolvedExports;
      }
      if (moduleSymbol->exports()->get(ast::internalSymbolNameExportStar) != nullptr) {
        recordNotPorted("getExportsOfModule:exportStar");
        links->resolvedExports = moduleSymbol->exports();
        return links->resolvedExports;
      }
      links->resolvedExports = moduleSymbol->exports()->clone(arena_);
    } else {
      links->resolvedExports = ast::newSymbolTable(arena_);
    }
  }
  return links->resolvedExports;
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
  LateBoundLinks* links = lateBoundLinks_.get(symbol);
  if (links->lateSymbol == nullptr) {
    bool anyLateBindable = false;
    bool anyStatic = false;
    for (ast::Node* d : symbol->declarations()) {
      if (hasLateBindableName(d)) {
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
  if (links->lateSymbol == nullptr) {
    links->lateSymbol = symbol;
  }
  return links->lateSymbol;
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
    return getTypeOfFuncClassEnumModule(symbol);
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

Type* Checker::getTypeOfParameter(ast::Symbol* symbol) {
  ast::Node* declaration = symbol->valueDeclaration();
  return addOptionalityEx(
      getTypeOfSymbol(symbol), false /*isProperty*/,
      declaration != nullptr && (declaration->initializer() != nullptr || isOptionalDeclaration(declaration)));
}

Type* Checker::getNonMissingTypeOfSymbol(ast::Symbol* symbol) {
  return removeMissingType(getTypeOfSymbol(symbol), core::hasFlag(symbol->flags(), ast::SymbolFlags::Optional));
}

Type* Checker::getWriteTypeOfSymbol(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::SyntheticProperty)) {
    if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::DeferredType)) {
      recordNotPorted("getWriteTypeOfSymbolWithDeferredType");
      return errorType_;
    }
    ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
    return links->getWriteType() != nullptr ? links->getWriteType() : links->resolvedType;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Property)) {
    return removeMissingType(getTypeOfSymbol(symbol), core::hasFlag(symbol->flags(), ast::SymbolFlags::Optional));
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Accessor)) {
    recordNotPorted("getWriteTypeOfAccessors");
    return errorType_;
  }
  return getTypeOfSymbol(symbol);
}

Type* Checker::removeMissingType(Type* t, bool isOptional) {
  if (exactOptionalPropertyTypes_ && isOptional) {
    return filterType(t, [this](Type* m) { return m != missingType_; });
  }
  return t;
}

Type* Checker::getTypeOfFuncClassEnumModule(ast::Symbol* symbol) {
  ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
  if (links->resolvedType == nullptr) {
    links->resolvedType = getTypeOfFuncClassEnumModuleWorker(symbol);
  }
  return links->resolvedType;
}

Type* Checker::getTypeOfFuncClassEnumModuleWorker(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class)) {
    recordNotPorted("getTypeOfFuncClassEnumModule:class");
    return errorType_;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Enum)) {
    recordNotPorted("getTypeOfFuncClassEnumModule:enum");
    return errorType_;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Module) && isShorthandAmbientModuleSymbol(symbol)) {
    return anyType_;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::ValueModule)) {
    if (symbol != globalThisSymbol_) {
      recordNotPorted("getTypeOfFuncClassEnumModule:valueModule");
      return errorType_;
    }
  }
  Type* t = newObjectType(ObjectFlags::Anonymous, symbol);
  if (strictNullChecks_ && core::hasFlag(symbol->flags(), ast::SymbolFlags::Optional)) {
    return getOptionalType(t, true /*isProperty*/);
  }
  return t;
}

Type* Checker::getTypeOfVariableOrParameterOrProperty(ast::Symbol* symbol) {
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
    ast::Symbol* paramSym =
        declaration->declarationData() == nullptr ? nullptr : declaration->declarationData()->symbol;
    if (paramSym == nullptr) {
      return nullptr;
    }
    ast::Node* fn = declaration->parent;
    if (ast::isSetAccessorDeclaration(fn)) {
      recordNotPorted("getTypeForParameterDeclaration:setAccessor");
      return errorType_;
    }
    if (ast::isInJSFile(fn) && fn->functionLikeData() != nullptr && fn->functionLikeData()->fullSignature != nullptr) {
      recordNotPorted("getParameterTypeOfFullSignature");
      return errorType_;
    }
    Type* t = nullptr;
    if (paramSym->name() == ast::internalSymbolNameThis) {
      recordNotPorted("getContextualThisParameterType");
      return errorType_;
    }
    t = getContextuallyTypedParameterType(declaration);
    if (t != nullptr) {
      return addOptionalityEx(t, false /*isProperty*/, isOptional);
    }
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
    return getDeclaredTypeOfTypeAlias(symbol);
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
        if ((kind == ast::Kind::FunctionExpression || kind == ast::Kind::ArrowFunction ||
             ast::isObjectLiteralMethod(node)) &&
            isContextSensitive(node)) {
          auto sigs = getSignaturesOfType(getTypeOfSymbol(getSymbolOfDeclaration(node)), SignatureKind::Call);
          if (!sigs.empty() && !sigs[0]->typeParameters().empty()) {
            outerTypeParameters.insert(outerTypeParameters.end(), sigs[0]->typeParameters().begin(),
                                       sigs[0]->typeParameters().end());
            return outerTypeParameters;
          }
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
      if (auto it = cachedTypes_.find(key); it != cachedTypes_.end()) {
        return it->second;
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
      recordNotPorted("getWidenedType:intersection");
      result = t;
    } else {
      recordNotPorted("getWidenedType:complex");
      result = t;
    }
    if (result != nullptr && context == nullptr) {
      cachedTypes_[CachedTypeKey{CachedTypeKind::Widened, t->id}] = result;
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
  if (auto it = undefinedProperties_.find(prop); it != undefinedProperties_.end()) {
    return it->second;
  }
  ast::Symbol* result = createSymbolWithType(prop, undefinedOrMissingType_);
  result->setFlags(result->flags() | ast::SymbolFlags::Optional);
  undefinedProperties_[prop] = result;
  return result;
}

Type* Checker::getDeclaredTypeOfTypeAlias(ast::Symbol* symbol) {
  TypeAliasLinks* links = typeAliasLinks_.get(symbol);
  if (links->declaredType == nullptr) {
    if (!pushTypeResolution(symbol, TypeSystemPropertyName::DeclaredType)) {
      return errorType_;
    }
    ast::Node* declaration = nullptr;
    for (ast::Node* d : symbol->declarations()) {
      if (ast::isTypeOrJSTypeAliasDeclaration(d)) {
        declaration = d;
        break;
      }
    }
    TSPP_ASSERT(declaration != nullptr, "TypeAlias symbol missing declaration");
    auto typeParameters = getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(symbol);
    if (!typeParameters.empty()) {
      popTypeResolution();
      recordNotPorted("getDeclaredTypeOfTypeAlias:generic");
      links->declaredType = errorType_;
      return links->declaredType;
    }
    Type* t = getTypeFromTypeNode(declaration->type());
    if (popTypeResolution()) {
      if (t == intrinsicMarkerType_ && symbol->name() == "BuiltinIteratorReturn") {
        t = strictBuiltinIteratorReturn_ ? undefinedType_ : anyType_;
      }
    } else {
      ast::Node* errorNode = declaration->name() != nullptr ? declaration->name() : declaration;
      error(errorNode, diagnostics::Type_alias_0_circularly_references_itself, {symbolToString(symbol)});
      t = errorType_;
    }
    if (links->declaredType == nullptr) {
      links->declaredType = t;
    }
  }
  return links->declaredType;
}

ast::Symbol* Checker::structuredGetMember(StructuredType* t, std::string_view name) {
  if (structuredMembers(t) != nullptr) {
    return structuredMembers(t)->get(name);
  }
  LazyState* lazy = t->getLazyState();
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
  LazyState* lazy = t->getLazyState();
  if (lazy == nullptr) {
    return structuredProperties(t)[index];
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
    int32_t baseIndex = lazy->layout->baseIndices[index];
    if (baseIndex < 0) {
      member = instantiateSymbol(symbol, lazy->mapper);
    } else {
      member = getPropertyOfType(lazy->baseTypes[static_cast<size_t>(baseIndex)], symbol->name());
    }
    props[index] = member;
  }
  return member;
}

std::span<ast::Symbol* const> Checker::structuredGetProperties(StructuredType* t) {
  if (LazyState* lazy = t->getLazyState(); lazy != nullptr && !lazy->propertiesResolved) {
    size_t n = ast::symbolTableSize(lazy->layout->members);
    for (size_t i = 0; i < n; ++i) {
      structuredGetPropertyAt(t, i);
    }
    lazy->propertiesResolved = true;
  }
  auto props = structuredProperties(t);
  return {props.data(), props.size()};
}

std::span<ast::Symbol* const> Checker::getPropertiesOfType(Type* t) {
  t = getReducedApparentType(t);
  if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
    recordNotPorted("getPropertiesOfUnionOrIntersectionType");
    return {};
  }
  return getPropertiesOfObjectType(t);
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
  MemberLayout* layout = lazy->layout;
  if (layout->layoutProperties.empty() && ast::symbolTableSize(layout->members) != 0) {
    size_t n = layout->members->size();
    std::span<ast::Symbol*> arr = arena_.makeArray<ast::Symbol*>(n);
    for (size_t i = 0; i < n; ++i) {
      arr[i] = layout->members->symbolAt(i);
    }
    layout->layoutProperties = arr;
  }
  return layout->layoutProperties;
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
    return resolveStructuredTypeMembers(t)->getLazyState();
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
    if (!core::hasFlag(t->objectFlags, ObjectFlags::MembersResolved) && !resolvingObjectTypeStack_.empty()) {
      if (ast::Symbol* symbol = getDeclaredPropertyOfResolvingType(t, name); symbol != nullptr) {
        return symbol;
      }
    }
    StructuredType* resolved = resolveStructuredTypeMembers(t);
    ast::Symbol* symbol = structuredGetMember(resolved, name);
    if (symbol != nullptr) {
      if (!includeTypeOnlyMembers && t->symbol != nullptr &&
          core::hasFlag(t->symbol->flags(), ast::SymbolFlags::ValueModule)) {
        auto& typeOnlyMap = moduleSymbolLinks_.get(t->symbol)->typeOnlyExportStarMap;
        if (typeOnlyMap.contains(std::string(name))) {
          return nullptr;
        }
      }
      if (symbolIsValue(symbol) || (includeTypeOnlyMembers && core::hasFlag(symbol->flags(), ast::SymbolFlags::Type))) {
        return symbol;
      }
    }
    if (skipObjectFunctionPropertyAugment) {
      return nullptr;
    }
    Type* functionType = nullptr;
    if (t == anyFunctionType_) {
      functionType = globalFunctionType_;
    } else if (!resolved->callSignatures().empty()) {
      functionType = globalCallableFunctionType_;
    } else if (!resolved->constructSignatures().empty()) {
      functionType = globalNewableFunctionType_;
    }
    if (functionType != nullptr) {
      symbol = getPropertyOfObjectType(functionType, name);
      if (symbol != nullptr) {
        return symbol;
      }
    }
    return getPropertyOfObjectType(globalObjectType_, name);
  }
  if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
    recordNotPorted("getPropertyOfUnionOrIntersectionType");
    return nullptr;
  }
  return nullptr;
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
        if (ast::Symbol* symbol = ast::symbolTableGet(decl->declaredMembers, name);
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
  return kind == SignatureKind::Call ? resolved->callSignatures() : resolved->constructSignatures();
}

Signature* Checker::getSingleCallSignature(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Object)) {
    StructuredType* resolved = resolveStructuredTypeMembers(t);
    if (!resolved->hasProperties() && resolved->getIndexInfos().empty() && resolved->callSignatures().size() == 1 &&
        resolved->constructSignatures().empty()) {
      return resolved->callSignatures()[0];
    }
  }
  return nullptr;
}

std::span<IndexInfo* const> Checker::getIndexInfosOfType(Type* t) {
  return getIndexInfosOfStructuredType(getReducedApparentType(t));
}

std::span<IndexInfo* const> Checker::getIndexInfosOfStructuredType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::StructuredType)) {
    return resolveStructuredTypeMembers(t)->getIndexInfos();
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

std::vector<IndexInfo*> Checker::getApplicableIndexInfos(Type* t, Type* keyType) {
  std::vector<IndexInfo*> result;
  for (IndexInfo* info : getIndexInfosOfType(t)) {
    if (isApplicableIndexType(keyType, info->keyType)) {
      result.push_back(info);
    }
  }
  return result;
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
  recordNotPorted("getIntersectionType");
  return newIndexInfo(unknownType_, errorType_, isReadonly, nullptr, {});
}

bool Checker::isApplicableIndexType(Type* source, Type* target) {
  return isTypeAssignableTo(source, target) || (target == stringType_ && isTypeAssignableTo(source, numberType_)) ||
         (target == numberType_ &&
          (source == numericStringType_ || (core::hasFlag(source->flags, TypeFlags::StringLiteral) &&
                                            jsnum::isNumericLiteralName(getStringLiteralValue(source)))));
}

StructuredType* Checker::resolveStructuredTypeMembers(Type* t) {
  if (!core::hasFlag(t->objectFlags, ObjectFlags::MembersResolved)) {
    if (core::hasFlag(t->flags, TypeFlags::Object)) {
      if (core::hasFlag(t->objectFlags, ObjectFlags::ClassOrInterface | ObjectFlags::Reference)) {
        resolveObjectTypeMembers(t);
      } else if (core::hasFlag(t->objectFlags, ObjectFlags::ReverseMapped)) {
        recordNotPorted("resolveReverseMappedTypeMembers");
        t->objectFlags |= ObjectFlags::MembersResolved;
      } else if (core::hasFlag(t->objectFlags, ObjectFlags::Anonymous)) {
        resolveAnonymousTypeMembers(t);
      } else if (core::hasFlag(t->objectFlags, ObjectFlags::Mapped)) {
        recordNotPorted("resolveMappedTypeMembers");
        t->objectFlags |= ObjectFlags::MembersResolved;
      } else {
        core::fatal("Unhandled case in resolveStructuredTypeMembers");
      }
    } else if (core::hasFlag(t->flags, TypeFlags::Union)) {
      resolveUnionTypeMembers(t);
    } else if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
      recordNotPorted("resolveIntersectionTypeMembers");
      t->objectFlags |= ObjectFlags::MembersResolved;
    } else {
      core::fatal("Unhandled case in resolveStructuredTypeMembers");
    }
  }
  return t->asStructuredType();
}

void Checker::resolveUnionTypeMembers(Type* t) {
  auto members = t->types();
  bool allHaveCalls = !members.empty();
  bool allHaveConstructs = !members.empty();
  bool allArrayMembers = !members.empty();
  std::string_view arrayMemberName;
  for (size_t i = 0; i < members.size(); ++i) {
    Type* m = members[i];
    if (m != globalFunctionType_ && getSignaturesOfType(m, SignatureKind::Call).empty()) {
      allHaveCalls = false;
    }
    if (getSignaturesOfType(m, SignatureKind::Construct).empty()) {
      allHaveConstructs = false;
    }
    bool isArrMem =
        core::hasFlag(m->objectFlags, ObjectFlags::Instantiated) && m->symbol != nullptr &&
        m->symbol->parent() != nullptr &&
        (m->symbol->parent() == globalArrayType_->symbol || m->symbol->parent() == globalReadonlyArrayType_->symbol);
    if (!isArrMem) {
      allArrayMembers = false;
    } else if (i == 0) {
      arrayMemberName = m->symbol->name();
    } else if (m->symbol->name() != arrayMemberName) {
      allArrayMembers = false;
    }
  }
  if (allHaveCalls || allHaveConstructs) {
    recordNotPorted("getUnionSignatures");
  } else if (allArrayMembers) {
    recordNotPorted("getArrayMemberCallSignatures");
  }
  std::vector<IndexInfo*> indexInfos = getUnionIndexInfos(t->types());
  setStructuredTypeMembers(t, nullptr, {}, {}, indexInfos);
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
  std::vector<Type*> typeArguments;
  std::vector<Signature*> callSignatures;
  std::vector<Signature*> constructSignatures;
  std::vector<IndexInfo*> indexInfos;

  Type* source = getTargetType(t);
  if (core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {
    typeParameters = source->asInterfaceType()->allTypeParameters;
    auto resolvedArgs = getTypeArguments(t);
    typeArguments.assign(resolvedArgs.begin(), resolvedArgs.end());
    if (typeArguments.size() + 1 == typeParameters.size()) {
      typeArguments.push_back(t);
    }
  }
  InterfaceType* resolved = resolveDeclaredMembers(source);
  if (std::ranges::equal(typeParameters, typeArguments)) {
    callSignatures.assign(resolved->declaredCallSignatures.begin(), resolved->declaredCallSignatures.end());
    constructSignatures.assign(resolved->declaredConstructSignatures.begin(),
                               resolved->declaredConstructSignatures.end());
    indexInfos.assign(resolved->declaredIndexInfos.begin(), resolved->declaredIndexInfos.end());
  } else {
    mapper = newMapperForTypes(arena_, typeParameters, typeArguments);
    if (!resolved->declaredCallSignatures.empty() || !resolved->declaredConstructSignatures.empty() ||
        !resolved->declaredIndexInfos.empty()) {
      recordNotPorted("resolveObjectTypeMembers:instantiateSignaturesOrIndexInfos");
    }
  }
  auto baseTypes = getBaseTypes(source);
  resolvingObjectTypeStack_.push_back(ResolvingObjectType{t, mapper, {}, nullptr});
  std::vector<Type*> instantiatedBaseTypes(baseTypes.begin(), baseTypes.end());
  Type* thisArgument = typeArguments.empty() ? nullptr : typeArguments.back();
  if (!baseTypes.empty() && thisArgument != nullptr) {
    for (size_t i = 0; i < baseTypes.size(); ++i) {
      Type* base = baseTypes[i];
      if (mapper != nullptr) {
        if (mapper->mapsThisOnly() && !core::hasFlag(base->objectFlags, ObjectFlags::Reference)) {
          // Non-generic base type unaffected by this-only mapper.
        } else {
          base = instantiateType(base, mapper);
        }
      }
      instantiatedBaseTypes[i] = getTypeWithThisArgument(base, thisArgument, false /*needApparentType*/);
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
  t->asTypeReference()->lazy = lazyState;
  propagateResolvedDeclaredMembers();
  resolvingObjectTypeStack_.pop_back();
}

void Checker::propagateResolvedDeclaredMembers() {
  ResolvingObjectType& r = resolvingObjectTypeStack_.back();
  TypeReference* s = r.t->asTypeReference();
  if (r.resolvedMembers != nullptr && s->lazy != nullptr && s->lazy->layout != nullptr &&
      s->lazy->layout->members != nullptr) {
    for (size_t i = 0; i < r.resolvedMembers->size(); ++i) {
      ast::Symbol* symbol = r.resolvedMembers->symbolAt(i);
      int32_t index = s->lazy->layout->members->find(symbol->name());
      if (index >= 0) {
        auto props = structuredProperties(s);
        if (props.empty()) {
          props = arena_.makeArray<ast::Symbol*>(s->lazy->layout->members->size());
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
  if (auto it = memberLayoutCache_.find(key); it != memberLayoutCache_.end()) {
    return it->second;
  }
  MemberLayout* layout = createMemberLayout(source, baseTypes);
  memberLayoutCache_[key] = layout;
  return layout;
}

CacheHashKey Checker::getMemberLayoutKey(Type* t, std::span<Type* const> baseTypes) {
  KeyBuilder b;
  b.writeType(t);
  b.writeInt(static_cast<int64_t>(ast::symbolTableSize(t->asInterfaceType()->declaredMembers)));
  b.writeInt(static_cast<int64_t>(baseTypes.size()));
  for (Type* baseType : baseTypes) {
    if (core::hasFlag(baseType->objectFlags, ObjectFlags::Reference)) {
      resolveStructuredTypeMembers(baseType);
      b.writeByte('+');
      b.writeUint32(baseType->asTypeReference()->lazy->layout->id);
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
      layoutMembers = ast::newSymbolTable(arena_);
    }
    if (layoutMembers->addIfAbsent(arena_, symbol->name(), symbol)) {
      layoutBaseIndices.push_back(baseIndex);
    }
  };
  ast::SymbolTable* declared = t->asInterfaceType()->declaredMembers;
  if (declared != nullptr) {
    for (size_t i = 0; i < declared->size(); ++i) {
      std::string_view id = declared->keyAt(i);
      ast::Symbol* symbol = declared->symbolAt(i);
      if (isNamedMember(symbol, id)) {
        addMember(symbol, -1);
      }
    }
  }
  for (size_t baseIndex = 0; baseIndex < baseTypes.size(); ++baseIndex) {
    Type* baseType = baseTypes[baseIndex];
    if (core::hasFlag(baseType->objectFlags, ObjectFlags::Reference | ObjectFlags::ClassOrInterface)) {
      resolveStructuredTypeMembers(baseType);
      ast::SymbolTable* baseLayoutMembers = baseType->asTypeReference()->lazy->layout->members;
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
  layout->id = memberLayoutCount_++;
  layout->members = layoutMembers;
  layout->baseIndices = arena_.copyArray<int32_t>(layoutBaseIndices);
  return layout;
}

std::span<Type* const> Checker::getBaseTypes(Type* t) {
  if (!core::hasFlag(t->objectFlags, ObjectFlags::ClassOrInterface | ObjectFlags::Tuple)) {
    return {};
  }
  InterfaceType* data = t->asInterfaceType();
  if (!data->baseTypesResolved) {
    if (!pushTypeResolution(t, TypeSystemPropertyName::ResolvedBaseTypes)) {
      return data->resolvedBaseTypes;
    }
    if (core::hasFlag(t->objectFlags, ObjectFlags::Tuple)) {
      recordNotPorted("getTupleBaseType");
    } else if (core::hasFlag(t->symbol->flags(), ast::SymbolFlags::Class | ast::SymbolFlags::Interface)) {
      if (core::hasFlag(t->symbol->flags(), ast::SymbolFlags::Class)) {
        recordNotPorted("resolveBaseTypesOfClass");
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
    t->objectFlags &= ~ObjectFlags::MembersResolved;
    data->baseTypesResolved = true;
  }
  return data->resolvedBaseTypes;
}

void Checker::resolveBaseTypesOfInterface(Type* t) {
  InterfaceType* data = t->asInterfaceType();
  std::vector<Type*> bases(data->resolvedBaseTypes.begin(), data->resolvedBaseTypes.end());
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
  data->resolvedBaseTypes = arena_.copyArray<Type*>(bases);
}

void Checker::reportCircularBaseType(ast::Node* node, Type* t) {
  error(node, diagnostics::Type_0_recursively_references_itself_as_a_base_type,
        {typeToStringEx(t, nullptr, TypeFormatFlags::WriteArrayAsGenericType)});
}

bool Checker::isValidBaseType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
    recordNotPorted("getBaseConstraintOfType");
    return false;
  }
  if (core::hasFlag(t->flags, TypeFlags::Object | TypeFlags::NonPrimitive | TypeFlags::Any)) {
    if (core::hasFlag(t->objectFlags, ObjectFlags::Mapped)) {
      recordNotPorted("isGenericMappedType");
      return false;
    }
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    return std::ranges::all_of(t->types(), [this](Type* m) { return isValidBaseType(m); });
  }
  return false;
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
        thisArgument = target->asInterfaceType()->thisType;
      }
      std::vector<Type*> args(typeArguments.begin(), typeArguments.end());
      args.push_back(thisArgument);
      return createTypeReference(target, args);
    }
    return t;
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    recordNotPorted("getTypeWithThisArgument:intersection");
    return t;
  }
  if (needApparentType) {
    return getApparentType(t);
  }
  return t;
}

InterfaceType* Checker::resolveDeclaredMembers(Type* t) {
  InterfaceType* d = t->asInterfaceType();
  if (!d->declaredMembersResolved) {
    ast::SymbolTable* members = getMembersOfSymbol(t->symbol);
    d->declaredMembersResolved = true;
    d->declaredMembers = members;
    d->declaredCallSignatures = getSignaturesOfSymbol(ast::symbolTableGet(members, ast::internalSymbolNameCall));
    d->declaredConstructSignatures = getSignaturesOfSymbol(ast::symbolTableGet(members, ast::internalSymbolNameNew));
    d->declaredIndexInfos = getIndexInfosOfSymbol(t->symbol);
  }
  return d;
}

std::span<IndexInfo* const> Checker::getIndexInfosOfSymbol(ast::Symbol* symbol) {
  ast::Symbol* indexSymbol = getIndexSymbol(symbol);
  if (indexSymbol != nullptr) {
    return getIndexInfosOfIndexSymbol(indexSymbol);
  }
  return {};
}

std::span<IndexInfo* const> Checker::getIndexInfosOfIndexSymbol(ast::Symbol* indexSymbol) {
  std::vector<IndexInfo*> indexInfos;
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
    } else {
      recordNotPorted("getIndexInfosOfIndexSymbol:lateBound");
    }
  }
  return arena_.copyArray<IndexInfo*>(indexInfos);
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
    if (ast::isInJSFile(decl) && decl->functionLikeData() != nullptr &&
        decl->functionLikeData()->fullSignature != nullptr) {
      recordNotPorted("getSignatureOfFullSignatureType");
    }
    result.push_back(getSignatureFromDeclaration(decl));
  }
  return arena_.copyArray<Signature*>(result);
}

Signature* Checker::getSignatureFromDeclaration(ast::Node* declaration) {
  SignatureLinks* links = signatureLinks_.get(declaration);
  if (links->resolvedSignature != nullptr) {
    return links->resolvedSignature;
  }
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
    bool isOptionalParameter = isOptionalDeclaration(param) || param->initializer() != nullptr ||
                               isRestParameter(param) ||
                               (iife != nullptr && parameters.size() > iife->arguments().size() && typeNode == nullptr);
    if (!isOptionalParameter) {
      minArgumentCount = static_cast<int32_t>(parameters.size());
    }
  }
  if (ast::isGetAccessorDeclaration(declaration) || ast::isSetAccessorDeclaration(declaration)) {
    recordNotPorted("getSignatureFromDeclaration:accessor");
  }
  std::vector<Type*> typeParameters;
  if (ast::isConstructorDeclaration(declaration)) {
    Type* classType =
        getDeclaredTypeOfClassOrInterface(getMergedSymbol(declaration->parent->declarationData()->symbol));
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
  links->resolvedSignature =
      newSignature(flags, declaration, typeParameters, thisParameter, parameters, nullptr /*resolvedReturnType*/,
                   nullptr /*resolvedTypePredicate*/, minArgumentCount);
  return links->resolvedSignature;
}

std::vector<Type*> Checker::getTypeParametersFromDeclaration(ast::Node* declaration) {
  std::vector<Type*> result;
  for (ast::Node* node : declaration->typeParameters()) {
    Type* tp = getDeclaredTypeOfTypeParameter(node->declarationData()->symbol);
    if (std::ranges::find(result, tp) == result.end()) {
      result.push_back(tp);
    }
  }
  return result;
}

bool Checker::hasBindableName(ast::Node* node) {
  if (!ast::hasDynamicName(node)) {
    return true;
  }
  recordNotPorted("hasLateBindableName");
  return false;
}

Type* Checker::getReturnTypeOfSignature(Signature* sig) {
  if (sig->resolvedReturnType != nullptr) {
    return sig->resolvedReturnType;
  }
  if (!pushTypeResolution(sig, TypeSystemPropertyName::ResolvedReturnType)) {
    return errorType_;
  }
  Type* t = nullptr;
  if (sig->target != nullptr) {
    t = instantiateType(getReturnTypeOfSignature(sig->target), sig->mapper);
  } else if (sig->extra != nullptr && sig->extra->composite != nullptr) {
    recordNotPorted("getReturnTypeOfSignature:composite");
    t = errorType_;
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
  if (core::hasFlag(sig->flags, SignatureFlags::IsInnerCallChain | SignatureFlags::IsOuterCallChain)) {
    recordNotPorted("getReturnTypeOfSignature:callChain");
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
  if (sig->resolvedReturnType == nullptr) {
    sig->resolvedReturnType = t;
  }
  return sig->resolvedReturnType;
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
    return getDeclaredTypeOfClassOrInterface(getMergedSymbol(declaration->parent->declarationData()->symbol));
  }
  ast::Node* returnType = declaration->type();
  if (returnType != nullptr) {
    return getTypeFromTypeNode(returnType);
  }
  if (ast::isGetAccessorDeclaration(declaration)) {
    recordNotPorted("getReturnTypeFromAnnotation:getAccessor");
    return nullptr;
  }
  if (ast::isInJSFile(declaration) && declaration->functionLikeData() != nullptr &&
      declaration->functionLikeData()->fullSignature != nullptr) {
    recordNotPorted("getReturnTypeOfFullSignature");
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
  if (isAsync || isGenerator) {
    recordNotPorted(isGenerator ? "getReturnTypeFromBody:generator" : "getReturnTypeFromBody:async");
    return errorType_;
  }
  Type* returnType = nullptr;
  if (!ast::isBlock(body)) {
    returnType = checkExpressionCachedEx(body, checkMode & ~CheckMode::SkipGenericFunctions);
    if (isConstContext(body)) {
      returnType = getRegularTypeOfLiteralType(returnType);
    }
  } else {
    auto [types, isNeverReturning] = checkAndAggregateReturnExpressionTypes(fn, checkMode);
    if (isNeverReturning) {
      return neverType_;
    }
    if (types.empty()) {
      Signature* contextualSig = getContextualSignatureForFunctionLikeDeclaration(fn);
      Type* contextualReturnType = contextualSig != nullptr && contextualSig != getSignatureFromDeclaration(fn)
                                       ? getReturnTypeOfSignature(contextualSig)
                                       : nullptr;
      bool wantsUndefined = false;
      if (contextualReturnType != nullptr) {
        Type* unwrapped = unwrapReturnType(contextualReturnType, functionFlags);
        if (unwrapped == nullptr) {
          unwrapped = voidType_;
        }
        Type* slot = nullptr;
        for (Type* u : unwrapped->distributed(slot)) {
          if (core::hasFlag(u->flags, TypeFlags::Undefined)) {
            wantsUndefined = true;
            break;
          }
        }
      }
      return wantsUndefined ? undefinedType_ : voidType_;
    }
    returnType = getUnionTypeEx(types, UnionReduction::Subtype, nullptr, nullptr);
  }
  if (returnType != nullptr) {
    reportErrorsFromWidening(fn, returnType, WideningKind::FunctionReturn);
    if (isUnitType(returnType)) {
      Signature* contextualSignature = getContextualSignatureForFunctionLikeDeclaration(fn);
      Type* contextualType = nullptr;
      if (contextualSignature == getSignatureFromDeclaration(fn)) {
        contextualType = returnType;
      } else if (contextualSignature != nullptr) {
        contextualType = getReturnTypeOfSignature(contextualSignature);
      }
      returnType = getWidenedLiteralLikeTypeForContextualReturnTypeIfNeeded(returnType, contextualType, false);
    }
    returnType = getWidenedType(returnType);
  }
  return returnType != nullptr ? returnType : voidType_;
}

std::pair<std::vector<Type*>, bool> Checker::checkAndAggregateReturnExpressionTypes(ast::Node* fn,
                                                                                    CheckMode checkMode) {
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
    ast::Symbol* fnSym = fn->declarationData() == nullptr ? nullptr : fn->declarationData()->symbol;
    if (ast::isCallExpression(expr) && ast::isIdentifier(expr->expression()) && fnSym != nullptr &&
        checkExpressionCached(expr->expression())->symbol == getMergedSymbol(fnSym)) {
      ast::Node* valDecl = fnSym->valueDeclaration();
      if (valDecl == nullptr || !ast::isFunctionExpressionOrArrowFunction(valDecl) ||
          isConstantVariable(getResolvedSymbol(expr->expression()))) {
        hasReturnOfTypeNever = true;
        return false;
      }
    }
    Type* t = checkExpressionCachedEx(expr, checkMode & ~CheckMode::SkipGenericFunctions);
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

Type* Checker::unwrapReturnType(Type* returnType, ast::FunctionFlags functionFlags) {
  if (core::hasFlag(functionFlags, ast::FunctionFlags::Generator | ast::FunctionFlags::Async)) {
    recordNotPorted("unwrapReturnType:asyncOrGenerator");
    return errorType_;
  }
  return returnType;
}

void Checker::resolveAnonymousTypeMembers(Type* t) {
  ObjectType* d = t->asObjectType();
  if (d->target != nullptr) {
    recordNotPorted("resolveAnonymousTypeMembers:instantiated");
    setStructuredTypeMembers(t, nullptr, {}, {}, {});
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
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class)) {
    recordNotPorted("resolveAnonymousTypeMembers:class");
    setStructuredTypeMembers(t, members, {}, {}, {});
    return;
  }
  setStructuredTypeMembers(t, members, {}, {}, {});
  if (ast::Symbol* indexSymbol = ast::symbolTableGet(members, ast::internalSymbolNameIndex); indexSymbol != nullptr) {
    auto indexInfos = getIndexInfosOfIndexSymbol(indexSymbol);
    if (!indexInfos.empty()) {
      ensureStructuredExtra(d)->indexInfos = indexInfos;
    }
  } else if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Enum)) {
    recordNotPorted("resolveAnonymousTypeMembers:enum");
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Function | ast::SymbolFlags::Method)) {
    auto signatures = getSignaturesOfSymbol(symbol);
    if (!signatures.empty()) {
      StructuredTypeExtra* extra = ensureStructuredExtra(d);
      extra->signatures = signatures;
      extra->callSignatureCount = static_cast<int32_t>(signatures.size());
    }
  }
}

ast::Symbol* Checker::instantiateSymbol(ast::Symbol* symbol, TypeMapper* m) {
  if (symbol == nullptr || m == nullptr) {
    return symbol;
  }
  ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
  if (m->mapsThisOnly() && isThislessSymbol(symbol)) {
    return symbol;
  }
  if (links->resolvedType != nullptr &&
      !core::hasFlag(links->resolvedType->flags, TypeFlags::StructuredOrInstantiable)) {
    if (!core::hasFlag(symbol->flags(), ast::SymbolFlags::SetAccessor)) {
      return symbol;
    }
    if (links->getWriteType() != nullptr &&
        !core::hasFlag(links->getWriteType()->flags, TypeFlags::StructuredOrInstantiable)) {
      return symbol;
    }
  }
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Instantiated)) {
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
  setValueSymbolNameType(arena_, resultLinks, links->getNameType());
  return result;
}

Signature* Checker::getErasedSignature(Signature* signature) {
  if (signature->typeParameters().empty()) {
    return signature;
  }
  recordNotPorted("getErasedSignature:generic");
  return signature;
}

Signature* Checker::cloneSignature(Signature* sig) {
  Signature* result =
      newSignature(sig->flags & SignatureFlags::PropagatingFlags, sig->declaration, sig->typeParameters(),
                   sig->thisParameter(), sig->parameters, nullptr, nullptr, sig->minArgumentCount);
  result->target = sig->target;
  result->mapper = sig->mapper;
  if (sig->extra != nullptr && sig->extra->composite != nullptr) {
    ensureSignatureExtra(result)->composite = sig->extra->composite;
  }
  return result;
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
    recordNotPorted("getApparentType:instantiable");
    return errorType_;
  }
  if (core::hasFlag(t->objectFlags, ObjectFlags::Mapped)) {
    recordNotPorted("getApparentTypeOfMappedType");
    return t;
  }
  if (core::hasFlag(t->objectFlags, ObjectFlags::Reference) && t != originalType) {
    return getTypeWithThisArgument(t, originalType, false /*needApparentType*/);
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    recordNotPorted("getApparentTypeOfIntersectionType");
    return t;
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
      recordNotPorted("getReducedUnionType");
    }
    return t;
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    recordNotPorted("getReducedIntersectionType");
  }
  return t;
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

Type* Checker::getGlobalESSymbolType() {
  if (globalESSymbolType_ == nullptr) {
    globalESSymbolType_ = getGlobalType("Symbol", 0, false);
  }
  return globalESSymbolType_;
}

bool Checker::typeHasCallOrConstructSignatures(Type* t) {
  return core::hasFlag(t->flags, TypeFlags::StructuredType) &&
         !resolveStructuredTypeMembers(t)->getSignatures().empty();
}

Type* Checker::getLiteralTypeFromProperty(ast::Symbol* prop, TypeFlags include, bool includeNonPublic) {
  if (includeNonPublic ||
      !core::hasFlag(getDeclarationModifierFlagsFromSymbol(prop), ast::ModifierFlags::NonPublicAccessibilityModifier)) {
    Type* t = valueSymbolLinks_.get(getLateBoundSymbol(prop))->getNameType();
    if (t == nullptr) {
      if (prop->name() == ast::internalSymbolNameDefault) {
        t = getStringLiteralType("default");
      } else {
        ast::Node* name = ast::getNameOfDeclaration(prop->valueDeclaration());
        if (name != nullptr) {
          if (ast::isPrivateIdentifier(name)) {
            t = neverType_;
          } else if (ast::isNumericLiteral(name)) {
            t = getRegularTypeOfLiteralType(checkExpression(name));
          } else if (ast::isComputedPropertyName(name)) {
            recordNotPorted("checkComputedPropertyName");
            t = neverType_;
          } else {
            std::string propName = getPropertyNameForPropertyNameNodeLocal(name);
            if (propName != ast::internalSymbolNameMissing) {
              t = getStringLiteralType(propName);
            } else if (ast::isExpressionNode(name)) {
              t = getRegularTypeOfLiteralType(checkExpression(name));
            } else {
              t = neverType_;
            }
          }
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
  auto args = resolvedTypeArguments(d);
  if (args.empty() && d->node != nullptr) {
    recordNotPorted("getTypeArguments:deferred");
  }
  return args;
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
    if (hasTypeFacts(m, TypeFacts::EQUndefinedOrNull)) {
      if (core::hasFlag(m->flags, TypeFlags::Any)) {
        if (m == wildcardType_) {
          return wildcardType_;
        }
        if (isErrorType(m)) {
          return errorType_;
        }
        return anyType_;
      }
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
    bool shouldReport = wideningKind == WideningKind::Normal;
    if (!shouldReport && ast::isFunctionLikeDeclaration(declaration)) {
      Signature* signature = getContextualSignatureForFunctionLikeDeclaration(declaration);
      if (signature == nullptr) {
        shouldReport = true;
      } else if (wideningKind == WideningKind::FunctionReturn) {
        Type* returnType = getReturnTypeOfSignature(signature);
        ast::FunctionFlags fnFlags = ast::getFunctionFlags(declaration);
        if (core::hasFlag(fnFlags, ast::FunctionFlags::Generator | ast::FunctionFlags::Async)) {
          recordNotPorted("shouldReportErrorsFromWideningWithContextualSignature:asyncOrGenerator");
        }
        shouldReport = getGenericObjectFlags(returnType) != ObjectFlags::None;
      }
    }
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

}  // namespace tspp::checker

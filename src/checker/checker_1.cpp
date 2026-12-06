// Port of tsc/internal/checker/checker.go (part 1: Checker construction, initialization, global symbols and types,
// NameResolver / resolveName / spelling suggestions / block-scoped checks, getSymbol, checkSourceFile, and top-level
// type node checks).
//
// Functions appear in Go's order so subsequent slices slot in cleanly.

#include <algorithm>
#include <array>
#include <atomic>
#include <utility>

#include "ast/ast.hpp"
#include "binder/binder.hpp"
#include "checker/checker.hpp"
#include "core/compileroptions.hpp"
#include "core/core.hpp"
#include "core/tristate.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"

namespace tspp::checker {

namespace {

std::atomic<uint32_t> nextCheckerId{0};

size_t countGlobalSymbols(std::span<ast::SourceFile* const> files) {
  size_t count = 0;
  for (const ast::SourceFile* file : files) {
    if (!ast::isExternalOrCommonJSModule(file)) {
      count += ast::symbolTableSize(file->locals);
    }
  }
  return count;
}

ast::Node* getGlobalTypeDeclaration(ast::Symbol* symbol) {
  for (ast::Node* declaration : symbol->declarations()) {
    switch (declaration->kind) {
      case ast::Kind::ClassDeclaration:
      case ast::Kind::InterfaceDeclaration:
      case ast::Kind::EnumDeclaration:
      case ast::Kind::TypeAliasDeclaration:
        return declaration;
      default:
        break;
    }
  }
  return nullptr;
}

bool isPrimitiveTypeName(std::string_view s) {
  return s == "any" || s == "string" || s == "number" || s == "boolean" || s == "never" || s == "unknown";
}

bool isES2015OrLaterConstructorName(std::string_view s) {
  return s == "Promise" || s == "Symbol" || s == "Map" || s == "WeakMap" || s == "Set" || s == "WeakSet";
}

bool isSameScopeDescendentOf(ast::Node* initial, ast::Node* parent, ast::Node* stopAt) {
  if (parent == nullptr) {
    return false;
  }
  for (ast::Node* n = initial; n != nullptr; n = n->parent) {
    if (n == parent) {
      return true;
    }
    if (n == stopAt ||
        (ast::isFunctionLike(n) && (ast::getImmediatelyInvokedFunctionExpression(n) == nullptr ||
                                    core::hasFlag(ast::getFunctionFlags(n), ast::FunctionFlags::AsyncGenerator)))) {
      return false;
    }
  }
  return false;
}

bool isImmediatelyUsedInInitializerOfBlockScopedVariable(ast::Node* declaration, ast::Node* usage,
                                                         ast::Node* declContainer) {
  switch (declaration->parent->parent->kind) {
    case ast::Kind::VariableStatement:
    case ast::Kind::ForStatement:
    case ast::Kind::ForOfStatement:
      if (isSameScopeDescendentOf(usage, declaration, declContainer)) {
        return true;
      }
      break;
    default:
      break;
  }
  ast::Node* grandparent = declaration->parent->parent;
  return ast::isForInOrOfStatement(grandparent) &&
         isSameScopeDescendentOf(usage, grandparent->expression(), declContainer);
}

bool isPropertyImmediatelyReferencedWithinDeclaration(ast::Node* declaration, ast::Node* usage,
                                                      bool stopAtAnyPropertyDeclaration) {
  if (usage->end() > declaration->end()) {
    return false;
  }
  for (ast::Node* node = usage; node != nullptr && node != declaration; node = node->parent) {
    switch (node->kind) {
      case ast::Kind::ArrowFunction:
        return false;
      case ast::Kind::PropertyDeclaration:
        return stopAtAnyPropertyDeclaration &&
               ((ast::isPropertyDeclaration(declaration) && node->parent == declaration->parent) ||
                (ast::isParameterPropertyDeclaration(declaration, declaration->parent) &&
                 node->parent == declaration->parent->parent));
      case ast::Kind::Block:
        switch (node->parent->kind) {
          case ast::Kind::MethodDeclaration:
          case ast::Kind::GetAccessor:
          case ast::Kind::SetAccessor:
            return false;
          default:
            break;
        }
        break;
      default:
        break;
    }
  }
  return true;
}

bool isThisProperty(ast::Node* node) {
  return ast::isPropertyAccessExpression(node) && node->expression()->kind == ast::Kind::ThisKeyword;
}

// Sorted keys of Go's typeofNEFacts (flow.go).
constexpr std::array<std::string_view, 8> typeofSortedNames = {
    "bigint", "boolean", "function", "number", "object", "string", "symbol", "undefined",
};

constexpr std::array<std::pair<std::string_view, std::string_view>, 6> primitiveTypeSuggestionPairs = {{
    {"String", "string"},
    {"Number", "number"},
    {"Boolean", "boolean"},
    {"Object", "object"},
    {"BigInt", "bigint"},
    {"Symbol", "symbol"},
}};

}  // namespace

Checker::Checker(CheckerHost& program)
    : id_(nextCheckerId.fetch_add(1) + 1),
      program_(program),
      compilerOptions_(program.options()),
      files_(program.sourceFiles()),
      mergedSymbols_(arena_),
      symbolReferenceLinks_(arena_),
      nodeLinks_(arena_),
      signatureLinks_(arena_),
      symbolNodeLinks_(arena_),
      typeNodeLinks_(arena_),
      valueSymbolLinks_(arena_),
      aliasSymbolLinks_(arena_),
      lateBoundLinks_(arena_),
      typeAliasLinks_(arena_),
      declaredTypeLinks_(arena_),
      sourceFileLinks_(arena_) {
  program_.bindSourceFiles();

  fileIndexMap_.reserve(files_.size());
  for (size_t i = 0; i < files_.size(); ++i) {
    fileIndexMap_[files_[i]] = static_cast<int32_t>(i);
  }

  languageVersion_ = core::getEmitScriptTarget(compilerOptions_);
  moduleKind_ = core::getEmitModuleKind(compilerOptions_);
  moduleResolutionKind_ = core::getModuleResolutionKind(compilerOptions_);
  legacyDecorators_ = core::isTrue(compilerOptions_.experimentalDecorators);
  emitStandardClassFields_ = core::getEmitStandardClassFields(compilerOptions_);
  strictNullChecks_ = core::getStrictOptionValue(compilerOptions_, compilerOptions_.strictNullChecks);
  strictFunctionTypes_ = core::getStrictOptionValue(compilerOptions_, compilerOptions_.strictFunctionTypes);
  strictBindCallApply_ = core::getStrictOptionValue(compilerOptions_, compilerOptions_.strictBindCallApply);
  strictPropertyInitialization_ =
      core::getStrictOptionValue(compilerOptions_, compilerOptions_.strictPropertyInitialization);
  strictBuiltinIteratorReturn_ =
      core::getStrictOptionValue(compilerOptions_, compilerOptions_.strictBuiltinIteratorReturn);
  noImplicitAny_ = core::getStrictOptionValue(compilerOptions_, compilerOptions_.noImplicitAny);
  noImplicitThis_ = core::getStrictOptionValue(compilerOptions_, compilerOptions_.noImplicitThis);
  useUnknownInCatchVariables_ =
      core::getStrictOptionValue(compilerOptions_, compilerOptions_.useUnknownInCatchVariables);
  exactOptionalPropertyTypes_ = core::isTrue(compilerOptions_.exactOptionalPropertyTypes);
  canCollectSymbolAliasAccessibilityData_ = !core::isTrue(compilerOptions_.verbatimModuleSyntax);

  globals_ = ast::newSymbolTableWithCapacity(arena_, countGlobalSymbols(files_));

  undefinedSymbol_ = newSymbol(ast::SymbolFlags::Property, "undefined");
  argumentsSymbol_ = newSymbol(ast::SymbolFlags::Property, "arguments");
  requireSymbol_ = newSymbol(ast::SymbolFlags::Property, "require");
  unknownSymbol_ = newSymbol(ast::SymbolFlags::Property, "unknown");
  globalThisSymbol_ = newSymbolEx(ast::SymbolFlags::Module, "globalThis", ast::CheckFlags::Readonly);
  globalThisSymbol_->setExports(globals_, arena_);
  globals_->set(arena_, globalThisSymbol_->name(), globalThisSymbol_);

  for (size_t i = 0; i < primitiveTypeSuggestionPairs.size(); ++i) {
    ast::Symbol* sym = ast::newSymbol(arena_);
    sym->setFlags(ast::SymbolFlags::TypeAlias | ast::SymbolFlags::Transient);
    sym->setName(primitiveTypeSuggestionPairs[i].second);
    primitiveTypeAliasSuggestions_[i] = {primitiveTypeSuggestionPairs[i].first, sym};
  }

  nameResolver_ = createNameResolver();
  nameResolverForSuggestion_ = createNameResolverForSuggestion();

  anyType_ = newIntrinsicType(TypeFlags::Any, "any");
  autoType_ = newIntrinsicTypeEx(TypeFlags::Any, "any", ObjectFlags::NonInferrableType);
  wildcardType_ = newIntrinsicType(TypeFlags::Any, "any");
  blockedStringType_ = newIntrinsicType(TypeFlags::Any, "any");
  errorType_ = newIntrinsicType(TypeFlags::Any, "error");
  unresolvedType_ = newIntrinsicType(TypeFlags::Any, "unresolved");
  nonInferrableAnyType_ = newIntrinsicTypeEx(TypeFlags::Any, "any", ObjectFlags::ContainsWideningType);
  intrinsicMarkerType_ = newIntrinsicType(TypeFlags::Any, "intrinsic");
  unknownType_ = newIntrinsicType(TypeFlags::Unknown, "unknown");
  undefinedType_ = newIntrinsicType(TypeFlags::Undefined, "undefined");
  undefinedWideningType_ = createWideningType(undefinedType_);
  missingType_ = newIntrinsicType(TypeFlags::Undefined, "undefined");
  undefinedOrMissingType_ = exactOptionalPropertyTypes_ ? missingType_ : undefinedType_;
  optionalType_ = newIntrinsicType(TypeFlags::Undefined, "undefined");
  nullType_ = newIntrinsicType(TypeFlags::Null, "null");
  nullWideningType_ = createWideningType(nullType_);
  stringType_ = newIntrinsicType(TypeFlags::String, "string");
  numberType_ = newIntrinsicType(TypeFlags::Number, "number");
  bigintType_ = newIntrinsicType(TypeFlags::BigInt, "bigint");

  regularFalseType_ = newLiteralType(TypeFlags::BooleanLiteral, false, nullptr);
  falseType_ = newLiteralType(TypeFlags::BooleanLiteral, false, regularFalseType_);
  regularFalseType_->asLiteralType()->freshType = falseType_;
  falseType_->asLiteralType()->freshType = falseType_;

  regularTrueType_ = newLiteralType(TypeFlags::BooleanLiteral, true, nullptr);
  trueType_ = newLiteralType(TypeFlags::BooleanLiteral, true, regularTrueType_);
  regularTrueType_->asLiteralType()->freshType = trueType_;
  trueType_->asLiteralType()->freshType = trueType_;

  {
    std::array<Type*, 2> boolParts = {regularFalseType_, regularTrueType_};
    booleanType_ = getUnionType(boolParts);
  }
  esSymbolType_ = newIntrinsicType(TypeFlags::ESSymbol, "symbol");
  voidType_ = newIntrinsicType(TypeFlags::Void, "void");
  neverType_ = newIntrinsicType(TypeFlags::Never, "never");
  silentNeverType_ = newIntrinsicTypeEx(TypeFlags::Never, "never", ObjectFlags::NonInferrableType);
  implicitNeverType_ = newIntrinsicType(TypeFlags::Never, "never");
  unreachableNeverType_ = newIntrinsicType(TypeFlags::Never, "never");
  nonPrimitiveType_ = newIntrinsicType(TypeFlags::NonPrimitive, "object");

  {
    std::array<Type*, 2> sn = {stringType_, numberType_};
    stringOrNumberType_ = getUnionType(sn);
    std::array<Type*, 3> sns = {stringType_, numberType_, esSymbolType_};
    stringNumberSymbolType_ = getUnionType(sns);
    std::array<Type*, 2> nb = {numberType_, bigintType_};
    numberOrBigIntType_ = getUnionType(nb);
    std::array<std::string_view, 2> numTexts = {"", ""};
    std::array<Type*, 1> numTypes = {numberType_};
    numericStringType_ = getTemplateLiteralType(numTexts, numTypes);
    std::array<Type*, 6> tc = {stringType_, numberType_, booleanType_, bigintType_, nullType_, undefinedType_};
    templateConstraintType_ = getUnionType(tc);
  }
  uniqueLiteralType_ = newIntrinsicType(TypeFlags::Never, "never");

  emptyObjectType_ = newAnonymousType(nullptr, nullptr, {}, {}, {});
  emptyJsxObjectType_ = newAnonymousType(nullptr, nullptr, {}, {}, {});
  emptyFreshJsxObjectType_ = newAnonymousType(nullptr, nullptr, {}, {}, {});
  emptyTypeLiteralType_ =
      newAnonymousType(newSymbol(ast::SymbolFlags::TypeLiteral, ast::internalSymbolNameType), nullptr, {}, {}, {});
  unknownEmptyObjectType_ = newAnonymousType(nullptr, nullptr, {}, {}, {});
  unknownUnionType_ = createUnknownUnionType();
  emptyGenericType_ = newAnonymousType(nullptr, nullptr, {}, {}, {});
  ensureInstantiations(emptyGenericType_->asObjectType());
  anyFunctionType_ = newAnonymousType(nullptr, nullptr, {}, {}, {});
  anyFunctionType_->objectFlags |= ObjectFlags::NonInferrableType;
  noConstraintType_ = newAnonymousType(nullptr, nullptr, {}, {}, {});
  circularConstraintType_ = newAnonymousType(nullptr, nullptr, {}, {}, {});
  resolvingDefaultType_ = newAnonymousType(nullptr, nullptr, {}, {}, {});

  markerSuperType_ = newTypeParameter(nullptr);
  markerSubType_ = newTypeParameter(nullptr);
  markerSubType_->asTypeParameter()->constraint = markerSuperType_;
  markerOtherType_ = newTypeParameter(nullptr);
  markerSuperTypeForCheck_ = newTypeParameter(nullptr);
  markerSubTypeForCheck_ = newTypeParameter(nullptr);
  markerSubTypeForCheck_->asTypeParameter()->constraint = markerSuperTypeForCheck_;

  noTypePredicate_ = arena_.make<TypePredicate>();
  noTypePredicate_->kind = TypePredicateKind::Identifier;
  noTypePredicate_->parameterIndex = 0;
  noTypePredicate_->parameterName = "<<unresolved>>";
  noTypePredicate_->t = anyType_;

  anySignature_ = newSignature(SignatureFlags::None, nullptr, {}, nullptr, {}, anyType_, nullptr, 0);
  unknownSignature_ = newSignature(SignatureFlags::None, nullptr, {}, nullptr, {}, errorType_, nullptr, 0);
  resolvingSignature_ = newSignature(SignatureFlags::None, nullptr, {}, nullptr, {}, anyType_, nullptr, 0);
  silentNeverSignature_ = newSignature(SignatureFlags::None, nullptr, {}, nullptr, {}, silentNeverType_, nullptr, 0);

  enumNumberIndexInfo_ = arena_.make<IndexInfo>();
  enumNumberIndexInfo_->keyType = numberType_;
  enumNumberIndexInfo_->valueType = stringType_;
  enumNumberIndexInfo_->isReadonly = true;

  anyBaseTypeIndexInfo_ = arena_.make<IndexInfo>();
  anyBaseTypeIndexInfo_->keyType = stringType_;
  anyBaseTypeIndexInfo_->valueType = anyType_;
  anyBaseTypeIndexInfo_->isReadonly = false;

  emptyStringType_ = getStringLiteralType("");
  zeroType_ = getNumberLiteralType(jsnum::Number(0.0));
  zeroBigIntType_ = getBigIntLiteralType(BigIntValue{false, ""});
  {
    std::array<Type*, 8> typeofTypes{};
    for (size_t i = 0; i < typeofSortedNames.size(); ++i) {
      typeofTypes[i] = getStringLiteralType(typeofSortedNames[i]);
    }
    typeofType_ = getUnionType(typeofTypes);
  }

  initializeChecker();
}

void Checker::recordNotPorted(std::string_view fn) {
  if (unportedSet_.insert(fn).second) {
    unportedFunctions_.push_back(fn);
  }
}

Type* Checker::instantiateType(Type* /*t*/, TypeMapper* /*mapper*/) {
  recordNotPorted("instantiateType");
  return errorType_;
}

SignatureExtra* Checker::ensureSignatureExtra(Signature* s) {
  if (s->extra == nullptr) {
    s->extra = arena_.make<SignatureExtra>();
  }
  return s->extra;
}

void Checker::setSignatureTypeParameters(Signature* s, std::span<Type* const> types) {
  if (!types.empty() || s->extra != nullptr) {
    ensureSignatureExtra(s)->typeParameters = arena_.copyArray(types);
  }
}

void Checker::setSignatureThisParameter(Signature* s, ast::Symbol* parameter) {
  if (parameter != nullptr || s->extra != nullptr) {
    ensureSignatureExtra(s)->thisParameter = parameter;
  }
}

TypePredicate* Checker::getSignatureResolvedTypePredicate(Signature* s) const {
  if (core::hasFlag(s->flags, SignatureFlags::NoTypePredicate)) {
    return noTypePredicate_;
  }
  return s->extra == nullptr ? nullptr : s->extra->resolvedTypePredicate;
}

void Checker::setSignatureResolvedTypePredicate(Signature* s, TypePredicate* predicate) {
  s->flags &= ~SignatureFlags::NoTypePredicate;
  if (predicate != nullptr && predicate == noTypePredicate_) {
    s->flags |= SignatureFlags::NoTypePredicate;
    predicate = nullptr;
  }
  if (predicate != nullptr || s->extra != nullptr) {
    ensureSignatureExtra(s)->resolvedTypePredicate = predicate;
  }
}

Type* Checker::getGlobalType(std::string_view name, size_t arity, bool reportErrors) {
  ast::Symbol* symbol =
      getGlobalSymbol(name, ast::SymbolFlags::Type, reportErrors ? &diagnostics::Cannot_find_global_type_0 : nullptr);
  if (symbol != nullptr) {
    if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class | ast::SymbolFlags::Interface)) {
      Type* t = getDeclaredTypeOfSymbol(symbol);
      if (t->asInterfaceType()->typeParameters().size() == arity) {
        return t;
      }
      if (reportErrors) {
        error(getGlobalTypeDeclaration(symbol), diagnostics::Global_type_0_must_have_1_type_parameter_s,
              {std::string(ast::symbolName(symbol)), std::to_string(arity)});
      }
    } else if (reportErrors) {
      error(getGlobalTypeDeclaration(symbol), diagnostics::Global_type_0_must_be_a_class_or_interface_type,
            {std::string(ast::symbolName(symbol))});
    }
  }
  return arity != 0 ? emptyGenericType_ : emptyObjectType_;
}

ast::Symbol* Checker::getGlobalSymbol(std::string_view name, ast::SymbolFlags meaning,
                                      const diagnostics::Message* diagnostic) {
  return resolveName(nullptr, name, meaning, diagnostic, false /*isUse*/, false /*excludeGlobals*/);
}

void Checker::initializeChecker() {
  std::vector<ast::Symbol*> ambientModuleSymbols;
  std::vector<std::span<ast::Node* const>> augmentations;
  augmentations.reserve(files_.size());

  for (ast::SourceFile* file : files_) {
    if (!ast::isExternalOrCommonJSModule(file)) {
      if (ast::Symbol* fileGlobalThisSymbol = ast::symbolTableGet(file->locals, "globalThis");
          fileGlobalThisSymbol != nullptr) {
        for (ast::Node* d : fileGlobalThisSymbol->declarations()) {
          addDiagnostic(newDiagnosticForNode(
              d, diagnostics::Declaration_name_conflicts_with_built_in_global_identifier_0, {"globalThis"}));
        }
      }
      if (file->locals != nullptr) {
        for (size_t i = 0; i < file->locals->size(); ++i) {
          ast::Symbol* symbol = file->locals->symbolAt(i);
          if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Module) &&
              ast::isAmbientModuleSymbolName(symbol->name())) {
            ambientModuleSymbols.push_back(symbol);
          } else {
            mergeGlobalSymbol(symbol);
          }
        }
      }
    }
    for (const ast::PatternAmbientModule& mod : file->patternAmbientModules) {
      patternAmbientModules_.push_back(mod);
    }
    if (!file->moduleAugmentations.empty()) {
      augmentations.push_back(file->moduleAugmentations);
    }
    if (file->symbol != nullptr && file->globalExports != nullptr) {
      for (size_t i = 0; i < file->globalExports->size(); ++i) {
        std::string_view name = file->globalExports->keyAt(i);
        if (globals_->find(name) < 0) {
          globals_->set(arena_, name, file->globalExports->symbolAt(i));
        }
      }
    }
  }

  for (std::span<ast::Node* const> list : augmentations) {
    for (ast::Node* augmentation : list) {
      if (ast::isGlobalScopeAugmentation(augmentation->parent)) {
        mergeModuleAugmentation(augmentation);
      }
    }
  }

  addUndefinedToGlobalsOrErrorOnRedeclaration();
  valueSymbolLinks_.get(undefinedSymbol_)->resolvedType = undefinedWideningType_;
  valueSymbolLinks_.get(argumentsSymbol_)->resolvedType = getGlobalType("IArguments", 0, true);
  valueSymbolLinks_.get(unknownSymbol_)->resolvedType = errorType_;
  valueSymbolLinks_.get(globalThisSymbol_)->resolvedType = newObjectType(ObjectFlags::Anonymous, globalThisSymbol_);

  // Initialize special types.
  globalArrayType_ = getGlobalType("Array", 1, true);
  globalObjectType_ = getGlobalType("Object", 0, true);
  globalFunctionType_ = getGlobalType("Function", 0, true);
  globalCallableFunctionType_ = getGlobalStrictFunctionType("CallableFunction");
  globalNewableFunctionType_ = getGlobalStrictFunctionType("NewableFunction");
  globalStringType_ = getGlobalType("String", 0, true);
  globalNumberType_ = getGlobalType("Number", 0, true);
  globalBooleanType_ = getGlobalType("Boolean", 0, true);
  globalRegExpType_ = getGlobalType("RegExp", 0, true);
  anyArrayType_ = createArrayType(anyType_);
  autoArrayType_ = createArrayType(autoType_);
  if (autoArrayType_ == emptyObjectType_) {
    autoArrayType_ = newAnonymousType(nullptr, nullptr, {}, {}, {});
  }
  globalReadonlyArrayType_ = getGlobalType("ReadonlyArray", 1, false);
  if (globalReadonlyArrayType_ == emptyGenericType_) {
    globalReadonlyArrayType_ = globalArrayType_;
  }
  {
    std::array<Type*, 1> args = {anyType_};
    anyReadonlyArrayType_ = createTypeFromGenericGlobalType(globalReadonlyArrayType_, args);
  }
  globalThisType_ = getGlobalType("ThisType", 1, false);

  // Merge global ambient module declarations.
  for (ast::Symbol* symbol : ambientModuleSymbols) {
    mergeGlobalSymbol(symbol);
  }
  if (!patternAmbientModules_.empty()) {
    mergePatternAmbientModules();
  }
  // Merge non-global module augmentations.
  for (std::span<ast::Node* const> list : augmentations) {
    for (ast::Node* augmentation : list) {
      if (!ast::isGlobalScopeAugmentation(augmentation->parent)) {
        mergeModuleAugmentation(augmentation);
      }
    }
  }
}

void Checker::mergeGlobalSymbol(ast::Symbol* symbol) {
  ast::Symbol* globalSymbol = globals_->get(symbol->name());
  ast::Symbol* merged =
      globalSymbol != nullptr ? mergeSymbol(globalSymbol, symbol, false /*unidirectional*/) : getMergedSymbol(symbol);
  globals_->set(arena_, symbol->name(), merged);
}

void Checker::mergePatternAmbientModules() { recordNotPorted("mergePatternAmbientModules"); }

void Checker::mergeModuleAugmentation(ast::Node* moduleName) {
  ast::Node* moduleNode = moduleName->parent;
  ast::ModuleDeclaration* moduleAugmentation = moduleNode->asModuleDeclaration();
  if (moduleAugmentation->symbol->declarations()[0] != moduleNode) {
    return;
  }
  if (ast::isGlobalScopeAugmentation(moduleNode)) {
    mergeSymbolTable(globals_, moduleAugmentation->symbol->exports(), false /*unidirectional*/, nullptr);
  } else {
    recordNotPorted("mergeModuleAugmentation");
  }
}

void Checker::addUndefinedToGlobalsOrErrorOnRedeclaration() {
  std::string_view name = undefinedSymbol_->name();
  ast::Symbol* targetSymbol = globals_->get(name);
  if (targetSymbol != nullptr) {
    for (ast::Node* declaration : targetSymbol->declarations()) {
      if (!ast::isTypeDeclaration(declaration)) {
        addDiagnostic(newDiagnosticForNode(declaration,
                                           diagnostics::Declaration_name_conflicts_with_built_in_global_identifier_0,
                                           {std::string(name)}));
      }
    }
  } else {
    globals_->set(arena_, name, undefinedSymbol_);
  }
}

binder::NameResolver Checker::createNameResolver() {
  binder::NameResolver r;
  r.compilerOptions = &compilerOptions_;
  r.arena = &arena_;
  r.getSymbolOfDeclarationFn = [this](ast::Node* n) { return getSymbolOfDeclaration(n); };
  r.errorFn = [this](ast::Node* loc, const diagnostics::Message& msg, std::vector<std::string> args) {
    error(loc, msg, std::move(args));
  };
  r.globals = globals_;
  r.argumentsSymbol = argumentsSymbol_;
  r.requireSymbol = requireSymbol_;
  r.lookupFn = [this](const ast::SymbolTable* syms, std::string_view name, ast::SymbolFlags meaning) {
    return getSymbol(syms, name, meaning);
  };
  r.symbolReferencedFn = [this](ast::Symbol* sym, ast::SymbolFlags meaning) { symbolReferenced(sym, meaning); };
  r.setRequiresScopeChangeCacheFn = [this](ast::Node* n, core::Tristate v) { setRequiresScopeChangeCache(n, v); };
  r.getRequiresScopeChangeCacheFn = [this](ast::Node* n) { return getRequiresScopeChangeCache(n); };
  r.onPropertyWithInvalidInitializerFn = [this](ast::Node* loc, std::string_view name, ast::Node* decl,
                                                ast::Symbol* res) {
    return checkAndReportErrorForInvalidInitializer(loc, name, decl, res);
  };
  r.onFailedToResolveSymbolFn = [this](ast::Node* loc, std::string_view name, ast::SymbolFlags meaning,
                                       const diagnostics::Message* msg) {
    onFailedToResolveSymbol(loc, name, meaning, msg);
  };
  r.onSuccessfullyResolvedSymbolFn = [this](ast::Node* loc, ast::Symbol* res, ast::SymbolFlags meaning,
                                            ast::Node* lastLoc, ast::Node* assocDecl, bool deferred) {
    onSuccessfullyResolvedSymbol(loc, res, meaning, lastLoc, assocDecl, deferred);
  };
  return r;
}

binder::NameResolver Checker::createNameResolverForSuggestion() {
  binder::NameResolver r;
  r.compilerOptions = &compilerOptions_;
  r.arena = &arena_;
  r.getSymbolOfDeclarationFn = [this](ast::Node* n) { return getSymbolOfDeclaration(n); };
  r.errorFn = [this](ast::Node* loc, const diagnostics::Message& msg, std::vector<std::string> args) {
    error(loc, msg, std::move(args));
  };
  r.globals = globals_;
  r.argumentsSymbol = argumentsSymbol_;
  r.requireSymbol = requireSymbol_;
  r.lookupFn = [this](const ast::SymbolTable* syms, std::string_view name, ast::SymbolFlags meaning) {
    return getSuggestionForSymbolNameLookup(syms, name, meaning);
  };
  r.symbolReferencedFn = [this](ast::Symbol* sym, ast::SymbolFlags meaning) { symbolReferenced(sym, meaning); };
  r.setRequiresScopeChangeCacheFn = [this](ast::Node* n, core::Tristate v) { setRequiresScopeChangeCache(n, v); };
  r.getRequiresScopeChangeCacheFn = [this](ast::Node* n) { return getRequiresScopeChangeCache(n); };
  return r;
}

ast::Symbol* Checker::resolveName(ast::Node* location, std::string_view name, ast::SymbolFlags meaning,
                                  const diagnostics::Message* nameNotFoundMessage, bool isUse, bool excludeGlobals) {
  return nameResolver_.resolve(location, name, meaning, nameNotFoundMessage, isUse, excludeGlobals);
}

ast::Symbol* Checker::resolveNameForSymbolSuggestion(ast::Node* location, std::string_view name,
                                                     ast::SymbolFlags meaning,
                                                     const diagnostics::Message* nameNotFoundMessage, bool isUse,
                                                     bool excludeGlobals) {
  return nameResolverForSuggestion_.resolve(location, name, meaning, nameNotFoundMessage, isUse, excludeGlobals);
}

void Checker::symbolReferenced(ast::Symbol* symbol, ast::SymbolFlags meaning) {
  symbolReferenceLinks_.get(symbol)->referenceKinds |= meaning;
}

core::Tristate Checker::getRequiresScopeChangeCache(ast::Node* node) {
  return nodeLinks_.get(node)->declarationRequiresScopeChange;
}

void Checker::setRequiresScopeChangeCache(ast::Node* node, core::Tristate value) {
  nodeLinks_.get(node)->declarationRequiresScopeChange = value;
}

bool Checker::checkAndReportErrorForInvalidInitializer(ast::Node* errorLocation, std::string_view name,
                                                       ast::Node* propertyWithInvalidInitializer, ast::Symbol* result) {
  if (!core::getEmitStandardClassFields(compilerOptions_)) {
    if (errorLocation != nullptr && result == nullptr && checkAndReportErrorForMissingPrefix(errorLocation, name)) {
      return true;
    }
    ast::PropertyDeclaration* prop = propertyWithInvalidInitializer->asPropertyDeclaration();
    const diagnostics::Message& message =
        (errorLocation != nullptr && prop->type != nullptr && prop->type->loc.containsInclusive(errorLocation->pos()))
            ? diagnostics::Type_of_instance_member_variable_0_cannot_reference_identifier_1_declared_in_the_constructor
            : diagnostics::
                  Initializer_of_instance_member_variable_0_cannot_reference_identifier_1_declared_in_the_constructor;
    error(errorLocation, message, {scanner::declarationNameToString(prop->name()), std::string(name)});
    return true;
  }
  return false;
}

bool Checker::checkAndReportErrorForMissingPrefix(ast::Node* errorLocation, std::string_view name) {
  if (!ast::isIdentifier(errorLocation) || errorLocation->text() != name || isTypeReferenceIdentifier(errorLocation) ||
      isInTypeQuery(errorLocation)) {
    return false;
  }
  ast::Node* container =
      ast::getThisContainer(errorLocation, false /*includeArrowFunctions*/, false /*includeClassComputedPropertyName*/);
  for (ast::Node* location = container; location != nullptr && location->parent != nullptr;
       location = location->parent) {
    if (ast::isClassLike(location->parent)) {
      recordNotPorted("getPropertyOfType");
      return false;
    }
  }
  return false;
}

void Checker::onFailedToResolveSymbol(ast::Node* errorLocation, std::string_view name, ast::SymbolFlags meaning,
                                      const diagnostics::Message* nameNotFoundMessage) {
  if (isConstTypeReferenceName(errorLocation)) {
    return;
  }
  if (errorLocation != nullptr && (errorLocation->parent->kind == ast::Kind::JSDocLink ||
                                   checkAndReportErrorForMissingPrefix(errorLocation, name) ||
                                   checkAndReportErrorForExtendingInterface(errorLocation) ||
                                   checkAndReportErrorForUsingTypeAsNamespace(errorLocation, name, meaning) ||
                                   checkAndReportErrorForExportingPrimitiveType(errorLocation, name) ||
                                   checkAndReportErrorForUsingNamespaceAsTypeOrValue(errorLocation, name, meaning) ||
                                   checkAndReportErrorForUsingTypeAsValue(errorLocation, name, meaning) ||
                                   checkAndReportErrorForUsingValueAsType(errorLocation, name, meaning))) {
    return;
  }
  std::string declarationName(name);
  if (errorLocation != nullptr && ast::isIdentifier(errorLocation) && errorLocation->text() == name) {
    declarationName = scanner::declarationNameToString(errorLocation);
  }
  // Report missing lib first.
  std::string_view suggestedLib = getSuggestedLibForNonExistentName(name);
  if (!suggestedLib.empty()) {
    error(errorLocation, *nameNotFoundMessage, {declarationName, std::string(suggestedLib)});
    return;
  }
  // Then spelling suggestions.
  ast::Symbol* suggestion = getSuggestedSymbolForNonexistentSymbol(errorLocation, name, meaning);
  if (suggestion != nullptr &&
      !(suggestion->valueDeclaration() != nullptr && ast::isAmbientModule(suggestion->valueDeclaration()) &&
        ast::isGlobalScopeAugmentation(suggestion->valueDeclaration()))) {
    std::string suggestionName = symbolToString(suggestion);
    bool isUncheckedJS = isUncheckedJSSuggestion(errorLocation, suggestion, false /*excludeClasses*/);
    const diagnostics::Message& message = meaning == ast::SymbolFlags::Namespace
                                              ? diagnostics::Cannot_find_namespace_0_Did_you_mean_1
                                              : (isUncheckedJS ? diagnostics::Could_not_find_name_0_Did_you_mean_1
                                                               : diagnostics::Cannot_find_name_0_Did_you_mean_1);
    ast::DiagnosticPtr diagnostic = newDiagnosticForNode(errorLocation, message, {declarationName, suggestionName});
    if (suggestion->valueDeclaration() != nullptr) {
      diagnostic->addRelatedInfo(
          newDiagnosticForNode(suggestion->valueDeclaration(), diagnostics::X_0_is_declared_here, {suggestionName}));
    }
    addErrorOrSuggestion(!isUncheckedJS, std::move(diagnostic));
    return;
  }
  // Fall back to unspecified "not found".
  error(errorLocation, *nameNotFoundMessage, {declarationName});
}

bool Checker::checkAndReportErrorForUsingTypeAsNamespace(ast::Node* errorLocation, std::string_view name,
                                                         ast::SymbolFlags meaning) {
  if (meaning == ast::SymbolFlags::Namespace) {
    ast::Symbol* symbol =
        resolveSymbol(resolveName(errorLocation, name, ast::SymbolFlags::Type & ~ast::SymbolFlags::Namespace, nullptr,
                                  false /*isUse*/, false /*excludeGlobals*/));
    if (symbol != nullptr) {
      ast::Node* parent = errorLocation->parent;
      if (ast::isQualifiedName(parent)) {
        TSPP_ASSERT(parent->asQualifiedName()->left == errorLocation,
                    "Should only be resolving left side of qualified name as a namespace");
        recordNotPorted("getPropertyOfType");
      }
      error(errorLocation, diagnostics::X_0_only_refers_to_a_type_but_is_being_used_as_a_namespace_here,
            {std::string(name)});
      return true;
    }
  }
  return false;
}

bool Checker::checkAndReportErrorForExportingPrimitiveType(ast::Node* errorLocation, std::string_view name) {
  if (isPrimitiveTypeName(name) && errorLocation->parent->kind == ast::Kind::ExportSpecifier) {
    error(errorLocation, diagnostics::Cannot_export_0_Only_local_declarations_can_be_exported_from_a_module,
          {std::string(name)});
    return true;
  }
  return false;
}

bool Checker::checkAndReportErrorForUsingNamespaceAsTypeOrValue(ast::Node* errorLocation, std::string_view name,
                                                                ast::SymbolFlags meaning) {
  if (core::hasFlag(meaning, ast::SymbolFlags::Value & ~ast::SymbolFlags::Type)) {
    ast::Symbol* symbol = resolveSymbol(resolveName(errorLocation, name, ast::SymbolFlags::NamespaceModule, nullptr,
                                                    false /*isUse*/, false /*excludeGlobals*/));
    if (symbol != nullptr) {
      if (!isExportAssignmentExpressionName(errorLocation)) {
        error(errorLocation, diagnostics::Cannot_use_namespace_0_as_a_value, {std::string(name)});
      }
      return true;
    }
  } else if (core::hasFlag(meaning, ast::SymbolFlags::Type & ~ast::SymbolFlags::Value)) {
    ast::Symbol* symbol = resolveSymbol(
        resolveName(errorLocation, name, ast::SymbolFlags::Module, nullptr, false /*isUse*/, false /*excludeGlobals*/));
    if (symbol != nullptr) {
      error(errorLocation, diagnostics::Cannot_use_namespace_0_as_a_type, {std::string(name)});
      return true;
    }
  }
  return false;
}

bool Checker::checkAndReportErrorForUsingTypeAsValue(ast::Node* errorLocation, std::string_view name,
                                                     ast::SymbolFlags meaning) {
  if (core::hasFlag(meaning, ast::SymbolFlags::Value)) {
    if (isPrimitiveTypeName(name)) {
      ast::Node* grandparent = errorLocation->parent->parent;
      if (grandparent != nullptr && grandparent->parent != nullptr && ast::isHeritageClause(grandparent)) {
        ast::Kind heritageKind = grandparent->asHeritageClause()->token;
        ast::Kind containerKind = grandparent->parent->kind;
        if (containerKind == ast::Kind::InterfaceDeclaration && heritageKind == ast::Kind::ExtendsKeyword) {
          error(errorLocation,
                diagnostics::
                    An_interface_cannot_extend_a_primitive_type_like_0_It_can_only_extend_other_named_object_types,
                {std::string(name)});
        } else if (ast::isClassLike(grandparent->parent) && heritageKind == ast::Kind::ExtendsKeyword) {
          error(errorLocation,
                diagnostics::A_class_cannot_extend_a_primitive_type_like_0_Classes_can_only_extend_constructable_values,
                {std::string(name)});
        } else if (ast::isClassLike(grandparent->parent) && heritageKind == ast::Kind::ImplementsKeyword) {
          error(errorLocation,
                diagnostics::
                    A_class_cannot_implement_a_primitive_type_like_0_It_can_only_implement_other_named_object_types,
                {std::string(name)});
        }
      } else {
        error(errorLocation, diagnostics::X_0_only_refers_to_a_type_but_is_being_used_as_a_value_here,
              {std::string(name)});
      }
      return true;
    }
    ast::Symbol* symbol =
        resolveSymbol(resolveName(errorLocation, name, ast::SymbolFlags::Type & ~ast::SymbolFlags::Value, nullptr,
                                  false /*isUse*/, false /*excludeGlobals*/));
    if (symbol != nullptr) {
      ast::SymbolFlags allFlags = getSymbolFlags(symbol);
      if (!core::hasFlag(allFlags, ast::SymbolFlags::Value)) {
        if (isExportAssignmentExpressionName(errorLocation)) {
          return true;
        }
        if (isES2015OrLaterConstructorName(name)) {
          error(
              errorLocation,
              diagnostics::
                  X_0_only_refers_to_a_type_but_is_being_used_as_a_value_here_Do_you_need_to_change_your_target_library_Try_changing_the_lib_compiler_option_to_es2015_or_later,
              {std::string(name)});
        } else if (maybeMappedType(errorLocation, symbol)) {
          error(errorLocation,
                diagnostics::X_0_only_refers_to_a_type_but_is_being_used_as_a_value_here_Did_you_mean_to_use_1_in_0,
                {std::string(name), name == "K" ? "P" : "K"});
        } else {
          error(errorLocation, diagnostics::X_0_only_refers_to_a_type_but_is_being_used_as_a_value_here,
                {std::string(name)});
        }
        return true;
      }
    }
  }
  return false;
}

bool Checker::maybeMappedType(ast::Node* node, ast::Symbol* symbol) {
  for (;;) {
    node = node->parent;
    if (node == nullptr || !(ast::isComputedPropertyName(node) || ast::isPropertySignatureDeclaration(node))) {
      break;
    }
  }
  if (node != nullptr && ast::isTypeLiteralNode(node) && node->members().size() == 1) {
    Type* t = getDeclaredTypeOfSymbol(symbol);
    return core::hasFlag(t->flags, TypeFlags::Union) &&
           isTypeAssignableToKindEx(t, TypeFlags::StringOrNumberLiteral, true /*strict*/);
  }
  return false;
}

bool Checker::checkAndReportErrorForUsingValueAsType(ast::Node* errorLocation, std::string_view name,
                                                     ast::SymbolFlags meaning) {
  if (core::hasFlag(meaning, ast::SymbolFlags::Type & ~ast::SymbolFlags::Namespace)) {
    ast::Symbol* symbol =
        resolveSymbol(resolveName(errorLocation, name, ~ast::SymbolFlags::Type & ast::SymbolFlags::Value, nullptr,
                                  false /*isUse*/, false /*excludeGlobals*/));
    if (symbol != nullptr && !core::hasFlag(symbol->flags(), ast::SymbolFlags::Namespace)) {
      error(errorLocation, diagnostics::X_0_refers_to_a_value_but_is_being_used_as_a_type_here_Did_you_mean_typeof_0,
            {std::string(name)});
      return true;
    }
  }
  return false;
}

std::string_view Checker::getSuggestedLibForNonExistentName(std::string_view name) {
  return getSuggestedLibForFeature(name);
}

ast::Symbol* Checker::getSuggestedSymbolForNonexistentSymbol(ast::Node* location, std::string_view outerName,
                                                             ast::SymbolFlags meaning) {
  return resolveNameForSymbolSuggestion(location, outerName, meaning, nullptr, false /*isUse*/,
                                        false /*excludeGlobals*/);
}

ast::Symbol* Checker::getSuggestionForSymbolNameLookup(const ast::SymbolTable* symbols, std::string_view name,
                                                       ast::SymbolFlags meaning) {
  ast::Symbol* symbol = getSymbol(symbols, name, meaning);
  if (symbol != nullptr) {
    return symbol;
  }
  if (symbols == nullptr) {
    return nullptr;
  }
  std::vector<ast::Symbol*> candidates;
  candidates.reserve(symbols->size() + primitiveTypeAliasSuggestions_.size());
  for (size_t i = 0; i < symbols->size(); ++i) {
    candidates.push_back(symbols->symbolAt(i));
  }
  if (core::hasFlag(meaning, ast::SymbolFlags::GlobalLookup)) {
    for (const auto& [builtinName, suggestion] : primitiveTypeAliasSuggestions_) {
      if (symbols->find(builtinName) >= 0) {
        candidates.push_back(suggestion);
      }
    }
  }
  return getSpellingSuggestionForName(name, candidates, meaning);
}

ast::Symbol* Checker::getSpellingSuggestionForName(std::string_view name, std::span<ast::Symbol* const> symbols,
                                                   ast::SymbolFlags meaning) {
  auto getCandidateName = [meaning](ast::Symbol* candidate) -> std::string_view {
    std::string_view candidateName = ast::symbolName(candidate);
    if (candidateName.empty() || candidateName[0] == '"' || candidateName[0] == '\xFE') {
      return {};
    }
    if (core::hasFlag(candidate->flags(), meaning)) {
      return candidateName;
    }
    if (core::hasFlag(candidate->flags(), ast::SymbolFlags::Alias)) {
      // Alias target check will resolve once resolveAlias is ported.
      return {};
    }
    return {};
  };
  return core::getSpellingSuggestion(name, symbols, getCandidateName,
                                     [this](ast::Symbol* a, ast::Symbol* b) { return compareSymbols(a, b); });
}

void Checker::onSuccessfullyResolvedSymbol(ast::Node* errorLocation, ast::Symbol* result, ast::SymbolFlags meaning,
                                           ast::Node* lastLocation,
                                           ast::Node* associatedDeclarationForContainingInitializerOrBindingName,
                                           bool withinDeferredContext) {
  std::string_view name = result->name();
  bool isInExternalModule = lastLocation != nullptr && ast::isSourceFile(lastLocation) &&
                            ast::isExternalOrCommonJSModule(lastLocation->asSourceFile());

  if (errorLocation != nullptr && (core::hasFlag(meaning, ast::SymbolFlags::BlockScopedVariable) ||
                                   (core::hasFlag(meaning, ast::SymbolFlags::Class | ast::SymbolFlags::Enum) &&
                                    (meaning & ast::SymbolFlags::Value) == ast::SymbolFlags::Value))) {
    ast::Symbol* exportOrLocalSymbol = getExportSymbolOfValueSymbolIfExported(result);
    if (core::hasFlag(exportOrLocalSymbol->flags(),
                      ast::SymbolFlags::BlockScopedVariable | ast::SymbolFlags::Class | ast::SymbolFlags::Enum)) {
      checkResolvedBlockScopedVariable(exportOrLocalSymbol, errorLocation);
    }
  }

  if (isInExternalModule && (meaning & ast::SymbolFlags::Value) == ast::SymbolFlags::Value &&
      !core::hasFlag(errorLocation->flags, ast::NodeFlags::JSDoc)) {
    ast::Symbol* merged = getMergedSymbol(result);
    auto decls = merged->declarations();
    if (!decls.empty() && std::ranges::all_of(decls, [](ast::Node* d) {
          return ast::isNamespaceExportDeclaration(d) ||
                 (ast::isSourceFile(d) && d->asSourceFile()->globalExports != nullptr);
        })) {
      errorOrSuggestion(
          compilerOptions_.allowUmdGlobalAccess != core::Tristate::True, errorLocation,
          diagnostics::X_0_refers_to_a_UMD_global_but_the_current_file_is_a_module_Consider_adding_an_import_instead,
          {std::string(name)});
    }
  }

  if (associatedDeclarationForContainingInitializerOrBindingName != nullptr && !withinDeferredContext &&
      (meaning & ast::SymbolFlags::Value) == ast::SymbolFlags::Value) {
    ast::Symbol* candidate = getMergedSymbol(getLateBoundSymbol(result));
    ast::Node* root = ast::getRootDeclaration(associatedDeclarationForContainingInitializerOrBindingName);
    if (candidate == getSymbolOfDeclaration(associatedDeclarationForContainingInitializerOrBindingName)) {
      error(errorLocation, diagnostics::Parameter_0_cannot_reference_itself,
            {scanner::declarationNameToString(associatedDeclarationForContainingInitializerOrBindingName->name())});
    } else if (candidate->valueDeclaration() != nullptr &&
               candidate->valueDeclaration()->pos() >
                   associatedDeclarationForContainingInitializerOrBindingName->pos() &&
               ast::nodeLocals(root->parent) != nullptr &&
               getSymbol(ast::nodeLocals(root->parent), candidate->name(), meaning) == candidate) {
      error(errorLocation, diagnostics::Parameter_0_cannot_reference_identifier_1_declared_after_it,
            {scanner::declarationNameToString(associatedDeclarationForContainingInitializerOrBindingName->name()),
             scanner::declarationNameToString(errorLocation)});
    }
  }

  if (errorLocation != nullptr && core::hasFlag(meaning, ast::SymbolFlags::Value) &&
      core::hasFlag(result->flags(), ast::SymbolFlags::Alias) &&
      !core::hasFlag(result->flags(), ast::SymbolFlags::Value) && !ast::isValidTypeOnlyAliasUseSite(errorLocation)) {
    recordNotPorted("getTypeOnlyAliasDeclarationEx");
  }

  if (compilerOptions_.isolatedModules == core::Tristate::True && result != nullptr && isInExternalModule &&
      (meaning & ast::SymbolFlags::Value) == ast::SymbolFlags::Value) {
    bool isGlobal = getSymbol(globals_, name, meaning) == result;
    ast::Symbol* nonValueSymbol = nullptr;
    if (isGlobal && ast::isSourceFile(lastLocation)) {
      nonValueSymbol = getSymbol(ast::nodeLocals(lastLocation), name, ~ast::SymbolFlags::Value);
    }
    if (nonValueSymbol != nullptr) {
      ast::Node* importDecl = nullptr;
      for (ast::Node* d : nonValueSymbol->declarations()) {
        if (d->kind == ast::Kind::ImportSpecifier || d->kind == ast::Kind::ImportClause ||
            d->kind == ast::Kind::NamespaceImport || d->kind == ast::Kind::ImportEqualsDeclaration) {
          importDecl = d;
          break;
        }
      }
      if (importDecl != nullptr && !ast::isTypeOnlyImportDeclaration(importDecl)) {
        error(
            importDecl,
            diagnostics::
                Import_0_conflicts_with_global_value_used_in_this_file_so_must_be_declared_with_a_type_only_import_when_isolatedModules_is_enabled,
            {std::string(name)});
      }
    }
  }
}

void Checker::checkResolvedBlockScopedVariable(ast::Symbol* result, ast::Node* errorLocation) {
  TSPP_ASSERT(core::hasFlag(result->flags(),
                            ast::SymbolFlags::BlockScopedVariable | ast::SymbolFlags::Class | ast::SymbolFlags::Enum),
              "Expected block-scoped variable, class, or enum");
  if (core::hasFlag(result->flags(), ast::SymbolFlags::Function | ast::SymbolFlags::FunctionScopedVariable |
                                         ast::SymbolFlags::Assignment) &&
      core::hasFlag(result->flags(), ast::SymbolFlags::Class)) {
    return;
  }
  ast::Node* declaration = nullptr;
  for (ast::Node* d : result->declarations()) {
    if (ast::isBlockOrCatchScoped(d) || ast::isClassLike(d) || ast::isEnumDeclaration(d)) {
      declaration = d;
      break;
    }
  }
  TSPP_ASSERT(declaration != nullptr, "checkResolvedBlockScopedVariable could not find block-scoped declaration");
  if (!core::hasFlag(declaration->flags, ast::NodeFlags::Ambient) &&
      !isBlockScopedNameDeclaredBeforeUse(declaration, errorLocation)) {
    ast::DiagnosticPtr diagnostic;
    std::string declarationName = scanner::declarationNameToString(ast::getNameOfDeclaration(declaration));
    if (core::hasFlag(result->flags(), ast::SymbolFlags::BlockScopedVariable)) {
      diagnostic =
          error(errorLocation, diagnostics::Block_scoped_variable_0_used_before_its_declaration, {declarationName});
    } else if (core::hasFlag(result->flags(), ast::SymbolFlags::Class)) {
      diagnostic = error(errorLocation, diagnostics::Class_0_used_before_its_declaration, {declarationName});
    } else if (core::hasFlag(result->flags(), ast::SymbolFlags::RegularEnum)) {
      diagnostic = error(errorLocation, diagnostics::Enum_0_used_before_its_declaration, {declarationName});
    } else {
      TSPP_ASSERT(core::hasFlag(result->flags(), ast::SymbolFlags::ConstEnum), "Expected const enum");
      if (core::getIsolatedModules(compilerOptions_)) {
        diagnostic = error(errorLocation, diagnostics::Enum_0_used_before_its_declaration, {declarationName});
      }
    }
    if (diagnostic != nullptr) {
      diagnostic->addRelatedInfo(
          newDiagnosticForNode(declaration, diagnostics::X_0_is_declared_here, {declarationName}));
    }
  }
}

bool Checker::isBlockScopedNameDeclaredBeforeUse(ast::Node* declaration, ast::Node* usage) {
  ast::SourceFile* declarationFile = ast::getSourceFileOfNode(declaration);
  ast::SourceFile* useFile = ast::getSourceFileOfNode(usage);
  ast::Node* declContainer = ast::getEnclosingBlockScopeContainer(declaration);
  if (declarationFile != useFile) {
    return true;
  }
  if (core::hasFlag(usage->flags, ast::NodeFlags::JSDoc) || isInTypeQuery(usage) || isInAmbientOrTypeNode(usage)) {
    return true;
  }
  if (declaration->pos() <= usage->pos() && !(ast::isPropertyDeclaration(declaration) &&
                                              isThisProperty(usage->parent) && declaration->initializer() == nullptr &&
                                              !(declaration->postfixToken() != nullptr &&
                                                declaration->postfixToken()->kind == ast::Kind::ExclamationToken))) {
    if (declaration->kind == ast::Kind::BindingElement) {
      ast::Node* errorBindingElement =
          ast::findAncestor(usage, [](ast::Node* n) { return n->kind == ast::Kind::BindingElement; });
      if (errorBindingElement != nullptr) {
        return ast::findAncestor(errorBindingElement, [](ast::Node* n) { return ast::isBindingElement(n); }) !=
                   ast::findAncestor(declaration, [](ast::Node* n) { return ast::isBindingElement(n); }) ||
               declaration->pos() < errorBindingElement->pos();
      }
      ast::Node* varDecl =
          ast::findAncestor(declaration, [](ast::Node* n) { return n->kind == ast::Kind::VariableDeclaration; });
      return isBlockScopedNameDeclaredBeforeUse(varDecl, usage);
    }
    if (declaration->kind == ast::Kind::VariableDeclaration) {
      return !isImmediatelyUsedInInitializerOfBlockScopedVariable(declaration, usage, declContainer);
    }
    if (ast::isClassLike(declaration)) {
      ast::Node* container = usage;
      while (container != nullptr && container != declaration) {
        if ((ast::isComputedPropertyName(container) && container->parent->parent == declaration) ||
            (!legacyDecorators_ && ast::isDecorator(container) &&
             (container->parent == declaration ||
              (ast::isMethodDeclaration(container->parent) && container->parent->parent == declaration) ||
              (ast::isAccessor(container->parent) && container->parent->parent == declaration) ||
              (ast::isPropertyDeclaration(container->parent) && container->parent->parent == declaration) ||
              (ast::isParameterDeclaration(container->parent) && container->parent->parent->parent == declaration)))) {
          break;
        }
        container = container->parent;
      }
      if (container == nullptr || container == declaration) {
        return true;
      }
      if (!legacyDecorators_ && ast::isDecorator(container)) {
        ast::Node* n = usage;
        while (n != nullptr && n != container) {
          if (ast::isFunctionLike(n) && ast::getImmediatelyInvokedFunctionExpression(n) == nullptr) {
            break;
          }
          n = n->parent;
        }
        return n != nullptr && n != container;
      }
      return false;
    }
    if (ast::isPropertyDeclaration(declaration)) {
      return !isPropertyImmediatelyReferencedWithinDeclaration(declaration, usage,
                                                               false /*stopAtAnyPropertyDeclaration*/);
    }
    if (ast::isParameterPropertyDeclaration(declaration, declaration->parent)) {
      return !(emitStandardClassFields_ && ast::getContainingClass(declaration) == ast::getContainingClass(usage) &&
               isUsedInFunctionOrInstanceProperty(usage, declaration, declContainer));
    }
    return true;
  }
  if (ast::isExportSpecifier(usage->parent) ||
      (ast::isExportAssignment(usage->parent) && usage->parent->asExportAssignment()->isExportEquals)) {
    return true;
  }
  if (ast::isExportAssignment(usage) && usage->asExportAssignment()->isExportEquals) {
    return true;
  }
  if (isUsedInFunctionOrInstanceProperty(usage, declaration, declContainer)) {
    if (emitStandardClassFields_ && ast::getContainingClass(declaration) != nullptr &&
        (ast::isPropertyDeclaration(declaration) ||
         ast::isParameterPropertyDeclaration(declaration, declaration->parent))) {
      return !isPropertyImmediatelyReferencedWithinDeclaration(declaration, usage,
                                                               true /*stopAtAnyPropertyDeclaration*/);
    }
    return true;
  }
  return false;
}

bool Checker::isUsedInFunctionOrInstanceProperty(ast::Node* usage, ast::Node* declaration, ast::Node* declContainer) {
  return ast::findAncestorOrQuit(usage, [&](ast::Node* current) -> ast::FindAncestorResult {
           if (current == declContainer) {
             return ast::FindAncestorResult::Quit;
           }
           if (ast::isFunctionLike(current)) {
             return ast::toFindAncestorResult(ast::getImmediatelyInvokedFunctionExpression(current) == nullptr);
           }
           if (ast::isClassStaticBlockDeclaration(current)) {
             return ast::toFindAncestorResult(declaration->pos() < usage->pos());
           }
           if (current->parent != nullptr && ast::isPropertyDeclaration(current->parent)) {
             ast::Node* propertyDeclaration = current->parent;
             if (propertyDeclaration->initializer() == current) {
               if (ast::isStatic(current->parent)) {
                 if (ast::isMethodDeclaration(declaration)) {
                   return ast::FindAncestorResult::True;
                 }
                 if (ast::isPropertyDeclaration(declaration) &&
                     ast::getContainingClass(usage) == ast::getContainingClass(declaration)) {
                   recordNotPorted("isPropertyInitializedInStaticBlocks");
                 }
               } else {
                 bool isDeclarationInstanceProperty =
                     ast::isPropertyDeclaration(declaration) && !ast::isStatic(declaration);
                 if (!isDeclarationInstanceProperty ||
                     ast::getContainingClass(usage) != ast::getContainingClass(declaration)) {
                   return ast::FindAncestorResult::True;
                 }
               }
             }
           }
           if (current->parent != nullptr && ast::isDecorator(current->parent)) {
             ast::Decorator* decorator = current->parent->asDecorator();
             if (decorator->expression == current) {
               if (ast::isParameterDeclaration(decorator->parent)) {
                 if (isUsedInFunctionOrInstanceProperty(decorator->parent->parent->parent, declaration,
                                                        declContainer)) {
                   return ast::FindAncestorResult::True;
                 }
                 return ast::FindAncestorResult::Quit;
               }
               if (ast::isMethodDeclaration(decorator->parent)) {
                 if (isUsedInFunctionOrInstanceProperty(decorator->parent->parent, declaration, declContainer)) {
                   return ast::FindAncestorResult::True;
                 }
                 return ast::FindAncestorResult::Quit;
               }
             }
           }
           return ast::FindAncestorResult::False;
         }) != nullptr;
}

ast::Symbol* Checker::getSymbol(const ast::SymbolTable* symbols, std::string_view name, ast::SymbolFlags meaning) {
  if (core::hasFlag(meaning, ast::SymbolFlags::All)) {
    ast::Symbol* symbol = getMergedSymbol(ast::symbolTableGet(symbols, name));
    if (symbol != nullptr) {
      if (core::hasFlag(symbol->flags(), meaning)) {
        return symbol;
      }
      if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
        ast::SymbolFlags targetFlags = getSymbolFlags(symbol);
        if (core::hasFlag(targetFlags, meaning)) {
          return symbol;
        }
      }
    }
  }
  return nullptr;
}

void Checker::checkSourceFile(ast::SourceFile* sourceFile, bool checkUnused) {
  SourceFileLinks* links = sourceFileLinks_.get(sourceFile);
  if (!links->typeChecked) {
    checkGrammarSourceFile(sourceFile);
    if (sourceFile->statements != nullptr) {
      checkSourceElements(sourceFile->statements->nodes);
    }
    checkDeferredNodes(sourceFile);
    if (ast::isExternalOrCommonJSModule(sourceFile)) {
      recordNotPorted("checkExternalModuleExports");
    }
    produceDeferredDiagnostics();
    reportedUnreachableNodes_.clear();
    links->typeChecked = true;
  }
  if (checkUnused && !links->unusedChecked) {
    if (!sourceFile->isDeclarationFile) {
      recordNotPorted("checkUnusedIdentifiers");
    }
    links->unusedChecked = true;
  }
}

void Checker::checkSourceElements(std::span<ast::Node* const> nodes) {
  for (ast::Node* node : nodes) {
    checkSourceElement(node);
  }
}

bool Checker::checkSourceElement(ast::Node* node) {
  if (node != nullptr) {
    ast::Node* saveCurrentNode = currentNode_;
    bool saveWithinUnreachableCode = withinUnreachableCode_;
    currentNode_ = node;
    instantiationCount_ = 0;
    checkSourceElementWorker(node);
    currentNode_ = saveCurrentNode;
    withinUnreachableCode_ = saveWithinUnreachableCode;
  }
  return false;
}

void Checker::checkSourceElementWorker(ast::Node* node) {
  if (!node->eagerJSDoc(nullptr).empty()) {
    recordNotPorted("checkJSDocComments");
  }

  if (!withinUnreachableCode_ && compilerOptions_.allowUnreachableCode != core::Tristate::True) {
    if (checkSourceElementUnreachable(node)) {
      withinUnreachableCode_ = true;
    }
  }

  switch (node->kind) {
    case ast::Kind::TypeParameter:
      recordNotPorted("checkTypeParameter");
      break;
    case ast::Kind::Parameter:
      recordNotPorted("checkParameter");
      break;
    case ast::Kind::PropertyDeclaration:
      recordNotPorted("checkPropertyDeclaration");
      break;
    case ast::Kind::PropertySignature:
      recordNotPorted("checkPropertySignature");
      break;
    case ast::Kind::ConstructorType:
    case ast::Kind::FunctionType:
    case ast::Kind::CallSignature:
    case ast::Kind::ConstructSignature:
    case ast::Kind::IndexSignature:
      recordNotPorted("checkSignatureDeclaration");
      break;
    case ast::Kind::MethodDeclaration:
    case ast::Kind::MethodSignature:
      recordNotPorted("checkMethodDeclaration");
      break;
    case ast::Kind::ClassStaticBlockDeclaration:
      recordNotPorted("checkClassStaticBlockDeclaration");
      break;
    case ast::Kind::Constructor:
      recordNotPorted("checkConstructorDeclaration");
      break;
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
      recordNotPorted("checkAccessorDeclaration");
      break;
    case ast::Kind::TypeReference:
      checkTypeReferenceNode(node);
      break;
    case ast::Kind::TypePredicate:
      recordNotPorted("checkTypePredicate");
      break;
    case ast::Kind::TypeQuery:
      recordNotPorted("checkTypeQuery");
      break;
    case ast::Kind::TypeLiteral:
      recordNotPorted("checkTypeLiteral");
      break;
    case ast::Kind::ArrayType:
      recordNotPorted("checkArrayType");
      break;
    case ast::Kind::TupleType:
      recordNotPorted("checkTupleType");
      break;
    case ast::Kind::UnionType:
    case ast::Kind::IntersectionType:
      checkUnionOrIntersectionType(node);
      break;
    case ast::Kind::ParenthesizedType:
    case ast::Kind::OptionalType:
    case ast::Kind::RestType:
      node->forEachChild([this](ast::Node* child) { return checkSourceElement(child); });
      break;
    case ast::Kind::ThisType:
      recordNotPorted("checkThisType");
      break;
    case ast::Kind::TypeOperator:
      recordNotPorted("checkTypeOperator");
      break;
    case ast::Kind::ConditionalType:
      recordNotPorted("checkConditionalType");
      break;
    case ast::Kind::InferType:
      recordNotPorted("checkInferType");
      break;
    case ast::Kind::TemplateLiteralType:
      recordNotPorted("checkTemplateLiteralType");
      break;
    case ast::Kind::ImportType:
      recordNotPorted("checkImportType");
      break;
    case ast::Kind::NamedTupleMember:
      recordNotPorted("checkNamedTupleMember");
      break;
    case ast::Kind::IndexedAccessType:
      recordNotPorted("checkIndexedAccessType");
      break;
    case ast::Kind::MappedType:
      recordNotPorted("checkMappedType");
      break;
    case ast::Kind::FunctionDeclaration:
      recordNotPorted("checkFunctionDeclaration");
      break;
    case ast::Kind::Block:
    case ast::Kind::ModuleBlock:
      checkBlock(node);
      break;
    case ast::Kind::VariableStatement:
      checkVariableStatement(node);
      break;
    case ast::Kind::ExpressionStatement:
      checkExpressionStatement(node);
      break;
    case ast::Kind::IfStatement:
      recordNotPorted("checkIfStatement");
      break;
    case ast::Kind::DoStatement:
      recordNotPorted("checkDoStatement");
      break;
    case ast::Kind::WhileStatement:
      recordNotPorted("checkWhileStatement");
      break;
    case ast::Kind::ForStatement:
      recordNotPorted("checkForStatement");
      break;
    case ast::Kind::ForInStatement:
      recordNotPorted("checkForInStatement");
      break;
    case ast::Kind::ForOfStatement:
      recordNotPorted("checkForOfStatement");
      break;
    case ast::Kind::ContinueStatement:
    case ast::Kind::BreakStatement:
      recordNotPorted("checkBreakOrContinueStatement");
      break;
    case ast::Kind::ReturnStatement:
      recordNotPorted("checkReturnStatement");
      break;
    case ast::Kind::WithStatement:
      recordNotPorted("checkWithStatement");
      break;
    case ast::Kind::SwitchStatement:
      recordNotPorted("checkSwitchStatement");
      break;
    case ast::Kind::LabeledStatement:
      recordNotPorted("checkLabeledStatement");
      break;
    case ast::Kind::ThrowStatement:
      recordNotPorted("checkThrowStatement");
      break;
    case ast::Kind::TryStatement:
      recordNotPorted("checkTryStatement");
      break;
    case ast::Kind::VariableDeclaration:
      checkVariableDeclaration(node);
      break;
    case ast::Kind::BindingElement:
      recordNotPorted("checkBindingElement");
      break;
    case ast::Kind::ClassDeclaration:
      recordNotPorted("checkClassDeclaration");
      break;
    case ast::Kind::InterfaceDeclaration:
      recordNotPorted("checkInterfaceDeclaration");
      break;
    case ast::Kind::TypeAliasDeclaration:
    case ast::Kind::JSTypeAliasDeclaration:
      recordNotPorted("checkTypeAliasDeclaration");
      break;
    case ast::Kind::EnumDeclaration:
      recordNotPorted("checkEnumDeclaration");
      break;
    case ast::Kind::EnumMember:
      recordNotPorted("checkEnumMember");
      break;
    case ast::Kind::ModuleDeclaration:
      recordNotPorted("checkModuleDeclaration");
      break;
    case ast::Kind::ImportDeclaration:
    case ast::Kind::JSImportDeclaration:
      recordNotPorted("checkImportDeclaration");
      break;
    case ast::Kind::ImportEqualsDeclaration:
      recordNotPorted("checkImportEqualsDeclaration");
      break;
    case ast::Kind::ExportDeclaration:
      recordNotPorted("checkExportDeclaration");
      break;
    case ast::Kind::ExportAssignment:
      recordNotPorted("checkExportAssignment");
      break;
    case ast::Kind::EmptyStatement:
    case ast::Kind::DebuggerStatement:
      checkGrammarStatementInAmbientContext(node);
      break;
    case ast::Kind::MissingDeclaration:
      recordNotPorted("checkMissingDeclaration");
      break;
    case ast::Kind::JSDocNonNullableType:
    case ast::Kind::JSDocNullableType:
    case ast::Kind::JSDocAllType:
    case ast::Kind::JSDocTypeLiteral:
      recordNotPorted("checkJSDocType");
      break;
    default:
      break;
  }
}

bool Checker::checkSourceElementUnreachable(ast::Node* node) {
  if (!ast::isPotentiallyExecutableNode(node)) {
    return false;
  }
  if (reportedUnreachableNodes_.contains(node)) {
    return true;
  }
  if (!isSourceElementUnreachable(node)) {
    return false;
  }
  reportedUnreachableNodes_.insert(node);

  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
  ast::Node* startNode = node;
  ast::Node* endNode = node;

  ast::Node* parent = node->parent;
  if (parent != nullptr && parent->canHaveStatements()) {
    std::span<ast::Node* const> statements = parent->statements();
    auto it = std::ranges::find(statements, node);
    if (it != statements.end()) {
      size_t first = static_cast<size_t>(it - statements.begin());
      size_t last = first;
      for (size_t i = first + 1; i < statements.size(); ++i) {
        ast::Node* nextNode = statements[i];
        if (!ast::isPotentiallyExecutableNode(nextNode) || !isSourceElementUnreachable(nextNode)) {
          break;
        }
        last = i;
        reportedUnreachableNodes_.insert(nextNode);
      }
      startNode = statements[first];
      endNode = statements[last];
    }
  }

  int32_t start = scanner::getTokenPosOfNode(startNode, sourceFile, false /*includeJSDoc*/);
  ast::DiagnosticPtr diagnostic =
      ast::newDiagnostic(sourceFile, core::TextRange(start, endNode->end()), diagnostics::Unreachable_code_detected);
  addErrorOrSuggestion(compilerOptions_.allowUnreachableCode == core::Tristate::False, std::move(diagnostic));
  return true;
}

bool Checker::isSourceElementUnreachable(ast::Node* node) {
  if (core::hasFlag(node->flags, ast::NodeFlags::Unreachable)) {
    switch (node->kind) {
      case ast::Kind::EnumDeclaration:
        return !ast::isEnumConst(node) || core::shouldPreserveConstEnums(compilerOptions_);
      case ast::Kind::ModuleDeclaration:
        return ast::isInstantiatedModule(node, core::shouldPreserveConstEnums(compilerOptions_));
      default:
        return true;
    }
  }
  if (ast::FlowNodeBase* flowData = node->flowNodeData(); flowData != nullptr && flowData->flowNode != nullptr) {
    return !isReachableFlowNode(flowData->flowNode);
  }
  return false;
}

void Checker::checkDeferredNodes(ast::SourceFile* sourceFile) {
  SourceFileLinks* links = sourceFileLinks_.get(sourceFile);
  for (size_t i = 0; i < links->deferredNodes.size(); ++i) {
    ast::Node* node = links->deferredNodes[i];
    if (node->kind == ast::Kind::VoidExpression) {
      checkExpression(node->expression());
    } else {
      recordNotPorted("checkDeferredNode");
    }
  }
  links->deferredNodes.clear();
  links->deferredNodesSet.clear();
}

void Checker::checkNodeDeferred(ast::Node* node) {
  ast::SourceFile* file = ast::getSourceFileOfNode(node);
  SourceFileLinks* links = sourceFileLinks_.get(file);
  if (links->deferredNodesSet.insert(node).second) {
    links->deferredNodes.push_back(node);
  }
}

void Checker::checkBlock(ast::Node* node) {
  if (node->kind == ast::Kind::Block) {
    checkGrammarStatementInAmbientContext(node);
  }
  if (ast::isFunctionOrModuleBlock(node)) {
    bool saveFlowAnalysisDisabled = flowAnalysisDisabled_;
    checkSourceElements(node->statements());
    flowAnalysisDisabled_ = saveFlowAnalysisDisabled;
  } else {
    checkSourceElements(node->statements());
  }
}

void Checker::checkTypeReferenceNode(ast::Node* node) {
  checkGrammarTypeArguments(node, node->typeArgumentList());
  if (ast::isTypeReferenceNode(node) && !core::hasFlag(node->flags, ast::NodeFlags::JSDoc)) {
    ast::TypeReferenceNode* data = node->asTypeReferenceNode();
    if (data->typeArguments != nullptr && data->typeName->end() != data->typeArguments->pos()) {
      ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
      if (scanner::scanTokenAtPosition(sourceFile, data->typeName->end()) == ast::Kind::DotToken) {
        grammarErrorAtPos(node, scanner::skipTrivia(sourceFile->text, data->typeName->end()), 1,
                          diagnostics::JSDoc_types_can_only_be_used_inside_documentation_comments);
      }
    }
  }
  checkSourceElements(node->typeArguments());
  if (!(ast::isConstTypeReference(node) && ast::isAssertionExpression(node->parent))) {
    checkTypeReferenceOrImport(node);
  }
}

void Checker::checkTypeReferenceOrImport(ast::Node* node) {
  Type* t = getTypeFromTypeNode(node);
  if (!isErrorType(t)) {
    if (!node->typeArguments().empty()) {
      recordNotPorted("checkTypeArgumentConstraints");
    }
  }
}

void Checker::checkUnionOrIntersectionType(ast::Node* node) {
  node->forEachChild([this](ast::Node* child) { return checkSourceElement(child); });
  getTypeFromTypeNode(node);
}

}  // namespace tspp::checker

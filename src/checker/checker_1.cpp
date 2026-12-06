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
      membersAndExportsLinks_(arena_),
      moduleSymbolLinks_(arena_),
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
      checkExternalModuleExports(sourceFile);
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
      checkParameter(node);
      break;
    case ast::Kind::PropertyDeclaration:
      checkPropertyDeclaration(node);
      break;
    case ast::Kind::PropertySignature:
      checkPropertySignature(node);
      break;
    case ast::Kind::ConstructorType:
    case ast::Kind::FunctionType:
    case ast::Kind::CallSignature:
    case ast::Kind::ConstructSignature:
    case ast::Kind::IndexSignature:
      checkSignatureDeclaration(node);
      break;
    case ast::Kind::MethodDeclaration:
    case ast::Kind::MethodSignature:
      checkMethodDeclaration(node);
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
      checkTypeLiteral(node);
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
      checkFunctionDeclaration(node);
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
      checkIfStatement(node);
      break;
    case ast::Kind::DoStatement:
      checkDoStatement(node);
      break;
    case ast::Kind::WhileStatement:
      checkWhileStatement(node);
      break;
    case ast::Kind::ForStatement:
      checkForStatement(node);
      break;
    case ast::Kind::ForInStatement:
      recordNotPorted("checkForInStatement");
      break;
    case ast::Kind::ForOfStatement:
      recordNotPorted("checkForOfStatement");
      break;
    case ast::Kind::ContinueStatement:
    case ast::Kind::BreakStatement:
      checkBreakOrContinueStatement(node);
      break;
    case ast::Kind::ReturnStatement:
      checkReturnStatement(node);
      break;
    case ast::Kind::WithStatement:
      checkWithStatement(node);
      break;
    case ast::Kind::SwitchStatement:
      checkSwitchStatement(node);
      break;
    case ast::Kind::LabeledStatement:
      checkLabeledStatement(node);
      break;
    case ast::Kind::ThrowStatement:
      checkThrowStatement(node);
      break;
    case ast::Kind::TryStatement:
      checkTryStatement(node);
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
      checkInterfaceDeclaration(node);
      break;
    case ast::Kind::TypeAliasDeclaration:
    case ast::Kind::JSTypeAliasDeclaration:
      checkTypeAliasDeclaration(node);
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
    ast::Node* saveCurrentNode = currentNode_;
    currentNode_ = node;
    instantiationCount_ = 0;
    switch (node->kind) {
      case ast::Kind::CallExpression:
      case ast::Kind::NewExpression:
        resolveUntypedCall(node);
        break;
      case ast::Kind::FunctionExpression:
      case ast::Kind::ArrowFunction:
      case ast::Kind::MethodDeclaration:
      case ast::Kind::MethodSignature:
        checkFunctionExpressionOrObjectLiteralMethodDeferred(node);
        break;
      case ast::Kind::VoidExpression:
        checkExpression(node->expression());
        break;
      case ast::Kind::ObjectLiteralExpression:
        break;
      default:
        recordNotPorted("checkDeferredNode");
        break;
    }
    currentNode_ = saveCurrentNode;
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

bool Checker::shouldCheckErasableSyntax(ast::Node* node) {
  return core::isTrue(compilerOptions_.erasableSyntaxOnly) && !ast::isInJSFile(node);
}

void Checker::checkParameter(ast::Node* node) {
  checkGrammarModifiers(node);
  checkVariableLikeDeclaration(node);
  ast::Node* fn = ast::getContainingFunction(node);
  std::string_view paramName;
  if (node->name() != nullptr && ast::isIdentifier(node->name())) {
    paramName = node->name()->text();
  }
  if (ast::hasSyntacticModifier(node, ast::ModifierFlags::ParameterPropertyModifier)) {
    if (shouldCheckErasableSyntax(node)) {
      error(node, diagnostics::This_syntax_is_not_allowed_when_erasableSyntaxOnly_is_enabled);
    }
    if (fn == nullptr || !(ast::isConstructorDeclaration(fn) && ast::nodeIsPresent(fn->body()))) {
      error(node, diagnostics::A_parameter_property_is_only_allowed_in_a_constructor_implementation);
    }
    if (fn != nullptr && ast::isConstructorDeclaration(fn) && paramName == "constructor") {
      error(node->name(), diagnostics::X_constructor_cannot_be_used_as_a_parameter_property_name);
    }
  }
  if (node->initializer() == nullptr && isOptionalDeclaration(node) && ast::isBindingPattern(node->name()) &&
      fn != nullptr && fn->body() != nullptr) {
    error(node, diagnostics::A_binding_pattern_parameter_cannot_be_optional_in_an_implementation_signature);
  }
  if (fn != nullptr && (paramName == "this" || paramName == "new")) {
    auto params = fn->parameters();
    if (params.empty() || params[0] != node) {
      error(node, diagnostics::A_0_parameter_must_be_the_first_parameter, {std::string(paramName)});
    }
    if (ast::isConstructorDeclaration(fn) || ast::isConstructSignatureDeclaration(fn) ||
        ast::isConstructorTypeNode(fn)) {
      error(node, diagnostics::A_constructor_cannot_have_a_this_parameter);
    }
    if (ast::isArrowFunction(fn)) {
      error(node, diagnostics::An_arrow_function_cannot_have_a_this_parameter);
    }
    if (ast::isAccessor(fn)) {
      error(node, diagnostics::X_get_and_set_accessors_cannot_declare_this_parameters);
    }
  }
  if (hasDotDotDotToken(node) && !ast::isBindingPattern(node->name())) {
    ast::Symbol* sym = node->declarationData() == nullptr ? nullptr : node->declarationData()->symbol;
    if (sym != nullptr && !isTypeAssignableTo(getReducedType(getTypeOfSymbol(sym)), anyReadonlyArrayType_)) {
      error(node, diagnostics::A_rest_parameter_must_be_of_an_array_type);
    }
  }
}

void Checker::checkPropertyDeclaration(ast::Node* node) {
  if (!checkGrammarModifiers(node) && !checkGrammarProperty(node)) {
    checkGrammarComputedPropertyName(node->name());
  }
  checkVariableLikeDeclaration(node);
  if (ast::hasSyntacticModifier(node, ast::ModifierFlags::Abstract) && ast::isPropertyDeclaration(node)) {
    if (node->initializer() != nullptr) {
      error(node, diagnostics::Property_0_cannot_have_an_initializer_because_it_is_marked_abstract,
            {scanner::declarationNameToString(node->name())});
    }
  }
}

void Checker::checkPropertySignature(ast::Node* node) {
  if (ast::isPrivateIdentifier(node->asPropertySignatureDeclaration()->name())) {
    error(node, diagnostics::Private_identifiers_are_not_allowed_outside_class_bodies);
  }
  checkPropertyDeclaration(node);
}

void Checker::checkSignatureDeclaration(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::IndexSignature:
      checkGrammarIndexSignature(node->asIndexSignatureDeclaration());
      break;
    case ast::Kind::FunctionType:
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::ConstructorType:
    case ast::Kind::CallSignature:
    case ast::Kind::Constructor:
    case ast::Kind::ConstructSignature:
      checkGrammarFunctionLikeDeclaration(node);
      break;
    default:
      break;
  }
  ast::FunctionFlags functionFlags = ast::getFunctionFlags(node);
  if (core::hasFlag(functionFlags, ast::FunctionFlags::Async | ast::FunctionFlags::Generator) &&
      !core::hasFlag(functionFlags, ast::FunctionFlags::Invalid)) {
    recordNotPorted("checkSignatureDeclaration:asyncOrGenerator");
  }
  if (!node->typeParameters().empty()) {
    recordNotPorted("checkTypeParameters");
  }
  checkSourceElements(node->parameters());
  ast::Node* returnTypeNode = node->type();
  if (returnTypeNode != nullptr) {
    checkSourceElement(returnTypeNode);
  }
  if (noImplicitAny_ && returnTypeNode == nullptr) {
    switch (node->kind) {
      case ast::Kind::ConstructSignature:
        error(node,
              diagnostics::Construct_signature_which_lacks_return_type_annotation_implicitly_has_an_any_return_type);
        break;
      case ast::Kind::CallSignature:
        error(node, diagnostics::Call_signature_which_lacks_return_type_annotation_implicitly_has_an_any_return_type);
        break;
      case ast::Kind::IndexSignature:
        error(node, diagnostics::Index_signature_which_lacks_type_annotation_implicitly_has_an_any_type);
        break;
      default:
        break;
    }
  }
}

void Checker::checkMethodDeclaration(ast::Node* node) {
  if (!checkGrammarMethod(node)) {
    checkGrammarComputedPropertyName(node->name());
    if (ast::isMethodDeclaration(node) && node->asMethodDeclaration()->asteriskToken != nullptr &&
        ast::isIdentifier(node->name()) && node->name()->text() == "constructor") {
      error(node->name(), diagnostics::Class_constructor_may_not_be_a_generator);
    }
  }
  checkFunctionOrMethodDeclaration(node);
  if (ast::hasSyntacticModifier(node, ast::ModifierFlags::Abstract) && ast::isMethodDeclaration(node) &&
      node->body() != nullptr) {
    error(node, diagnostics::Method_0_cannot_have_an_implementation_because_it_is_marked_abstract,
          {scanner::declarationNameToString(node->name())});
  }
  if (node->name() != nullptr && ast::isPrivateIdentifier(node->name()) && ast::getContainingClass(node) == nullptr) {
    error(node, diagnostics::Private_identifiers_are_not_allowed_outside_class_bodies);
  }
}

void Checker::checkTypeLiteral(ast::Node* node) {
  checkSourceElements(node->members());
  Type* t = getTypeFromTypeLiteralOrFunctionOrConstructorTypeNode(node);
  checkIndexConstraints(t, t->symbol, false /*isStaticIndex*/);
  checkTypeForDuplicateIndexSignatures(node);
  checkObjectTypeForDuplicateDeclarations(node, false /*checkPrivateNames*/);
}

void Checker::checkObjectTypeForDuplicateDeclarations(ast::Node* node, bool checkPrivateNames) {
  ankerl::unordered_dense::map<std::string_view, int> instanceNames;
  ankerl::unordered_dense::map<std::string_view, int> staticNames;
  ankerl::unordered_dense::map<std::string_view, int> privateNames;
  bool nodeInAmbientContext = core::hasFlag(node->flags, ast::NodeFlags::Ambient);
  auto checkPropertyOrAccessor = [&](ast::Symbol* symbol, int kind, bool isStatic) {
    if (symbol != nullptr && symbol->declarations().size() > 1) {
      auto& names = isStatic ? staticNames : instanceNames;
      int state = names[symbol->name()];
      if (state == 0) {
        names[symbol->name()] = kind;
      } else if (state == 1 || (state == 2 && kind != 2)) {
        reportDuplicateMemberErrors(node, symbol->name(), true, isStatic, diagnostics::Duplicate_identifier_0);
        names[symbol->name()] = 3;
      }
    }
  };
  for (ast::Node* member : node->members()) {
    if (ast::isConstructorDeclaration(member)) {
      for (ast::Node* param : member->parameters()) {
        if (ast::isParameterPropertyDeclaration(param, member) && !ast::isBindingPattern(param->name())) {
          checkPropertyOrAccessor(getSymbolOfDeclaration(param), 1, false /*isStatic*/);
        }
      }
    } else {
      ast::Symbol* symbol = getSymbolOfDeclaration(member);
      bool isStatic = ast::hasStaticModifier(member);
      if (!nodeInAmbientContext && isStatic && symbol != nullptr && symbol->name() == "prototype") {
        error(member->name(),
              diagnostics::Static_property_0_conflicts_with_built_in_property_Function_0_of_constructor_function_1,
              {std::string(symbol->name()), symbolToString(getSymbolOfDeclaration(node))});
      }
      if ((ast::isPropertyDeclaration(member) && !ast::hasAccessorModifier(member)) ||
          ast::isPropertySignatureDeclaration(member)) {
        checkPropertyOrAccessor(symbol, 1, isStatic);
      } else if (ast::isAccessor(member) || (ast::isPropertyDeclaration(member) && ast::hasAccessorModifier(member))) {
        checkPropertyOrAccessor(symbol, 2, isStatic);
      }
      if (checkPrivateNames && symbol != nullptr && member->name() != nullptr &&
          ast::isPrivateIdentifier(member->name())) {
        int& flags = privateNames[symbol->name()];
        if (flags != 3) {
          flags |= ast::isStatic(member) ? 2 : 1;
          if (flags == 3) {
            reportDuplicateMemberErrors(
                node, symbol->name(), false, false,
                diagnostics::Duplicate_identifier_0_Static_and_instance_elements_cannot_share_the_same_private_name);
          }
        }
      }
    }
  }
}

void Checker::reportDuplicateMemberErrors(ast::Node* node, std::string_view name, bool checkStatic, bool isStatic,
                                          const diagnostics::Message& message) {
  for (ast::Node* member : node->members()) {
    if (ast::isConstructorDeclaration(member)) {
      for (ast::Node* param : member->parameters()) {
        if (ast::isParameterPropertyDeclaration(param, member) && !ast::isBindingPattern(param->name())) {
          if (ast::Symbol* symbol = getSymbolOfDeclaration(param); symbol != nullptr && symbol->name() == name) {
            error(param->name(), message, {symbolToString(symbol)});
          }
        }
      }
    } else if (ast::Symbol* symbol = getSymbolOfDeclaration(member);
               symbol != nullptr && symbol->name() == name && (!checkStatic || isStatic == ast::isStatic(member))) {
      error(member->name(), message, {symbolToString(symbol)});
    }
  }
}

void Checker::checkFunctionDeclaration(ast::Node* node) {
  checkFunctionOrMethodDeclaration(node);
  checkGrammarForGenerator(node);
  checkCollisionsForDeclarationName(node, node->name());
}

void Checker::checkFunctionOrMethodDeclaration(ast::Node* node) {
  if (nodeHasDecorators(node)) {
    recordNotPorted("checkDecorators");
  }
  checkSignatureDeclaration(node);
  ast::FunctionFlags functionFlags = ast::getFunctionFlags(node);
  if (node->name() != nullptr && ast::isComputedPropertyName(node->name())) {
    recordNotPorted("checkComputedPropertyName");
  }
  if (hasBindableName(node)) {
    ast::Symbol* symbol = getSymbolOfDeclaration(node);
    ast::Symbol* localSymbol = (node->exportableData() != nullptr && node->exportableData()->localSymbol != nullptr)
                                   ? node->exportableData()->localSymbol
                                   : symbol;
    if (!core::hasFlag(node->flags, ast::NodeFlags::JavaScriptFile) && localSymbol != nullptr) {
      checkFunctionOrConstructorSymbol(localSymbol);
    }
    if (symbol != nullptr && symbol->parent() != nullptr) {
      checkFunctionOrConstructorSymbol(symbol);
    }
  }
  ast::Node* body = node->body();
  checkSourceElement(body);
  checkAllCodePathsInNonVoidFunctionReturnOrThrow(node, getReturnTypeFromAnnotation(node));
  if (node->functionLikeData() != nullptr && node->functionLikeData()->fullSignature != nullptr) {
    recordNotPorted("checkFullSignature");
  }
  if (node->type() == nullptr) {
    if (ast::nodeIsMissing(body) && !isPrivateWithinAmbient(node)) {
      reportImplicitAny(node, anyType_, WideningKind::Normal);
    }
    if (core::hasFlag(functionFlags, ast::FunctionFlags::Generator) && ast::nodeIsPresent(body)) {
      getReturnTypeOfSignature(getSignatureFromDeclaration(node));
    }
  }
}

void Checker::checkFunctionOrConstructorSymbol(ast::Symbol* symbol) {
  if (constructorOrFunctionChecked_.insert(symbol).second) {
    checkFunctionOrConstructorSymbolWorker(symbol);
  }
}

void Checker::checkFunctionOrConstructorSymbolWorker(ast::Symbol* symbol) {
  constexpr ast::ModifierFlags flagsToCheck = ast::ModifierFlags::Export | ast::ModifierFlags::Ambient |
                                              ast::ModifierFlags::Private | ast::ModifierFlags::Protected |
                                              ast::ModifierFlags::Abstract;
  ast::ModifierFlags someNodeFlags = ast::ModifierFlags::None;
  ast::ModifierFlags allNodeFlags = flagsToCheck;
  bool someHaveQuestionToken = false;
  bool allHaveQuestionToken = true;
  bool hasOverloads = false;
  ast::Node* bodyDeclaration = nullptr;
  ast::Node* lastSeenNonAmbientDeclaration = nullptr;
  ast::Node* previousDeclaration = nullptr;
  auto declarations = symbol->declarations();
  bool isConstructor = core::hasFlag(symbol->flags(), ast::SymbolFlags::Constructor);
  bool duplicateFunctionDeclaration = false;
  bool multipleConstructorImplementation = false;
  bool hasNonAmbientClass = false;
  std::vector<ast::Node*> functionDeclarations;

  auto getCanonicalOverload = [](std::span<ast::Node* const> overloads, ast::Node* implementation) -> ast::Node* {
    if (implementation != nullptr && implementation->parent == overloads[0]->parent) {
      return implementation;
    }
    return overloads[0];
  };

  auto checkFlagAgreement = [&]() {
    ast::ModifierFlags diff = someNodeFlags ^ allNodeFlags;
    if (diff == ast::ModifierFlags::None) {
      return;
    }
    ast::ModifierFlags canonicalFlags =
        getEffectiveDeclarationFlags(getCanonicalOverload(declarations, bodyDeclaration), flagsToCheck);
    std::vector<std::pair<ast::SourceFile*, std::vector<ast::Node*>>> groups;
    for (ast::Node* overload : declarations) {
      ast::SourceFile* sf = ast::getSourceFileOfNode(overload);
      auto it = std::ranges::find_if(groups, [&](const auto& g) { return g.first == sf; });
      if (it == groups.end()) {
        groups.push_back({sf, {overload}});
      } else {
        it->second.push_back(overload);
      }
    }
    for (const auto& [sf, overloadsInFile] : groups) {
      (void)sf;
      ast::ModifierFlags canonicalFlagsForFile =
          getEffectiveDeclarationFlags(getCanonicalOverload(overloadsInFile, bodyDeclaration), flagsToCheck);
      for (ast::Node* overload : overloadsInFile) {
        ast::ModifierFlags eff = getEffectiveDeclarationFlags(overload, flagsToCheck);
        ast::ModifierFlags deviation = eff ^ canonicalFlags;
        ast::ModifierFlags deviationInFile = eff ^ canonicalFlagsForFile;
        ast::Node* nameNode = ast::getNameOfDeclaration(overload);
        if (core::hasFlag(deviationInFile, ast::ModifierFlags::Export)) {
          error(nameNode, diagnostics::Overload_signatures_must_all_be_exported_or_non_exported);
        } else if (core::hasFlag(deviationInFile, ast::ModifierFlags::Ambient)) {
          error(nameNode, diagnostics::Overload_signatures_must_all_be_ambient_or_non_ambient);
        } else if (core::hasFlag(deviation, ast::ModifierFlags::Private | ast::ModifierFlags::Protected)) {
          error(nameNode != nullptr ? nameNode : overload,
                diagnostics::Overload_signatures_must_all_be_public_private_or_protected);
        } else if (core::hasFlag(deviation, ast::ModifierFlags::Abstract)) {
          error(nameNode, diagnostics::Overload_signatures_must_all_be_abstract_or_non_abstract);
        }
      }
    }
  };

  auto checkQuestionTokenAgreement = [&]() {
    if (someHaveQuestionToken != allHaveQuestionToken) {
      bool canonicalHasQuestion = isOptionalDeclaration(getCanonicalOverload(declarations, bodyDeclaration));
      for (ast::Node* o : declarations) {
        if (isOptionalDeclaration(o) != canonicalHasQuestion) {
          error(ast::getNameOfDeclaration(o), diagnostics::Overload_signatures_must_all_be_optional_or_required);
        }
      }
    }
  };

  auto reportImplementationExpectedError = [&](ast::Node* node) {
    ast::Node* name = node->name();
    if (name != nullptr && ast::nodeIsMissing(name)) {
      return;
    }
    bool seen = false;
    ast::Node* subsequentNode = nullptr;
    if (node->parent != nullptr) {
      node->parent->forEachChild([&](ast::Node* child) -> bool {
        if (seen) {
          subsequentNode = child;
          return true;
        }
        seen = (child == node);
        return false;
      });
    }
    if (subsequentNode != nullptr && subsequentNode->pos() == node->end() && subsequentNode->kind == node->kind) {
      ast::Node* subsequentName = subsequentNode->name();
      ast::Node* errorNode = subsequentName != nullptr ? subsequentName : subsequentNode;
      if (name != nullptr && subsequentName != nullptr &&
          ((ast::isPrivateIdentifier(name) && ast::isPrivateIdentifier(subsequentName) &&
            name->text() == subsequentName->text()) ||
           (ast::isPropertyNameLiteral(name) && ast::isPropertyNameLiteral(subsequentName) &&
            name->text() == subsequentName->text()))) {
        if ((ast::isMethodDeclaration(node) || ast::isMethodSignatureDeclaration(node)) &&
            ast::isStatic(node) != ast::isStatic(subsequentNode)) {
          error(errorNode, ast::isStatic(node) ? diagnostics::Function_overload_must_be_static
                                               : diagnostics::Function_overload_must_not_be_static);
        }
        return;
      }
      if (ast::nodeIsPresent(subsequentNode->body()) &&
          !ast::hasSyntacticModifier(node, ast::ModifierFlags::Abstract)) {
        error(errorNode, diagnostics::Function_implementation_name_must_be_0, {scanner::declarationNameToString(name)});
        return;
      }
    }
    ast::Node* errorNode = name != nullptr ? name : node;
    if (isConstructor) {
      error(errorNode, diagnostics::Constructor_implementation_is_missing);
    } else if (ast::hasSyntacticModifier(node, ast::ModifierFlags::Abstract)) {
      error(errorNode, diagnostics::All_declarations_of_an_abstract_method_must_be_consecutive);
    } else {
      error(errorNode, diagnostics::Function_implementation_is_missing_or_not_immediately_following_the_declaration);
    }
  };

  for (ast::Node* node : declarations) {
    bool inAmbientContext = core::hasFlag(node->flags, ast::NodeFlags::Ambient);
    bool inAmbientContextOrInterface =
        inAmbientContext || (node->parent != nullptr &&
                             (ast::isInterfaceDeclaration(node->parent) || ast::isTypeLiteralNode(node->parent)));
    if (inAmbientContextOrInterface) {
      previousDeclaration = nullptr;
    }
    if (ast::isClassLike(node) && !inAmbientContext) {
      hasNonAmbientClass = true;
    }
    if (ast::isFunctionDeclaration(node) || ast::isMethodDeclaration(node) || ast::isMethodSignatureDeclaration(node) ||
        ast::isConstructorDeclaration(node)) {
      functionDeclarations.push_back(node);
      ast::ModifierFlags curFlags = getEffectiveDeclarationFlags(node, flagsToCheck);
      someNodeFlags |= curFlags;
      allNodeFlags &= curFlags;
      someHaveQuestionToken = someHaveQuestionToken || isOptionalDeclaration(node);
      allHaveQuestionToken = allHaveQuestionToken && isOptionalDeclaration(node);
      bool bodyIsPresent = ast::nodeIsPresent(node->body());
      if (bodyIsPresent && bodyDeclaration != nullptr) {
        if (isConstructor) {
          multipleConstructorImplementation = true;
        } else {
          duplicateFunctionDeclaration = true;
        }
      } else if (previousDeclaration != nullptr && previousDeclaration->parent == node->parent &&
                 previousDeclaration->end() != node->pos() &&
                 !core::hasFlag(previousDeclaration->flags, ast::NodeFlags::Reparsed)) {
        reportImplementationExpectedError(previousDeclaration);
      }
      if (bodyIsPresent) {
        if (bodyDeclaration == nullptr) {
          bodyDeclaration = node;
        }
      } else {
        hasOverloads = true;
      }
      previousDeclaration = node;
      if (!inAmbientContextOrInterface) {
        lastSeenNonAmbientDeclaration = node;
      }
    }
  }
  if (multipleConstructorImplementation) {
    for (ast::Node* declaration : functionDeclarations) {
      error(declaration, diagnostics::Multiple_constructor_implementations_are_not_allowed);
    }
  }
  if (duplicateFunctionDeclaration) {
    for (ast::Node* declaration : functionDeclarations) {
      ast::Node* errNode = ast::getNameOfDeclaration(declaration);
      error(errNode != nullptr ? errNode : declaration, diagnostics::Duplicate_function_implementation);
    }
  }
  if (hasNonAmbientClass && !isConstructor && core::hasFlag(symbol->flags(), ast::SymbolFlags::Function) &&
      !declarations.empty()) {
    std::vector<ast::DiagnosticPtr> related;
    for (ast::Node* declaration : declarations) {
      if (ast::isClassDeclaration(declaration)) {
        related.push_back(
            newDiagnosticForNode(declaration, diagnostics::Consider_adding_a_declare_modifier_to_this_class));
      }
    }
    for (ast::Node* declaration : declarations) {
      const diagnostics::Message* msg = nullptr;
      if (declaration->kind == ast::Kind::ClassDeclaration) {
        msg = &diagnostics::Class_declaration_cannot_implement_overload_list_for_0;
      } else if (declaration->kind == ast::Kind::FunctionDeclaration) {
        msg = &diagnostics::Function_with_bodies_can_only_merge_with_classes_that_are_ambient;
      }
      if (msg != nullptr) {
        ast::Node* errNode = ast::getNameOfDeclaration(declaration);
        ast::DiagnosticPtr diag =
            error(errNode != nullptr ? errNode : declaration, *msg, {std::string(symbol->name())});
        for (const auto& r : related) {
          diag->addRelatedInfo(r);
        }
      }
    }
  }
  if (lastSeenNonAmbientDeclaration != nullptr && lastSeenNonAmbientDeclaration->body() == nullptr &&
      !ast::hasSyntacticModifier(lastSeenNonAmbientDeclaration, ast::ModifierFlags::Abstract) &&
      !isOptionalDeclaration(lastSeenNonAmbientDeclaration)) {
    reportImplementationExpectedError(lastSeenNonAmbientDeclaration);
  }
  if (hasOverloads) {
    checkFlagAgreement();
    checkQuestionTokenAgreement();
    if (bodyDeclaration != nullptr) {
      auto signatures = getSignaturesOfSymbol(symbol);
      Signature* bodySignature = getSignatureFromDeclaration(bodyDeclaration);
      for (Signature* signature : signatures) {
        if (!isImplementationCompatibleWithOverload(bodySignature, signature)) {
          ast::DiagnosticPtr diag =
              error(signature->declaration,
                    diagnostics::This_overload_signature_is_not_compatible_with_its_implementation_signature);
          diag->addRelatedInfo(
              newDiagnosticForNode(bodyDeclaration, diagnostics::The_implementation_signature_is_declared_here));
          break;
        }
      }
    }
  }
}

ast::ModifierFlags Checker::getEffectiveDeclarationFlags(ast::Node* n, ast::ModifierFlags flagsToCheck) {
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
}

bool Checker::isImplementationCompatibleWithOverload(Signature* implementation, Signature* overload) {
  Signature* erasedSource = getErasedSignature(implementation);
  Signature* erasedTarget = getErasedSignature(overload);
  Type* sourceReturnType = getReturnTypeOfSignature(erasedSource);
  Type* targetReturnType = getReturnTypeOfSignature(erasedTarget);
  if (targetReturnType == voidType_ || isTypeRelatedTo(targetReturnType, sourceReturnType, &assignableRelation_) ||
      isTypeRelatedTo(sourceReturnType, targetReturnType, &assignableRelation_)) {
    return isSignatureAssignableTo(erasedSource, erasedTarget, true /*ignoreReturnTypes*/);
  }
  return false;
}

void Checker::checkAllCodePathsInNonVoidFunctionReturnOrThrow(ast::Node* fn, Type* returnType) {
  ast::FunctionFlags functionFlags = ast::getFunctionFlags(fn);
  Type* t = returnType != nullptr ? unwrapReturnType(returnType, functionFlags) : nullptr;
  if (t != nullptr &&
      (maybeTypeOfKind(t, TypeFlags::Void) || core::hasFlag(t->flags, TypeFlags::Any | TypeFlags::Undefined))) {
    return;
  }
  if (ast::isMethodSignatureDeclaration(fn) || ast::nodeIsMissing(fn->body()) || !ast::isBlock(fn->body()) ||
      !functionHasImplicitReturn(fn)) {
    return;
  }
  bool hasExplicitReturn = core::hasFlag(fn->flags, ast::NodeFlags::HasExplicitReturn);
  ast::Node* errorNode = fn->type();
  if (errorNode == nullptr && fn->functionLikeData() != nullptr && fn->functionLikeData()->fullSignature != nullptr) {
    errorNode = fn->functionLikeData()->fullSignature;
  }
  if (errorNode == nullptr) {
    errorNode = fn;
  }
  if (t != nullptr && core::hasFlag(t->flags, TypeFlags::Never)) {
    error(errorNode, diagnostics::A_function_returning_never_cannot_have_a_reachable_end_point);
  } else if (t != nullptr && !hasExplicitReturn) {
    error(errorNode, diagnostics::A_function_whose_declared_type_is_neither_undefined_void_nor_any_must_return_a_value);
  } else if (t != nullptr && strictNullChecks_ && !isTypeAssignableTo(undefinedType_, t)) {
    error(errorNode, diagnostics::Function_lacks_ending_return_statement_and_return_type_does_not_include_undefined);
  } else if (core::isTrue(compilerOptions_.noImplicitReturns)) {
    if (t == nullptr) {
      if (!hasExplicitReturn) {
        return;
      }
      Type* inferredReturnType = getReturnTypeOfSignature(getSignatureFromDeclaration(fn));
      if (isUnwrappedReturnTypeUndefinedVoidOrAny(fn, inferredReturnType)) {
        return;
      }
    }
    error(errorNode, diagnostics::Not_all_code_paths_return_a_value);
  }
}

bool Checker::isUnwrappedReturnTypeUndefinedVoidOrAny(ast::Node* fn, Type* returnType) {
  Type* t = unwrapReturnType(returnType, ast::getFunctionFlags(fn));
  return t != nullptr &&
         (maybeTypeOfKind(t, TypeFlags::Void) || core::hasFlag(t->flags, TypeFlags::Any | TypeFlags::Undefined));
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

void Checker::checkIfStatement(ast::Node* node) {
  checkGrammarStatementInAmbientContext(node);
  Type* t = checkTruthinessExpression(node->expression(), CheckMode::Normal);
  ast::IfStatement* data = node->asIfStatement();
  checkTestingKnownTruthyCallableOrAwaitableOrEnumMemberType(node->expression(), t, data->thenStatement);
  checkSourceElement(data->thenStatement);
  if (ast::isEmptyStatement(data->thenStatement)) {
    error(data->thenStatement, diagnostics::The_body_of_an_if_statement_cannot_be_the_empty_statement);
  }
  checkSourceElement(data->elseStatement);
}

void Checker::checkTestingKnownTruthyCallableOrAwaitableOrEnumMemberType(ast::Node* condExpr, Type* condType,
                                                                         ast::Node* body) {
  if (!strictNullChecks_) {
    return;
  }
  auto getSimpleSymbolAtLocation = [&](ast::Node* n) -> ast::Symbol* {
    if (n == nullptr) {
      return nullptr;
    }
    if (ast::isIdentifier(n)) {
      if (n->parent != nullptr && ast::isPropertyAccessExpression(n->parent) && n->parent->name() == n) {
        if (ast::Symbol* cached = symbolNodeLinks_.get(n->parent)->resolvedSymbol; cached != nullptr) {
          return cached;
        }
        Type* lhsType = getTypeOfExpression(n->parent->expression());
        return getPropertyOfType(lhsType, n->text());
      }
      ast::Symbol* sym = getResolvedSymbolOrNil(n);
      if (sym == nullptr) {
        sym = resolveName(n, n->text(), ast::SymbolFlags::Value | ast::SymbolFlags::ExportValue, nullptr, false, false);
      }
      return sym == unknownSymbol_ ? nullptr : sym;
    }
    return nullptr;
  };

  auto isSymbolUsedInBinaryChain = [&](ast::Node* node, ast::Symbol* testedSymbol) -> bool {
    std::function<bool(ast::Node*)> visit = [&](ast::Node* child) -> bool {
      if (ast::isIdentifier(child)) {
        ast::Symbol* sym = getSimpleSymbolAtLocation(child);
        if (sym != nullptr && sym == testedSymbol) {
          return true;
        }
      }
      return child->forEachChild(visit);
    };
    while (node != nullptr && ast::isBinaryExpression(node) &&
           node->asBinaryExpression()->operatorToken->kind == ast::Kind::AmpersandAmpersandToken) {
      if (node->asBinaryExpression()->right->forEachChild(visit)) {
        return true;
      }
      node = node->parent;
    }
    return false;
  };

  auto isSymbolUsedInBody = [&](ast::Node* expr, ast::Node* bodyNode, ast::Node* testedNode,
                                ast::Symbol* testedSymbol) -> bool {
    std::function<bool(ast::Node*)> visit = [&](ast::Node* childNode) -> bool {
      if (ast::isIdentifier(childNode)) {
        ast::Symbol* childSym = getSimpleSymbolAtLocation(childNode);
        if (childSym != nullptr && childSym == testedSymbol) {
          if (ast::isIdentifier(expr) || (ast::isIdentifier(testedNode) && testedNode->parent != nullptr &&
                                          ast::isBinaryExpression(testedNode->parent))) {
            return true;
          }
          ast::Node* testedExpr = testedNode->parent;
          ast::Node* childExpr = childNode->parent;
          while (testedExpr != nullptr && childExpr != nullptr) {
            if ((ast::isIdentifier(testedExpr) && ast::isIdentifier(childExpr)) ||
                (testedExpr->kind == ast::Kind::ThisKeyword && childExpr->kind == ast::Kind::ThisKeyword)) {
              return getSimpleSymbolAtLocation(testedExpr) == getSimpleSymbolAtLocation(childExpr);
            }
            if (ast::isPropertyAccessExpression(testedExpr) && ast::isPropertyAccessExpression(childExpr)) {
              if (getSimpleSymbolAtLocation(testedExpr->name()) != getSimpleSymbolAtLocation(childExpr->name())) {
                return false;
              }
              childExpr = childExpr->expression();
              testedExpr = testedExpr->expression();
            } else if (ast::isCallExpression(testedExpr) && ast::isCallExpression(childExpr)) {
              childExpr = childExpr->expression();
              testedExpr = testedExpr->expression();
            } else {
              return false;
            }
          }
        }
      }
      return childNode->forEachChild(visit);
    };
    return bodyNode->forEachChild(visit);
  };

  std::function<void(ast::Node*, Type*)> checkOne = [&](ast::Node* expr, Type* cType) {
    ast::Node* location = expr;
    if (ast::isLogicalOrCoalescingBinaryExpression(expr)) {
      location = ast::skipParentheses(expr->asBinaryExpression()->right);
    }
    if (ast::isModuleExportsAccessExpression(location)) {
      return;
    }
    if (ast::isLogicalOrCoalescingBinaryExpression(location)) {
      ast::Node* cur = ast::skipParentheses(location);
      checkOne(cur, cType);
      while (ast::isBinaryExpression(cur) &&
             (cur->asBinaryExpression()->operatorToken->kind == ast::Kind::BarBarToken ||
              cur->asBinaryExpression()->operatorToken->kind == ast::Kind::QuestionQuestionToken)) {
        cur = ast::skipParentheses(cur->asBinaryExpression()->left);
        checkOne(cur, cType);
      }
      return;
    }
    Type* t = location != expr ? checkExpression(location) : cType;
    if (core::hasFlag(t->flags, TypeFlags::EnumLiteral) && ast::isPropertyAccessExpression(location)) {
      recordNotPorted("checkTestingKnownTruthyType:enum");
      return;
    }
    bool isPropExprCast = ast::isPropertyAccessExpression(location) && isTypeAssertion(location->expression());
    if (!hasTypeFacts(t, TypeFacts::Truthy) || isPropExprCast) {
      return;
    }
    auto callSignatures = getSignaturesOfType(t, SignatureKind::Call);
    if (callSignatures.empty()) {
      return;
    }
    ast::Node* testedNode = nullptr;
    if (ast::isIdentifier(location)) {
      testedNode = location;
    } else if (ast::isPropertyAccessExpression(location)) {
      testedNode = location->name();
    }
    ast::Symbol* testedSymbol = getSimpleSymbolAtLocation(testedNode);
    if (testedSymbol == nullptr) {
      return;
    }
    bool isUsed = (expr->parent != nullptr && ast::isBinaryExpression(expr->parent) &&
                   isSymbolUsedInBinaryChain(expr->parent, testedSymbol)) ||
                  (body != nullptr && isSymbolUsedInBody(expr, body, testedNode, testedSymbol));
    if (!isUsed) {
      error(
          location,
          diagnostics::
              This_condition_will_always_return_true_since_this_function_is_always_defined_Did_you_mean_to_call_it_instead);
    }
  };

  condExpr = ast::skipParentheses(condExpr);
  checkOne(condExpr, condType);
  while (ast::isBinaryExpression(condExpr) &&
         (condExpr->asBinaryExpression()->operatorToken->kind == ast::Kind::BarBarToken ||
          condExpr->asBinaryExpression()->operatorToken->kind == ast::Kind::QuestionQuestionToken)) {
    condExpr = ast::skipParentheses(condExpr->asBinaryExpression()->left);
    checkOne(condExpr, condType);
  }
}

void Checker::checkDoStatement(ast::Node* node) {
  checkGrammarStatementInAmbientContext(node);
  checkSourceElement(node->statement());
  checkTruthinessExpression(node->expression(), CheckMode::Normal);
}

void Checker::checkWhileStatement(ast::Node* node) {
  checkGrammarStatementInAmbientContext(node);
  checkTruthinessExpression(node->expression(), CheckMode::Normal);
  checkSourceElement(node->statement());
}

void Checker::checkForStatement(ast::Node* node) {
  if (!checkGrammarStatementInAmbientContext(node)) {
    if (ast::Node* init = node->initializer(); init != nullptr && init->kind == ast::Kind::VariableDeclarationList) {
      checkGrammarVariableDeclarationList(init->asVariableDeclarationList());
    }
  }
  ast::ForStatement* data = node->asForStatement();
  if (data->initializer != nullptr) {
    if (ast::isVariableDeclarationList(data->initializer)) {
      checkVariableDeclarationList(data->initializer);
    } else {
      checkExpression(data->initializer);
    }
  }
  if (data->condition != nullptr) {
    checkTruthinessExpression(data->condition, CheckMode::Normal);
  }
  if (data->incrementor != nullptr) {
    checkExpression(data->incrementor);
  }
  checkSourceElement(data->statement);
}

void Checker::checkBreakOrContinueStatement(ast::Node* node) {
  if (!checkGrammarStatementInAmbientContext(node)) {
    checkGrammarBreakOrContinueStatement(node);
  }
}

void Checker::checkReturnStatement(ast::Node* node) {
  ast::Node* exprNode = node->expression();
  Type* exprType = exprNode != nullptr ? checkExpressionCached(exprNode) : undefinedType_;
  if (checkGrammarStatementInAmbientContext(node)) {
    return;
  }
  ast::Node* container = getContainingFunctionOrClassStaticBlock(node);
  if (container != nullptr && ast::isClassStaticBlockDeclaration(container)) {
    grammarErrorOnFirstToken(node, diagnostics::A_return_statement_cannot_be_used_inside_a_class_static_block);
    return;
  }
  if (container == nullptr) {
    grammarErrorOnFirstToken(node, diagnostics::A_return_statement_can_only_be_used_within_a_function_body);
    return;
  }
  Signature* signature = getSignatureFromDeclaration(container);
  Type* returnType = getReturnTypeOfSignature(signature);
  ast::FunctionFlags functionFlags = ast::getFunctionFlags(container);
  if (strictNullChecks_ || exprNode != nullptr || core::hasFlag(returnType->flags, TypeFlags::Never)) {
    if (ast::isSetAccessorDeclaration(container)) {
      if (exprNode != nullptr) {
        error(node, diagnostics::Setters_cannot_return_a_value);
      }
    } else if (ast::isConstructorDeclaration(container)) {
      if (exprNode != nullptr &&
          !checkTypeAssignableToAndOptionallyElaborate(exprType, returnType, node, exprNode, nullptr, nullptr)) {
        error(node,
              diagnostics::Return_type_of_constructor_signature_must_be_assignable_to_the_instance_type_of_the_class);
      }
    } else if (getReturnTypeFromAnnotation(container) != nullptr) {
      Type* unwrappedReturnType = unwrapReturnType(returnType, functionFlags);
      if (unwrappedReturnType == nullptr) {
        unwrappedReturnType = returnType;
      }
      checkReturnExpression(container, unwrappedReturnType, node, node->expression(), exprType, false);
    }
  } else if (!ast::isConstructorDeclaration(container) && core::isTrue(compilerOptions_.noImplicitReturns) &&
             !isUnwrappedReturnTypeUndefinedVoidOrAny(container, returnType)) {
    error(node, diagnostics::Not_all_code_paths_return_a_value);
  }
}

void Checker::checkReturnExpression(ast::Node* container, Type* unwrappedReturnType, ast::Node* node, ast::Node* expr,
                                    Type* exprType, bool inConditionalExpression) {
  Type* unwrappedExprType = exprType;
  ast::FunctionFlags functionFlags = ast::getFunctionFlags(container);
  if (expr != nullptr) {
    ast::Node* unwrappedExpr = ast::skipParentheses(expr);
    if (ast::isConditionalExpression(unwrappedExpr)) {
      ast::Node* whenTrue = unwrappedExpr->asConditionalExpression()->whenTrue;
      ast::Node* whenFalse = unwrappedExpr->asConditionalExpression()->whenFalse;
      checkReturnExpression(container, unwrappedReturnType, node, whenTrue, checkExpression(whenTrue),
                            true /*inConditionalExpression*/);
      checkReturnExpression(container, unwrappedReturnType, node, whenFalse, checkExpression(whenFalse),
                            true /*inConditionalExpression*/);
      return;
    }
  }
  bool inReturnStatement = node->kind == ast::Kind::ReturnStatement;
  if (core::hasFlag(functionFlags, ast::FunctionFlags::Async)) {
    recordNotPorted("checkReturnExpression:async");
  }
  ast::Node* effectiveExpr = expr != nullptr ? getEffectiveCheckNode(expr) : nullptr;
  ast::Node* errorNode = (inReturnStatement && !inConditionalExpression) ? node : effectiveExpr;
  checkTypeAssignableToAndOptionallyElaborate(unwrappedExprType, unwrappedReturnType, errorNode, effectiveExpr, nullptr,
                                              nullptr);
}

void Checker::checkWithStatement(ast::Node* node) {
  if (!checkGrammarStatementInAmbientContext(node)) {
    if (core::hasFlag(node->flags, ast::NodeFlags::AwaitContext)) {
      grammarErrorOnFirstToken(node, diagnostics::X_with_statements_are_not_allowed_in_an_async_function_block);
    }
  }
  checkExpression(node->expression());
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
  if (!hasParseDiagnostics(sourceFile)) {
    int32_t start = scanner::skipTrivia(sourceFile->text, node->pos());
    int32_t end = node->statement()->pos();
    grammarErrorAtPos(sourceFile, start, end - start,
                      diagnostics::The_with_statement_is_not_supported_All_symbols_in_a_with_block_will_have_type_any);
  }
}

void Checker::checkSwitchStatement(ast::Node* node) {
  checkGrammarStatementInAmbientContext(node);
  ast::Node* firstDefaultClause = nullptr;
  bool hasDuplicateDefaultClause = false;
  Type* expressionType = checkExpression(node->expression());
  ast::Node* caseBlock = node->asSwitchStatement()->caseBlock;
  if (caseBlock->asCaseBlock()->clauses != nullptr) {
    for (ast::Node* clause : caseBlock->asCaseBlock()->clauses->nodes) {
      if (ast::isDefaultClause(clause) && !hasDuplicateDefaultClause) {
        if (firstDefaultClause == nullptr) {
          firstDefaultClause = clause;
        } else {
          grammarErrorOnNode(clause, diagnostics::A_default_clause_cannot_appear_more_than_once_in_a_switch_statement);
          hasDuplicateDefaultClause = true;
        }
      }
      if (ast::isCaseClause(clause)) {
        Type* caseType = checkExpression(clause->expression());
        if (!isTypeEqualityComparableTo(expressionType, caseType)) {
          checkTypeComparableTo(caseType, expressionType, clause->expression(), nullptr);
        }
      }
      checkSourceElements(clause->statements());
      if (core::isTrue(compilerOptions_.noFallthroughCasesInSwitch)) {
        ast::FlowNode* flowNode = ast::isCaseClause(clause) ? clause->asCaseClause()->fallthroughFlowNode
                                                            : clause->asDefaultClause()->fallthroughFlowNode;
        if (flowNode != nullptr && isReachableFlowNode(flowNode)) {
          error(clause, diagnostics::Fallthrough_case_in_switch);
        }
      }
    }
  }
}

void Checker::checkLabeledStatement(ast::Node* node) {
  ast::LabeledStatement* labeledStatement = node->asLabeledStatement();
  ast::Node* labelNode = labeledStatement->label;
  std::string_view labelText = labelNode->text();
  if (!checkGrammarStatementInAmbientContext(node)) {
    for (ast::Node* current = node->parent; current != nullptr && !ast::isFunctionLike(current);
         current = current->parent) {
      if (ast::isLabeledStatement(current) && current->label()->text() == labelText) {
        grammarErrorOnNode(labelNode, diagnostics::Duplicate_label_0, {std::string(labelText)});
        break;
      }
    }
  }
  if (core::hasFlag(labelNode->flags, ast::NodeFlags::Unreachable) &&
      compilerOptions_.allowUnusedLabels != core::Tristate::True) {
    errorOrSuggestion(compilerOptions_.allowUnusedLabels == core::Tristate::False, labelNode,
                      diagnostics::Unused_label);
  }
  checkSourceElement(labeledStatement->statement);
}

void Checker::checkThrowStatement(ast::Node* node) {
  ast::Node* throwExpr = node->expression();
  if (!checkGrammarStatementInAmbientContext(node)) {
    if (throwExpr != nullptr && ast::isIdentifier(throwExpr) && throwExpr->text().empty()) {
      grammarErrorAtPos(node, throwExpr->pos(), 0, diagnostics::Line_break_not_permitted_here);
    }
  }
  if (throwExpr != nullptr) {
    checkExpression(throwExpr);
  }
}

void Checker::checkTryStatement(ast::Node* node) {
  checkGrammarStatementInAmbientContext(node);
  ast::TryStatement* data = node->asTryStatement();
  checkBlock(data->tryBlock);
  if (data->catchClause != nullptr) {
    checkCatchClause(data->catchClause);
  }
  if (data->finallyBlock != nullptr) {
    checkBlock(data->finallyBlock);
  }
}

void Checker::checkCatchClause(ast::Node* node) {
  ast::Node* declaration = node->asCatchClause()->variableDeclaration;
  if (declaration != nullptr) {
    checkVariableLikeDeclaration(declaration);
    ast::Node* typeNode = declaration->type();
    if (typeNode != nullptr) {
      Type* t = getTypeFromTypeNode(typeNode);
      if (t != nullptr && !core::hasFlag(t->flags, TypeFlags::AnyOrUnknown)) {
        grammarErrorOnFirstToken(
            typeNode, diagnostics::Catch_clause_variable_type_annotation_must_be_any_or_unknown_if_specified);
      }
    } else if (declaration->initializer() != nullptr) {
      grammarErrorOnFirstToken(declaration->initializer(),
                               diagnostics::Catch_clause_variable_cannot_have_an_initializer);
    } else {
      ast::SymbolTable* blockLocals = node->asCatchClause()->block->localsContainerData() != nullptr
                                          ? node->asCatchClause()->block->localsContainerData()->locals
                                          : nullptr;
      ast::SymbolTable* catchLocals =
          node->localsContainerData() != nullptr ? node->localsContainerData()->locals : nullptr;
      if (blockLocals != nullptr && catchLocals != nullptr) {
        for (size_t i = 0; i < catchLocals->size(); ++i) {
          std::string_view caughtName = catchLocals->keyAt(i);
          ast::Symbol* blockLocal = blockLocals->get(caughtName);
          if (blockLocal != nullptr && blockLocal->valueDeclaration() != nullptr &&
              core::hasFlag(blockLocal->flags(), ast::SymbolFlags::BlockScopedVariable)) {
            grammarErrorOnNode(blockLocal->valueDeclaration(),
                               diagnostics::Cannot_redeclare_identifier_0_in_catch_clause, {std::string(caughtName)});
          }
        }
      }
    }
  }
  checkBlock(node->asCatchClause()->block);
}

void Checker::checkTypeParameterListsIdentical(ast::Symbol* symbol) {
  if (symbol->declarations().size() == 1) {
    return;
  }
  DeclaredTypeLinks* links = declaredTypeLinks_.get(symbol);
  if (!links->typeParametersChecked) {
    links->typeParametersChecked = true;
    size_t classOrIntfCount = 0;
    for (ast::Node* d : symbol->declarations()) {
      if (ast::isClassDeclaration(d) || ast::isInterfaceDeclaration(d)) {
        classOrIntfCount++;
      }
    }
    if (classOrIntfCount <= 1) {
      return;
    }
    Type* t = getDeclaredTypeOfSymbol(symbol);
    if (!t->asInterfaceType()->localTypeParameters().empty()) {
      recordNotPorted("areTypeParametersIdentical");
    }
  }
}

void Checker::checkIndexConstraints(Type* t, ast::Symbol* symbol, bool isStaticIndex) {
  auto indexInfos = getIndexInfosOfType(t);
  if (indexInfos.empty()) {
    return;
  }
  for (ast::Symbol* prop : getPropertiesOfObjectType(t)) {
    if (!(isStaticIndex && core::hasFlag(prop->flags(), ast::SymbolFlags::Prototype))) {
      checkIndexConstraintForProperty(
          t, prop,
          getLiteralTypeFromProperty(prop, TypeFlags::StringOrNumberLiteralOrUnique, true /*includeNonPublic*/),
          getNonMissingTypeOfSymbol(prop));
    }
  }
  ast::Node* typeDeclaration = symbol == nullptr ? nullptr : symbol->valueDeclaration();
  if (typeDeclaration != nullptr && ast::isClassLike(typeDeclaration)) {
    for (ast::Node* member : typeDeclaration->members()) {
      if (ast::isStatic(member) == isStaticIndex && !hasBindableName(member)) {
        ast::Symbol* memberSym = getSymbolOfDeclaration(member);
        checkIndexConstraintForProperty(t, memberSym, getTypeOfExpression(member->name()->expression()),
                                        getNonMissingTypeOfSymbol(memberSym));
      }
    }
  }
  if (indexInfos.size() > 1) {
    for (IndexInfo* info : indexInfos) {
      checkIndexConstraintForIndexSignature(t, info);
    }
  }
}

void Checker::checkIndexConstraintForProperty(Type* t, ast::Symbol* prop, Type* propNameType, Type* propType) {
  ast::Node* declaration = prop->valueDeclaration();
  ast::Node* name = ast::getNameOfDeclaration(declaration);
  if (name != nullptr && ast::isPrivateIdentifier(name)) {
    return;
  }
  auto indexInfos = getApplicableIndexInfos(t, propNameType);
  if (indexInfos.empty()) {
    return;
  }
  ast::Node* interfaceDeclaration = core::hasFlag(t->objectFlags, ObjectFlags::Interface)
                                        ? ast::getDeclarationOfKind(t->symbol, ast::Kind::InterfaceDeclaration)
                                        : nullptr;
  ast::Node* propDeclaration = ((declaration != nullptr && ast::isBinaryExpression(declaration)) ||
                                (name != nullptr && ast::isComputedPropertyName(name)))
                                   ? declaration
                                   : nullptr;
  ast::Node* localPropDeclaration = getParentOfSymbol(prop) == t->symbol ? declaration : nullptr;
  for (IndexInfo* info : indexInfos) {
    ast::Node* localIndexDeclaration =
        (info->declaration != nullptr && getParentOfSymbol(getSymbolOfDeclaration(info->declaration)) == t->symbol)
            ? info->declaration
            : nullptr;
    ast::Node* errorNode = localPropDeclaration != nullptr ? localPropDeclaration : localIndexDeclaration;
    if (errorNode == nullptr && interfaceDeclaration != nullptr) {
      auto bases = getBaseTypes(t);
      bool someBaseHasBoth = std::ranges::any_of(bases, [&](Type* base) {
        return getPropertyOfObjectType(base, prop->name()) != nullptr &&
               getIndexTypeOfType(base, info->keyType) != nullptr;
      });
      if (!someBaseHasBoth) {
        errorNode = interfaceDeclaration;
      }
    }
    if (errorNode != nullptr && !isTypeAssignableTo(propType, info->valueType)) {
      ast::DiagnosticPtr diag = newDiagnosticForNode(
          errorNode, diagnostics::Property_0_of_type_1_is_not_assignable_to_2_index_type_3,
          {symbolToString(prop), typeToString(propType), typeToString(info->keyType), typeToString(info->valueType)});
      if (propDeclaration != nullptr && errorNode != propDeclaration) {
        diag->addRelatedInfo(
            newDiagnosticForNode(propDeclaration, diagnostics::X_0_is_declared_here, {symbolToString(prop)}));
      }
      addDiagnostic(std::move(diag));
    }
  }
}

void Checker::checkIndexConstraintForIndexSignature(Type* t, IndexInfo* checkInfo) {
  ast::Node* declaration = checkInfo->declaration;
  auto indexInfos = getApplicableIndexInfos(t, checkInfo->keyType);
  if (indexInfos.empty()) {
    return;
  }
  ast::Node* interfaceDeclaration = core::hasFlag(t->objectFlags, ObjectFlags::Interface)
                                        ? ast::getDeclarationOfKind(t->symbol, ast::Kind::InterfaceDeclaration)
                                        : nullptr;
  ast::Node* localCheckDeclaration =
      (declaration != nullptr && getParentOfSymbol(getSymbolOfDeclaration(declaration)) == t->symbol) ? declaration
                                                                                                      : nullptr;
  for (IndexInfo* info : indexInfos) {
    if (info == checkInfo) {
      continue;
    }
    ast::Node* localIndexDeclaration =
        (info->declaration != nullptr && getParentOfSymbol(getSymbolOfDeclaration(info->declaration)) == t->symbol)
            ? info->declaration
            : nullptr;
    ast::Node* errorNode = localCheckDeclaration != nullptr ? localCheckDeclaration : localIndexDeclaration;
    if (errorNode == nullptr && interfaceDeclaration != nullptr) {
      auto bases = getBaseTypes(t);
      bool someBaseHasBoth = std::ranges::any_of(bases, [&](Type* base) {
        return getIndexInfoOfType(base, checkInfo->keyType) != nullptr &&
               getIndexTypeOfType(base, info->keyType) != nullptr;
      });
      if (!someBaseHasBoth) {
        errorNode = interfaceDeclaration;
      }
    }
    if (errorNode != nullptr && !isTypeAssignableTo(checkInfo->valueType, info->valueType)) {
      error(errorNode, diagnostics::X_0_index_type_1_is_not_assignable_to_2_index_type_3,
            {typeToString(checkInfo->keyType), typeToString(checkInfo->valueType), typeToString(info->keyType),
             typeToString(info->valueType)});
    }
  }
}

void Checker::checkClassOrInterfaceForDuplicateIndexSignatures(ast::Node* node) {
  DeclaredTypeLinks* links = declaredTypeLinks_.get(getSymbolOfDeclaration(node));
  if (!links->indexSignaturesChecked) {
    links->indexSignaturesChecked = true;
    checkTypeForDuplicateIndexSignatures(node);
  }
}

void Checker::checkTypeForDuplicateIndexSignatures(ast::Node* node) {
  ast::Symbol* sym = getSymbolOfDeclaration(node);
  ast::Symbol* indexSymbol = sym == nullptr ? nullptr : getIndexSymbol(sym);
  if (indexSymbol == nullptr || indexSymbol->declarations().size() <= 1) {
    return;
  }
  std::vector<std::pair<Type*, std::vector<ast::Node*>>> indexSignatureList;
  for (ast::Node* declaration : indexSymbol->declarations()) {
    if (ast::isIndexSignatureDeclaration(declaration)) {
      auto parameters = declaration->parameters();
      if (parameters.size() == 1 && parameters[0]->type() != nullptr) {
        Type* slot = nullptr;
        for (Type* t : getTypeFromTypeNode(parameters[0]->type())->distributed(slot)) {
          auto it = std::ranges::find_if(indexSignatureList, [&](const auto& p) { return p.first == t; });
          if (it == indexSignatureList.end()) {
            indexSignatureList.push_back({t, {declaration}});
          } else {
            it->second.push_back(declaration);
          }
        }
      }
    }
  }
  for (const auto& [t, declarations] : indexSignatureList) {
    if (declarations.size() > 1) {
      for (ast::Node* declaration : declarations) {
        error(declaration, diagnostics::Duplicate_index_signature_for_type_0, {typeToString(t)});
      }
    }
  }
}

void Checker::checkInterfaceDeclaration(ast::Node* node) {
  if (!checkGrammarModifiers(node)) {
    checkGrammarInterfaceDeclaration(node->asInterfaceDeclaration());
  }
  if (!containerAllowsBlockScopedVariable(node->parent)) {
    grammarErrorOnNode(node, diagnostics::X_0_declarations_can_only_be_declared_inside_a_block, {"interface"});
  }
  if (!node->typeParameters().empty()) {
    recordNotPorted("checkTypeParameters");
  }
  checkTypeNameIsReserved(node->name(), diagnostics::Interface_name_cannot_be_0);
  checkExportsOnMergedDeclarations(node);
  ast::Symbol* symbol = getSymbolOfDeclaration(node);
  checkTypeParameterListsIdentical(symbol);
  DeclaredTypeLinks* links = declaredTypeLinks_.get(symbol);
  if (!links->interfaceChecked) {
    links->interfaceChecked = true;
    ast::Node* firstInterfaceDeclaration = ast::getDeclarationOfKind(symbol, ast::Kind::InterfaceDeclaration);
    Type* t = getDeclaredTypeOfSymbol(symbol);
    Type* typeWithThis = getTypeWithThisArgument(t, nullptr, false);
    if (checkInheritedPropertiesAreIdentical(t, firstInterfaceDeclaration->name())) {
      for (Type* baseType : getBaseTypes(t)) {
        const diagnostics::Message& message = core::hasFlag(baseType->flags, TypeFlags::TypeParameter)
                                                  ? diagnostics::Interface_0_cannot_extend_type_parameter_1
                                                  : diagnostics::Interface_0_incorrectly_extends_interface_1;
        checkTypeAssignableTo(typeWithThis, getTypeWithThisArgument(baseType, t->asInterfaceType()->thisType, false),
                              firstInterfaceDeclaration->name(), &message);
      }
      checkIndexConstraints(t, symbol, false /*isStaticIndex*/);
    }
  }
  checkObjectTypeForDuplicateDeclarations(node, false /*checkPrivateNames*/);
  for (ast::Node* heritageElement : ast::getExtendsHeritageClauseElements(node)) {
    if (ast::isExpressionWithTypeArguments(heritageElement)) {
      ast::Node* expr = heritageElement->expression();
      if (!ast::isEntityNameExpression(expr) || ast::isOptionalChain(expr)) {
        error(expr,
              diagnostics::An_interface_can_only_extend_an_identifier_Slashqualified_name_with_optional_type_arguments);
      }
    }
    checkTypeReferenceNode(heritageElement);
  }
  checkSourceElements(node->members());
  checkClassOrInterfaceForDuplicateIndexSignatures(node);
}

bool Checker::checkInheritedPropertiesAreIdentical(Type* t, ast::Node* typeNode) {
  auto baseTypes = getBaseTypes(t);
  if (baseTypes.size() < 2) {
    return true;
  }
  struct InheritanceInfo {
    ast::Symbol* prop = nullptr;
    Type* containingType = nullptr;
  };
  ankerl::unordered_dense::map<std::string_view, InheritanceInfo> seen;
  ast::SymbolTable* declared = resolveDeclaredMembers(t)->declaredMembers;
  if (declared != nullptr) {
    for (size_t i = 0; i < declared->size(); ++i) {
      std::string_view id = declared->keyAt(i);
      ast::Symbol* p = declared->symbolAt(i);
      if (isNamedMember(p, id)) {
        seen[p->name()] = InheritanceInfo{p, t};
      }
    }
  }
  bool identical = true;
  for (Type* base : baseTypes) {
    auto properties = getPropertiesOfType(getTypeWithThisArgument(base, t->asInterfaceType()->thisType, false));
    for (ast::Symbol* prop : properties) {
      auto it = seen.find(prop->name());
      if (it == seen.end()) {
        seen[prop->name()] = InheritanceInfo{prop, base};
      } else {
        bool isInheritedProperty = it->second.containingType != t;
        if (isInheritedProperty && !isPropertyIdenticalTo(it->second.prop, prop)) {
          identical = false;
          std::string typeName1 = typeToString(it->second.containingType);
          std::string typeName2 = typeToString(base);
          ast::DiagnosticPtr child =
              newDiagnosticForNode(typeNode, diagnostics::Named_property_0_of_types_1_and_2_are_not_identical,
                                   {symbolToString(prop), typeName1, typeName2});
          ast::DiagnosticPtr parent =
              newDiagnosticForNode(typeNode, diagnostics::Interface_0_cannot_simultaneously_extend_types_1_and_2,
                                   {typeToString(t), std::move(typeName1), std::move(typeName2)});
          parent->addMessageChain(std::move(child));
          addDiagnostic(std::move(parent));
        }
      }
    }
  }
  return identical;
}

bool Checker::isPropertyIdenticalTo(ast::Symbol* sourceProp, ast::Symbol* targetProp) {
  return compareProperties(sourceProp, targetProp, [this](Type* s, Type* t) { return compareTypesIdentical(s, t); }) !=
         Ternary::False;
}

void Checker::checkExternalModuleExports(ast::Node* node) {
  ast::Symbol* moduleSymbol = getSymbolOfDeclaration(node);
  if (moduleSymbol == nullptr) {
    return;
  }
  ModuleSymbolLinks* links = moduleSymbolLinks_.get(moduleSymbol);
  if (!links->exportsChecked) {
    if (ast::symbolTableGet(moduleSymbol->exports(), ast::internalSymbolNameExportEquals) != nullptr) {
      recordNotPorted("checkExternalModuleExports:exportEquals");
    }
    ast::SymbolTable* exports = getExportsOfModule(moduleSymbol);
    if (exports != nullptr) {
      for (size_t i = 0; i < exports->size(); ++i) {
        std::string_view id = exports->keyAt(i);
        ast::Symbol* symbol = exports->symbolAt(i);
        if (id == ast::internalSymbolNameExportStar) {
          continue;
        }
        if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Namespace | ast::SymbolFlags::Enum)) {
          continue;
        }
        size_t exportedDeclarationsCount = 0;
        for (ast::Node* d : symbol->declarations()) {
          if (isNotOverload(d) && !ast::isAccessor(d) && !ast::isInterfaceDeclaration(d)) {
            exportedDeclarationsCount++;
          }
        }
        if (core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeAlias) && exportedDeclarationsCount <= 2) {
          continue;
        }
        if (exportedDeclarationsCount > 1) {
          for (ast::Node* declaration : symbol->declarations()) {
            if (isNotOverload(declaration)) {
              error(declaration, diagnostics::Cannot_redeclare_exported_variable_0, {std::string(id)});
            }
          }
        }
      }
    }
    links->exportsChecked = true;
  }
}

void Checker::checkTypeAliasDeclaration(ast::Node* node) {
  checkGrammarModifiers(node);
  checkTypeNameIsReserved(node->name(), diagnostics::Type_alias_name_cannot_be_0);
  if (!containerAllowsBlockScopedVariable(node->parent)) {
    grammarErrorOnNode(node, diagnostics::X_0_declarations_can_only_be_declared_inside_a_block, {"type"});
  }
  checkExportsOnMergedDeclarations(node);
  ast::Node* typeNode = node->type();
  auto typeParameters = node->typeParameters();
  if (!typeParameters.empty()) {
    recordNotPorted("checkTypeParameters");
  }
  if (typeNode != nullptr && typeNode->kind == ast::Kind::IntrinsicKeyword) {
    std::string_view nameText = node->name()->text();
    bool validIntrinsic = (typeParameters.empty() && nameText == "BuiltinIteratorReturn") ||
                          (typeParameters.size() == 1 &&
                           (nameText == "Uppercase" || nameText == "Lowercase" || nameText == "Capitalize" ||
                            nameText == "Uncapitalize" || nameText == "NoInfer"));
    if (!validIntrinsic) {
      error(typeNode, diagnostics::The_intrinsic_keyword_can_only_be_used_to_declare_compiler_provided_intrinsic_types);
    }
    return;
  }
  checkSourceElement(typeNode);
}

void Checker::checkTypeNameIsReserved(ast::Node* name, const diagnostics::Message& message) {
  if (name == nullptr) {
    return;
  }
  std::string_view text = name->text();
  if (text == "any" || text == "unknown" || text == "never" || text == "number" || text == "bigint" ||
      text == "boolean" || text == "string" || text == "symbol" || text == "void" || text == "object" ||
      text == "undefined") {
    error(name, message, {std::string(text)});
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

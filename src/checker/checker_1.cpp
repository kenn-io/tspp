// Port of tsc/internal/checker/checker.go (part 1: skeleton, initialization, global symbols and types,
// checkSourceFile, diagnostics, type construction, and basic union/template literal creation).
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
#include "core/tristate.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/scanner.hpp"
#include "stringutil/util.hpp"

namespace tspp::checker {

namespace {

std::atomic<uint32_t> nextCheckerId{0};

constexpr int32_t maxSerializationLevel = 10;
constexpr size_t maxTemplateLiteralTypeLength = 1'000'000;
constexpr size_t maxTemplateLiteralTypeSpans = 100'000;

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

// Sorted keys of Go's typeofNEFacts (flow.go).
constexpr std::array<std::string_view, 8> typeofSortedNames = {
    "bigint", "boolean", "function", "number", "object", "string", "symbol", "undefined",
};

}  // namespace

Checker::Checker(CheckerHost& program)
    : id_(nextCheckerId.fetch_add(1) + 1),
      program_(program),
      compilerOptions_(program.options()),
      files_(program.sourceFiles()),
      mergedSymbols_(arena_),
      nodeLinks_(arena_),
      signatureLinks_(arena_),
      symbolNodeLinks_(arena_),
      typeNodeLinks_(arena_),
      valueSymbolLinks_(arena_),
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
  // Matches resolveName(nil, name, meaning, diagnostic, false, false) for global-only lookup.
  ast::Symbol* result = getSymbol(globals_, name, meaning | ast::SymbolFlags::GlobalLookup);
  if (result == nullptr && diagnostic != nullptr) {
    error(nullptr, *diagnostic, {std::string(name)});
  }
  return result;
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

ast::Symbol* Checker::getSymbol(const ast::SymbolTable* symbols, std::string_view name, ast::SymbolFlags meaning) {
  if (core::hasFlag(meaning, ast::SymbolFlags::All)) {
    ast::Symbol* symbol = getMergedSymbol(ast::symbolTableGet(symbols, name));
    if (symbol != nullptr) {
      if (core::hasFlag(symbol->flags(), meaning)) {
        return symbol;
      }
      if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
        recordNotPorted("getSymbolFlags");
        return symbol;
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
      recordNotPorted("checkTypeReferenceNode");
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
      recordNotPorted("checkUnionOrIntersectionType");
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
      recordNotPorted("checkVariableStatement");
      break;
    case ast::Kind::ExpressionStatement:
      recordNotPorted("checkExpressionStatement");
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
      recordNotPorted("checkVariableDeclaration");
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
  if (parent->canHaveStatements()) {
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
  if (ast::FlowNodeBase* data = node->flowNodeData(); data != nullptr && data->flowNode != nullptr) {
    ast::FlowNode* flow = data->flowNode;
    while (flow != nullptr) {
      ast::FlowFlags flags = flow->flags;
      if (core::hasFlag(flags,
                        ast::FlowFlags::Assignment | ast::FlowFlags::Condition | ast::FlowFlags::ArrayMutation)) {
        flow = flow->antecedent;
      } else if (core::hasFlag(flags, ast::FlowFlags::LoopLabel)) {
        if (flow->antecedents == nullptr) {
          return true;
        }
        flow = flow->antecedents->flow;
      } else if (core::hasFlag(flags, ast::FlowFlags::Start)) {
        return false;
      } else if (core::hasFlag(flags, ast::FlowFlags::Unreachable)) {
        return true;
      } else {
        recordNotPorted("isReachableFlowNode");
        return false;
      }
    }
  }
  return false;
}

void Checker::checkDeferredNodes(ast::SourceFile* sourceFile) {
  SourceFileLinks* links = sourceFileLinks_.get(sourceFile);
  for (size_t i = 0; i < links->deferredNodes.size(); ++i) {
    recordNotPorted("checkDeferredNode");
  }
  links->deferredNodes.clear();
  links->deferredNodesSet.clear();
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

std::string Checker::symbolToString(ast::Symbol* symbol) {
  // Exact for plain identifier symbols; nodebuilder-based formatting arrives in a later slice.
  if (symbol == nullptr) {
    return "";
  }
  return std::string(ast::symbolName(symbol));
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
          // For top-level global interfaces (like CallableFunction extends Function in lib.es5.d.ts), resolve direct
          // global identifiers without requiring the full lexical NameResolver yet.
          ast::Symbol* baseSymbol = nullptr;
          if (ast::isIdentifier(name) && ast::isSourceFile(declaration->parent) &&
              !ast::isExternalOrCommonJSModule(declaration->parent->asSourceFile())) {
            baseSymbol = getSymbol(globals_, name->text(), ast::SymbolFlags::Type | ast::SymbolFlags::GlobalLookup);
          } else {
            recordNotPorted("resolveEntityName");
          }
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

Type* Checker::newType(TypeFlags flags, ObjectFlags objectFlags, Type* t, TypeKind kind) {
  typeCount_++;
  t->flags = flags;
  t->objectFlags = objectFlags & ~(ObjectFlags::CouldContainTypeVariablesComputed |
                                   ObjectFlags::CouldContainTypeVariables | ObjectFlags::MembersResolved);
  t->id = typeCount_;
  t->kind = kind;
  return t;
}

Type* Checker::newIntrinsicType(TypeFlags flags, std::string_view intrinsicName) {
  return newIntrinsicTypeEx(flags, intrinsicName, ObjectFlags::None);
}

Type* Checker::newIntrinsicTypeEx(TypeFlags flags, std::string_view intrinsicName, ObjectFlags objectFlags) {
  IntrinsicType* data = arena_.make<IntrinsicType>();
  data->intrinsicName = intrinsicName;
  return newType(flags, objectFlags, data->asType(), TypeKind::Intrinsic);
}

Type* Checker::createWideningType(Type* nonWideningType) {
  if (strictNullChecks_) {
    return nonWideningType;
  }
  Type* t = newIntrinsicType(nonWideningType->flags, nonWideningType->asIntrinsicType()->intrinsicName);
  t->objectFlags |= ObjectFlags::ContainsWideningType;
  return t;
}

Type* Checker::createUnknownUnionType() {
  if (strictNullChecks_) {
    std::array<Type*, 3> parts = {undefinedType_, nullType_, unknownEmptyObjectType_};
    return getUnionType(parts);
  }
  return unknownType_;
}

Type* Checker::newLiteralType(TypeFlags flags, LiteralValue value, Type* regularType) {
  LiteralType* data = arena_.make<LiteralType>();
  data->value = value;
  Type* t = newType(flags, ObjectFlags::None, data->asType(), TypeKind::Literal);
  data->regularType = regularType != nullptr ? regularType : t;
  return t;
}

Type* Checker::newObjectType(ObjectFlags objectFlags, ast::Symbol* symbol) {
  Type* t = nullptr;
  TypeKind kind = TypeKind::Object;
  if (core::hasFlag(objectFlags, ObjectFlags::ClassOrInterface)) {
    t = arena_.make<InterfaceType>()->asType();
    kind = TypeKind::Interface;
  } else if (core::hasFlag(objectFlags, ObjectFlags::Tuple)) {
    t = arena_.make<TupleType>()->asType();
    kind = TypeKind::Tuple;
  } else if (core::hasFlag(objectFlags, ObjectFlags::Reference)) {
    t = arena_.make<TypeReference>()->asType();
    kind = TypeKind::TypeReference;
  } else if (core::hasFlag(objectFlags, ObjectFlags::Mapped)) {
    t = arena_.make<MappedType>()->asType();
    kind = TypeKind::Mapped;
  } else if (core::hasFlag(objectFlags, ObjectFlags::ReverseMapped)) {
    t = arena_.make<ReverseMappedType>()->asType();
    kind = TypeKind::ReverseMapped;
  } else if (core::hasFlag(objectFlags, ObjectFlags::EvolvingArray)) {
    t = arena_.make<EvolvingArrayType>()->asType();
    kind = TypeKind::EvolvingArray;
  } else if (core::hasFlag(objectFlags, ObjectFlags::InstantiationExpressionType)) {
    t = arena_.make<InstantiationExpressionType>()->asType();
    kind = TypeKind::InstantiationExpression;
  } else if (core::hasFlag(objectFlags, ObjectFlags::Anonymous)) {
    t = arena_.make<ObjectType>()->asType();
    kind = TypeKind::Object;
  } else {
    core::fatal("Unhandled case in newObjectType");
  }
  newType(TypeFlags::Object, objectFlags, t, kind);
  t->symbol = symbol;
  return t;
}

Type* Checker::newAnonymousType(ast::Symbol* symbol, ast::SymbolTable* members,
                                std::span<Signature* const> callSignatures,
                                std::span<Signature* const> constructSignatures,
                                std::span<IndexInfo* const> indexInfos) {
  Type* t = newObjectType(ObjectFlags::Anonymous, symbol);
  setStructuredTypeMembers(t, members, callSignatures, constructSignatures, indexInfos);
  return t;
}

Type* Checker::createTypeReference(Type* target, std::span<Type* const> typeArguments) {
  return createTypeReferenceEx(target, typeArguments, ObjectFlags::None);
}

Type* Checker::createTypeReferenceEx(Type* target, std::span<Type* const> typeArguments, ObjectFlags objectFlags) {
  CacheHashKey id = getTypeListKey(typeArguments);
  InterfaceType* intf = target->asInterfaceType();
  InstantiationMap& inst = ensureInstantiations(intf);
  if (auto it = inst.find(id); it != inst.end()) {
    return it->second;
  }
  Type* t =
      newObjectType(ObjectFlags::Reference | objectFlags | getPropagatingFlagsOfTypes(typeArguments, TypeFlags::None),
                    target->symbol);
  TypeReference* d = t->asTypeReference();
  d->target = target;
  setResolvedTypeArguments(d, arena_.copyArray(typeArguments));
  inst[id] = t;
  return t;
}

void Checker::setStructuredTypeMembers(Type* t, ast::SymbolTable* members, std::span<Signature* const> callSignatures,
                                       std::span<Signature* const> constructSignatures,
                                       std::span<IndexInfo* const> indexInfos) {
  t->objectFlags |= ObjectFlags::MembersResolved;
  StructuredType* data = t->asStructuredType();
  setStructuredMembers(data, members);
  setStructuredProperties(data, getNamedMembers(members));
  setStructuredTypeSignatures(data, callSignatures, constructSignatures, indexInfos);
}

void Checker::setStructuredTypeSignatures(StructuredType* data, std::span<Signature* const> callSignatures,
                                          std::span<Signature* const> constructSignatures,
                                          std::span<IndexInfo* const> indexInfos) {
  if (structuredExtra(data) == nullptr && callSignatures.empty() && constructSignatures.empty() && indexInfos.empty()) {
    return;
  }
  StructuredTypeExtra* extra = ensureStructuredExtra(data);
  if (!callSignatures.empty()) {
    if (!constructSignatures.empty()) {
      std::vector<Signature*> combined;
      combined.reserve(callSignatures.size() + constructSignatures.size());
      combined.insert(combined.end(), callSignatures.begin(), callSignatures.end());
      combined.insert(combined.end(), constructSignatures.begin(), constructSignatures.end());
      extra->signatures = arena_.copyArray<Signature*>(combined);
    } else {
      extra->signatures = arena_.copyArray(callSignatures);
    }
    extra->callSignatureCount = static_cast<int32_t>(callSignatures.size());
  } else {
    extra->signatures =
        constructSignatures.empty() ? std::span<Signature* const>{} : arena_.copyArray(constructSignatures);
    extra->callSignatureCount = 0;
  }
  extra->indexInfos = indexInfos.empty() ? std::span<IndexInfo* const>{} : arena_.copyArray(indexInfos);
}

Type* Checker::newTypeParameter(ast::Symbol* symbol) {
  Type* t = newType(TypeFlags::TypeParameter, ObjectFlags::None, arena_.make<TypeParameter>()->asType(),
                    TypeKind::TypeParameter);
  t->symbol = symbol;
  return t;
}

ObjectFlags Checker::getPropagatingFlagsOfTypes(std::span<Type* const> types, TypeFlags excludeKinds) {
  ObjectFlags result = ObjectFlags::None;
  for (const Type* t : types) {
    if (!core::hasFlag(t->flags, excludeKinds)) {
      result |= t->objectFlags;
    }
  }
  return result & ObjectFlags::PropagatingFlags;
}

Type* Checker::newUnionType(ObjectFlags objectFlags, std::span<Type* const> types) {
  UnionType* data = arena_.make<UnionType>();
  data->types = arena_.copyArray(types);
  return newType(TypeFlags::Union, objectFlags, data->asType(), TypeKind::Union);
}

Type* Checker::newIntersectionType(ObjectFlags objectFlags, std::span<Type* const> types) {
  IntersectionType* data = arena_.make<IntersectionType>();
  data->types = arena_.copyArray(types);
  return newType(TypeFlags::Intersection, objectFlags, data->asType(), TypeKind::Intersection);
}

Type* Checker::newTemplateLiteralType(std::span<std::string_view const> texts, std::span<Type* const> types) {
  TemplateLiteralType* data = arena_.make<TemplateLiteralType>();
  std::span<std::string_view> copiedTexts = arena_.makeArray<std::string_view>(texts.size());
  for (size_t i = 0; i < texts.size(); ++i) {
    copiedTexts[i] = arena_.copyString(texts[i]);
  }
  data->texts = copiedTexts;
  data->types = arena_.copyArray(types);
  return newType(TypeFlags::TemplateLiteral, ObjectFlags::None, data->asType(), TypeKind::TemplateLiteral);
}

Signature* Checker::newSignature(SignatureFlags flags, ast::Node* declaration, std::span<Type* const> typeParameters,
                                 ast::Symbol* thisParameter, std::span<ast::Symbol* const> parameters,
                                 Type* resolvedReturnType, TypePredicate* resolvedTypePredicate,
                                 int32_t minArgumentCount) {
  signatureCount_++;
  Signature* sig = arena_.make<Signature>();
  sig->id = signatureCount_;
  sig->flags = flags;
  sig->declaration = declaration;
  setSignatureTypeParameters(sig, typeParameters);
  sig->parameters = arena_.copyArray(parameters);
  setSignatureThisParameter(sig, thisParameter);
  sig->resolvedReturnType = resolvedReturnType;
  setSignatureResolvedTypePredicate(sig, resolvedTypePredicate);
  sig->minArgumentCount = minArgumentCount;
  sig->resolvedMinArgumentCount = -1;
  return sig;
}

Type* Checker::getStringLiteralType(std::string_view value) {
  if (auto it = stringLiteralTypes_.find(value); it != stringLiteralTypes_.end()) {
    return it->second;
  }
  std::string_view owned = arena_.copyString(value);
  Type* t = newLiteralType(TypeFlags::StringLiteral, owned, nullptr);
  stringLiteralTypes_[owned] = t;
  return t;
}

Type* Checker::getNumberLiteralType(jsnum::Number value) {
  if (value.isNaN()) {
    if (nanType_ == nullptr) {
      nanType_ = newLiteralType(TypeFlags::NumberLiteral, value, nullptr);
    }
    return nanType_;
  }
  if (auto it = numberLiteralTypes_.find(value); it != numberLiteralTypes_.end()) {
    return it->second;
  }
  Type* t = newLiteralType(TypeFlags::NumberLiteral, value, nullptr);
  numberLiteralTypes_[value] = t;
  return t;
}

Type* Checker::getBigIntLiteralType(BigIntValue value) {
  if (auto it = bigintLiteralTypes_.find(value); it != bigintLiteralTypes_.end()) {
    return it->second;
  }
  BigIntValue owned{value.negative, arena_.copyString(value.base10Value)};
  Type* t = newLiteralType(TypeFlags::BigIntLiteral, owned, nullptr);
  bigintLiteralTypes_[owned] = t;
  return t;
}

Type* Checker::getUnionType(std::span<Type* const> types) {
  return getUnionTypeEx(types, UnionReduction::Literal, nullptr, nullptr);
}

Type* Checker::getUnionTypeEx(std::span<Type* const> types, UnionReduction unionReduction, TypeAlias* alias,
                              Type* origin) {
  if (types.empty()) {
    return neverType_;
  }
  if (types.size() == 1) {
    return types[0];
  }
  if (types.size() == 2 && origin == nullptr &&
      (core::hasFlag(types[0]->flags, TypeFlags::Union) || core::hasFlag(types[1]->flags, TypeFlags::Union))) {
    TypeId id1 = types[0]->id;
    TypeId id2 = types[1]->id;
    if (id1 > id2) {
      std::swap(id1, id2);
    }
    UnionOfUnionKey key{id1, id2, unionReduction, getAliasKey(alias)};
    if (auto it = unionOfUnionTypes_.find(key); it != unionOfUnionTypes_.end()) {
      return it->second;
    }
    Type* t = getUnionTypeWorker(types, unionReduction, alias, nullptr);
    unionOfUnionTypes_[key] = t;
    return t;
  }
  return getUnionTypeWorker(types, unionReduction, alias, origin);
}

Type* Checker::getUnionTypeWorker(std::span<Type* const> types, UnionReduction unionReduction, TypeAlias* alias,
                                  Type* origin) {
  auto [typeSet, includes] = addTypesToUnion(types);
  if (unionReduction != UnionReduction::None) {
    if (core::hasFlag(includes, TypeFlags::AnyOrUnknown)) {
      if (core::hasFlag(includes, TypeFlags::Any)) {
        if (core::hasFlag(includes, TypeFlags::IncludesWildcard)) {
          return wildcardType_;
        }
        if (core::hasFlag(includes, TypeFlags::IncludesError)) {
          return errorType_;
        }
        return anyType_;
      }
      return unknownType_;
    }
    if (core::hasFlag(includes, TypeFlags::Undefined)) {
      if (typeSet.size() >= 2 && typeSet[0] == undefinedType_ && typeSet[1] == missingType_) {
        typeSet.erase(typeSet.begin() + 1);
      }
    }
    if (core::hasFlag(includes, TypeFlags::Enum | TypeFlags::Literal | TypeFlags::UniqueESSymbol |
                                    TypeFlags::TemplateLiteral | TypeFlags::StringMapping) ||
        (core::hasFlag(includes, TypeFlags::Void) && core::hasFlag(includes, TypeFlags::Undefined))) {
      removeRedundantLiteralTypes(typeSet, includes, unionReduction == UnionReduction::Subtype);
    }
    if (core::hasFlag(includes, TypeFlags::StringLiteral) &&
        core::hasFlag(includes, TypeFlags::TemplateLiteral | TypeFlags::StringMapping)) {
      recordNotPorted("removeStringLiteralsMatchedByTemplateLiterals");
    }
    if (core::hasFlag(includes, TypeFlags::IncludesConstrainedTypeVariable)) {
      recordNotPorted("removeConstrainedTypeVariables");
    }
    if (unionReduction == UnionReduction::Subtype) {
      recordNotPorted("removeSubtypes");
    }
    if (typeSet.empty()) {
      if (core::hasFlag(includes, TypeFlags::Null)) {
        return core::hasFlag(includes, TypeFlags::IncludesNonWideningType) ? nullType_ : nullWideningType_;
      }
      if (core::hasFlag(includes, TypeFlags::Undefined)) {
        return core::hasFlag(includes, TypeFlags::IncludesNonWideningType) ? undefinedType_ : undefinedWideningType_;
      }
      return neverType_;
    }
  }
  if (origin == nullptr && core::hasFlag(includes, TypeFlags::Union)) {
    std::vector<Type*> namedUnions = addNamedUnions({}, types);
    ankerl::unordered_dense::set<Type*> namedTypes;
    for (Type* u : namedUnions) {
      for (Type* member : u->types()) {
        namedTypes.insert(member);
      }
    }
    std::vector<Type*> reducedTypes;
    for (Type* member : typeSet) {
      if (!namedTypes.contains(member)) {
        reducedTypes.push_back(member);
      }
    }
    if (alias == nullptr && namedUnions.size() == 1 && reducedTypes.empty()) {
      return namedUnions[0];
    }
    size_t namedTypesCount = 0;
    for (Type* u : namedUnions) {
      namedTypesCount += u->types().size();
    }
    if (namedTypesCount + reducedTypes.size() == typeSet.size()) {
      for (Type* u : namedUnions) {
        insertType(reducedTypes, u);
      }
      origin = newUnionType(ObjectFlags::None, reducedTypes);
    }
  }
  ObjectFlags objectFlags =
      (core::hasFlag(includes, TypeFlags::NotPrimitiveUnion) ? ObjectFlags::None : ObjectFlags::PrimitiveUnion) |
      (core::hasFlag(includes, TypeFlags::Intersection) ? ObjectFlags::ContainsIntersections : ObjectFlags::None);
  return getUnionTypeFromSortedList(typeSet, objectFlags, alias, origin);
}

Type* Checker::getUnionTypeFromSortedList(std::span<Type* const> types, ObjectFlags precomputedObjectFlags,
                                          TypeAlias* alias, Type* origin) {
  if (types.empty()) {
    return neverType_;
  }
  if (types.size() == 1) {
    return types[0];
  }
  CacheHashKey key = getUnionKey(types, origin, alias);
  if (auto it = unionTypes_.find(key); it != unionTypes_.end()) {
    return it->second;
  }
  Type* t = newUnionType(precomputedObjectFlags | getPropagatingFlagsOfTypes(types, TypeFlags::Nullable), types);
  t->asUnionType()->origin = origin;
  t->alias = alias;
  if (types.size() == 2 && core::hasFlag(types[0]->flags, TypeFlags::BooleanLiteral) &&
      core::hasFlag(types[1]->flags, TypeFlags::BooleanLiteral)) {
    t->flags |= TypeFlags::Boolean;
  }
  unionTypes_[key] = t;
  return t;
}

std::pair<std::vector<Type*>, TypeFlags> Checker::addTypesToUnion(std::span<Type* const> sourceTypes) {
  std::vector<Type*> types;
  types.reserve(sourceTypes.size());
  TypeFlags includes = TypeFlags::None;

  auto addType = [&](Type* t) {
    TypeFlags flags = t->flags;
    if (core::hasFlag(flags, TypeFlags::Never)) {
      return;
    }
    includes |= flags & TypeFlags::IncludesMask;
    if (core::hasFlag(flags, TypeFlags::Instantiable)) {
      includes |= TypeFlags::IncludesInstantiable;
    }
    if (core::hasFlag(flags, TypeFlags::Intersection) &&
        core::hasFlag(t->objectFlags, ObjectFlags::IsConstrainedTypeVariable)) {
      includes |= TypeFlags::IncludesConstrainedTypeVariable;
    }
    if (t == wildcardType_) {
      includes |= TypeFlags::IncludesWildcard;
    }
    if (isErrorType(t)) {
      includes |= TypeFlags::IncludesError;
    }
    if (!strictNullChecks_ && core::hasFlag(flags, TypeFlags::Nullable)) {
      if (!core::hasFlag(t->objectFlags, ObjectFlags::ContainsWideningType)) {
        includes |= TypeFlags::IncludesNonWideningType;
      }
      return;
    }
    types.push_back(t);
  };

  Type* lastType = nullptr;
  for (Type* t : sourceTypes) {
    if (t != lastType) {
      if (core::hasFlag(t->flags, TypeFlags::Union)) {
        UnionType* u = t->asUnionType();
        if (t->alias != nullptr || u->origin != nullptr) {
          includes |= TypeFlags::Union;
        }
        for (Type* s : u->types) {
          addType(s);
        }
      } else {
        addType(t);
      }
      lastType = t;
    }
  }
  if (types.size() >= 2) {
    std::stable_sort(types.begin(), types.end(), [this](Type* a, Type* b) { return compareTypes(a, b) < 0; });
    size_t unique = 1;
    for (size_t i = 1; i < types.size(); ++i) {
      if (types[i] != types[unique - 1]) {
        types[unique++] = types[i];
      }
    }
    types.resize(unique);
  }
  return {std::move(types), includes};
}

std::vector<Type*> Checker::addNamedUnions(std::vector<Type*> namedUnions, std::span<Type* const> types) {
  for (Type* t : types) {
    if (core::hasFlag(t->flags, TypeFlags::Union)) {
      UnionType* u = t->asUnionType();
      if (t->alias != nullptr || (u->origin != nullptr && !core::hasFlag(u->origin->flags, TypeFlags::Union))) {
        if (std::ranges::find(namedUnions, t) == namedUnions.end()) {
          namedUnions.push_back(t);
        }
      } else if (u->origin != nullptr && core::hasFlag(u->origin->flags, TypeFlags::Union)) {
        namedUnions = addNamedUnions(std::move(namedUnions), u->origin->types());
      }
    }
  }
  return namedUnions;
}

void Checker::removeRedundantLiteralTypes(std::vector<Type*>& types, TypeFlags includes, bool reduceVoidUndefined) {
  for (size_t i = types.size(); i > 0;) {
    --i;
    Type* t = types[i];
    TypeFlags flags = t->flags;
    bool remove =
        (core::hasFlag(flags, TypeFlags::StringLiteral | TypeFlags::TemplateLiteral | TypeFlags::StringMapping) &&
         core::hasFlag(includes, TypeFlags::String)) ||
        (core::hasFlag(flags, TypeFlags::NumberLiteral) && core::hasFlag(includes, TypeFlags::Number)) ||
        (core::hasFlag(flags, TypeFlags::BigIntLiteral) && core::hasFlag(includes, TypeFlags::BigInt)) ||
        (core::hasFlag(flags, TypeFlags::UniqueESSymbol) && core::hasFlag(includes, TypeFlags::ESSymbol)) ||
        (reduceVoidUndefined && core::hasFlag(flags, TypeFlags::Undefined) &&
         core::hasFlag(includes, TypeFlags::Void)) ||
        (isFreshLiteralType(t) && containsType(types, t->asLiteralType()->regularType));
    if (remove) {
      types.erase(types.begin() + static_cast<ptrdiff_t>(i));
    }
  }
}

bool Checker::isPatternLiteralPlaceholderType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    bool seenPlaceholder = false;
    for (Type* s : t->types()) {
      if (core::hasFlag(s->flags, TypeFlags::Literal | TypeFlags::Nullable) || isPatternLiteralPlaceholderType(s)) {
        seenPlaceholder = true;
      } else if (!core::hasFlag(s->flags, TypeFlags::Object)) {
        return false;
      }
    }
    return seenPlaceholder;
  }
  return core::hasFlag(t->flags, TypeFlags::Any | TypeFlags::String | TypeFlags::Number | TypeFlags::BigInt) ||
         isPatternLiteralType(t);
}

bool Checker::isPatternLiteralType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::TemplateLiteral)) {
    return std::ranges::all_of(t->asTemplateLiteralType()->types,
                               [this](Type* sub) { return isPatternLiteralPlaceholderType(sub); });
  }
  if (core::hasFlag(t->flags, TypeFlags::StringMapping)) {
    return isPatternLiteralPlaceholderType(t->target());
  }
  return false;
}

Type* Checker::getTemplateLiteralType(std::span<std::string_view const> texts, std::span<Type* const> types) {
  for (size_t i = 0; i < types.size(); ++i) {
    if (core::hasFlag(types[i]->flags, TypeFlags::Never | TypeFlags::Union)) {
      recordNotPorted("getTemplateLiteralType:unionDistribution");
      return errorType_;
    }
  }
  if (std::ranges::find(types, wildcardType_) != types.end()) {
    return wildcardType_;
  }
  std::vector<Type*> newTypes;
  std::vector<std::string> newTextsOwned;
  std::string sb(texts[0]);
  size_t textLength = 0;
  bool tooLarge = false;

  std::function<bool(std::span<std::string_view const>, std::span<Type* const>)> addSpans =
      [&](std::span<std::string_view const> curTexts, std::span<Type* const> curTypes) -> bool {
    for (size_t i = 0; i < curTypes.size(); ++i) {
      Type* t = curTypes[i];
      if (core::hasFlag(t->flags, TypeFlags::Literal | TypeFlags::Null | TypeFlags::Undefined)) {
        sb += getTemplateStringForType(t);
        sb += curTexts[i + 1];
      } else if (core::hasFlag(t->flags, TypeFlags::TemplateLiteral)) {
        TemplateLiteralType* tpl = t->asTemplateLiteralType();
        sb += tpl->texts[0];
        if (!addSpans(tpl->texts, tpl->types)) {
          return false;
        }
        sb += curTexts[i + 1];
      } else if (isGenericIndexType(t) || isPatternLiteralPlaceholderType(t)) {
        newTypes.push_back(t);
        newTextsOwned.push_back(stringutil::combineSurrogatePairs(sb));
        textLength += sb.size();
        sb.clear();
        sb += curTexts[i + 1];
      } else {
        return false;
      }
      if (textLength + sb.size() > maxTemplateLiteralTypeLength || newTypes.size() > maxTemplateLiteralTypeSpans) {
        tooLarge = true;
        return false;
      }
    }
    return true;
  };

  if (!addSpans(texts, types)) {
    if (tooLarge) {
      error(currentNode_, diagnostics::Type_instantiation_is_excessively_deep_and_possibly_infinite);
      return errorType_;
    }
    return stringType_;
  }
  if (newTypes.empty()) {
    return getStringLiteralType(stringutil::combineSurrogatePairs(sb));
  }
  newTextsOwned.push_back(stringutil::combineSurrogatePairs(sb));
  std::vector<std::string_view> newTexts;
  newTexts.reserve(newTextsOwned.size());
  for (const std::string& s : newTextsOwned) {
    newTexts.push_back(s);
  }
  if (std::ranges::all_of(newTexts, [](std::string_view s) { return s.empty(); })) {
    if (std::ranges::all_of(newTypes, [](const Type* t) { return core::hasFlag(t->flags, TypeFlags::String); })) {
      return stringType_;
    }
    if (newTypes.size() == 1 && isPatternLiteralType(newTypes[0])) {
      return newTypes[0];
    }
  }
  CacheHashKey key = getTemplateTypeKey(newTexts, newTypes);
  if (auto it = templateLiteralTypes_.find(key); it != templateLiteralTypes_.end()) {
    return it->second;
  }
  Type* t = newTemplateLiteralType(newTexts, newTypes);
  templateLiteralTypes_[key] = t;
  return t;
}

std::string Checker::getTemplateStringForType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral)) {
    return std::string(getStringLiteralValue(t));
  }
  if (core::hasFlag(t->flags, TypeFlags::NumberLiteral)) {
    return getNumberLiteralValue(t).toString();
  }
  if (core::hasFlag(t->flags, TypeFlags::BooleanLiteral)) {
    return std::get<bool>(t->asLiteralType()->value) ? "true" : "false";
  }
  if (core::hasFlag(t->flags, TypeFlags::BigIntLiteral)) {
    return getBigIntLiteralValue(t).toPseudoBigInt().toString();
  }
  if (core::hasFlag(t->flags, TypeFlags::Nullable)) {
    return std::string(t->asIntrinsicType()->intrinsicName);
  }
  return "";
}

Type* Checker::mapType(Type* t, const std::function<Type*(Type*)>& mapper) {
  if (core::hasFlag(t->flags, TypeFlags::Never)) {
    return t;
  }
  if (!core::hasFlag(t->flags, TypeFlags::Union)) {
    return mapper(t);
  }
  std::vector<Type*> mapped;
  auto members = t->types();
  mapped.reserve(members.size());
  for (Type* member : members) {
    Type* m = mapper(member);
    if (m != nullptr) {
      mapped.push_back(m);
    }
  }
  return getUnionType(mapped);
}

bool Checker::containsType(std::span<Type* const> types, Type* t) {
  return std::binary_search(types.begin(), types.end(), t, [this](Type* a, Type* b) { return compareTypes(a, b) < 0; });
}

void Checker::insertType(std::vector<Type*>& types, Type* t) {
  auto it =
      std::lower_bound(types.begin(), types.end(), t, [this](Type* a, Type* b) { return compareTypes(a, b) < 0; });
  if (it == types.end() || *it != t) {
    types.insert(it, t);
  }
}

}  // namespace tspp::checker

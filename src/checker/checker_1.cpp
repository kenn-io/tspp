// Port of tsc/internal/checker/checker.go (part 1: Checker construction, initialization, global symbols and types,
// NameResolver / resolveName / spelling suggestions / block-scoped checks, getSymbol, checkSourceFile, and top-level
// type node checks).
//
// Functions appear in Go's order so subsequent slices slot in cleanly.

#include <algorithm>
#include <array>
#include <atomic>
#ifdef TSPP_CENSUS
#include <chrono>
#endif
#include <utility>

#include "ast/ast.hpp"
#include "binder/binder.hpp"
#include "checker/checker.hpp"
#include "checker/nodebuilder.hpp"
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

std::unique_ptr<Checker> Checker::createPrelude(CheckerHost& program, std::vector<Type*>& typesOut,
                                                std::vector<Signature*>& signaturesOut) {
  return std::unique_ptr<Checker>(new Checker(program, PreludeBuildTag{}, typesOut, signaturesOut));
}

Checker::Checker(CheckerHost& program, PreludeBuildTag, std::vector<Type*>& typesOut,
                 std::vector<Signature*>& signaturesOut)
    : id_(0),
      program_(program),
      compilerOptions_(program.options()),
      files_(program.sourceFiles()),
      recordPreludeTypes_(&typesOut),
      recordPreludeSignatures_(&signaturesOut),
      isBuildingPrelude_(true),
      shareInstantiationMaps_(program.storeSharesPrelude()),
      denseLayout_(&program.denseLayout()),
      localUid_(ast::nextFileUid()),
      mergedSymbols_(arena_, denseLayout_, localUid_),
      symbolReferenceLinks_(arena_, denseLayout_, localUid_),
      nodeLinks_(arena_),
      signatureLinks_(arena_, denseLayout_, localUid_),
      symbolNodeLinks_(arena_, denseLayout_, localUid_),
      typeNodeLinks_(arena_, denseLayout_, localUid_),
      valueSymbolLinks_(arena_, denseLayout_, localUid_),
      aliasSymbolLinks_(arena_, denseLayout_, localUid_),
      lateBoundLinks_(arena_),
      typeAliasLinks_(arena_),
      declaredTypeLinks_(arena_),
      spreadLinks_(arena_),
      membersAndExportsLinks_(arena_),
      deferredSymbolLinks_(arena_, denseLayout_, localUid_),
      mappedSymbolLinks_(arena_, denseLayout_, localUid_),
      reverseMappedSymbolLinks_(arena_, denseLayout_, localUid_),
      moduleSymbolLinks_(arena_),
      exportTypeLinks_(arena_),
      enumMemberLinks_(arena_),
      assertionLinks_(arena_),
      arrayLiteralLinks_(arena_),
      computedNameLinks_(arena_),
      sourceFileLinks_(arena_),
      varianceLinks_(arena_),
      markedAssignmentSymbolLinks_(arena_),
      switchStatementLinks_(arena_),
      jsxElementLinks_(arena_),
      containingSymbolLinks_(arena_),
      declarationLinks_(arena_),
      declarationFileLinks_(arena_) {
  if (const CheckerStore* store = program.checkerStore(); store != nullptr) {
    orderLayout_ = &store->layout();
  }
  factory_->setDenseFileUid(localUid_);
  evaluator_ =
      evaluator::newEvaluator([this](ast::Node* expr, ast::Node* location) { return evaluateEntity(expr, location); },
                              ast::OuterExpressionKinds::None);
  program_.bindSourceFiles();
  initStandalone();
  produceDeferredDiagnostics();
  recordPreludeTypes_ = nullptr;
  recordPreludeSignatures_ = nullptr;
}

Checker::Checker(CheckerHost& program, StoreRole role)
    : id_(nextCheckerId.fetch_add(1) + 1),
      program_(program),
      compilerOptions_(program.options()),
      files_(program.sourceFiles()),
      prelude_(program.checkerPrelude()),
      preludeUid_(prelude_ != nullptr ? prelude_->preludeUid() : 0),
      denseLayout_(&program.denseLayout()),
      localUid_(ast::nextFileUid()),
      store_(program.checkerStore()),
      orderLayout_(store_ != nullptr ? &store_->layout() : nullptr),
      mergedSymbols_(arena_, denseLayout_, localUid_, preludeUid_),
      symbolReferenceLinks_(arena_, denseLayout_, localUid_, preludeUid_),
      nodeLinks_(arena_),
      signatureLinks_(arena_, denseLayout_, localUid_, preludeUid_),
      symbolNodeLinks_(arena_, denseLayout_, localUid_, preludeUid_),
      typeNodeLinks_(arena_, denseLayout_, localUid_, preludeUid_),
      valueSymbolLinks_(arena_, denseLayout_, localUid_, preludeUid_),
      aliasSymbolLinks_(arena_, denseLayout_, localUid_, preludeUid_),
      lateBoundLinks_(arena_),
      typeAliasLinks_(arena_),
      declaredTypeLinks_(arena_),
      spreadLinks_(arena_),
      membersAndExportsLinks_(arena_),
      deferredSymbolLinks_(arena_, denseLayout_, localUid_, preludeUid_),
      mappedSymbolLinks_(arena_, denseLayout_, localUid_, preludeUid_),
      reverseMappedSymbolLinks_(arena_, denseLayout_, localUid_, preludeUid_),
      moduleSymbolLinks_(arena_),
      exportTypeLinks_(arena_),
      enumMemberLinks_(arena_),
      assertionLinks_(arena_),
      arrayLiteralLinks_(arena_),
      computedNameLinks_(arena_),
      sourceFileLinks_(arena_),
      varianceLinks_(arena_),
      markedAssignmentSymbolLinks_(arena_),
      switchStatementLinks_(arena_),
      jsxElementLinks_(arena_),
      containingSymbolLinks_(arena_),
      declarationLinks_(arena_),
      declarationFileLinks_(arena_) {
  if (store_ != nullptr) {
    if (prelude_ != nullptr) {
      store_->adoptPrelude(*prelude_);
    }
    ownedTask_ = std::make_unique<store::Task>(store_->program());
    if (role != StoreRole::Discard) {
      store_->registerTask(localUid_, this);
      if (role == StoreRole::Shared) {
        shareInstantiationMaps_ = true;
        interns_ = &store_->interns();
        wireStoreLinkOwners();
      }
    }
  }
  factory_->setDenseFileUid(localUid_);
  evaluator_ =
      evaluator::newEvaluator([this](ast::Node* expr, ast::Node* location) { return evaluateEntity(expr, location); },
                              ast::OuterExpressionKinds::None);
  program_.bindSourceFiles();
  if (prelude_ != nullptr) {
    initFromPrelude(*prelude_);
  } else {
    initStandalone();
  }
  // Another task may already have merged a symbol. Only a lone checker can use the prelude shortcut.
  if (shareInstantiationMaps_) {
    activeMergedSymbols_ = nullptr;
  }
  registerCensusDupStats();
}

void Checker::initCommonOptions() {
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
}

void Checker::initVarianceMarkers() {
  markerSuperType_ = newTypeParameter(nullptr);
  markerSubType_ = newTypeParameter(nullptr);
  markerSubType_->asTypeParameter()->constraint = markerSuperType_;
  markerOtherType_ = newTypeParameter(nullptr);
}

void Checker::initStandalone() {
  ownedFileIndexMap_.reserve(files_.size());
  for (size_t i = 0; i < files_.size(); ++i) {
    ownedFileIndexMap_[files_[i]] = static_cast<int32_t>(i);
  }
  fileIndexMapPtr_ = &ownedFileIndexMap_;

  initCommonOptions();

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
    assignLocalSymbolDenseKey(sym);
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

  reportUnreliableMapper_ = newFunctionTypeMapper(arena_, &Checker::reportUnreliableWorker);
  uniqueLiteralMapper_ = newFunctionTypeMapper(arena_, &Checker::getUniqueLiteralTypeForTypeParameter);
  reportUnmeasurableMapper_ = newFunctionTypeMapper(arena_, &Checker::reportUnmeasurableWorker);
  restrictiveMapper_ = newFunctionTypeMapper(arena_, &Checker::restrictiveMapperWorker);
  permissiveMapper_ = newFunctionTypeMapper(arena_, &Checker::permissiveMapperWorker);
  initVarianceMarkers();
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

// Store mode: objects a task creates keep their shared links in that task's stores. Variance links
// stay with the task that measured them. They describe a comparison and create no new object identities.
void Checker::wireStoreLinkOwners() {
  mergedSymbols_.setOwnerLookup(&ownerDenseLinks<&Checker::mergedSymbols_>, store_);
  mergedSymbols_.setShared();
  symbolReferenceLinks_.setOwnerLookup(&ownerDenseLinks<&Checker::symbolReferenceLinks_>, store_);
  symbolReferenceLinks_.setShared();
  signatureLinks_.setOwnerLookup(&ownerDenseLinks<&Checker::signatureLinks_>, store_);
  signatureLinks_.setShared();
  symbolNodeLinks_.setOwnerLookup(&ownerDenseLinks<&Checker::symbolNodeLinks_>, store_);
  symbolNodeLinks_.setShared();
  typeNodeLinks_.setOwnerLookup(&ownerDenseLinks<&Checker::typeNodeLinks_>, store_);
  typeNodeLinks_.setShared();
  valueSymbolLinks_.setOwnerLookup(&ownerDenseLinks<&Checker::valueSymbolLinks_>, store_);
  valueSymbolLinks_.setShared();
  aliasSymbolLinks_.setOwnerLookup(&ownerDenseLinks<&Checker::aliasSymbolLinks_>, store_);
  aliasSymbolLinks_.setShared();
  deferredSymbolLinks_.setOwnerLookup(&ownerDenseLinks<&Checker::deferredSymbolLinks_>, store_);
  deferredSymbolLinks_.setShared();
  mappedSymbolLinks_.setOwnerLookup(&ownerDenseLinks<&Checker::mappedSymbolLinks_>, store_);
  mappedSymbolLinks_.setShared();
  reverseMappedSymbolLinks_.setOwnerLookup(&ownerDenseLinks<&Checker::reverseMappedSymbolLinks_>, store_);
  reverseMappedSymbolLinks_.setShared();
  nodeLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::nodeLinks_>, store_);
  nodeLinks_.setShared();
  lateBoundLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::lateBoundLinks_>, store_);
  lateBoundLinks_.setShared();
  typeAliasLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::typeAliasLinks_>, store_);
  typeAliasLinks_.setShared();
  declaredTypeLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::declaredTypeLinks_>, store_);
  declaredTypeLinks_.setShared();
  spreadLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::spreadLinks_>, store_);
  spreadLinks_.setShared();
  membersAndExportsLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::membersAndExportsLinks_>, store_);
  membersAndExportsLinks_.setShared();
  moduleSymbolLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::moduleSymbolLinks_>, store_);
  moduleSymbolLinks_.setShared();
  exportTypeLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::exportTypeLinks_>, store_);
  exportTypeLinks_.setShared();
  enumMemberLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::enumMemberLinks_>, store_);
  enumMemberLinks_.setShared();
  assertionLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::assertionLinks_>, store_);
  assertionLinks_.setShared();
  arrayLiteralLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::arrayLiteralLinks_>, store_);
  arrayLiteralLinks_.setShared();
  computedNameLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::computedNameLinks_>, store_);
  computedNameLinks_.setShared();
  switchStatementLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::switchStatementLinks_>, store_);
  switchStatementLinks_.setShared();
  jsxElementLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::jsxElementLinks_>, store_);
  jsxElementLinks_.setShared();
  containingSymbolLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::containingSymbolLinks_>, store_);
  containingSymbolLinks_.setShared();
  declarationLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::declarationLinks_>, store_);
  declarationLinks_.setShared();
  sourceFileLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::sourceFileLinks_>, store_);
  sourceFileLinks_.setShared();
  declarationFileLinks_.setOwnerLookup(&ownerKeyedLinks<&Checker::declarationFileLinks_>, store_);
  declarationFileLinks_.setShared();
  if (Checker* owner = store_->programOwner(); owner != nullptr) {
    mergedSymbols_.setProgramOwner(&owner->mergedSymbols_);
    symbolReferenceLinks_.setProgramOwner(&owner->symbolReferenceLinks_);
    signatureLinks_.setProgramOwner(&owner->signatureLinks_);
    symbolNodeLinks_.setProgramOwner(&owner->symbolNodeLinks_);
    typeNodeLinks_.setProgramOwner(&owner->typeNodeLinks_);
    valueSymbolLinks_.setProgramOwner(&owner->valueSymbolLinks_);
    aliasSymbolLinks_.setProgramOwner(&owner->aliasSymbolLinks_);
    deferredSymbolLinks_.setProgramOwner(&owner->deferredSymbolLinks_);
    mappedSymbolLinks_.setProgramOwner(&owner->mappedSymbolLinks_);
    reverseMappedSymbolLinks_.setProgramOwner(&owner->reverseMappedSymbolLinks_);
  }
}

// Another task can still read a method in an earlier file after inference compared two methods.
// Check their relative order after joining. Both reads can move earlier without changing the result.
bool Checker::storeObservationsAgree(const CheckerStore& store) {
  for (const auto& [uid, task] : store.tasks()) {
    for (auto [older, newer] : task->functionOrder_) {
      uint64_t first = older->load(std::memory_order_relaxed);
      // An indirect instantiation can hide a still earlier read. A zero
      // on either side invalidates a comparison, even if it didn't flip.
      if (first == 0 || first >= newer->load(std::memory_order_relaxed)) {
        return false;
      }
    }
  }
  // Overlapping cycles can give a symbol different variances depending on which file a task
  // checked first. Compare the finished measurements so no task sees another's provisional
  // result. Inference only distinguishes contravariant parameters (inferFromTypeArguments).
  struct Measurement {
    std::span<VarianceFlags const> first;
    bool compared = false;
    bool differs = false;
  };
  ankerl::unordered_dense::map<ast::Symbol*, Measurement> measurements;
  auto contravariant = [](VarianceFlags v) {
    return (v & VarianceFlags::VarianceMask) == VarianceFlags::Contravariant;
  };
  for (const auto& [uid, task] : store.tasks()) {
    bool agree = true;
    task->varianceLinks_.forEach([&](ast::Symbol* symbol, const VarianceLinks& links) {
      if (!agree || links.variances.empty()) {
        return;
      }
      auto [it, inserted] = measurements.try_emplace(symbol, Measurement{links.variances, links.compared});
      if (!inserted) {
        Measurement& m = it->second;
        m.compared |= links.compared;
        if (!std::ranges::equal(m.first, links.variances)) {
          m.differs = true;
          agree = std::ranges::equal(m.first, links.variances, {}, contravariant, contravariant);
        }
        if (m.compared && m.differs) {
          agree = false;
        }
      }
    });
    if (!agree) {
      return false;
    }
  }
  return true;
}

void Checker::initFromPrelude(const CheckerPrelude& prelude) {
  const Checker& src = prelude.checker();
  fileIndexMapPtr_ = src.fileIndexMapPtr_;
  preludeTypeCount_ = prelude.typeCount();
  preludeSignatureCount_ = prelude.signatureCount();
  preludeObjectFlags_.assign(prelude.objectFlags().begin(), prelude.objectFlags().end());
  preludeTypeOverlays_.assign(static_cast<size_t>(preludeTypeCount_) + 1, nullptr);
  preludeSigOverlays_.assign(static_cast<size_t>(preludeSignatureCount_) + 1, nullptr);

  initCommonOptions();

  typeCount_ = src.typeCount_;
  symbolCount_ = src.symbolCount_;
  signatureCount_ = src.signatureCount_;
  totalInstantiationCount_ = src.totalInstantiationCount_;
  // Tasks start one at a time, before any runs, so a plain maximum is enough here.
  interns_->memberLayoutCount_.store(std::max(interns_->memberLayoutCount_.load(std::memory_order_relaxed),
                                              src.interns_->memberLayoutCount_.load(std::memory_order_relaxed)),
                                     std::memory_order_relaxed);

  // Frozen global symbols and tables live in the prelude arena.
  globals_ = src.globals_;
  activeMergedSymbols_ = &src.mergedSymbols_;
  undefinedSymbol_ = src.undefinedSymbol_;
  argumentsSymbol_ = src.argumentsSymbol_;
  requireSymbol_ = src.requireSymbol_;
  unknownSymbol_ = src.unknownSymbol_;
  globalThisSymbol_ = src.globalThisSymbol_;
  globalNaNSymbol_ = src.globalNaNSymbol_;
  globalNaNSymbolResolved_ = src.globalNaNSymbolResolved_;
  primitiveTypeAliasSuggestions_ = src.primitiveTypeAliasSuggestions_;
  patternAmbientModules_ = src.patternAmbientModules_;
  patternAmbientModuleAugmentations_ = src.patternAmbientModuleAugmentations_;
  patternAmbientModuleAugmentationTargets_ = src.patternAmbientModuleAugmentationTargets_;

  nameResolver_ = createNameResolver();
  nameResolverForSuggestion_ = createNameResolverForSuggestion();

  // Frozen built-in types, mappers, signatures, index infos, and global types.
  reportUnreliableMapper_ = src.reportUnreliableMapper_;
  uniqueLiteralMapper_ = src.uniqueLiteralMapper_;
  reportUnmeasurableMapper_ = src.reportUnmeasurableMapper_;
  restrictiveMapper_ = src.restrictiveMapper_;
  permissiveMapper_ = src.permissiveMapper_;
  anyType_ = src.anyType_;
  autoType_ = src.autoType_;
  wildcardType_ = src.wildcardType_;
  blockedStringType_ = src.blockedStringType_;
  errorType_ = src.errorType_;
  unresolvedType_ = src.unresolvedType_;
  nonInferrableAnyType_ = src.nonInferrableAnyType_;
  intrinsicMarkerType_ = src.intrinsicMarkerType_;
  unknownType_ = src.unknownType_;
  undefinedType_ = src.undefinedType_;
  undefinedWideningType_ = src.undefinedWideningType_;
  missingType_ = src.missingType_;
  undefinedOrMissingType_ = src.undefinedOrMissingType_;
  optionalType_ = src.optionalType_;
  nullType_ = src.nullType_;
  nullWideningType_ = src.nullWideningType_;
  stringType_ = src.stringType_;
  numberType_ = src.numberType_;
  bigintType_ = src.bigintType_;
  regularFalseType_ = src.regularFalseType_;
  falseType_ = src.falseType_;
  regularTrueType_ = src.regularTrueType_;
  trueType_ = src.trueType_;
  booleanType_ = src.booleanType_;
  esSymbolType_ = src.esSymbolType_;
  voidType_ = src.voidType_;
  neverType_ = src.neverType_;
  silentNeverType_ = src.silentNeverType_;
  implicitNeverType_ = src.implicitNeverType_;
  unreachableNeverType_ = src.unreachableNeverType_;
  nonPrimitiveType_ = src.nonPrimitiveType_;
  stringOrNumberType_ = src.stringOrNumberType_;
  stringNumberSymbolType_ = src.stringNumberSymbolType_;
  numberOrBigIntType_ = src.numberOrBigIntType_;
  numericStringType_ = src.numericStringType_;
  templateConstraintType_ = src.templateConstraintType_;
  uniqueLiteralType_ = src.uniqueLiteralType_;
  emptyObjectType_ = src.emptyObjectType_;
  emptyJsxObjectType_ = src.emptyJsxObjectType_;
  emptyFreshJsxObjectType_ = src.emptyFreshJsxObjectType_;
  emptyTypeLiteralType_ = src.emptyTypeLiteralType_;
  unknownEmptyObjectType_ = src.unknownEmptyObjectType_;
  unknownUnionType_ = src.unknownUnionType_;
  emptyGenericType_ = src.emptyGenericType_;
  anyFunctionType_ = src.anyFunctionType_;
  noConstraintType_ = src.noConstraintType_;
  circularConstraintType_ = src.circularConstraintType_;
  resolvingDefaultType_ = src.resolvingDefaultType_;
  if (shareInstantiationMaps_) {
    // A marker is a type argument. Giving each task its own markers keeps the instantiations
    // used to measure variance in creation order, even when tasks measure the same symbol.
    initVarianceMarkers();
  } else {
    markerSuperType_ = src.markerSuperType_;
    markerSubType_ = src.markerSubType_;
    markerOtherType_ = src.markerOtherType_;
  }
  markerSuperTypeForCheck_ = src.markerSuperTypeForCheck_;
  varianceTypeParameter_ = src.varianceTypeParameter_;
  markerSubTypeForCheck_ = src.markerSubTypeForCheck_;
  noTypePredicate_ = src.noTypePredicate_;
  anySignature_ = src.anySignature_;
  unknownSignature_ = src.unknownSignature_;
  resolvingSignature_ = src.resolvingSignature_;
  silentNeverSignature_ = src.silentNeverSignature_;
  enumNumberIndexInfo_ = src.enumNumberIndexInfo_;
  anyBaseTypeIndexInfo_ = src.anyBaseTypeIndexInfo_;
  emptyStringType_ = src.emptyStringType_;
  zeroType_ = src.zeroType_;
  zeroBigIntType_ = src.zeroBigIntType_;
  typeofType_ = src.typeofType_;
  nanType_ = src.nanType_;

  globalObjectType_ = src.globalObjectType_;
  globalFunctionType_ = src.globalFunctionType_;
  globalCallableFunctionType_ = src.globalCallableFunctionType_;
  globalNewableFunctionType_ = src.globalNewableFunctionType_;
  globalArrayType_ = src.globalArrayType_;
  globalReadonlyArrayType_ = src.globalReadonlyArrayType_;
  globalStringType_ = src.globalStringType_;
  globalNumberType_ = src.globalNumberType_;
  globalBooleanType_ = src.globalBooleanType_;
  globalBigIntType_ = src.globalBigIntType_;
  globalESSymbolConstructorTypeSymbolResolved_ = src.globalESSymbolConstructorTypeSymbolResolved_;
  globalESSymbolConstructorTypeSymbol_ = src.globalESSymbolConstructorTypeSymbol_;
  globalESSymbolConstructorSymbol_ = src.globalESSymbolConstructorSymbol_;
  globalESSymbolConstructorSymbolResolved_ = src.globalESSymbolConstructorSymbolResolved_;
  globalPromiseConstructorSymbol_ = src.globalPromiseConstructorSymbol_;
  globalPromiseConstructorSymbolResolved_ = src.globalPromiseConstructorSymbolResolved_;
  globalPromiseConstructorSymbolChecked_ = src.globalPromiseConstructorSymbolChecked_;
  globalPromiseConstructorSymbolCheckedResolved_ = src.globalPromiseConstructorSymbolCheckedResolved_;
  globalESSymbolType_ = src.globalESSymbolType_;
  globalRegExpType_ = src.globalRegExpType_;
  globalThisType_ = src.globalThisType_;
  globalImportAttributesType_ = src.globalImportAttributesType_;
  globalAbstractModuleSourceType_ = src.globalAbstractModuleSourceType_;
  anyArrayType_ = src.anyArrayType_;
  autoArrayType_ = src.autoArrayType_;
  anyReadonlyArrayType_ = src.anyReadonlyArrayType_;

  // Seed startup intern/cache tables (typically ~20 entries total; mergedSymbols_ stays shared read-only). In store
  // mode the intern tables are the store's, which other tasks may already have added to, so entries are merged in.
  auto copyMap = [](auto& dst, const auto& s) {
    if (!s.empty()) {
      if (dst.empty()) {
        dst = s;
      } else {
        dst.insert(s.begin(), s.end());
      }
    }
  };
  interns_->stringLiteralTypes_.insertAll(src.interns_->stringLiteralTypes_);
  interns_->numberLiteralTypes_.insertAll(src.interns_->numberLiteralTypes_);
  interns_->bigintLiteralTypes_.insertAll(src.interns_->bigintLiteralTypes_);
  interns_->enumLiteralTypes_.insertAll(src.interns_->enumLiteralTypes_);
  interns_->enumNaNLiteralTypes_.insertAll(src.interns_->enumNaNLiteralTypes_);
  copyMap(enumRelation_, src.enumRelation_);
  interns_->moduleImportAttributesTypes_.insertAll(src.interns_->moduleImportAttributesTypes_);
  interns_->stringMappingTypes_.insertAll(src.interns_->stringMappingTypes_);
  interns_->templateLiteralTypes_.insertAll(src.interns_->templateLiteralTypes_);
  interns_->unionTypes_.insertAll(src.interns_->unionTypes_);
  copyMap(subtypeReductionCache_, src.subtypeReductionCache_);
  interns_->errorTypes_.insertAll(src.interns_->errorTypes_);
  interns_->tupleTypes_.insertAll(src.interns_->tupleTypes_);
  copyMap(globalTypeCache_, src.globalTypeCache_);
  copyMap(globalTypeAliasCache_, src.globalTypeAliasCache_);
  copyMap(contextFreeTypes_, src.contextFreeTypes_);
  interns_->patternForType_.insertAll(src.interns_->patternForType_);
  interns_->propertiesTypes_.insertAll(src.interns_->propertiesTypes_);
  interns_->indexedAccessTypes_.insertAll(src.interns_->indexedAccessTypes_);
  interns_->substitutionTypes_.insertAll(src.interns_->substitutionTypes_);
  interns_->reverseMappedCache_.insertAll(src.interns_->reverseMappedCache_);
  interns_->reverseHomomorphicMappedCache_.insertAll(src.interns_->reverseHomomorphicMappedCache_);
  copyMap(iterationTypesCache_, src.iterationTypesCache_);
  interns_->unionOfUnionTypes_.insertAll(src.interns_->unionOfUnionTypes_);
  interns_->intersectionTypes_.insertAll(src.interns_->intersectionTypes_);
  interns_->cachedTypes_.insertAll(src.interns_->cachedTypes_);
  interns_->unresolvedSymbols_.insertAll(src.interns_->unresolvedSymbols_);
  interns_->markerTypes_.insertAll(src.interns_->markerTypes_);
  interns_->signatureInstantiations_.insertAll(src.interns_->signatureInstantiations_);
  interns_->cachedSignatures_.insertAll(src.interns_->cachedSignatures_);
  interns_->undefinedProperties_.insertAll(src.interns_->undefinedProperties_);
  copyMap(nonExistentProperties_, src.nonExistentProperties_);
  interns_->uniqueESSymbolTypes_.insertAll(src.interns_->uniqueESSymbolTypes_);
  copyMap(identityRelation_.results, src.identityRelation_.results);
  copyMap(subtypeRelation_.results, src.subtypeRelation_.results);
  copyMap(strictSubtypeRelation_.results, src.strictSubtypeRelation_.results);
  copyMap(assignableRelation_.results, src.assignableRelation_.results);
  copyMap(comparableRelation_.results, src.comparableRelation_.results);
  interns_->memberLayoutCache_.insertAll(src.interns_->memberLayoutCache_);

  // Seed any link stores populated by initializeChecker() (mergedSymbols_ is read from prelude on miss).
  symbolReferenceLinks_.copyFromPrelude(src.symbolReferenceLinks_);
  nodeLinks_.copyFrom(src.nodeLinks_);
  signatureLinks_.copyFromPrelude(src.signatureLinks_);
  symbolNodeLinks_.copyFromPrelude(src.symbolNodeLinks_);
  typeNodeLinks_.copyFromPrelude(src.typeNodeLinks_);
  valueSymbolLinks_.copyFromPrelude(src.valueSymbolLinks_, [this](ValueSymbolLinks& dst, const ValueSymbolLinks& val) {
    dst = val;
    if (val.extra != nullptr) {
      dst.extra = arena_.make<ValueSymbolExtra>(*val.extra);
    }
  });
  aliasSymbolLinks_.copyFromPrelude(src.aliasSymbolLinks_);
  lateBoundLinks_.copyFrom(src.lateBoundLinks_);
  if (!src.typeAliasLinks_.empty()) {
    src.typeAliasLinks_.forEach([this](ast::Symbol* sym, const TypeAliasLinks& val) {
      TypeAliasLinks* dst = typeAliasLinks_.get(sym);
      *dst = val;
      if (val.instantiations != nullptr) {
        dst->instantiations = newInstantiationMap();
        dst->instantiations->insertAll(*val.instantiations);
      }
    });
  }
  declaredTypeLinks_.copyFrom(src.declaredTypeLinks_);
  spreadLinks_.copyFrom(src.spreadLinks_);
  if (!src.membersAndExportsLinks_.empty()) {
    src.membersAndExportsLinks_.forEach([this](ast::Symbol* sym, const MembersAndExportsLinks& val) {
      MembersAndExportsLinks* dst = membersAndExportsLinks_.get(sym);
      dst->tables[0] = val.tables[0] != nullptr ? val.tables[0]->clone(arena_) : nullptr;
      dst->tables[1] = val.tables[1] != nullptr ? val.tables[1]->clone(arena_) : nullptr;
    });
  }
  deferredSymbolLinks_.copyFromPrelude(src.deferredSymbolLinks_);
  mappedSymbolLinks_.copyFromPrelude(src.mappedSymbolLinks_);
  reverseMappedSymbolLinks_.copyFromPrelude(src.reverseMappedSymbolLinks_);
  if (!src.moduleSymbolLinks_.empty()) {
    src.moduleSymbolLinks_.forEach([this](ast::Symbol* sym, const ModuleSymbolLinks& val) {
      ModuleSymbolLinks* dst = moduleSymbolLinks_.get(sym);
      *dst = val;
      if (val.resolvedExports != nullptr) {
        dst->resolvedExports = val.resolvedExports->clone(arena_);
      }
    });
  }
  exportTypeLinks_.copyFrom(src.exportTypeLinks_);
  enumMemberLinks_.copyFrom(src.enumMemberLinks_);
  assertionLinks_.copyFrom(src.assertionLinks_);
  arrayLiteralLinks_.copyFrom(src.arrayLiteralLinks_);
  computedNameLinks_.copyFrom(src.computedNameLinks_);
  sourceFileLinks_.copyFrom(src.sourceFileLinks_);
  varianceLinks_.copyFrom(src.varianceLinks_);
  assignmentsMarked_ = src.assignmentsMarked_;
  markedAssignmentSymbolLinks_.copyFrom(src.markedAssignmentSymbolLinks_);
  switchStatementLinks_.copyFrom(src.switchStatementLinks_);
  jsxElementLinks_.copyFrom(src.jsxElementLinks_);
  containingSymbolLinks_.copyFrom(src.containingSymbolLinks_);
  declarationLinks_.copyFrom(src.declarationLinks_);
  declarationFileLinks_.copyFrom(src.declarationFileLinks_);

  src.diagnostics_.copyInto(diagnostics_);
  src.suggestionDiagnostics_.copyInto(suggestionDiagnostics_);
  for (std::string_view fn : src.unportedFunctions_) {
    recordNotPorted(fn);
  }
}

void Checker::registerCensusDupStats() {
#ifdef TSPP_CENSUS
  censusDup_.snapshotMaps = [this](census::CheckerDupStats& stats) {
    stats.tables[static_cast<size_t>(census::Table::UnionType)].totalMisses =
        static_cast<int64_t>(interns_->unionTypes_.size());
    stats.tables[static_cast<size_t>(census::Table::IntersectionType)].totalMisses =
        static_cast<int64_t>(interns_->intersectionTypes_.size());
    stats.tables[static_cast<size_t>(census::Table::CachedType)].totalMisses =
        static_cast<int64_t>(interns_->cachedTypes_.size());
    stats.tables[static_cast<size_t>(census::Table::Relation)].totalMisses =
        static_cast<int64_t>(identityRelation_.size() + subtypeRelation_.size() + strictSubtypeRelation_.size() +
                             assignableRelation_.size() + comparableRelation_.size());
    stats.tables[static_cast<size_t>(census::Table::SignatureInstantiation)].totalMisses =
        static_cast<int64_t>(interns_->signatureInstantiations_.size());
  };
  census::registerDupStats(&censusDup_);
#endif
}

bool Checker::hasPrivateOverlaySlow(const Type* t) const { return privateOverlays_.contains(t); }

const PreludeTypeOverlay* Checker::preludeOverlaySlow(const Type* t) const {
  if (!t->isPrelude()) {
    auto it = privateOverlays_.find(t);
    return it != privateOverlays_.end() ? it->second : nullptr;
  }
  TSPP_ASSERT(t->id <= preludeTypeCount_, "prelude type id out of range");
  return preludeTypeOverlays_[t->id];
}

const PreludeSignatureOverlay* Checker::preludeSigOverlaySlow(const Signature* s) const {
  TSPP_ASSERT(s->id <= preludeSignatureCount_, "prelude signature id out of range");
  return preludeSigOverlays_[s->id];
}

ObjectFlags Checker::preludeObjectFlagsSlow(const Type* t) const {
  if (!t->isPrelude()) {
    return privateOverlays_.at(t)->privateFlags;
  }
  TSPP_ASSERT(t->id <= preludeTypeCount_, "prelude type id out of range");
  return preludeObjectFlags_[t->id];
}

void Checker::addPreludeObjectFlagsSlow(Type* t, ObjectFlags flags) {
  if (!t->isPrelude()) {
    privateOverlays_.at(t)->privateFlags |= flags;
    return;
  }
  TSPP_ASSERT(t->id <= preludeTypeCount_, "prelude type id out of range");
  preludeObjectFlags_[t->id] |= flags;
}

void Checker::clearPreludeObjectFlagsSlow(Type* t, ObjectFlags flags) {
  if (!t->isPrelude()) {
    privateOverlays_.at(t)->privateFlags &= ~flags;
    return;
  }
  TSPP_ASSERT(t->id <= preludeTypeCount_, "prelude type id out of range");
  preludeObjectFlags_[t->id] &= ~flags;
}

const StructuredTypeExtra* Checker::preludeStructuredExtraSlow(const StructuredType* t) const {
  if (const PreludeTypeOverlay* ov = preludeOverlaySlow(t); ov != nullptr) {
    return ov->extra;
  }
  return t->extra;
}

StructuredTypeExtra* Checker::ensurePreludeStructuredExtraSlow(StructuredType* t) {
  PreludeTypeOverlay* ov = ensurePreludeOverlay(t);
  if (ov->extra == nullptr) {
    ov->extra = arena_.make<StructuredTypeExtra>();
  } else if (t->isPrelude() && ov->extra == t->extra) {
    ov->extra = arena_.make<StructuredTypeExtra>(*ov->extra);
  }
  return ov->extra;
}

ast::SymbolTable* Checker::preludeStructuredMembersSlow(const StructuredType* t) const {
  if (const PreludeTypeOverlay* ov = preludeOverlaySlow(t); ov != nullptr) {
    return ov->members;
  }
  return t->members;
}

std::span<ast::Symbol*> Checker::preludeStructuredPropertiesSlow(const StructuredType* t) const {
  if (const PreludeTypeOverlay* ov = preludeOverlaySlow(t); ov != nullptr) {
    return ov->properties;
  }
  return t->properties;
}

std::span<ast::Symbol*> Checker::ensureMutablePreludeStructuredPropertiesSlow(StructuredType* t) {
  PreludeTypeOverlay* ov = ensurePreludeOverlay(t);
  if (t->isPrelude() && !ov->properties.empty() && ov->properties.data() == t->properties.data()) {
    ov->properties = arena_.copyArray<ast::Symbol*>(ov->properties);
  }
  return ov->properties;
}

std::span<Type* const> Checker::preludeResolvedTypeArgumentsSlow(const TypeReference* t) const {
  if (const PreludeTypeOverlay* ov = preludeOverlaySlow(t); ov != nullptr) {
    return ov->resolvedTypeArguments;
  }
  return t->resolvedTypeArguments;
}

LazyState* Checker::preludeTypeRefLazySlow(const TypeReference* t) const {
  if (const PreludeTypeOverlay* ov = preludeOverlaySlow(t); ov != nullptr) {
    return ov->lazy;
  }
  return t->lazy;
}

LazyState* Checker::ensureMutablePreludeTypeRefLazySlow(TypeReference* t) {
  PreludeTypeOverlay* ov = ensurePreludeOverlay(t);
  if (t->isPrelude() && ov->lazy != nullptr && ov->lazy == t->lazy) {
    ov->lazy = arena_.make<LazyState>(*t->lazy);
  }
  return ov->lazy;
}

const InstantiationMap* Checker::preludeInstantiationsSlow(const ObjectType* t) const {
  if (const PreludeTypeOverlay* ov = preludeOverlaySlow(t); ov != nullptr && ov->instantiations != nullptr) {
    return ov->instantiations;
  }
  return loadField(t->instantiations);
}

InstantiationMap& Checker::ensurePreludeInstantiationsSlow(ObjectType* t) {
  PreludeTypeOverlay* ov = ensurePreludeOverlay(t);
  if (ov->instantiations == nullptr) {
    ov->instantiations = newInstantiationMap();
    // Only a frozen map can be enumerated while other tasks are running.
    if (t->isPrelude() && t->instantiations != nullptr) {
      ov->instantiations->insertAll(*t->instantiations);
    }
  }
  return *ov->instantiations;
}

ast::SymbolTable* Checker::ensurePreludeUnionPropertyCacheSlow(UnionOrIntersectionType* t, bool withoutAugment) {
  PreludeTypeOverlay* ov = ensurePreludeOverlay(t);
  ast::SymbolTable*& slot = withoutAugment ? ov->propertyCacheWithoutFunctionPropertyAugment : ov->propertyCache;
  if (slot == nullptr) {
    slot = ast::newSymbolTable(arena_);
  } else if (t->isPrelude() &&
             slot == (withoutAugment ? t->propertyCacheWithoutFunctionPropertyAugment : t->propertyCache)) {
    slot = slot->clone(arena_);
  }
  return slot;
}

InstantiationMap& Checker::ensurePreludeConditionalInstantiationsSlow(ConditionalRoot* root) {
  InstantiationMap*& slot = preludeConditionalInstantiations_[root];
  if (slot == nullptr) {
    slot = newInstantiationMap();
    if (root->instantiations != nullptr) {
      slot->insertAll(*root->instantiations);
    }
  }
  return *slot;
}

SignatureFlags Checker::preludeSignatureFlagsSlow(const Signature* s) const {
  if (const PreludeSignatureOverlay* ov = preludeSigOverlaySlow(s); ov != nullptr) {
    return ov->flags;
  }
  return s->flags;
}

Type* Checker::preludeSignatureResolvedReturnTypeSlow(const Signature* s) const {
  if (const PreludeSignatureOverlay* ov = preludeSigOverlaySlow(s); ov != nullptr) {
    return ov->resolvedReturnType;
  }
  return s->resolvedReturnType;
}

int32_t Checker::preludeSignatureResolvedMinArgumentCountSlow(const Signature* s) const {
  if (const PreludeSignatureOverlay* ov = preludeSigOverlaySlow(s); ov != nullptr) {
    return ov->resolvedMinArgumentCount;
  }
  return s->resolvedMinArgumentCount;
}

const SignatureExtra* Checker::preludeSignatureExtraSlow(const Signature* s) const {
  if (const PreludeSignatureOverlay* ov = preludeSigOverlaySlow(s); ov != nullptr) {
    return ov->extra;
  }
  return s->extra;
}

PreludeTypeOverlay* Checker::ensurePreludeOverlay(Type* t) {
  if (!t->isPrelude()) {
    return privateOverlays_.at(t);
  }
  PreludeTypeOverlay*& slot = preludeTypeOverlays_[t->id];
  if (slot != nullptr) {
    return slot;
  }
  PreludeTypeOverlay* ov = arena_.make<PreludeTypeOverlay>();
  snapshotOverlay(ov, t);
  slot = ov;
  return ov;
}

// The prelude is frozen. When a wait cycle forces a task to resolve a live type privately, take
// only groups that were already published. Copying an unfinished span and then clearing it would
// race the task filling it. Individual lazy fields have their own atomic publication.
void Checker::snapshotOverlay(PreludeTypeOverlay* ov, Type* t) {
  bool frozen = t->isPrelude();
  uint16_t lazy = t->lazyObjectFlags.load(std::memory_order_acquire);
  bool membersReady = frozen || (lazy & lazyObjectFlagBits(ObjectFlags::MembersComplete)) != 0;
  if (!frozen) {
    ov->privateFlags = t->allObjectFlags() & ~(ObjectFlags::MembersClaimed | ObjectFlags::MembersComplete);
    if (!membersReady) {
      ov->privateFlags &= ~ObjectFlags::MembersResolved;
    }
  }
  if (t->kind == TypeKind::Literal) {
    ov->freshType = loadField(t->asLiteralType()->freshType);
  }
  if (ConstrainedType* c = t->asConstrainedType(); c != nullptr) {
    ov->resolvedBaseConstraint = loadField(c->resolvedBaseConstraint);
  }
  if (TypeReference* r = t->asTypeReference(); r != nullptr) {
    if (frozen || r->node == nullptr || (lazy & Type::kTypeArgumentsCompleteBit) != 0) {
      ov->resolvedTypeArguments = r->resolvedTypeArguments;
    }
    if (membersReady) {
      ov->lazy = r->lazy;
    }
  }
  if (StructuredType* s = t->asStructuredType(); s != nullptr && membersReady) {
    ov->members = loadField(s->members);
    ov->extra = s->extra;
    if (frozen) {
      ov->properties = s->properties;
    } else {
      if (ov->extra != nullptr) {
        ov->extra = arena_.make<StructuredTypeExtra>(*ov->extra);
      }
      if (LazyState* state = ov->lazy; state != nullptr) {
        // Even a completed layout can still be populating its property array. Resolve the slots locally.
        ov->lazy = arena_.make<LazyState>();
        ov->lazy->layout = state->layout;
        ov->lazy->mapper = state->mapper;
        ov->lazy->baseTypes = state->baseTypes;
      } else {
        ov->properties = arena_.copyArray<ast::Symbol*>(s->properties);
      }
    }
  }
  if (InterfaceType* iface = t->asInterfaceType(); iface != nullptr) {
    ov->thisType = loadField(iface->thisType);
    ov->resolvedBaseConstructorType = loadField(iface->resolvedBaseConstructorType);
    if (frozen || (lazy & Type::kBaseTypesCompleteBit) != 0) {
      ov->baseTypesResolved = iface->baseTypesResolved;
      ov->resolvedBaseTypes = iface->resolvedBaseTypes;
    }
    if (frozen || iface->declaredMembersState.load(std::memory_order_acquire) == 2) {
      ov->declaredMembersResolved = iface->declaredMembersResolved;
      ov->declaredMembers = iface->declaredMembers;
      ov->declaredCallSignatures = iface->declaredCallSignatures;
      ov->declaredConstructSignatures = iface->declaredConstructSignatures;
      ov->declaredIndexInfos = iface->declaredIndexInfos;
    }
  }
  if (UnionOrIntersectionType* uo = t->asUnionOrIntersectionType(); uo != nullptr) {
    if (frozen) {
      ov->propertyCache = uo->propertyCache;
      ov->propertyCacheWithoutFunctionPropertyAugment = uo->propertyCacheWithoutFunctionPropertyAugment;
    }
    if (frozen || (lazy & Type::kUnionPropertiesCompleteBit) != 0) {
      ov->resolvedProperties = uo->resolvedProperties;
    }
  }
  if (t->kind == TypeKind::Union) {
    UnionType* u = t->asUnionType();
    ov->resolvedReducedType = loadField(u->resolvedReducedType);
    ov->unionRegularType = loadField(u->regularType);
    if (frozen || (lazy & Type::kKeyPropertyCompleteBit) != 0) {
      ov->keyPropertyName = u->keyPropertyName;
    }
  } else if (t->kind == TypeKind::Intersection) {
    IntersectionType* inter = t->asIntersectionType();
    ov->resolvedApparentType = loadField(inter->resolvedApparentType);
    ov->uniqueLiteralFilledInstantiation = loadField(inter->uniqueLiteralFilledInstantiation);
  } else if (t->kind == TypeKind::TypeParameter) {
    TypeParameter* tp = t->asTypeParameter();
    ov->tpConstraint = loadField(tp->constraint);
    ov->resolvedDefaultType = loadField(tp->resolvedDefaultType);
    ov->distributedType = loadField(tp->distributedType);
  } else if (t->kind == TypeKind::Mapped) {
    MappedType* m = t->asMappedType();
    ov->mappedTypeParameter = loadField(m->typeParameter);
    ov->mappedConstraintType = loadField(m->constraintType);
    ov->mappedNameType = loadField(m->nameType);
    ov->mappedTemplateType = loadField(m->templateType);
    ov->mappedModifiersType = loadField(m->modifiersType);
    ov->resolvedApparentType = loadField(m->resolvedApparentType);
    ov->containsError = loadField(m->containsError);
  } else if (t->kind == TypeKind::EvolvingArray) {
    ov->finalArrayType = loadField(t->asEvolvingArrayType()->finalArrayType);
  } else if (t->kind == TypeKind::IndexedAccess) {
    ov->resolvedConstraint = loadField(t->asIndexedAccessType()->resolvedConstraint);
  } else if (t->kind == TypeKind::Conditional) {
    ConditionalType* cond = t->asConditionalType();
    ov->resolvedTrueType = loadField(cond->resolvedTrueType);
    ov->resolvedFalseType = loadField(cond->resolvedFalseType);
    ov->resolvedInferredTrueType = loadField(cond->resolvedInferredTrueType);
    ov->resolvedDefaultConstraint = loadField(cond->resolvedDefaultConstraint);
    ov->resolvedConstraintOfDistributive = loadField(cond->resolvedConstraintOfDistributive);
    ov->combinedMapper = loadField(cond->combinedMapper);
  }
}

// Store mode: this task needs t's members while another task resolves them, and waiting would never end (that task
// waits, directly or not, for a group this task holds). As one checker would when it re-enters a cycle, this task
// resolves t's members itself, but into an overlay of its own: it never writes the shared type, and the other task's
// result, when it completes, does not change what this task already saw. The result depends on which task got there
// first, so the program checks again after all tasks finish.
PreludeTypeOverlay* Checker::privatizeType(Type* t) {
  if (auto it = privateOverlays_.find(t); it != privateOverlays_.end()) {
    return it->second;
  }
  PreludeTypeOverlay* ov = arena_.make<PreludeTypeOverlay>();
  snapshotOverlay(ov, t);
  privateOverlays_[t] = ov;
  hasPrivateOverlays_ = true;
  std::atomic_ref(t->overlayBits).fetch_or(Type::kPrivateOverlay, std::memory_order_relaxed);
  ++privatizedTypes_;
  return ov;
}

void Checker::privatizeTypeMembers(Type* t) {
  PreludeTypeOverlay* ov = privatizeType(t);
  ov->members = nullptr;
  ov->properties = {};
  ov->extra = nullptr;
  ov->lazy = nullptr;
  ov->privateFlags &= ~ObjectFlags::MembersResolved;
}

PreludeSignatureOverlay* Checker::ensurePreludeSigOverlay(Signature* s) {
  TSPP_ASSERT(isPreludeSignature(s), "ensurePreludeSigOverlay called on non-prelude signature");
  PreludeSignatureOverlay*& slot = preludeSigOverlays_[s->id];
  if (slot != nullptr) {
    return slot;
  }
  PreludeSignatureOverlay* ov = arena_.make<PreludeSignatureOverlay>();
  ov->flags = s->flags;
  ov->resolvedMinArgumentCount = s->resolvedMinArgumentCount;
  ov->resolvedReturnType = s->resolvedReturnType;
  ov->extra = s->extra;
  slot = ov;
  return ov;
}

#ifdef TSPP_CENSUS
void Checker::censusCheckOnceSymbol(ast::Symbol* symbol) const {
  if (censusFile_ == nullptr || symbol == nullptr || symbol->declarations().empty()) {
    return;
  }
  ast::SourceFile* declFile = ast::getSourceFileOfNode(symbol->declarations()[0]);
  if (declFile != nullptr && declFile != censusFile_) {
    TSPP_CENSUS_RECORD(CheckOnceCrossFile);
  }
}

void Checker::censusCheckDiagnostic(const ast::DiagnosticPtr& diagnostic) const {
  if (censusFile_ == nullptr || diagnostic == nullptr || diagnostic->file() == nullptr ||
      diagnostic->file() == censusFile_) {
    return;
  }
  auto curIt = fileIndexMap().find(censusFile_);
  auto diagIt = fileIndexMap().find(diagnostic->file());
  if (curIt != fileIndexMap().end() && diagIt != fileIndexMap().end() && diagIt->second < curIt->second) {
    TSPP_CENSUS_RECORD(EarlierFileDiagnostic);
  }
}
#endif

size_t Checker::linkStoreBytes() const {
  return mergedSymbols_.bytesAllocated() + symbolReferenceLinks_.bytesAllocated() + nodeLinks_.bytesAllocated() +
         signatureLinks_.bytesAllocated() + symbolNodeLinks_.bytesAllocated() + typeNodeLinks_.bytesAllocated() +
         valueSymbolLinks_.bytesAllocated() + aliasSymbolLinks_.bytesAllocated() + lateBoundLinks_.bytesAllocated() +
         typeAliasLinks_.bytesAllocated() + declaredTypeLinks_.bytesAllocated() + spreadLinks_.bytesAllocated() +
         membersAndExportsLinks_.bytesAllocated() + deferredSymbolLinks_.bytesAllocated() +
         mappedSymbolLinks_.bytesAllocated() + reverseMappedSymbolLinks_.bytesAllocated() +
         moduleSymbolLinks_.bytesAllocated() + exportTypeLinks_.bytesAllocated() + enumMemberLinks_.bytesAllocated() +
         assertionLinks_.bytesAllocated() + arrayLiteralLinks_.bytesAllocated() + computedNameLinks_.bytesAllocated() +
         sourceFileLinks_.bytesAllocated() + varianceLinks_.bytesAllocated() +
         markedAssignmentSymbolLinks_.bytesAllocated() + switchStatementLinks_.bytesAllocated() +
         jsxElementLinks_.bytesAllocated() + containingSymbolLinks_.bytesAllocated() +
         declarationLinks_.bytesAllocated() + declarationFileLinks_.bytesAllocated();
}

void Checker::recordNotPorted(std::string_view fn) {
  if (!unportedSet_.contains(fn)) {
    // Some markers are built at run time, so the checker keeps its own copy.
    std::string_view owned = arena_.copyString(fn);
    unportedSet_.insert(owned);
    unportedFunctions_.push_back(owned);
  }
}

Type* Checker::instantiateType(Type* t, TypeMapper* mapper) { return instantiateTypeWithAlias(t, mapper, nullptr); }

SignatureExtra* Checker::ensureSignatureExtra(Signature* s) {
  if (isPreludeSignature(s)) [[unlikely]] {
    PreludeSignatureOverlay* ov = ensurePreludeSigOverlay(s);
    if (ov->extra == nullptr || ov->extra == s->extra) {
      SignatureExtra* copy = arena_.make<SignatureExtra>();
      if (s->extra != nullptr) {
        *copy = *s->extra;
      }
      ov->extra = copy;
    }
    return ov->extra;
  }
  // Installed once: tasks on other threads may reach the signature at the same time.
  std::atomic_ref ref(s->extra);
  if (SignatureExtra* cur = ref.load(std::memory_order_acquire); cur == nullptr) {
    SignatureExtra* fresh = arena_.make<SignatureExtra>();
    ref.compare_exchange_strong(cur, fresh, std::memory_order_acq_rel, std::memory_order_acquire);
  }
  return ref.load(std::memory_order_acquire);
}

void Checker::setSignatureTypeParameters(Signature* s, std::span<Type* const> types) {
  if (!types.empty() || signatureExtra(s) != nullptr) {
    ensureSignatureExtra(s)->typeParameters = arena_.copyArray(types);
  }
}

void Checker::setSignatureThisParameter(Signature* s, ast::Symbol* parameter) {
  if (parameter != nullptr || signatureExtra(s) != nullptr) {
    ensureSignatureExtra(s)->thisParameter = parameter;
  }
}

TypePredicate* Checker::getSignatureResolvedTypePredicate(Signature* s) const {
  if (isPreludeSignature(s) ? core::hasFlag(signatureFlags(s), SignatureFlags::NoTypePredicate)
                            : s->noTypePredicate.load(std::memory_order_acquire)) {
    return noTypePredicate_;
  }
  const SignatureExtra* extra = signatureExtra(s);
  return extra == nullptr ? nullptr : loadField(extra->resolvedTypePredicate);
}

void Checker::setSignatureResolvedTypePredicate(Signature* s, TypePredicate* predicate) {
  bool none = predicate != nullptr && predicate == noTypePredicate_;
  if (isPreludeSignature(s)) {
    clearSignatureFlags(s, SignatureFlags::NoTypePredicate);
    if (none) {
      addSignatureFlags(s, SignatureFlags::NoTypePredicate);
    }
  } else {
    s->noTypePredicate.store(none, std::memory_order_release);
  }
  if (none) {
    predicate = nullptr;
  }
  if (predicate != nullptr || signatureExtra(s) != nullptr) {
    storeField(ensureSignatureExtra(s)->resolvedTypePredicate, predicate);
  }
}

Type* Checker::reportUnreliableWorker(Type* t) {
  if (t == markerSuperType_ || t == markerSubType_ || t == markerOtherType_) {
    reliabilityFlags_ |= RelationComparisonResult::ReportsUnreliable;
  }
  return t;
}

Type* Checker::reportUnmeasurableWorker(Type* t) {
  if (t == markerSuperType_ || t == markerSubType_ || t == markerOtherType_) {
    reliabilityFlags_ |= RelationComparisonResult::ReportsUnmeasurable;
  }
  return t;
}

ast::Symbol* Checker::getGlobalTypeAliasSymbol(std::string_view name, size_t arity, bool reportErrors) {
  ast::Symbol* symbol = getGlobalSymbol(name, ast::SymbolFlags::TypeAlias,
                                        reportErrors ? &diagnostics::Cannot_find_global_type_0 : nullptr);
  if (symbol == nullptr) {
    return nullptr;
  }
  // Resolve the declared type of the symbol. This resolves type parameters for the type alias so that we can check
  // arity.
  getDeclaredTypeOfSymbol(symbol);
  if (cachedTypeAliasParameters(symbol).size() != arity) {
    if (reportErrors) {
      auto decls = symbol->declarations();
      auto decl = std::ranges::find_if(decls, [](ast::Node* d) { return ast::isTypeAliasDeclaration(d); });
      error(decl != decls.end() ? *decl : nullptr, diagnostics::Global_type_0_must_have_1_type_parameter_s,
            {std::string(ast::symbolName(symbol)), std::to_string(arity)});
    }
    return nullptr;
  }
  return symbol;
}

// Go memoizes each global type alias resolver (getGlobalTypeAliasResolver); the cache is keyed the same way here.
ast::Symbol* Checker::getGlobalTypeAliasSymbolCached(std::string_view name, size_t arity, bool reportErrors) {
  std::string key = std::string(name) + "/" + std::to_string(arity) + (reportErrors ? "!" : "");
  if (auto it = globalTypeAliasCache_.find(key); it != globalTypeAliasCache_.end()) {
    return it->second;
  }
  ast::Symbol* symbol = getGlobalTypeAliasSymbol(name, arity, reportErrors);
  globalTypeAliasCache_[key] = symbol;
  return symbol;
}

ast::Symbol* Checker::getGlobalNonNullableTypeAliasOrNil() {
  return getGlobalTypeAliasSymbolCached("NonNullable", 1 /*arity*/, false /*reportErrors*/);
}

ast::Symbol* Checker::getGlobalRecordSymbol() {
  return getGlobalTypeAliasSymbolCached("Record", 2 /*arity*/, true /*reportErrors*/);
}

ast::Symbol* Checker::getGlobalOmitSymbol() {
  return getGlobalTypeAliasSymbolCached("Omit", 2 /*arity*/, true /*reportErrors*/);
}

ast::Symbol* Checker::getGlobalExtractSymbol() {
  return getGlobalTypeAliasSymbolCached("Extract", 2 /*arity*/, true /*reportErrors*/);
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

Type* Checker::getGlobalTypeCached(std::string_view name, size_t arity, bool reportErrors) {
  std::string key = std::string(name) + "/" + std::to_string(arity) + (reportErrors ? "!" : "");
  if (auto it = globalTypeCache_.find(key); it != globalTypeCache_.end()) {
    return it->second;
  }
  Type* t = getGlobalType(name, arity, reportErrors);
  globalTypeCache_[key] = t;
  return t;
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

void Checker::mergePatternAmbientModules() {
  ankerl::unordered_dense::map<std::string_view, std::vector<size_t>> groupsByPattern;
  std::vector<ast::PatternAmbientModule> grouped;
  grouped.reserve(patternAmbientModules_.size());
  for (const ast::PatternAmbientModule& mod : patternAmbientModules_) {
    Type* attributesType = getTypeOfModuleImportAttributes(mod.symbol);
    int64_t groupIndex = -1;
    if (auto it = groupsByPattern.find(mod.pattern.text); it != groupsByPattern.end()) {
      for (size_t idx : it->second) {
        if (isTypeIdenticalTo(attributesType, getTypeOfModuleImportAttributes(grouped[idx].symbol))) {
          groupIndex = static_cast<int64_t>(idx);
          break;
        }
      }
    }
    if (groupIndex == -1) {
      groupsByPattern[mod.pattern.text].push_back(grouped.size());
      grouped.push_back(ast::PatternAmbientModule{mod.pattern, mod.symbol});
    } else {
      grouped[static_cast<size_t>(groupIndex)].symbol =
          mergeSymbol(grouped[static_cast<size_t>(groupIndex)].symbol, mod.symbol, false /*unidirectional*/);
    }
  }
  for (const ast::PatternAmbientModule& mod : patternAmbientModules_) {
    if (globals_->get(mod.symbol->name()) != nullptr) {
      globals_->set(arena_, mod.symbol->name(), getMergedSymbol(mod.symbol));
    }
  }
  patternAmbientModules_ = std::move(grouped);
}

void Checker::mergeModuleAugmentation(ast::Node* moduleName) {
  ast::Node* moduleNode = moduleName->parent;
  ast::ModuleDeclaration* moduleAugmentation = moduleNode->asModuleDeclaration();
  if (moduleAugmentation->symbol->declarations()[0] != moduleNode) {
    return;
  }
  if (ast::isGlobalScopeAugmentation(moduleNode)) {
    mergeSymbolTable(globals_, moduleAugmentation->symbol->exports(), false /*unidirectional*/, nullptr);
  } else {
    const diagnostics::Message* moduleNotFoundError = nullptr;
    if (!core::hasFlag(moduleName->parent->parent->flags, ast::NodeFlags::Ambient)) {
      moduleNotFoundError = &diagnostics::Invalid_module_name_in_augmentation_module_0_cannot_be_found;
    }
    ast::Symbol* mainModule = resolveExternalModuleNameWorker(
        moduleName, moduleName, moduleNotFoundError, false /*ignoreErrors*/, true /*isForAugmentation*/, nullptr);
    if (mainModule == nullptr) {
      return;
    }
    mainModule = resolveExternalModuleSymbol(mainModule, false /*dontResolveAlias*/);
    if (core::hasFlag(mainModule->flags(), ast::SymbolFlags::Namespace)) {
      bool isPatternTarget = std::ranges::any_of(patternAmbientModules_, [this, mainModule](const auto& mod) {
        return mainModule == getMergedSymbol(mod.symbol);
      });
      if (isPatternTarget) {
        ast::Symbol* merged = mergeSymbol(moduleAugmentation->symbol, mainModule, true /*unidirectional*/);
        if (patternAmbientModuleAugmentations_ == nullptr) {
          patternAmbientModuleAugmentations_ = ast::newSymbolTable(arena_);
        }
        if (patternAmbientModuleAugmentationTargets_ == nullptr) {
          patternAmbientModuleAugmentationTargets_ = ast::newSymbolTable(arena_);
        }
        patternAmbientModuleAugmentations_->set(arena_, moduleName->text(), merged);
        patternAmbientModuleAugmentationTargets_->set(arena_, moduleName->text(), mainModule);
      } else {
        if (ast::symbolTableGet(mainModule->exports(), ast::internalSymbolNameExportStar) != nullptr &&
            moduleAugmentation->symbol->exports() != nullptr && moduleAugmentation->symbol->exports()->size() != 0) {
          ast::SymbolTable* resolvedExports =
              getResolvedMembersOrExportsOfSymbol(mainModule, MembersOrExportsResolutionKind::ResolvedExports);
          ast::SymbolTable* augExports = moduleAugmentation->symbol->exports();
          for (size_t i = 0; i < augExports->size(); ++i) {
            std::string_view key = augExports->keyAt(i);
            ast::Symbol* value = augExports->symbolAt(i);
            if (ast::symbolTableGet(resolvedExports, key) != nullptr &&
                ast::symbolTableGet(mainModule->exports(), key) == nullptr) {
              mergeSymbol(ast::symbolTableGet(resolvedExports, key), value, false /*unidirectional*/);
            }
          }
        }
        mergeSymbol(mainModule, moduleAugmentation->symbol, false /*unidirectional*/);
      }
    } else {
      error(moduleName, diagnostics::Cannot_augment_module_0_because_it_resolves_to_a_non_module_entity,
            {std::string(moduleName->text())});
    }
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
  const NodeLinks* links = nodeLinks_.tryGet(node);
  return links != nullptr ? links->declarationRequiresScopeChange : core::Tristate::Unknown;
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
      ast::Symbol* classSymbol = getSymbolOfDeclaration(location->parent);
      if (classSymbol == nullptr) {
        break;
      }
      // Check to see if a static member exists.
      Type* constructorType = getTypeOfSymbol(classSymbol);
      if (getPropertyOfType(constructorType, name) != nullptr) {
        error(errorLocation, diagnostics::Cannot_find_name_0_Did_you_mean_the_static_member_1_0,
              {std::string(name), symbolToString(classSymbol)});
        return true;
      }
      // No static member is present.
      // Check if we're in an instance method and look for a relevant instance member.
      if (location == container && !ast::isStatic(location)) {
        Type* instanceType = interfaceThisType(getDeclaredTypeOfSymbol(classSymbol)->asInterfaceType());
        if (getPropertyOfType(instanceType, name) != nullptr) {
          error(errorLocation, diagnostics::Cannot_find_name_0_Did_you_mean_the_instance_member_this_0,
                {std::string(name)});
          return true;
        }
      }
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
        std::string_view propName = parent->asQualifiedName()->right->text();
        ast::Symbol* propType = getPropertyOfType(getDeclaredTypeOfSymbol(symbol), propName);
        if (propType != nullptr) {
          error(
              parent,
              diagnostics::
                  Cannot_access_0_1_because_0_is_a_type_but_not_a_namespace_Did_you_mean_to_retrieve_the_type_of_the_property_1_in_0_with_0_1,
              {std::string(name), std::string(propName)});
          return true;
        }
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
           allTypesAssignableToKindEx(t, TypeFlags::StringOrNumberLiteral, true /*strict*/);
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
  auto getCandidateName = [this, meaning](ast::Symbol* candidate) -> std::string_view {
    std::string_view candidateName = ast::symbolName(candidate);
    if (candidateName.empty() || candidateName[0] == '"' || candidateName[0] == '\xFE') {
      return {};
    }
    if (core::hasFlag(candidate->flags(), meaning)) {
      return candidateName;
    }
    if (core::hasFlag(candidate->flags(), ast::SymbolFlags::Alias)) {
      ast::Symbol* alias = tryResolveAlias(candidate);
      if (alias != nullptr && core::hasFlag(alias->flags(), meaning)) {
        return candidateName;
      }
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
    if (ast::Node* typeOnlyDeclaration = getTypeOnlyAliasDeclarationEx(result, ast::SymbolFlags::Value);
        typeOnlyDeclaration != nullptr) {
      bool isExport = typeOnlyDeclaration->kind == ast::Kind::ExportSpecifier ||
                      typeOnlyDeclaration->kind == ast::Kind::ExportDeclaration ||
                      typeOnlyDeclaration->kind == ast::Kind::NamespaceExport;
      const diagnostics::Message& message =
          isExport ? diagnostics::X_0_cannot_be_used_as_a_value_because_it_was_exported_using_export_type
                   : diagnostics::X_0_cannot_be_used_as_a_value_because_it_was_imported_using_import_type;
      addTypeOnlyDeclarationRelatedInfo(error(errorLocation, message, {std::string(name)}), typeOnlyDeclaration, name);
    }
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
                   ast::Node* propName = declaration->name();
                   if (ast::isIdentifier(propName) || ast::isPrivateIdentifier(propName)) {
                     Type* t = getTypeOfSymbol(getSymbolOfDeclaration(declaration));
                     std::vector<ast::Node*> staticBlocks;
                     for (ast::Node* member : declaration->parent->members()) {
                       if (ast::isClassStaticBlockDeclaration(member)) {
                         staticBlocks.push_back(member);
                       }
                     }
                     if (isPropertyInitializedInStaticBlocks(propName, t, staticBlocks, declaration->parent->pos(),
                                                             current->pos())) {
                       return ast::FindAncestorResult::True;
                     }
                   }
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

ast::Node* Checker::getTypeOnlyAliasDeclaration(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
    resolveAlias(symbol);
    const AliasSymbolLinks* links = aliasSymbolLinks_.tryGet(symbol);
    return links != nullptr ? loadField(links->typeOnlyDeclaration) : nullptr;
  }
  return nullptr;
}

ast::Node* Checker::getTypeOnlyAliasDeclarationEx(ast::Symbol* symbol, ast::SymbolFlags meaning) {
  while (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias) && !core::hasFlag(symbol->flags(), meaning)) {
    ast::Symbol* resolved = resolveAlias(symbol);
    if (const AliasSymbolLinks* links = aliasSymbolLinks_.tryGet(symbol)) {
      if (ast::Node* declaration = loadField(links->typeOnlyDeclaration)) {
        return declaration;
      }
    }
    symbol = resolved;
  }
  return nullptr;
}

ast::Symbol* Checker::getImmediateAliasedSymbol(ast::Symbol* symbol) {
  TSPP_ASSERT(core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias), "Should only get Alias here.");
  AliasSymbolLinks* links = aliasSymbolLinks_.get(symbol);
  if (ast::Symbol* target = loadField(links->immediateTarget)) {
    return target;
  }
  ast::Node* node = getDeclarationOfAliasSymbol(symbol);
  TSPP_ASSERT(node != nullptr, "Unexpected nil in getImmediateAliasedSymbol");
  return publishOnce(links->immediateTarget, getTargetOfAliasDeclaration(node, true /*dontRecursivelyResolve*/));
}

ast::DiagnosticPtr Checker::addTypeOnlyDeclarationRelatedInfo(ast::DiagnosticPtr diagnostic,
                                                              ast::Node* typeOnlyDeclaration, std::string_view name) {
  if (typeOnlyDeclaration == nullptr) {
    return diagnostic;
  }
  bool isExport = ast::isExportSpecifier(typeOnlyDeclaration) || ast::isExportDeclaration(typeOnlyDeclaration) ||
                  ast::isNamespaceExport(typeOnlyDeclaration);
  diagnostic->addRelatedInfo(newDiagnosticForNode(
      typeOnlyDeclaration, isExport ? diagnostics::X_0_was_exported_here : diagnostics::X_0_was_imported_here,
      {std::string(name)}));
  return diagnostic;
}

void Checker::checkStoreFile(ast::SourceFile* sourceFile) {
  TSPP_ASSERT(sharesClaims() && activeTask_ == nullptr, "checker store: expected an idle worker");
  checkSourceFile(sourceFile, false /*suggestions*/, store_);
}

void Checker::checkSourceFile(ast::SourceFile* sourceFile, bool suggestions, const CheckerStore* firstPass) {
#ifdef TSPP_CENSUS
  if (censusStartupTypeCount_ == 0) {
    censusStartupTypeCount_ = typeCount_;
  }
  const ast::SourceFile* censusSaved = censusFile_;
  censusFile_ = sourceFile;
  auto censusStart = std::chrono::steady_clock::now();
  struct CensusScope {
    Checker* c;
    const ast::SourceFile* saved;
    const ast::SourceFile* file;
    std::chrono::steady_clock::time_point start;
    ~CensusScope() {
      census::recordCheckTime(
          c->censusProgramId(), file,
          std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
      c->censusFile_ = saved;
    }
  } censusScope{this, censusSaved, sourceFile, censusStart};
#endif
  bool checkUnused =
      suggestions || core::isTrue(compilerOptions_.noUnusedLocals) || core::isTrue(compilerOptions_.noUnusedParameters);
  SourceFileLinks* links = sourceFileLinks_.get(sourceFile);
  if (links->typeChecked && (!checkUnused || links->unusedChecked)) {
    return;
  }
  if (store_ != nullptr && activeTask_ == nullptr) {
    if (store::FileId fileId = store_->fileIdOf(sourceFile); fileId != kInvalidStoreFile) {
      TSPP_ASSERT(ownedTask_ != nullptr, "checker store: missing task");
      firstTypeIdInFile_ = storeTypeIds_.next;
      nextFunctionRead_ = (uint64_t{store_->checkOrder(fileId)} << 32) | 1;
      checkedReferences_.clear();
      ownedTask_->beginFile(fileId);
      activeTask_ = ownedTask_.get();
      checkSourceFileBody(sourceFile, links, checkUnused, firstPass);
      activeTask_ = nullptr;
      TSPP_ASSERT(diagnosticFrames_.empty(), "checker store: unbalanced diagnostic frames");
      if (firstPass != nullptr && firstPass->orderDependent()) {
        // Other workers can still be using our published types. Leave them alive
        // until the join, but don't commit the unfinished file or mark it final.
        TSPP_ASSERT(claimCount_.load(std::memory_order_relaxed) == 0, "checker store: stopped with a live claim");
        return;
      }
      std::vector<store::DiagnosticPayload> topPayloads = diagnosticFrames_.drainTopLevel();
      if (!topPayloads.empty()) {
        ownedTask_->reportInFilePayloads(topPayloads);
      }
      store::CommitResult res = ownedTask_->commit();
      TSPP_ASSERT(res == store::CommitResult::Committed, "checker store: single-task commit must succeed");
      store_->program().markFinal(fileId);
      store_->stats().commits.fetch_add(1, std::memory_order_relaxed);
      hasCommittedToStore_ = true;
      drainCommittedStoreDiagnostics();
      return;
    }
  }
  checkSourceFileBody(sourceFile, links, checkUnused, nullptr);
}

void Checker::checkSourceFileDiscarded(ast::SourceFile* sourceFile, bool checkUnused) {
  TSPP_ASSERT(store_ != nullptr && activeTask_ == nullptr,
              "checker store: discarded check requires idle store checker");
  SourceFileLinks* links = sourceFileLinks_.get(sourceFile);
  if (links->typeChecked && (!checkUnused || links->unusedChecked)) {
    return;
  }
  store::FileId fileId = store_->fileIdOf(sourceFile);
  TSPP_ASSERT(fileId != kInvalidStoreFile, "checker store: source file not in store layout");
  store::Task discardedTask(store_->program());
  discardedTask.beginFile(fileId);
  activeTask_ = &discardedTask;
  checkSourceFileBody(sourceFile, links, checkUnused, nullptr);
  activeTask_ = nullptr;
  TSPP_ASSERT(diagnosticFrames_.empty(), "checker store: unbalanced diagnostic frames in discarded pass");
  (void)diagnosticFrames_.drainTopLevel();
  store_->stats().discardedAttempts.fetch_add(1, std::memory_order_relaxed);
}

void Checker::checkSourceFileBody(ast::SourceFile* sourceFile, SourceFileLinks* links, bool checkUnused,
                                  const CheckerStore* firstPass) {
  if (!links->typeChecked) {
    checkGrammarSourceFile(sourceFile);
    renamedBindingElementsInTypes_.clear();
    if (sourceFile->statements != nullptr) {
      if (activeTask_ != nullptr) {
        for (ast::Node* stmt : sourceFile->statements->nodes) {
          if (firstPass != nullptr && firstPass->orderDependent()) {
            return;
          }
          checkSourceElement(stmt);
          if (diagnosticFrames_.empty()) {
            activeTask_->endStatement();
          }
        }
      } else {
        checkSourceElements(sourceFile->statements->nodes);
      }
    }
    checkDeferredNodes(sourceFile, firstPass);
    if (firstPass != nullptr && firstPass->orderDependent()) {
      return;
    }
    if (ast::isExternalOrCommonJSModule(sourceFile)) {
      checkExternalModuleExports(sourceFile);
      registerForUnusedIdentifiersCheck(sourceFile);
    }
    if (!sourceFile->isDeclarationFile) {
      checkUnusedRenamedBindingElements();
    }
    produceDeferredDiagnostics();
    reportedUnreachableNodes_.clear();
    links->typeChecked = true;
  }
  if (checkUnused && !links->unusedChecked) {
    // The unused identifiers check relies on a full type check having first been performed
    if (!sourceFile->isDeclarationFile) {
      std::vector<ast::Node*> nodes;
      {
        std::lock_guard lock(links->queueMu);
        nodes = links->identifierCheckNodes;
      }
      checkUnusedIdentifiers(nodes);
    }
    links->unusedChecked = true;
  }
}

void Checker::drainCommittedStoreDiagnostics() {
  std::vector<store::DiagnosticPayload> payloads = store_->program().diagnosticPayloadsSince(committedPayloadCursor_);
  committedPayloadCursor_ += payloads.size();
  for (const store::DiagnosticPayload& payload : payloads) {
    ast::DiagnosticPtr diag =
        std::const_pointer_cast<ast::Diagnostic>(std::static_pointer_cast<const ast::Diagnostic>(payload));
    diagnostics_.add(std::move(diag));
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
  for (ast::Node* jsdoc : node->eagerJSDoc(nullptr)) {
    checkJSDocComments(jsdoc);
    if (ast::NodeList* tags = jsdoc->asJSDoc()->tags; tags != nullptr) {
      for (ast::Node* tag : tags->nodes) {
        checkJSDocComments(tag);
      }
    }
  }

  if (!withinUnreachableCode_ && compilerOptions_.allowUnreachableCode != core::Tristate::True) {
    if (checkSourceElementUnreachable(node)) {
      withinUnreachableCode_ = true;
    }
  }

  switch (node->kind) {
    case ast::Kind::TypeParameter:
      checkTypeParameter(node);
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
      checkClassStaticBlockDeclaration(node);
      break;
    case ast::Kind::Constructor:
      checkConstructorDeclaration(node);
      break;
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
      checkAccessorDeclaration(node);
      break;
    case ast::Kind::TypeReference:
      checkTypeReferenceNode(node);
      break;
    case ast::Kind::TypePredicate:
      checkTypePredicate(node);
      break;
    case ast::Kind::TypeQuery:
      checkTypeQuery(node);
      break;
    case ast::Kind::TypeLiteral:
      checkTypeLiteral(node);
      break;
    case ast::Kind::ArrayType:
      checkArrayType(node);
      break;
    case ast::Kind::TupleType:
      checkTupleType(node);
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
      checkThisType(node);
      break;
    case ast::Kind::TypeOperator:
      checkTypeOperator(node);
      break;
    case ast::Kind::ConditionalType:
      checkConditionalType(node);
      break;
    case ast::Kind::InferType:
      checkInferType(node);
      break;
    case ast::Kind::TemplateLiteralType:
      checkTemplateLiteralType(node);
      break;
    case ast::Kind::ImportType:
      checkImportType(node);
      break;
    case ast::Kind::NamedTupleMember:
      checkNamedTupleMember(node);
      break;
    case ast::Kind::IndexedAccessType:
      checkIndexedAccessType(node);
      break;
    case ast::Kind::MappedType:
      checkMappedType(node);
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
      checkForInStatement(node);
      break;
    case ast::Kind::ForOfStatement:
      checkForOfStatement(node);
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
      checkBindingElement(node);
      break;
    case ast::Kind::ClassDeclaration:
      checkClassDeclaration(node);
      break;
    case ast::Kind::InterfaceDeclaration:
      checkInterfaceDeclaration(node);
      break;
    case ast::Kind::TypeAliasDeclaration:
    case ast::Kind::JSTypeAliasDeclaration:
      checkTypeAliasDeclaration(node);
      break;
    case ast::Kind::EnumDeclaration:
      checkEnumDeclaration(node);
      break;
    case ast::Kind::EnumMember:
      checkEnumMember(node);
      break;
    case ast::Kind::ModuleDeclaration:
      checkModuleDeclaration(node);
      break;
    case ast::Kind::ImportDeclaration:
    case ast::Kind::JSImportDeclaration:
      checkImportDeclaration(node);
      break;
    case ast::Kind::ImportEqualsDeclaration:
      checkImportEqualsDeclaration(node);
      break;
    case ast::Kind::ExportDeclaration:
      checkExportDeclaration(node);
      break;
    case ast::Kind::ExportAssignment:
      checkExportAssignment(node);
      break;
    case ast::Kind::EmptyStatement:
    case ast::Kind::DebuggerStatement:
      checkGrammarStatementInAmbientContext(node);
      break;
    case ast::Kind::MissingDeclaration:
      checkMissingDeclaration(node);
      break;
    case ast::Kind::JSDocNonNullableType:
    case ast::Kind::JSDocNullableType:
    case ast::Kind::JSDocAllType:
    case ast::Kind::JSDocTypeLiteral:
      checkJSDocType(node);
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

void Checker::checkDeferredNodes(ast::SourceFile* sourceFile, const CheckerStore* firstPass) {
  SourceFileLinks* links = sourceFileLinks_.get(sourceFile);
  for (size_t i = 0;; ++i) {
    if (firstPass != nullptr && firstPass->orderDependent()) {
      return;
    }
    ast::Node* node = nullptr;
    {
      std::lock_guard lock(links->queueMu);
      if (i >= links->deferredNodes.size()) {
        break;
      }
      node = links->deferredNodes[i];
    }
    ast::Node* saveCurrentNode = currentNode_;
    currentNode_ = node;
    instantiationCount_ = 0;
    switch (node->kind) {
      case ast::Kind::CallExpression:
      case ast::Kind::NewExpression:
      case ast::Kind::TaggedTemplateExpression:
      case ast::Kind::Decorator:
      case ast::Kind::JsxOpeningElement:
        // These node kinds are deferred checked when overload resolution fails. To save on work,
        // we ensure the arguments are checked just once in a deferred way.
        resolveUntypedCall(node);
        break;
      case ast::Kind::FunctionExpression:
      case ast::Kind::ArrowFunction:
      case ast::Kind::MethodDeclaration:
      case ast::Kind::MethodSignature:
        checkFunctionExpressionOrObjectLiteralMethodDeferred(node);
        break;
      case ast::Kind::GetAccessor:
      case ast::Kind::SetAccessor:
        checkAccessorDeclaration(node);
        break;
      case ast::Kind::VoidExpression:
        checkExpression(node->expression());
        break;
      case ast::Kind::ObjectLiteralExpression:
      case ast::Kind::JsxAttributes:
        checkContextualDeprecations(node);
        break;
      case ast::Kind::TypeAssertionExpression:
      case ast::Kind::AsExpression:
        checkAssertionDeferred(node);
        break;
      case ast::Kind::TypeParameter:
        checkTypeParameterDeferred(node);
        break;
      case ast::Kind::ClassExpression:
        checkClassExpressionDeferred(node);
        break;
      case ast::Kind::JsxSelfClosingElement:
        checkJsxSelfClosingElementDeferred(node);
        break;
      case ast::Kind::JsxElement:
        checkJsxElementDeferred(node);
        break;
      case ast::Kind::BinaryExpression:
        if (ast::isInstanceOfExpression(node)) {
          resolveUntypedCall(node);
        }
        break;
      default:
        break;
    }
    currentNode_ = saveCurrentNode;
  }
  std::lock_guard lock(links->queueMu);
  links->deferredNodes.clear();
  links->deferredNodesSet.clear();
}

void Checker::checkJSDocComments(ast::Node* node) {
  for (ast::Node* comment : node->comments()) {
    checkJSDocComment(comment);
  }
}

void Checker::checkJSDocComment(ast::Node* node) {
  // This performs minimal checking of JSDoc nodes to ensure that @link references to entities are recorded
  // for purposes of checking unused identifiers.
  switch (node->kind) {
    case ast::Kind::JSDocLink:
    case ast::Kind::JSDocLinkCode:
    case ast::Kind::JSDocLinkPlain:
      resolveJSDocMemberName(node->name());
      break;
    default:
      break;
  }
}

ast::Symbol* Checker::resolveJSDocMemberName(ast::Node* name) {
  if (name != nullptr && ast::isEntityName(name)) {
    ast::SymbolFlags meaning = ast::SymbolFlags::Type | ast::SymbolFlags::Namespace | ast::SymbolFlags::Value;
    if (ast::Symbol* symbol = resolveEntityName(name, meaning, true /*ignoreErrors*/, true /*dontResolveAlias*/,
                                                ast::getHostSignatureFromJSDoc(name));
        symbol != nullptr) {
      return symbol;
    }
    if (ast::isQualifiedName(name)) {
      if (ast::Symbol* symbol = resolveJSDocMemberName(name->asQualifiedName()->left); symbol != nullptr) {
        Type* t = nullptr;
        if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Value)) {
          if (ast::Symbol* proto = getPropertyOfType(getTypeOfSymbol(symbol), "prototype"); proto != nullptr) {
            t = getTypeOfSymbol(proto);
          }
        }
        if (t == nullptr) {
          t = getDeclaredTypeOfSymbol(symbol);
        }
        return getPropertyOfType(t, name->asQualifiedName()->right->text());
      }
    }
  }
  return nullptr;
}

void Checker::checkNodeDeferred(ast::Node* node) {
  ast::SourceFile* file = ast::getSourceFileOfNode(node);
#ifdef TSPP_CENSUS
  if (file != censusFile_) {
    TSPP_CENSUS_RECORD(CrossFileDeferral);
  }
#endif
  SourceFileLinks* links = sourceFileLinks_.get(file);
  std::lock_guard lock(links->queueMu);
  if (links->deferredNodesSet.insert(node).second) {
    links->deferredNodes.push_back(node);
  }
}

void Checker::checkJSDocType(ast::Node* node) {
  checkJSDocTypeIsInJsFile(node);
  node->forEachChild([this](ast::Node* child) {
    checkSourceElement(child);
    return false;
  });
}

void Checker::checkJSDocTypeIsInJsFile(ast::Node* node) {
  if (!ast::isInJSFile(node)) {
    if (ast::isJSDocNonNullableType(node) || ast::isJSDocNullableType(node)) {
      std::string token = ast::isJSDocNonNullableType(node) ? "!" : "?";
      bool postfix = node->pos() == node->type()->pos();
      const diagnostics::Message& message =
          postfix ? diagnostics::X_0_at_the_end_of_a_type_is_not_valid_TypeScript_syntax_Did_you_mean_to_write_1
                  : diagnostics::X_0_at_the_start_of_a_type_is_not_valid_TypeScript_syntax_Did_you_mean_to_write_1;
      Type* t = getTypeFromTypeNode(node->type());
      if (ast::isJSDocNullableType(node) && t != neverType_ && t != voidType_) {
        t = getNullableType(t, postfix ? TypeFlags::Undefined : TypeFlags::Nullable);
      }
      grammarErrorOnNode(node, message, {token, typeToString(t)});
    } else {
      grammarErrorOnNode(node, diagnostics::JSDoc_types_can_only_be_used_inside_documentation_comments);
    }
  }
}

void Checker::checkTypeParameter(ast::Node* node) {
  // Grammar Checking
  checkGrammarModifiers(node);
  ast::TypeParameterDeclaration* tpNode = node->asTypeParameterDeclaration();
  if (ast::Node* expr = tpNode->expression; expr != nullptr) {
    grammarErrorOnFirstToken(expr, diagnostics::Type_expected);
  }
  checkSourceElement(tpNode->constraint);
  checkSourceElement(tpNode->defaultType);
  Type* typeParameter = getDeclaredTypeOfSymbol(getSymbolOfDeclaration(node));
  // Resolve base constraint to reveal circularity errors
  getBaseConstraintOfType(typeParameter);
  if (getResolvedTypeParameterDefault(typeParameter) == circularConstraintType_) {
    error(tpNode->defaultType, diagnostics::Type_parameter_0_has_a_circular_default, {typeToString(typeParameter)});
  }
  Type* constraintType = getConstraintOfTypeParameter(typeParameter);
  Type* defaultType = getDefaultFromTypeParameter(typeParameter);
  if (constraintType != nullptr && defaultType != nullptr) {
    checkTypeAssignableTo(defaultType,
                          getTypeWithThisArgument(
                              instantiateType(constraintType, newSimpleTypeMapper(arena_, typeParameter, defaultType)),
                              defaultType, false),
                          tpNode->defaultType, &diagnostics::Type_0_does_not_satisfy_the_constraint_1);
  }
  checkTypeNameIsReserved(node->name(), diagnostics::Type_parameter_name_cannot_be_0);
  checkNodeDeferred(node);
}

void Checker::checkTypeParameterDeferred(ast::Node* node) {
  if (ast::isInterfaceDeclaration(node->parent) || ast::isClassLike(node->parent) ||
      ast::isTypeOrJSTypeAliasDeclaration(node->parent)) {
    Type* typeParameter = getDeclaredTypeOfSymbol(getSymbolOfDeclaration(node));
    ast::ModifierFlags modifiers =
        getTypeParameterModifiers(typeParameter) & (ast::ModifierFlags::In | ast::ModifierFlags::Out);
    if (modifiers != ast::ModifierFlags::None) {
      ast::Symbol* symbol = getSymbolOfDeclaration(node->parent);
      if (ast::isTypeOrJSTypeAliasDeclaration(node->parent) &&
          !core::hasFlag(getDeclaredTypeOfSymbol(symbol)->objectFlags, ObjectFlags::Anonymous | ObjectFlags::Mapped)) {
        error(
            node,
            diagnostics::
                Variance_annotations_are_only_supported_in_type_aliases_for_object_function_constructor_and_mapped_types);
      } else if (modifiers == ast::ModifierFlags::In || modifiers == ast::ModifierFlags::Out) {
        Type* source =
            createMarkerType(symbol, typeParameter,
                             modifiers == ast::ModifierFlags::Out ? markerSubTypeForCheck_ : markerSuperTypeForCheck_);
        Type* target =
            createMarkerType(symbol, typeParameter,
                             modifiers == ast::ModifierFlags::Out ? markerSuperTypeForCheck_ : markerSubTypeForCheck_);
        Type* saveVarianceTypeParameter = varianceTypeParameter_;
        varianceTypeParameter_ = typeParameter;
        checkTypeAssignableTo(source, target, node,
                              &diagnostics::Type_0_is_not_assignable_to_type_1_as_implied_by_variance_annotation);
        varianceTypeParameter_ = saveVarianceTypeParameter;
      }
    }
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
  setNodeLinksForPrivateIdentifierScope(node);
  // property signatures already report "initializer not allowed in ambient context" elsewhere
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
  if (!core::hasFlag(functionFlags, ast::FunctionFlags::Invalid)) {
    // Async generators prior to ES2018 require the __await and __asyncGenerator helpers
    if ((functionFlags & ast::FunctionFlags::AsyncGenerator) == ast::FunctionFlags::AsyncGenerator &&
        languageVersion_ < languageFeatureMinimumTarget.asyncGenerators) {
      checkExternalEmitHelpers(node, ExternalEmitHelpers::AsyncGeneratorIncludes);
    }
    if ((functionFlags & ast::FunctionFlags::AsyncGenerator) == ast::FunctionFlags::Async &&
        languageVersion_ < languageFeatureMinimumTarget.asyncFunctions) {
      checkExternalEmitHelpers(node, ExternalEmitHelpers::Awaiter);
    }
  }
  checkTypeParameters(node->typeParameters());
  checkUnmatchedJSDocParameters(node);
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
  if (returnTypeNode != nullptr) {
    if ((functionFlags & (ast::FunctionFlags::Invalid | ast::FunctionFlags::Generator)) ==
        ast::FunctionFlags::Generator) {
      Type* returnType = getTypeFromTypeNode(returnTypeNode);
      if (returnType == voidType_) {
        error(returnTypeNode, diagnostics::A_generator_cannot_have_a_void_type_annotation);
      } else {
        checkGeneratorInstantiationAssignabilityToReturnType(returnType, functionFlags, returnTypeNode);
      }
    } else if ((functionFlags & ast::FunctionFlags::AsyncGenerator) == ast::FunctionFlags::Async) {
      checkAsyncFunctionReturnType(node, returnTypeNode);
    }
  }
  if (!ast::isIndexSignatureDeclaration(node)) {
    registerForUnusedIdentifiersCheck(node);
  }
}

void Checker::checkAsyncFunctionReturnType(ast::Node* node, ast::Node* returnTypeNode) {
  Type* returnType = getTypeFromTypeNode(returnTypeNode);
  if (isErrorType(returnType)) {
    return;
  }
  Type* globalPromiseType = getGlobalTypeCached("Promise", 1, true);
  if (globalPromiseType != emptyGenericType_ && !isReferenceToType(returnType, globalPromiseType)) {
    // The promise type was not a valid type reference to the global promise type, so we
    // report an error and return the unknown type.
    Type* awaited = getAwaitedTypeNoAlias(returnType);
    error(
        returnTypeNode,
        diagnostics::
            The_return_type_of_an_async_function_or_method_must_be_the_global_Promise_T_type_Did_you_mean_to_write_Promise_0,
        {typeToString(awaited != nullptr ? awaited : voidType_)});
    return;
  }
  checkAwaitedType(
      returnType, false /*withAlias*/, node,
      &diagnostics::
          The_return_type_of_an_async_function_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member);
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
  setNodeLinksForPrivateIdentifierScope(node);
}

void Checker::checkClassStaticBlockDeclaration(ast::Node* node) {
  // Grammar checking
  checkGrammarModifiers(node);
  node->forEachChild([this](ast::Node* child) {
    checkSourceElement(child);
    return false;
  });
  if (ast::symbolTableSize(ast::nodeLocals(node)) != 0) {
    registerForUnusedIdentifiersCheck(node);
  }
}

void Checker::checkConstructorDeclaration(ast::Node* node) {
  // Grammar check on signature of constructor and modifier of the constructor is done in checkSignatureDeclaration
  // function.
  checkSignatureDeclaration(node);
  // Grammar check for checking only related to constructorDeclaration
  if (!checkGrammarConstructorTypeParameters(node)) {
    checkGrammarConstructorTypeAnnotation(node);
  }
  checkSourceElement(node->body());
  ast::Symbol* symbol = getSymbolOfDeclaration(node);
  checkFunctionOrConstructorSymbol(symbol);
  // exit early in the case of signature - super checks are not relevant to them
  if (ast::nodeIsMissing(node->body())) {
    return;
  }
  // TS 1.0 spec (April 2014): 8.3.2
  // Constructors of classes with no extends clause may not contain super calls, whereas
  // constructors of derived classes must contain at least one super call somewhere in their function body.
  ast::Node* containingClassDecl = node->parent;
  if (ast::getClassExtendsHeritageElement(containingClassDecl) == nullptr) {
    return;
  }
  bool classExtendsNull = classDeclarationExtendsNull(containingClassDecl);
  ast::Node* superCall = findFirstSuperCall(node->body());
  if (superCall != nullptr) {
    if (classExtendsNull) {
      error(superCall, diagnostics::A_constructor_cannot_contain_a_super_call_when_its_class_extends_null);
    }
    // A super call must be root-level in a constructor if both of the following are true:
    // - The containing class is a derived class.
    // - The constructor declares parameter properties
    //   or the containing class declares instance member variables with initializers.
    bool superCallShouldBeRootLevel = false;
    if (!emitStandardClassFields_) {
      for (ast::Node* member : node->parent->members()) {
        if (isInstancePropertyWithInitializerOrPrivateIdentifierProperty(member)) {
          superCallShouldBeRootLevel = true;
          break;
        }
      }
      if (!superCallShouldBeRootLevel) {
        for (ast::Node* p : node->parameters()) {
          if (ast::hasSyntacticModifier(p, ast::ModifierFlags::ParameterPropertyModifier)) {
            superCallShouldBeRootLevel = true;
            break;
          }
        }
      }
    }
    if (superCallShouldBeRootLevel) {
      // Until we have better flow analysis, it is an error to place the super call within any kind of block or
      // conditional See GH #8277
      if (!superCallIsRootLevelInConstructor(superCall, node->body())) {
        error(
            superCall,
            diagnostics::
                A_super_call_must_be_a_root_level_statement_within_a_constructor_of_a_derived_class_that_contains_initialized_properties_parameter_properties_or_private_identifiers);
      } else {
        ast::Node* superCallStatement = nullptr;
        for (ast::Node* statement : node->body()->statements()) {
          if (ast::isExpressionStatement(statement) &&
              isSuperCall(ast::skipOuterExpressions(statement->expression(), ast::OuterExpressionKinds::All))) {
            superCallStatement = statement;
            break;
          }
          if (nodeImmediatelyReferencesSuperOrThis(statement)) {
            break;
          }
        }
        // Until we have better flow analysis, it is an error to place the super call within any kind of block or
        // conditional See GH #8277
        if (superCallStatement == nullptr) {
          error(
              node,
              diagnostics::
                  A_super_call_must_be_the_first_statement_in_the_constructor_to_refer_to_super_or_this_when_a_derived_class_contains_initialized_properties_parameter_properties_or_private_identifiers);
        }
      }
    }
  } else if (!classExtendsNull) {
    error(node, diagnostics::Constructors_for_derived_classes_must_contain_a_super_call);
  }
}

ast::Node* Checker::findFirstSuperCall(ast::Node* node) {
  ast::Node* superCall = nullptr;
  std::function<bool(ast::Node*)> visit = [&](ast::Node* n) -> bool {
    if (isSuperCall(n)) {
      superCall = n;
      return true;
    }
    if (ast::isFunctionLike(n)) {
      return false;
    }
    return n->forEachChild(visit);
  };
  visit(node);
  return superCall;
}

bool isInstancePropertyWithInitializerOrPrivateIdentifierProperty(ast::Node* n) {
  return ast::isPrivateIdentifierClassElementDeclaration(n) ||
         (ast::isPropertyDeclaration(n) && !ast::isStatic(n) && n->initializer() != nullptr);
}

bool superCallIsRootLevelInConstructor(ast::Node* superCall, ast::Node* body) {
  ast::Node* superCallParent = ast::walkUpParenthesizedExpressions(superCall->parent);
  return ast::isExpressionStatement(superCallParent) && superCallParent->parent == body;
}

bool nodeImmediatelyReferencesSuperOrThis(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::SuperKeyword:
    case ast::Kind::ThisKeyword:
      return true;
    case ast::Kind::ArrowFunction:
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::FunctionExpression:
    case ast::Kind::PropertyDeclaration:
      return false;
    case ast::Kind::Block:
      switch (node->parent->kind) {
        case ast::Kind::Constructor:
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
  return node->forEachChild([](ast::Node* child) { return nodeImmediatelyReferencesSuperOrThis(child); });
}

void Checker::checkAccessorDeclaration(ast::Node* node) {
  // Grammar checking accessors
  if (!checkGrammarFunctionLikeDeclaration(node) && !checkGrammarAccessor(node)) {
    checkGrammarComputedPropertyName(node->name());
  }
  ast::Node* name = node->name();
  if (ast::isIdentifier(name) && name->text() == "constructor" && ast::isClassLike(node->parent)) {
    error(node->name(), diagnostics::Class_constructor_may_not_be_an_accessor);
  }
  checkDecorators(node);
  checkSignatureDeclaration(node);
  if (ast::isGetAccessorDeclaration(node)) {
    if (!core::hasFlag(node->flags, ast::NodeFlags::Ambient) && ast::nodeIsPresent(node->body()) &&
        core::hasFlag(node->flags, ast::NodeFlags::HasImplicitReturn)) {
      if (!core::hasFlag(node->flags, ast::NodeFlags::HasExplicitReturn)) {
        error(name, diagnostics::A_get_accessor_must_return_a_value);
      }
    }
  }
  // Do not use hasDynamicName here, because that returns false for well known symbols.
  // We want to perform checkComputedPropertyName for all computed properties, including
  // well known symbols.
  if (ast::isComputedPropertyName(name)) {
    checkComputedPropertyName(name);
  }
  if (hasBindableName(node)) {
    // TypeScript 1.0 spec (April 2014): 8.4.3
    // Accessors for the same member name must specify the same accessibility.
    ast::Symbol* symbol = getSymbolOfDeclaration(node);
    ast::Node* getter = ast::getDeclarationOfKind(symbol, ast::Kind::GetAccessor);
    ast::Node* setter = ast::getDeclarationOfKind(symbol, ast::Kind::SetAccessor);
    if (getter != nullptr && setter != nullptr) {
      NodeLinks* getterLinks = nodeLinks_.get(getter);
      if (!core::hasFlag(getterLinks->flags, NodeCheckFlags::TypeChecked)) {
        getterLinks->flags |= NodeCheckFlags::TypeChecked;
        ast::ModifierFlags getterFlags = getter->modifierFlags();
        ast::ModifierFlags setterFlags = setter->modifierFlags();
        if ((getterFlags & ast::ModifierFlags::Abstract) != (setterFlags & ast::ModifierFlags::Abstract)) {
          error(getter->name(), diagnostics::Accessors_must_both_be_abstract_or_non_abstract);
          error(setter->name(), diagnostics::Accessors_must_both_be_abstract_or_non_abstract);
        }
        if ((core::hasFlag(getterFlags, ast::ModifierFlags::Protected) &&
             !core::hasFlag(setterFlags, ast::ModifierFlags::Protected | ast::ModifierFlags::Private)) ||
            (core::hasFlag(getterFlags, ast::ModifierFlags::Private) &&
             !core::hasFlag(setterFlags, ast::ModifierFlags::Private))) {
          error(getter->name(), diagnostics::A_get_accessor_must_be_at_least_as_accessible_as_the_setter);
          error(setter->name(), diagnostics::A_get_accessor_must_be_at_least_as_accessible_as_the_setter);
        }
      }
    }
  }
  // An importer may already be inferring the getter's return type while its
  // own file runs this deferred check. Use the same claim on the symbol.
  ast::Symbol* symbol = getSymbolOfDeclaration(node);
  Type* returnType = sharesClaims() ? getTypeOfSymbol(symbol) : getTypeOfAccessors(symbol);
  if (node->kind == ast::Kind::GetAccessor) {
    checkAllCodePathsInNonVoidFunctionReturnOrThrow(node, returnType);
  }
  checkSourceElement(node->body());
  setNodeLinksForPrivateIdentifierScope(node);
}

void Checker::checkTypePredicate(ast::Node* node) {
  // Always check the predicate's type so nested type errors are reported even when the
  // predicate is in an invalid position, keeping diagnostics stable.
  checkSourceElement(node->type());
  ast::Node* parent = getTypePredicateParent(node);
  if (parent == nullptr) {
    // The parent must not be valid.
    error(node, diagnostics::A_type_predicate_is_only_allowed_in_return_type_position_for_functions_and_methods);
    return;
  }
  Signature* signature = getSignatureFromDeclaration(parent);
  TypePredicate* typePredicate = getTypePredicateOfSignature(signature);
  if (typePredicate == nullptr) {
    return;
  }
  ast::Node* parameterName = node->asTypePredicateNode()->parameterName;
  if (typePredicate->kind != TypePredicateKind::This && typePredicate->kind != TypePredicateKind::AssertsThis) {
    if (typePredicate->parameterIndex >= 0) {
      if (signatureHasRestParameter(signature) &&
          static_cast<size_t>(typePredicate->parameterIndex) == signature->parameters.size() - 1) {
        error(parameterName, diagnostics::A_type_predicate_cannot_reference_a_rest_parameter);
      } else if (typePredicate->t != nullptr) {
        std::vector<ast::DiagnosticPtr> diags;
        if (!checkTypeAssignableToEx(typePredicate->t,
                                     getTypeOfSymbol(signature->parameters[typePredicate->parameterIndex]),
                                     node->type(), nullptr /*headMessage*/, &diags)) {
          addDiagnostic(ast::newDiagnosticChain(
              diags[0], diagnostics::A_type_predicate_s_type_must_be_assignable_to_its_parameter_s_type));
        }
      }
    } else if (parameterName != nullptr) {
      bool hasReportedError = false;
      for (ast::Node* param : parent->parameters()) {
        ast::Node* name = param->name();
        if (ast::isBindingPattern(name) &&
            checkIfTypePredicateVariableIsDeclaredInBindingPattern(name, parameterName, typePredicate->parameterName)) {
          hasReportedError = true;
          break;
        }
      }
      if (!hasReportedError) {
        error(parameterName, diagnostics::Cannot_find_parameter_0, {std::string(typePredicate->parameterName)});
      }
    }
  }
}

ast::Node* Checker::getTypePredicateParent(ast::Node* node) {
  ast::Node* parent = node->parent;
  switch (parent->kind) {
    case ast::Kind::ArrowFunction:
    case ast::Kind::CallSignature:
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::FunctionExpression:
    case ast::Kind::FunctionType:
    case ast::Kind::MethodDeclaration:
    case ast::Kind::MethodSignature:
      if (node == parent->type()) {
        return parent;
      }
      break;
    default:
      break;
  }
  return nullptr;
}

bool Checker::checkIfTypePredicateVariableIsDeclaredInBindingPattern(ast::Node* pattern,
                                                                     ast::Node* predicateVariableNode,
                                                                     std::string_view predicateVariableName) {
  for (ast::Node* element : pattern->elements()) {
    ast::Node* name = element->name();
    if (name == nullptr) {
      continue;
    }
    if (ast::isIdentifier(name) && name->text() == predicateVariableName) {
      error(predicateVariableNode, diagnostics::A_type_predicate_cannot_reference_element_0_in_a_binding_pattern,
            {std::string(predicateVariableName)});
      return true;
    }
    if (ast::isArrayBindingPattern(name) || ast::isObjectBindingPattern(name)) {
      if (checkIfTypePredicateVariableIsDeclaredInBindingPattern(name, predicateVariableNode, predicateVariableName)) {
        return true;
      }
    }
  }
  return false;
}

void Checker::checkIndexedAccessType(ast::Node* node) {
  node->forEachChild([this](ast::Node* child) {
    checkSourceElement(child);
    return false;
  });
  checkIndexedAccessIndexType(getTypeFromIndexedAccessTypeNode(node), node);
}

void Checker::checkTypeQuery(ast::Node* node) { getTypeFromTypeQueryNode(node); }

void Checker::checkTemplateLiteralType(ast::Node* node) {
  for (ast::Node* span : node->asTemplateLiteralTypeNode()->templateSpans->nodes) {
    checkSourceElement(span->type());
    Type* t = getTypeFromTypeNode(span->type());
    checkTypeAssignableTo(t, templateConstraintType_, span->type(), nullptr);
  }
  getTypeFromTypeNode(node);
}

void Checker::checkImportType(ast::Node* node) {
  checkSourceElement(node->asImportTypeNode()->argument);
  if (ast::Node* attributes = node->asImportTypeNode()->attributes; attributes != nullptr) {
    checkGrammarImportAttributeValues(attributes->asImportAttributes());
    getResolutionModeOverride(attributes, true /*reportErrors*/);
  }
  checkTypeReferenceOrImport(node);
  checkImportAttributes(node);
}

core::ResolutionMode Checker::getResolutionModeOverride(ast::Node* node, bool reportErrors) {
  if (node == nullptr) {
    return core::resolutionModeNone;
  }
  ast::NodeList* attributes = node->asImportAttributes()->attributes;
  if (attributes == nullptr) {
    return core::resolutionModeNone;
  }
  ast::Node* attribute = nullptr;
  for (ast::Node* attr : attributes->nodes) {
    if (attr->name()->text() == "resolution-mode") {
      attribute = attr;
      break;
    }
  }
  if (attribute == nullptr) {
    return core::resolutionModeNone;
  }
  ast::Node* val = attribute->asImportAttribute()->value;
  if (!ast::isStringLiteralLike(val)) {
    return core::resolutionModeNone;
  }
  if (val->text() != "import" && val->text() != "require") {
    if (reportErrors) {
      grammarErrorOnNode(val, diagnostics::X_resolution_mode_should_be_either_require_or_import);
    }
    return core::resolutionModeNone;
  }
  return val->text() == "import" ? core::resolutionModeESM : core::ModuleKind::CommonJS;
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

void Checker::checkMappedType(ast::Node* node) {
  ast::MappedTypeNode* mappedTypeNode = node->asMappedTypeNode();
  checkGrammarMappedType(mappedTypeNode);
  checkSourceElement(mappedTypeNode->typeParameter);
  checkSourceElement(mappedTypeNode->nameType);
  checkSourceElement(mappedTypeNode->type);
  if (mappedTypeNode->type == nullptr) {
    reportImplicitAny(node, anyType_, WideningKind::Normal);
  }
  Type* t = getTypeFromMappedTypeNode(node);
  if (Type* nameType = getNameTypeFromMappedType(t); nameType != nullptr) {
    checkTypeAssignableTo(nameType, stringNumberSymbolType_, mappedTypeNode->nameType, nullptr);
  } else {
    Type* constraintType = getConstraintTypeFromMappedType(t);
    checkTypeAssignableTo(constraintType, stringNumberSymbolType_,
                          mappedTypeNode->typeParameter->asTypeParameterDeclaration()->constraint, nullptr);
  }
}

void Checker::checkFunctionDeclaration(ast::Node* node) {
  checkFunctionOrMethodDeclaration(node);
  checkGrammarForGenerator(node);
  checkCollisionsForDeclarationName(node, node->name());
}

void Checker::checkFunctionOrMethodDeclaration(ast::Node* node) {
  checkDecorators(node);
  checkSignatureDeclaration(node);
  ast::FunctionFlags functionFlags = ast::getFunctionFlags(node);
  if (node->name() != nullptr && ast::isComputedPropertyName(node->name())) {
    // This check will account for methods in class/interface declarations,
    // as well as accessors in classes/object literals
    checkComputedPropertyName(node->name());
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
    checkSourceElement(node->functionLikeData()->fullSignature);
    if (getContextualCallSignature(getTypeFromTypeNode(node->functionLikeData()->fullSignature), node) == nullptr) {
      error(node->functionLikeData()->fullSignature,
            diagnostics::A_JSDoc_type_tag_on_a_function_must_have_a_signature_with_the_correct_number_of_arguments);
    }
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
#ifdef TSPP_CENSUS
    censusCheckOnceSymbol(symbol);
#endif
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
           (ast::isComputedPropertyName(name) && ast::isComputedPropertyName(subsequentName) &&
            isTypeIdenticalTo(checkComputedPropertyName(name), checkComputedPropertyName(subsequentName))) ||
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
  if (ast::SymbolTable* locals = ast::nodeLocals(node); locals != nullptr && locals->size() != 0) {
    registerForUnusedIdentifiersCheck(node);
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
        if (ast::Symbol* resolved = tryGetCachedResolvedSymbol(n->parent); resolved != nullptr) {
          return resolved;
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
      ast::Symbol* exprSym = getResolvedSymbolOrNil(location->expression());
      if (exprSym == nullptr) {
        exprSym = unknownSymbol_;
      }
      if (core::hasFlag(exprSym->flags(), ast::SymbolFlags::Enum)) {
        bool truthy = false;
        const LiteralValue& val = t->asLiteralType()->value;
        if (const auto* s = std::get_if<std::string_view>(&val)) {
          truthy = !s->empty();
        } else if (const auto* n = std::get_if<jsnum::Number>(&val)) {
          truthy = evaluator::isTruthy(evaluator::Value{*n});
        } else if (const auto* b = std::get_if<bool>(&val)) {
          truthy = *b;
        }
        error(location, diagnostics::This_condition_will_always_return_0, {truthy ? "true" : "false"});
        return;
      }
    }
    bool isPropExprCast = ast::isPropertyAccessExpression(location) && isTypeAssertion(location->expression());
    if (!hasTypeFacts(t, TypeFacts::Truthy) || isPropExprCast) {
      return;
    }
    // While it technically should be invalid for any known-truthy value
    // to be tested, we de-scope to functions and Promises unreferenced in
    // the block as a heuristic to identify the most common bugs. There
    // are too many false positives for values sourced from type
    // definitions without strictNullChecks otherwise.
    auto callSignatures = getSignaturesOfType(t, SignatureKind::Call);
    bool isPromise = getAwaitedTypeOfPromise(t) != nullptr;
    if (callSignatures.empty() && !isPromise) {
      return;
    }
    ast::Node* testedNode = nullptr;
    if (ast::isIdentifier(location)) {
      testedNode = location;
    } else if (ast::isPropertyAccessExpression(location)) {
      testedNode = location->name();
    }
    ast::Symbol* testedSymbol = getSimpleSymbolAtLocation(testedNode);
    if (testedSymbol == nullptr && !isPromise) {
      return;
    }
    bool isUsed =
        (testedSymbol != nullptr && expr->parent != nullptr && ast::isBinaryExpression(expr->parent) &&
         isSymbolUsedInBinaryChain(expr->parent, testedSymbol)) ||
        (testedSymbol != nullptr && body != nullptr && isSymbolUsedInBody(expr, body, testedNode, testedSymbol));
    if (!isUsed) {
      if (isPromise) {
        errorAndMaybeSuggestAwait(location, true,
                                  diagnostics::This_condition_will_always_return_true_since_this_0_is_always_defined,
                                  {getTypeNameForErrorDisplay(t)});
        return;
      }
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
  if (ast::nodeLocals(node) != nullptr) {
    registerForUnusedIdentifiersCheck(node);
  }
}

void Checker::checkForInStatement(ast::Node* node) {
  ast::ForInOrOfStatement* data = node->asForInOrOfStatement();
  checkGrammarForInOrForOfStatement(data);
  Type* rightType = getNonNullableTypeIfNeeded(checkExpression(data->expression));
  // TypeScript 1.0 spec (April 2014): 5.4
  // In a 'for-in' statement of the form
  // for (let VarDecl in Expr) Statement
  //   VarDecl must be a variable declaration without a type annotation that declares a variable of type Any,
  //   and Expr must be an expression of type Any, an object type, or a type parameter type.
  if (ast::isVariableDeclarationList(data->initializer)) {
    auto declarations = data->initializer->asVariableDeclarationList()->declarations->nodes;
    if (!declarations.empty() && ast::isBindingPattern(declarations[0]->name())) {
      error(declarations[0]->name(),
            diagnostics::The_left_hand_side_of_a_for_in_statement_cannot_be_a_destructuring_pattern);
    }
    checkVariableDeclarationList(data->initializer);
  } else {
    // In a 'for-in' statement of the form
    // for (Var in Expr) Statement
    //   Var must be an expression classified as a reference of type Any or the String primitive type,
    //   and Expr must be an expression of type Any, an object type, or a type parameter type.
    ast::Node* varExpr = data->initializer;
    Type* leftType = checkExpression(varExpr);
    if (ast::isArrayLiteralExpression(varExpr) || ast::isObjectLiteralExpression(varExpr)) {
      error(varExpr, diagnostics::The_left_hand_side_of_a_for_in_statement_cannot_be_a_destructuring_pattern);
    } else if (!isTypeAssignableTo(getIndexTypeOrString(rightType), leftType)) {
      error(varExpr, diagnostics::The_left_hand_side_of_a_for_in_statement_must_be_of_type_string_or_any);
    } else {
      // run check only former check succeeded to avoid cascading errors
      checkReferenceExpression(
          varExpr, diagnostics::The_left_hand_side_of_a_for_in_statement_must_be_a_variable_or_a_property_access,
          diagnostics::The_left_hand_side_of_a_for_in_statement_may_not_be_an_optional_property_access);
    }
  }
  // unknownType is returned i.e. if node.expression is identifier whose name cannot be resolved
  // in this case error about missing name is already reported - do not report extra one
  if (rightType == neverType_ ||
      !isTypeAssignableToKind(rightType, TypeFlags::NonPrimitive | TypeFlags::InstantiableNonPrimitive)) {
    error(
        data->expression,
        diagnostics::
            The_right_hand_side_of_a_for_in_statement_must_be_of_type_any_an_object_type_or_a_type_parameter_but_here_has_type_0,
        {typeToString(rightType)});
  }
  checkSourceElement(data->statement);
  if (ast::symbolTableSize(ast::nodeLocals(node)) != 0) {
    registerForUnusedIdentifiersCheck(node);
  }
}

Type* Checker::getIndexTypeOrString(Type* t) {
  Type* indexType = getExtractStringType(getIndexType(t));
  return core::hasFlag(indexType->flags, TypeFlags::Never) ? stringType_ : indexType;
}

void Checker::checkForOfStatement(ast::Node* node) {
  ast::ForInOrOfStatement* data = node->asForInOrOfStatement();
  checkGrammarForInOrForOfStatement(data);
  ast::Node* container = getContainingFunctionOrClassStaticBlock(node);
  if (data->awaitModifier != nullptr) {
    if (container != nullptr && ast::isClassStaticBlockDeclaration(container)) {
      grammarErrorOnNode(data->awaitModifier,
                         diagnostics::X_for_await_loops_cannot_be_used_inside_a_class_static_block);
    } else {
      ast::FunctionFlags functionFlags = ast::getFunctionFlags(container);
      if ((functionFlags & (ast::FunctionFlags::Invalid | ast::FunctionFlags::Async)) == ast::FunctionFlags::Async &&
          languageVersion_ < languageFeatureMinimumTarget.forAwaitOf) {
        // for..await..of in an async function or async generator function prior to ESNext requires the
        // __asyncValues helper
        checkExternalEmitHelpers(node, ExternalEmitHelpers::ForAwaitOfIncludes);
      }
    }
  }
  // Check the LHS and RHS
  // If the LHS is a declaration, just check it as a variable declaration, which will in turn check the RHS
  // via checkRightHandSideOfForOf.
  // If the LHS is an expression, check the LHS, as a destructuring assignment or as a reference.
  // Then check that the RHS is assignable to it.
  if (ast::isVariableDeclarationList(data->initializer)) {
    checkVariableDeclarationList(data->initializer);
  } else {
    ast::Node* varExpr = data->initializer;
    Type* iteratedType = checkRightHandSideOfForOf(node);
    // There may be a destructuring assignment on the left side
    if (ast::isArrayLiteralExpression(varExpr) || ast::isObjectLiteralExpression(varExpr)) {
      // There may be a destructuring assignment on the left side
      // iteratedType may be undefined. In this case, we still want to check the structure of
      // varExpr, in particular making sure it's a valid LeftHandSideExpression. But we'd like
      // to short circuit the type relation checking as much as possible, so we pass the unknownType.
      checkDestructuringAssignment(varExpr, iteratedType != nullptr ? iteratedType : errorType_, CheckMode::Normal,
                                   false);
    } else {
      Type* leftType = checkExpression(varExpr);
      checkReferenceExpression(
          varExpr, diagnostics::The_left_hand_side_of_a_for_of_statement_must_be_a_variable_or_a_property_access,
          diagnostics::The_left_hand_side_of_a_for_of_statement_may_not_be_an_optional_property_access);
      // iteratedType will be undefined if the rightType was missing properties/signatures
      // required to get its iteratedType (like [Symbol.iterator] or next). This may be
      // because we accessed properties from anyType, or it may have led to an error inside
      // getElementTypeOfIterable.
      if (iteratedType != nullptr) {
        checkTypeAssignableToAndOptionallyElaborate(iteratedType, leftType, varExpr, data->expression, nullptr,
                                                    nullptr);
      }
    }
  }
  checkSourceElement(data->statement);
  if (ast::symbolTableSize(ast::nodeLocals(node)) != 0) {
    registerForUnusedIdentifiersCheck(node);
  }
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
    unwrappedExprType = checkAwaitedType(
        exprType, false /*withAlias*/, node,
        &diagnostics::
            The_return_type_of_an_async_function_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member);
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
  if (ast::nodeLocals(caseBlock) != nullptr) {
    registerForUnusedIdentifiersCheck(caseBlock);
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

void Checker::checkBindingElement(ast::Node* node) {
  checkGrammarBindingElement(node);
  checkVariableLikeDeclaration(node);
}

void Checker::checkClassDeclaration(ast::Node* node) {
  ast::Node* firstDecorator = nullptr;
  for (ast::Node* modifier : node->modifierNodes()) {
    if (ast::isDecorator(modifier)) {
      firstDecorator = modifier;
      break;
    }
  }
  if (legacyDecorators_ && firstDecorator != nullptr && std::ranges::any_of(node->members(), [](ast::Node* p) {
        return ast::hasStaticModifier(p) && ast::isPrivateIdentifierClassElementDeclaration(p);
      })) {
    grammarErrorOnNode(
        firstDecorator,
        diagnostics::
            Class_decorators_can_t_be_used_with_static_private_identifier_Consider_removing_the_experimental_decorator);
  }
  if (node->name() == nullptr && !ast::hasSyntacticModifier(node, ast::ModifierFlags::Default)) {
    grammarErrorOnFirstToken(node, diagnostics::A_class_declaration_without_the_default_modifier_must_have_a_name);
  }
  if (!containerAllowsBlockScopedVariable(node->parent)) {
    grammarErrorOnNode(node, diagnostics::X_0_declarations_can_only_be_declared_inside_a_block, {"class"});
  }
  checkClassLikeDeclaration(node);
  checkSourceElements(node->members());
  checkConstructorDeclaredProperties(node);
  registerForUnusedIdentifiersCheck(node);
}

void Checker::checkConstructorDeclaredProperties(ast::Node* node) {
  if (!ast::isInJSFile(node)) {
    return;
  }
  Type* classType = getDeclaredTypeOfSymbol(getSymbolOfDeclaration(node));
  for (ast::Symbol* property : getPropertiesOfType(classType)) {
    if (auto [kind, constructor] = isConstructorDeclaredThisProperty(property);
        kind == ThisAssignmentDeclarationKind::Constructor && constructor->parent == node) {
      getTypeOfSymbol(property);
    }
  }
}

void Checker::checkClassLikeDeclaration(ast::Node* node) {
  checkGrammarClassLikeDeclaration(node);
  checkDecorators(node);
  checkCollisionsForDeclarationName(node, node->name());
  checkTypeParameters(node->typeParameters());
  checkExportsOnMergedDeclarations(node);
  ast::Symbol* symbol = getSymbolOfDeclaration(node);
  Type* classType = getDeclaredTypeOfSymbol(symbol);
  InterfaceType* classTypeData = classType->asInterfaceType();
  Type* typeWithThis = getTypeWithThisArgument(classType, nullptr, false);
  Type* staticType = getTypeOfSymbol(symbol);
  checkTypeParameterListsIdentical(symbol);
  checkFunctionOrConstructorSymbol(symbol);
  checkObjectTypeForDuplicateDeclarations(node, true /*checkPrivateNames*/);

  // Only check for reserved static identifiers on non-ambient context.
  bool nodeInAmbientContext = core::hasFlag(node->flags, ast::NodeFlags::Ambient);
  if (!nodeInAmbientContext) {
    checkClassForStaticPropertyNameConflicts(node);
  }

  ast::Node* baseTypeNode = ast::getClassExtendsHeritageElement(node);
  if (baseTypeNode != nullptr) {
    checkSourceElements(baseTypeNode->typeArguments());
    auto baseTypes = getBaseTypes(classType);
    if (!baseTypes.empty()) {
      Type* baseType = baseTypes[0];
      Type* baseConstructorType = getBaseConstructorTypeOfClass(classType);
      checkJSDocAugmentsTagMatchesExtends(node, baseTypeNode, baseType);
      Type* staticBaseType = getApparentType(baseConstructorType);
      checkBaseTypeAccessibility(staticBaseType, baseTypeNode);
      checkSourceElement(baseTypeNode->expression());
      if (!baseTypeNode->typeArguments().empty()) {
        checkSourceElements(baseTypeNode->typeArguments());
        for (Signature* constructor :
             getConstructorsForTypeArguments(staticBaseType, baseTypeNode->typeArguments(), baseTypeNode)) {
          if (!checkTypeArgumentConstraints(baseTypeNode, signatureTypeParameters(constructor))) {
            break;
          }
        }
      }
      Type* baseWithThis = getTypeWithThisArgument(baseType, interfaceThisType(classTypeData), false);
      if (!checkTypeAssignableTo(typeWithThis, baseWithThis, nullptr, nullptr)) {
        issueMemberSpecificError(node, typeWithThis, baseWithThis,
                                 diagnostics::Class_0_incorrectly_extends_base_class_1);
      } else {
        // Report static side error only when instance type is assignable
        checkTypeAssignableTo(staticType, getTypeWithoutSignatures(staticBaseType),
                              node->name() != nullptr ? node->name() : node,
                              &diagnostics::Class_static_side_0_incorrectly_extends_base_class_static_side_1);
      }
      if (core::hasFlag(baseConstructorType->flags, TypeFlags::TypeVariable)) {
        if (!isMixinConstructorType(staticType)) {
          error(node->name() != nullptr ? node->name() : node,
                diagnostics::A_mixin_class_must_have_a_constructor_with_a_single_rest_parameter_of_type_any);
        } else {
          auto constructSignatures = getSignaturesOfType(baseConstructorType, SignatureKind::Construct);
          if (std::ranges::any_of(constructSignatures,
                                  [](Signature* s) { return core::hasFlag(s->flags, SignatureFlags::Abstract); }) &&
              !ast::hasSyntacticModifier(node, ast::ModifierFlags::Abstract)) {
            error(
                node->name() != nullptr ? node->name() : node,
                diagnostics::
                    A_mixin_class_that_extends_from_a_type_variable_containing_an_abstract_construct_signature_must_also_be_declared_abstract);
          }
        }
      }
      if (!(staticBaseType->symbol != nullptr &&
            core::hasFlag(staticBaseType->symbol->flags(), ast::SymbolFlags::Class)) &&
          !core::hasFlag(baseConstructorType->flags, TypeFlags::TypeVariable)) {
        // When the static base type is a "class-like" constructor function (but not actually a class), we verify
        // that all instantiated base constructor signatures return the same type.
        std::vector<Signature*> constructors =
            getInstantiatedConstructorsForTypeArguments(staticBaseType, baseTypeNode->typeArguments(), baseTypeNode);
        if (!std::ranges::all_of(constructors, [&](Signature* sig) {
              return isTypeIdenticalTo(getReturnTypeOfSignature(sig), baseType);
            })) {
          error(baseTypeNode->expression(), diagnostics::Base_constructors_must_all_have_the_same_return_type);
        }
      }
      checkKindsOfPropertyMemberOverrides(classType, baseType);
    }
  }
  checkMembersForOverrideModifier(node, classType, typeWithThis, staticType);
  for (ast::Node* typeRefNode : ast::getImplementsHeritageClauseElements(node)) {
    if (ast::isExpressionWithTypeArguments(typeRefNode)) {
      ast::Node* expr = typeRefNode->expression();
      if (!ast::isEntityNameExpression(expr) || ast::isOptionalChain(expr)) {
        error(expr,
              diagnostics::A_class_can_only_implement_an_identifier_Slashqualified_name_with_optional_type_arguments);
      }
    }
    checkTypeReferenceNode(typeRefNode);
    Type* t = getReducedType(getTypeFromTypeNode(typeRefNode));
    if (!isErrorType(t)) {
      if (isValidBaseType(t)) {
        const diagnostics::Message& genericDiag =
            t->symbol != nullptr && core::hasFlag(t->symbol->flags(), ast::SymbolFlags::Class)
                ? diagnostics::
                      Class_0_incorrectly_implements_class_1_Did_you_mean_to_extend_1_and_inherit_its_members_as_a_subclass
                : diagnostics::Class_0_incorrectly_implements_interface_1;
        Type* baseWithThis = getTypeWithThisArgument(t, interfaceThisType(classType->asInterfaceType()), false);
        if (!checkTypeAssignableTo(typeWithThis, baseWithThis, nullptr, nullptr)) {
          issueMemberSpecificError(node, typeWithThis, baseWithThis, genericDiag);
        }
      } else {
        error(
            typeRefNode,
            diagnostics::
                A_class_can_only_implement_an_object_type_or_intersection_of_object_types_with_statically_known_members);
      }
    }
  }
  checkIndexConstraints(classType, symbol, false /*isStaticIndex*/);
  checkIndexConstraints(staticType, symbol, true /*isStaticIndex*/);
  checkClassOrInterfaceForDuplicateIndexSignatures(node);
  checkPropertyInitialization(node);
}

void Checker::checkClassForStaticPropertyNameConflicts(ast::Node* node) {
  if (core::getUseDefineForClassFields(compilerOptions_)) {
    return;
  }
  for (ast::Node* member : node->members()) {
    ast::Node* memberNameNode = member->name();
    bool isStaticMember = ast::isStatic(member);
    if (isStaticMember && memberNameNode != nullptr) {
      std::string memberName = getEffectivePropertyNameForPropertyNameNode(memberNameNode).value_or("");
      if (memberName == "name" || memberName == "length" || memberName == "caller" || memberName == "arguments") {
        error(memberNameNode,
              diagnostics::Static_property_0_conflicts_with_built_in_property_Function_0_of_constructor_function_1,
              {memberName, symbolToString(getSymbolOfDeclaration(node))});
      }
    }
  }
}

void Checker::checkTypeParameterListsIdentical(ast::Symbol* symbol) {
  if (symbol->declarations().size() == 1) {
    return;
  }
  DeclaredTypeLinks* links = declaredTypeLinks_.get(symbol);
  // Tasks checking files that declare the symbol may get here at once; the first checks.
  if (!std::atomic_ref(links->typeParametersChecked).exchange(true, std::memory_order_acq_rel)) {
#ifdef TSPP_CENSUS
    censusCheckOnceSymbol(symbol);
#endif
    std::vector<ast::Node*> declarations = getClassOrInterfaceDeclarationsOfSymbol(symbol);
    if (declarations.size() <= 1) {
      return;
    }
    Type* t = getDeclaredTypeOfSymbol(symbol);
    if (!areTypeParametersIdentical(declarations, t->asInterfaceType()->localTypeParameters(), [](ast::Node* n) {
          auto tps = n->typeParameters();
          return std::vector<ast::Node*>(tps.begin(), tps.end());
        })) {
      // Report an error on every conflicting declaration.
      std::string name = symbolToString(symbol);
      for (ast::Node* declaration : declarations) {
        error(declaration->name(), diagnostics::All_declarations_of_0_must_have_identical_type_parameters, {name});
      }
    }
  }
}

std::vector<ast::Node*> Checker::getClassOrInterfaceDeclarationsOfSymbol(ast::Symbol* symbol) {
  std::vector<ast::Node*> result;
  for (ast::Node* d : symbol->declarations()) {
    if (ast::isClassDeclaration(d) || ast::isInterfaceDeclaration(d)) {
      result.push_back(d);
    }
  }
  return result;
}

bool Checker::areTypeParametersIdentical(
    std::span<ast::Node* const> declarations, std::span<Type* const> targetParameters,
    core::FunctionRef<std::vector<ast::Node*>(ast::Node*)> getTypeParameterDeclarations) {
  size_t maxTypeArgumentCount = targetParameters.size();
  int32_t minTypeArgumentCount = getMinTypeArgumentCount(targetParameters);
  for (ast::Node* declaration : declarations) {
    // If this declaration has too few or too many type parameters, we report an error
    std::vector<ast::Node*> sourceParameters = getTypeParameterDeclarations(declaration);
    if (static_cast<int32_t>(sourceParameters.size()) < minTypeArgumentCount ||
        sourceParameters.size() > maxTypeArgumentCount) {
      return false;
    }
    for (size_t i = 0; i < sourceParameters.size(); ++i) {
      ast::Node* source = sourceParameters[i];
      Type* target = targetParameters[i];
      // If the type parameter node does not have the same name as the resolved type
      // parameter at this position, we report an error.
      if (source->name()->text() != target->symbol->name()) {
        return false;
      }
      // If the type parameter node does not have an identical constraintNode as the resolved
      // type parameter at this position, we report an error.
      ast::Node* constraintNode = source->asTypeParameterDeclaration()->constraint;
      Type* targetConstraint = getConstraintOfTypeParameter(target);
      // relax check if later interface augmentation has no constraint, it's more broad and is OK to merge with
      // a more constrained interface (this could be generalized to a full hierarchy check, but that's maybe
      // overkill)
      if (constraintNode != nullptr && targetConstraint != nullptr &&
          !isTypeIdenticalTo(getTypeFromTypeNode(constraintNode), targetConstraint)) {
        return false;
      }
      // If the type parameter node has a default and it is not identical to the default
      // for the type parameter at this position, we report an error.
      ast::Node* defaultNode = source->asTypeParameterDeclaration()->defaultType;
      Type* targetDefault = getDefaultFromTypeParameter(target);
      if (defaultNode != nullptr && targetDefault != nullptr &&
          !isTypeIdenticalTo(getTypeFromTypeNode(defaultNode), targetDefault)) {
        return false;
      }
    }
  }
  return true;
}

void Checker::checkBaseTypeAccessibility(Type* t, ast::Node* node) {
  auto signatures = getSignaturesOfType(t, SignatureKind::Construct);
  if (std::optional<ConstructorAccessibilityError> accessibilityError =
          getConstructorAccessibilityError(node, signatures, ast::ModifierFlags::Private)) {
    error(node, diagnostics::Cannot_extend_a_class_0_Class_constructor_is_marked_as_private,
          {getFullyQualifiedName(accessibilityError->declaringClass->symbol, nullptr)});
  }
}

void Checker::issueMemberSpecificError(ast::Node* node, Type* typeWithThis, Type* baseWithThis,
                                       const diagnostics::Message& broadDiag) {
  // iterate over all implemented properties and issue errors on each one which isn't compatible, rather than the
  // class as a whole, if possible
  bool issuedMemberError = false;
  for (ast::Node* member : node->members()) {
    if (ast::isStatic(member)) {
      continue;
    }
    ast::Symbol* declaredProp = getSymbolOfDeclaration(member);
    if (declaredProp != nullptr && declaredProp->name() != ast::internalSymbolNameComputed) {
      ast::Symbol* prop = getPropertyOfType(typeWithThis, declaredProp->name());
      ast::Symbol* baseProp = getPropertyOfType(baseWithThis, declaredProp->name());
      if (prop != nullptr && baseProp != nullptr) {
        std::vector<ast::DiagnosticPtr> diags;
        if (!checkTypeAssignableToEx(getTypeOfSymbol(prop), getTypeOfSymbol(baseProp),
                                     member->name() != nullptr ? member->name() : member, nullptr /*headMessage*/,
                                     &diags)) {
          addDiagnostic(ast::newDiagnosticChain(
              diags[0], diagnostics::Property_0_in_type_1_is_not_assignable_to_the_same_property_in_base_type_2,
              {symbolToString(declaredProp), typeToString(typeWithThis), typeToString(baseWithThis)}));
          issuedMemberError = true;
        }
      }
    }
  }
  if (!issuedMemberError) {
    // check again with diagnostics to generate a less-specific error
    checkTypeAssignableTo(typeWithThis, baseWithThis, node->name() != nullptr ? node->name() : node, &broadDiag);
  }
}

Type* Checker::getTypeWithoutSignatures(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Object)) {
    StructuredType* resolved = resolveStructuredTypeMembers(t);
    if (!structuredSignatures(resolved).empty()) {
      Type* result = newObjectType(ObjectFlags::Anonymous, t->symbol);
      result->objectFlags |= ObjectFlags::MembersResolved;
      setStructuredMembers(result->asObjectType(), structuredGetMembers(resolved));
      // Go's getProperties: materialize lazily instantiated properties, then share the resolved slice.
      structuredGetProperties(resolved);
      setStructuredProperties(result->asObjectType(), structuredProperties(resolved));
      return result;
    }
  } else if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    std::vector<Type*> types;
    for (Type* m : t->types()) {
      types.push_back(getTypeWithoutSignatures(m));
    }
    return getIntersectionType(types);
  }
  return t;
}

void Checker::checkKindsOfPropertyMemberOverrides(Type* t, Type* baseType) {
  // TypeScript 1.0 spec (April 2014): 8.2.3
  // A derived class inherits all members from its base class it doesn't override.
  // Inheritance means that a derived class implicitly contains all non - overridden members of the base class.
  // Both public and private property members are inherited, but only public property members can be overridden.
  // A property member in a derived class is said to override a property member in a base class
  // when the derived class property member has the same name and kind(instance or static)
  // as the base class property member.
  // The type of an overriding property member must be assignable(section 3.8.4)
  // to the type of the overridden property member, or otherwise a compile - time error occurs.
  // Base class instance member functions can be overridden by derived class instance member functions,
  // but not by other kinds of members.
  // Base class instance member variables and accessors can be overridden by
  // derived class instance member variables and accessors, but not by other kinds of members.
  // NOTE: assignability is checked in checkClassDeclaration
  struct MemberInfo {
    std::vector<std::string> missedProperties;
    std::string baseTypeName;
    std::string typeName;
  };
  // Go keys a map by the class declaration; there is only ever the one, and the errors are sorted anyway.
  std::vector<std::pair<ast::Node*, MemberInfo>> notImplementedInfo;
  for (ast::Symbol* baseProperty : getPropertiesOfType(baseType)) {
    ast::Symbol* base = getTargetSymbol(baseProperty);
    if (core::hasFlag(base->flags(), ast::SymbolFlags::Prototype)) {
      continue;
    }
    ast::Symbol* baseSymbol = getPropertyOfObjectType(t, base->name());
    if (baseSymbol == nullptr) {
      continue;
    }
    ast::Symbol* derived = getTargetSymbol(baseSymbol);
    ast::ModifierFlags baseDeclarationFlags = getDeclarationModifierFlagsFromSymbol(base);
    // In order to resolve whether the inherited method was overridden in the base class or not,
    // we compare the Symbols obtained. Since getTargetSymbol returns the symbol on the *uninstantiated*
    // type declaration, derived and base resolve to the same symbol even in the case of generic classes.
    if (derived == base) {
      // derived class inherits base without override/redeclaration.
      if (core::hasFlag(baseDeclarationFlags, ast::ModifierFlags::Abstract)) {
        // It is an error to inherit an abstract member without implementing it or being declared abstract.
        // If there is no declaration for the derived class (as in the case of class expressions),
        // then the class cannot be declared abstract.
        ast::Node* derivedClassDecl = ast::getClassLikeDeclarationOfSymbol(t->symbol);
        if (derivedClassDecl == nullptr || !ast::hasSyntacticModifier(derivedClassDecl, ast::ModifierFlags::Abstract)) {
          // Searches other base types for a declaration that would satisfy the inherited abstract member.
          // (The class may have more than one base type via declaration merging with an interface with the
          // same name.)
          bool foundElsewhere = false;
          for (Type* otherBaseType : getBaseTypes(t)) {
            if (otherBaseType == baseType) {
              continue;
            }
            ast::Symbol* other = getPropertyOfObjectType(otherBaseType, base->name());
            if (other != nullptr && base != getTargetSymbol(other)) {
              // Derived property exists elsewhere.
              foundElsewhere = true;
              break;
            }
          }
          if (foundElsewhere) {
            continue;
          }
          std::string baseTypeName = typeToString(baseType);
          std::string typeName = typeToString(t);
          auto it = std::ranges::find(notImplementedInfo, derivedClassDecl, &std::pair<ast::Node*, MemberInfo>::first);
          if (it == notImplementedInfo.end()) {
            notImplementedInfo.emplace_back(derivedClassDecl, MemberInfo{});
            it = std::prev(notImplementedInfo.end());
          }
          it->second.missedProperties.push_back(symbolToString(baseProperty));
          it->second.baseTypeName = std::move(baseTypeName);
          it->second.typeName = std::move(typeName);
        }
      }
    } else {
      // derived overrides base.
      ast::ModifierFlags derivedDeclarationFlags = getDeclarationModifierFlagsFromSymbol(derived);
      if (core::hasFlag(baseDeclarationFlags, ast::ModifierFlags::Private) ||
          core::hasFlag(derivedDeclarationFlags, ast::ModifierFlags::Private)) {
        // either base or derived property is private - not override, skip it
        continue;
      }
      const diagnostics::Message* errorMessage = nullptr;
      ast::SymbolFlags basePropertyFlags = base->flags() & ast::SymbolFlags::PropertyOrAccessor;
      ast::SymbolFlags derivedPropertyFlags = derived->flags() & ast::SymbolFlags::PropertyOrAccessor;
      ast::Node* derivedErrorNode = ast::getNameOfDeclaration(derived->valueDeclaration());
      if (derivedErrorNode == nullptr) {
        derivedErrorNode = derived->valueDeclaration();
      }
      if (basePropertyFlags != ast::SymbolFlags::None && derivedPropertyFlags != ast::SymbolFlags::None) {
        // property/accessor is overridden with property/accessor
        if (core::hasFlag(base->checkFlags(), ast::CheckFlags::Mapped) ||
            (derived->valueDeclaration() != nullptr && ast::isBinaryExpression(derived->valueDeclaration())) ||
            arePropertiesAbstractOrInterface(base, baseDeclarationFlags)) {
          // when the base property is abstract or from an interface, base/derived flags don't need to match
          // for intersection properties, this must be true of *any* of the declarations, for others it must be
          // true of *all* same when the derived property is from an assignment
          continue;
        }
        bool overriddenInstanceProperty =
            basePropertyFlags != ast::SymbolFlags::Property && derivedPropertyFlags == ast::SymbolFlags::Property;
        bool overriddenInstanceAccessor =
            basePropertyFlags == ast::SymbolFlags::Property && derivedPropertyFlags != ast::SymbolFlags::Property;
        if (overriddenInstanceProperty || overriddenInstanceAccessor) {
          const diagnostics::Message& message =
              overriddenInstanceProperty
                  ? diagnostics::
                        X_0_is_defined_as_an_accessor_in_class_1_but_is_overridden_here_in_2_as_an_instance_property
                  : diagnostics::X_0_is_defined_as_a_property_in_class_1_but_is_overridden_here_in_2_as_an_accessor;
          error(derivedErrorNode, message, {symbolToString(base), typeToString(baseType), typeToString(t)});
        } else if (core::getUseDefineForClassFields(compilerOptions_)) {
          ast::Node* uninitialized = nullptr;
          for (ast::Node* d : derived->declarations()) {
            if (ast::isPropertyDeclaration(d) && d->initializer() == nullptr) {
              uninitialized = d;
              break;
            }
          }
          if (uninitialized != nullptr && !core::hasFlag(derived->flags(), ast::SymbolFlags::Transient) &&
              !core::hasFlag(baseDeclarationFlags, ast::ModifierFlags::Abstract) &&
              !core::hasFlag(derivedDeclarationFlags, ast::ModifierFlags::Abstract) &&
              std::ranges::none_of(derived->declarations(),
                                   [](ast::Node* d) { return core::hasFlag(d->flags, ast::NodeFlags::Ambient); })) {
            ast::Node* constructor = ast::findConstructorDeclaration(ast::getClassLikeDeclarationOfSymbol(t->symbol));
            ast::Node* propName = uninitialized->name();
            if (isExclamationToken(uninitialized->postfixToken()) || constructor == nullptr ||
                !ast::isIdentifier(propName) || !strictNullChecks_ ||
                !isPropertyInitializedInConstructor(propName, t, constructor)) {
              error(
                  derivedErrorNode,
                  diagnostics::
                      Property_0_will_overwrite_the_base_property_in_1_If_this_is_intentional_add_an_initializer_Otherwise_add_a_declare_modifier_or_remove_the_redundant_declaration,
                  {symbolToString(base), typeToString(baseType)});
            }
          }
        }
        // correct case
        continue;
      }
      if (isPrototypeProperty(base)) {
        if (isPrototypeProperty(derived) || core::hasFlag(derived->flags(), ast::SymbolFlags::Property)) {
          // method is overridden with method or property -- correct case
          continue;
        }
        errorMessage =
            &diagnostics::
                Class_0_defines_instance_member_function_1_but_extended_class_2_defines_it_as_instance_member_accessor;
      } else if (core::hasFlag(base->flags(), ast::SymbolFlags::Accessor)) {
        errorMessage =
            &diagnostics::
                Class_0_defines_instance_member_accessor_1_but_extended_class_2_defines_it_as_instance_member_function;
      } else {
        errorMessage =
            &diagnostics::
                Class_0_defines_instance_member_property_1_but_extended_class_2_defines_it_as_instance_member_function;
      }
      error(derivedErrorNode, *errorMessage, {typeToString(baseType), symbolToString(base), typeToString(t)});
    }
  }
  for (auto& [errorNode, memberInfo] : notImplementedInfo) {
    if (memberInfo.missedProperties.size() == 1) {
      const std::string& missedProperty = memberInfo.missedProperties[0];
      if (ast::isClassExpression(errorNode)) {
        error(errorNode,
              diagnostics::Non_abstract_class_expression_does_not_implement_inherited_abstract_member_0_from_class_1,
              {missedProperty, memberInfo.baseTypeName});
      } else {
        error(errorNode, diagnostics::Non_abstract_class_0_does_not_implement_inherited_abstract_member_1_from_class_2,
              {memberInfo.typeName, missedProperty, memberInfo.baseTypeName});
      }
    } else if (memberInfo.missedProperties.size() > 5) {
      std::string missedProperties =
          quotedAndCommaSeparated(std::span<const std::string>(memberInfo.missedProperties).subspan(0, 4));
      std::string remainingMissedProperties = std::to_string(memberInfo.missedProperties.size() - 4);
      if (ast::isClassExpression(errorNode)) {
        error(
            errorNode,
            diagnostics::
                Non_abstract_class_expression_is_missing_implementations_for_the_following_members_of_0_Colon_1_and_2_more,
            {memberInfo.baseTypeName, missedProperties, remainingMissedProperties});
      } else {
        error(errorNode,
              diagnostics::
                  Non_abstract_class_0_is_missing_implementations_for_the_following_members_of_1_Colon_2_and_3_more,
              {memberInfo.typeName, memberInfo.baseTypeName, missedProperties, remainingMissedProperties});
      }
    } else {
      std::string missedProperties = quotedAndCommaSeparated(memberInfo.missedProperties);
      if (ast::isClassExpression(errorNode)) {
        error(errorNode,
              diagnostics::
                  Non_abstract_class_expression_is_missing_implementations_for_the_following_members_of_0_Colon_1,
              {memberInfo.baseTypeName, missedProperties});
      } else {
        error(errorNode,
              diagnostics::Non_abstract_class_0_is_missing_implementations_for_the_following_members_of_1_Colon_2,
              {memberInfo.typeName, memberInfo.baseTypeName, missedProperties});
      }
    }
  }
}

bool Checker::arePropertiesAbstractOrInterface(ast::Symbol* base, ast::ModifierFlags baseDeclarationFlags) {
  auto isAbstractOrInterface = [&](ast::Node* d) { return isPropertyAbstractOrInterface(d, baseDeclarationFlags); };
  if (core::hasFlag(base->checkFlags(), ast::CheckFlags::Synthetic)) {
    return std::ranges::any_of(base->declarations(), isAbstractOrInterface);
  }
  return std::ranges::all_of(base->declarations(), isAbstractOrInterface);
}

bool Checker::isPropertyAbstractOrInterface(ast::Node* declaration, ast::ModifierFlags baseDeclarationFlags) {
  return ast::isInterfaceDeclaration(declaration->parent) ||
         (core::hasFlag(baseDeclarationFlags, ast::ModifierFlags::Abstract) &&
          (!ast::isPropertyDeclaration(declaration) || declaration->initializer() == nullptr));
}

void Checker::checkMembersForOverrideModifier(ast::Node* node, Type* t, Type* typeWithThis, Type* staticType) {
  Type* baseWithThis = nullptr;
  ast::Node* baseTypeNode = ast::getClassExtendsHeritageElement(node);
  if (baseTypeNode != nullptr) {
    auto baseTypes = getBaseTypes(t);
    if (!baseTypes.empty()) {
      baseWithThis = getTypeWithThisArgument(baseTypes[0], interfaceThisType(t->asInterfaceType()), false);
    }
  }
  Type* baseStaticType = getBaseConstructorTypeOfClass(t);
  for (ast::Node* member : node->members()) {
    if (!ast::hasSyntacticModifier(member, ast::ModifierFlags::Ambient)) {
      if (ast::isConstructorDeclaration(member)) {
        for (ast::Node* param : member->parameters()) {
          if (ast::isParameterPropertyDeclaration(param, member)) {
            checkMemberForOverrideModifier(node, staticType, baseStaticType, baseWithThis, t, typeWithThis, param);
          }
        }
      } else {
        checkMemberForOverrideModifier(node, staticType, baseStaticType, baseWithThis, t, typeWithThis, member);
      }
    }
  }
}

void Checker::checkMemberForOverrideModifier(ast::Node* node, Type* staticType, Type* baseStaticType,
                                             Type* baseWithThis, Type* t, Type* typeWithThis, ast::Node* member) {
  ast::Symbol* symbol = getSymbolOfDeclaration(member);
  if (symbol == nullptr) {
    return;
  }
  checkMemberForOverrideModifierWorker(node, staticType, baseStaticType, baseWithThis, t, typeWithThis,
                                       ast::hasSyntacticModifier(member, ast::ModifierFlags::Override),
                                       ast::hasSyntacticModifier(member, ast::ModifierFlags::Abstract),
                                       ast::isStatic(member), ast::isParameterDeclaration(member), symbol, member);
}

MemberOverrideStatus Checker::checkMemberForOverrideModifierWorker(ast::Node* node, Type* staticType,
                                                                   Type* baseStaticType, Type* baseWithThis, Type* t,
                                                                   Type* typeWithThis, bool memberHasOverrideModifier,
                                                                   bool memberHasAbstractModifier, bool memberIsStatic,
                                                                   bool memberIsParameterProperty, ast::Symbol* member,
                                                                   ast::Node* errorNode) {
  bool isJs = ast::isInJSFile(node);
  if (memberHasOverrideModifier && member->valueDeclaration() != nullptr &&
      ast::isClassElement(member->valueDeclaration()) && member->valueDeclaration()->name() != nullptr &&
      isNonBindableDynamicName(member->valueDeclaration()->name())) {
    if (errorNode != nullptr) {
      error(errorNode,
            isJs ? diagnostics::This_member_cannot_have_a_JSDoc_comment_with_an_override_tag_because_its_name_is_dynamic
                 : diagnostics::This_member_cannot_have_an_override_modifier_because_its_name_is_dynamic);
    }
    return MemberOverrideStatus::HasInvalidOverride;
  }
  if (baseWithThis != nullptr && (memberHasOverrideModifier || core::isTrue(compilerOptions_.noImplicitOverride))) {
    Type* thisType = memberIsStatic ? staticType : typeWithThis;
    Type* baseType = memberIsStatic ? baseStaticType : baseWithThis;
    ast::Symbol* prop = getPropertyOfType(thisType, member->name());
    ast::Symbol* baseProp = getPropertyOfType(baseType, member->name());
    if (prop != nullptr && baseProp == nullptr && memberHasOverrideModifier) {
      if (errorNode != nullptr) {
        ast::Symbol* suggestion = getSuggestedSymbolForNonexistentClassMember(ast::symbolName(member), baseType);
        if (suggestion != nullptr) {
          error(
              errorNode,
              isJs
                  ? diagnostics::
                        This_member_cannot_have_a_JSDoc_comment_with_an_override_tag_because_it_is_not_declared_in_the_base_class_0_Did_you_mean_1
                  : diagnostics::
                        This_member_cannot_have_an_override_modifier_because_it_is_not_declared_in_the_base_class_0_Did_you_mean_1,
              {typeToString(baseWithThis), symbolToString(suggestion)});
        } else {
          error(
              errorNode,
              isJs
                  ? diagnostics::
                        This_member_cannot_have_a_JSDoc_comment_with_an_override_tag_because_it_is_not_declared_in_the_base_class_0
                  : diagnostics::
                        This_member_cannot_have_an_override_modifier_because_it_is_not_declared_in_the_base_class_0,
              {typeToString(baseWithThis)});
        }
      }
      return MemberOverrideStatus::HasInvalidOverride;
    }
    if (prop != nullptr && baseProp != nullptr && !baseProp->declarations().empty() &&
        core::isTrue(compilerOptions_.noImplicitOverride) && !core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
      bool baseHasAbstract = std::ranges::any_of(baseProp->declarations(), [](ast::Node* d) {
        return ast::hasSyntacticModifier(d, ast::ModifierFlags::Abstract);
      });
      if (memberHasOverrideModifier) {
        return MemberOverrideStatus::None;
      }
      if (!baseHasAbstract) {
        if (errorNode != nullptr) {
          const diagnostics::Message& message =
              memberIsParameterProperty
                  ? (isJs
                         ? diagnostics::
                               This_parameter_property_must_have_a_JSDoc_comment_with_an_override_tag_because_it_overrides_a_member_in_the_base_class_0
                         : diagnostics::
                               This_parameter_property_must_have_an_override_modifier_because_it_overrides_a_member_in_base_class_0)
                  : (isJs
                         ? diagnostics::
                               This_member_must_have_a_JSDoc_comment_with_an_override_tag_because_it_overrides_a_member_in_the_base_class_0
                         : diagnostics::
                               This_member_must_have_an_override_modifier_because_it_overrides_a_member_in_the_base_class_0);
          error(errorNode, message, {typeToString(baseWithThis)});
        }
        return MemberOverrideStatus::NeedsOverride;
      }
      if (memberHasAbstractModifier) {
        if (errorNode != nullptr) {
          error(
              errorNode,
              diagnostics::
                  This_member_must_have_an_override_modifier_because_it_overrides_an_abstract_method_that_is_declared_in_the_base_class_0,
              {typeToString(baseWithThis)});
        }
        return MemberOverrideStatus::NeedsOverride;
      }
    }
  } else if (memberHasOverrideModifier) {
    if (errorNode != nullptr) {
      error(
          errorNode,
          isJs
              ? diagnostics::
                    This_member_cannot_have_a_JSDoc_comment_with_an_override_tag_because_its_containing_class_0_does_not_extend_another_class
              : diagnostics::
                    This_member_cannot_have_an_override_modifier_because_its_containing_class_0_does_not_extend_another_class,
          {typeToString(t)});
    }
    return MemberOverrideStatus::HasInvalidOverride;
  }
  return MemberOverrideStatus::None;
}

ast::Symbol* Checker::getSuggestedSymbolForNonexistentClassMember(std::string_view name, Type* baseType) {
  return getSpellingSuggestionForName(name, getPropertiesOfType(baseType), ast::SymbolFlags::ClassMember);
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
  ast::Symbol* sym = getSymbolOfDeclaration(node);
  DeclaredTypeLinks* links = declaredTypeLinks_.get(sym);
  if (!std::atomic_ref(links->indexSignaturesChecked).exchange(true, std::memory_order_acq_rel)) {
#ifdef TSPP_CENSUS
    censusCheckOnceSymbol(sym);
#endif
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

void Checker::checkPropertyInitialization(ast::Node* node) {
  if (!strictNullChecks_ || !strictPropertyInitialization_ || core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
    return;
  }
  ast::Node* constructor = ast::findConstructorDeclaration(node);
  for (ast::Node* member : node->members()) {
    if (core::hasFlag(member->modifierFlags(), ast::ModifierFlags::Ambient)) {
      continue;
    }
    if (!ast::isStatic(member) && isPropertyWithoutInitializer(member)) {
      ast::Node* propName = member->name();
      if (ast::isIdentifier(propName) || ast::isPrivateIdentifier(propName) || ast::isComputedPropertyName(propName)) {
        Type* t = getTypeOfSymbol(getSymbolOfDeclaration(member));
        if (!(core::hasFlag(t->flags, TypeFlags::AnyOrUnknown) || containsUndefinedType(t))) {
          if (constructor == nullptr || !isPropertyInitializedInConstructor(propName, t, constructor)) {
            error(member->name(),
                  diagnostics::Property_0_has_no_initializer_and_is_not_definitely_assigned_in_the_constructor,
                  {scanner::declarationNameToString(propName)});
          }
        }
      }
    }
  }
}

bool Checker::isPropertyWithoutInitializer(ast::Node* node) {
  return ast::isPropertyDeclaration(node) && !ast::hasSyntacticModifier(node, ast::ModifierFlags::Abstract) &&
         !isExclamationToken(node->postfixToken()) && node->initializer() == nullptr;
}

bool Checker::isPropertyInitializedInStaticBlocks(ast::Node* propName, Type* propType,
                                                  std::span<ast::Node* const> staticBlocks, int32_t startPos,
                                                  int32_t endPos) {
  for (ast::Node* staticBlock : staticBlocks) {
    // static block must be within the provided range as they are evaluated in document order (unlike constructors)
    if (staticBlock->pos() >= startPos && staticBlock->pos() <= endPos) {
      ast::Node* reference = factory_->newPropertyAccessExpression(
          factory_->newKeywordExpression(ast::Kind::ThisKeyword), nullptr, propName, ast::NodeFlags::None);
      reference->expression()->parent = reference;
      reference->parent = staticBlock;
      reference->flowNodeData()->flowNode = staticBlock->asClassStaticBlockDeclaration()->returnFlowNode;
      Type* flowType =
          getFlowTypeOfReferenceEx(reference, propType, getOptionalType(propType, false), nullptr, nullptr);
      if (!containsUndefinedType(flowType)) {
        return true;
      }
    }
  }
  return false;
}

bool Checker::isPropertyInitializedInConstructor(ast::Node* propName, Type* propType, ast::Node* constructor) {
  ast::Node* reference = nullptr;
  if (ast::isComputedPropertyName(propName)) {
    reference = factory_->newElementAccessExpression(factory_->newKeywordExpression(ast::Kind::ThisKeyword), nullptr,
                                                     propName->expression(), ast::NodeFlags::None);
  } else {
    reference = factory_->newPropertyAccessExpression(factory_->newKeywordExpression(ast::Kind::ThisKeyword), nullptr,
                                                      propName, ast::NodeFlags::None);
  }
  reference->expression()->parent = reference;
  reference->parent = constructor;
  reference->flowNodeData()->flowNode = constructor->asConstructorDeclaration()->returnFlowNode;
  Type* flowType = getFlowTypeOfReferenceEx(reference, propType, getOptionalType(propType, false), nullptr, nullptr);
  return !containsUndefinedType(flowType);
}

bool Checker::checkTypeArgumentConstraints(ast::Node* node, std::span<Type* const> typeParameters) {
  std::vector<Type*> typeArguments;
  bool typeArgumentsComputed = false;
  TypeMapper* mapper = nullptr;
  bool result = true;
  for (size_t i = 0; i < typeParameters.size(); ++i) {
    Type* typeParameter = typeParameters[i];
    Type* constraint = getConstraintOfTypeParameter(typeParameter);
    if (constraint != nullptr) {
      if (!typeArgumentsComputed) {
        typeArguments = getEffectiveTypeArguments(node, typeParameters);
        mapper = newTypeMapper(arena_, typeParameters, typeArguments);
        typeArgumentsComputed = true;
      }
      auto nodeTypeArguments = node->typeArguments();
      ast::Node* errorNode = i < nodeTypeArguments.size() ? nodeTypeArguments[i] : nullptr;
      result = result && checkTypeAssignableTo(typeArguments[i], instantiateType(constraint, mapper), errorNode,
                                               &diagnostics::Type_0_does_not_satisfy_the_constraint_1);
    }
  }
  return result;
}

ast::Node* Checker::getDeprecatedSuggestionNode(ast::Node* node) {
  node = ast::skipParentheses(node);
  switch (node->kind) {
    case ast::Kind::CallExpression:
    case ast::Kind::Decorator:
    case ast::Kind::NewExpression:
      return getDeprecatedSuggestionNode(node->expression());
    case ast::Kind::TaggedTemplateExpression:
      return getDeprecatedSuggestionNode(node->asTaggedTemplateExpression()->tag);
    case ast::Kind::JsxOpeningElement:
    case ast::Kind::JsxSelfClosingElement:
      return getDeprecatedSuggestionNode(node->tagName());
    case ast::Kind::ElementAccessExpression:
      return node->asElementAccessExpression()->argumentExpression;
    case ast::Kind::PropertyAccessExpression:
      return node->name();
    case ast::Kind::TypeReference: {
      ast::Node* typeName = node->asTypeReferenceNode()->typeName;
      if (ast::isQualifiedName(typeName)) {
        return typeName->asQualifiedName()->right;
      }
      break;
    }
    default:
      break;
  }
  return node;
}

ast::Symbol* Checker::getTargetSymbol(ast::Symbol* s) {
  // if symbol is instantiated its flags are not copied from the 'target'
  // so we'll need to get back original 'target' symbol to work with correct set of flags
  if (s != nullptr && core::hasFlag(s->checkFlags(), ast::CheckFlags::Instantiated)) {
    const ValueSymbolLinks* links = valueSymbolLinks_.tryGet(s);
    return links != nullptr ? links->target : nullptr;
  }
  return s;
}

bool isPrototypeProperty(ast::Symbol* symbol) {
  return core::hasFlag(symbol->flags(), ast::SymbolFlags::Method) ||
         core::hasFlag(symbol->checkFlags(), ast::CheckFlags::SyntheticMethod);
}

bool isExclamationToken(ast::Node* node) { return node != nullptr && node->kind == ast::Kind::ExclamationToken; }

ast::Node* walkUpOuterExpressions(ast::Node* node) {
  ast::Node* parent = node->parent;
  while (parent != nullptr && ast::isOuterExpression(parent, ast::OuterExpressionKinds::All)) {
    parent = parent->parent;
  }
  return parent;
}

ast::Node* getSetAccessorValueParameter(ast::Node* accessor) {
  std::span<ast::Node* const> parameters = accessor->parameters();
  if (!parameters.empty()) {
    bool hasThis = parameters.size() == 2 && ast::isThisParameter(parameters[0]);
    return parameters[hasThis ? 1 : 0];
  }
  return nullptr;
}

std::string quotedAndCommaSeparated(std::span<const std::string> items) {
  std::string result;
  for (const std::string& item : items) {
    if (!result.empty()) {
      result += ", ";
    }
    result += "'" + item + "'";
  }
  return result;
}

bool Checker::isNonBindableDynamicName(ast::Node* node) {
  return ast::isDynamicName(node) && !isLateBindableName(node);
}

std::optional<Checker::ConstructorAccessibilityError> Checker::getConstructorAccessibilityError(
    ast::Node* node, std::span<Signature* const> signatures, ast::ModifierFlags modifiersMask) {
  for (Signature* signature : signatures) {
    if (signature->declaration == nullptr) {
      continue;
    }
    ast::Node* declaration = signature->declaration;
    ast::ModifierFlags modifiers = declaration->modifierFlags() & modifiersMask;
    // (1) Public constructors and (2) constructor functions are always accessible.
    if (modifiers == ast::ModifierFlags::None || !ast::isConstructorDeclaration(declaration)) {
      continue;
    }
    ast::Symbol* classSymbol = declaration->parent->declarationData()->symbol;
    ast::Node* declaringClassDeclaration = ast::getClassLikeDeclarationOfSymbol(classSymbol);
    // A private or protected constructor can only be instantiated within its own class (or a subclass, for protected)
    if (!isNodeWithinClass(node, declaringClassDeclaration)) {
      ast::Node* containingClass = ast::getContainingClass(node);
      if (containingClass != nullptr && core::hasFlag(modifiers, ast::ModifierFlags::Protected)) {
        Type* containingType = getTypeOfNode(containingClass);
        if (typeHasProtectedAccessibleBase(classSymbol, containingType)) {
          continue;
        }
      }
      return ConstructorAccessibilityError{modifiers, getDeclaredTypeOfSymbol(classSymbol)};
    }
  }
  return std::nullopt;
}

bool Checker::typeHasProtectedAccessibleBase(ast::Symbol* target, Type* t) {
  std::span<Type* const> baseTypes = getBaseTypes(getTargetType(t));
  if (baseTypes.empty()) {
    return false;
  }
  Type* firstBase = baseTypes[0];
  if (core::hasFlag(firstBase->flags, TypeFlags::Intersection)) {
    std::span<Type* const> types = firstBase->types();
    auto [mixinFlags, mixinCount] = findMixins(types);
    (void)mixinCount;
    for (size_t i = 0; i < types.size(); ++i) {
      Type* intersectionMember = types[i];
      // We want to ignore mixin ctors
      if (!mixinFlags[i] &&
          core::hasFlag(intersectionMember->objectFlags, ObjectFlags::Class | ObjectFlags::Interface)) {
        if (intersectionMember->symbol == target) {
          return true;
        }
        if (typeHasProtectedAccessibleBase(target, intersectionMember)) {
          return true;
        }
      }
    }
    return false;
  }
  if (firstBase->symbol == target) {
    return true;
  }
  return typeHasProtectedAccessibleBase(target, firstBase);
}

void Checker::checkTypeParameters(std::span<ast::Node* const> typeParameterDeclarations) {
  bool seenDefault = false;
  for (size_t i = 0; i < typeParameterDeclarations.size(); ++i) {
    ast::Node* node = typeParameterDeclarations[i];
    checkTypeParameter(node);
    ast::Node* defaultTypeNode = node->asTypeParameterDeclaration()->defaultType;
    if (defaultTypeNode != nullptr) {
      seenDefault = true;
      checkTypeParametersNotReferenced(defaultTypeNode, typeParameterDeclarations, i);
    } else if (seenDefault) {
      error(node, diagnostics::Required_type_parameters_may_not_follow_optional_type_parameters);
    }
    for (size_t j = 0; j < i; ++j) {
      if (typeParameterDeclarations[j]->declarationData()->symbol == node->declarationData()->symbol) {
        error(node->name(), diagnostics::Duplicate_identifier_0, {scanner::declarationNameToString(node->name())});
      }
    }
  }
}

// Check that type parameter defaults only reference previously declared type parameters
void Checker::checkTypeParametersNotReferenced(ast::Node* root, std::span<ast::Node* const> typeParameters,
                                               size_t index) {
  std::function<bool(ast::Node*)> visit = [&](ast::Node* node) -> bool {
    if (ast::isTypeReferenceNode(node)) {
      Type* t = getTypeFromTypeReference(node);
      if (core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
        for (size_t i = index; i < typeParameters.size(); ++i) {
          if (t->symbol == getSymbolOfDeclaration(typeParameters[i])) {
            error(node, diagnostics::Type_parameter_defaults_can_only_reference_previously_declared_type_parameters);
          }
        }
      }
    }
    return node->forEachChild(visit);
  };
  visit(root);
}

void Checker::registerForUnusedIdentifiersCheck(ast::Node* node) {
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
  SourceFileLinks* links = sourceFileLinks_.get(sourceFile);
  std::lock_guard lock(links->queueMu);
  links->identifierCheckNodes.push_back(node);
}

void Checker::checkDecorators(ast::Node* node) {
  // skip this check for nodes that cannot have decorators. These should have already had an error reported by
  // checkGrammarModifiers.
  if (!ast::canHaveDecorators(node) || !ast::hasDecorators(node) ||
      !ast::nodeCanBeDecorated(legacyDecorators_, node, node->parent, node->parent->parent)) {
    return;
  }
  ast::Node* firstDecorator = nullptr;
  for (ast::Node* modifier : node->modifierNodes()) {
    if (ast::isDecorator(modifier)) {
      firstDecorator = modifier;
      break;
    }
  }
  if (firstDecorator == nullptr) {
    return;
  }
  if (legacyDecorators_) {
    checkExternalEmitHelpers(firstDecorator, ExternalEmitHelpers::Decorate);
    if (ast::isParameterDeclaration(node)) {
      checkExternalEmitHelpers(firstDecorator, ExternalEmitHelpers::Param);
    }
  } else if (languageVersion_ < languageFeatureMinimumTarget.classAndClassElementDecorators) {
    checkExternalEmitHelpers(firstDecorator, ExternalEmitHelpers::ESDecorateAndRunInitializers);
    if (ast::isClassDeclaration(node)) {
      if (node->name() == nullptr || getFirstTransformableStaticClassElement(node) != nullptr) {
        checkExternalEmitHelpers(firstDecorator, ExternalEmitHelpers::SetFunctionName);
      }
    } else if (!ast::isClassExpression(node)) {
      ast::Node* name = node->name();
      if (ast::isPrivateIdentifier(name) &&
          (ast::isMethodDeclaration(node) || ast::isAccessor(node) || ast::isAutoAccessorPropertyDeclaration(node))) {
        checkExternalEmitHelpers(firstDecorator, ExternalEmitHelpers::SetFunctionName);
      }
      if (ast::isComputedPropertyName(name)) {
        checkExternalEmitHelpers(firstDecorator, ExternalEmitHelpers::PropKey);
      }
    }
  }
  markLinkedReferences(node, ReferenceHint::Decorator);
  for (ast::Node* modifier : node->modifierNodes()) {
    if (ast::isDecorator(modifier)) {
      checkDecorator(modifier);
    }
  }
}

void Checker::checkDecorator(ast::Node* node) {
  checkGrammarDecorator(node->asDecorator());
  Signature* signature = getResolvedSignature(node, nullptr, CheckMode::Normal);
  checkDeprecatedSignature(signature, node);
  Type* returnType = getReturnTypeOfSignature(signature);
  if (core::hasFlag(returnType->flags, TypeFlags::Any)) {
    return;
  }
  // if we fail to get a signature and return type here, we will have already reported a grammar error in
  // `checkDecorators`.
  Signature* decoratorSignature = getDecoratorCallSignature(node);
  if (decoratorSignature == nullptr || signatureResolvedReturnType(decoratorSignature) == nullptr) {
    return;
  }
  const diagnostics::Message* headMessage = nullptr;
  Type* expectedReturnType = signatureResolvedReturnType(decoratorSignature);
  switch (node->parent->kind) {
    case ast::Kind::ClassDeclaration:
    case ast::Kind::ClassExpression:
      headMessage = &diagnostics::Decorator_function_return_type_0_is_not_assignable_to_type_1;
      break;
    case ast::Kind::PropertyDeclaration:
      if (!legacyDecorators_) {
        headMessage = &diagnostics::Decorator_function_return_type_0_is_not_assignable_to_type_1;
        break;
      }
      [[fallthrough]];
    case ast::Kind::Parameter:
      headMessage = &diagnostics::Decorator_function_return_type_is_0_but_is_expected_to_be_void_or_any;
      break;
    case ast::Kind::MethodDeclaration:
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
      headMessage = &diagnostics::Decorator_function_return_type_0_is_not_assignable_to_type_1;
      break;
    default:
      core::fatal("Unhandled case in checkDecorator");
  }
  checkTypeAssignableTo(returnType, expectedReturnType, node->expression(), headMessage);
}

namespace {

constexpr std::array<std::string_view, 4> kSyncBuiltinIteratorTypeNames = {"ArrayIterator", "MapIterator",
                                                                           "SetIterator", "StringIterator"};

const IterationTypesResolver kSyncIterationTypesResolver = {
    false,
    "iterator",
    "Iterator",
    "Iterable",
    "IterableIterator",
    "IteratorObject",
    "Generator",
    kSyncBuiltinIteratorTypeNames,
    &diagnostics::An_iterator_must_have_a_next_method,
    &diagnostics::The_0_property_of_an_iterator_must_be_a_method,
    &diagnostics::The_type_returned_by_the_0_method_of_an_iterator_must_have_a_value_property,
};

constexpr std::array<std::string_view, 1> kAsyncBuiltinIteratorTypeNames = {"ReadableStreamAsyncIterator"};

const IterationTypesResolver kAsyncIterationTypesResolver = {
    true,
    "asyncIterator",
    "AsyncIterator",
    "AsyncIterable",
    "AsyncIterableIterator",
    "AsyncIteratorObject",
    "AsyncGenerator",
    kAsyncBuiltinIteratorTypeNames,
    &diagnostics::An_async_iterator_must_have_a_next_method,
    &diagnostics::The_0_property_of_an_async_iterator_must_be_a_method,
    &diagnostics::
        The_type_returned_by_the_0_method_of_an_async_iterator_must_be_a_promise_for_a_type_with_a_value_property,
};

bool isES2015OrLaterIterable(std::string_view n) {
  return n == "Float32Array" || n == "Float64Array" || n == "Int16Array" || n == "Int32Array" || n == "Int8Array" ||
         n == "NodeList" || n == "Uint16Array" || n == "Uint32Array" || n == "Uint8Array" || n == "Uint8ClampedArray";
}

}  // namespace

const IterationTypesResolver& Checker::syncIterationTypesResolver() { return kSyncIterationTypesResolver; }

const IterationTypesResolver& Checker::asyncIterationTypesResolver() { return kAsyncIterationTypesResolver; }

Type* Checker::checkIteratedTypeOrElementType(IterationUse use, Type* inputType, Type* sentType, ast::Node* errorNode) {
  if (isTypeAny(inputType)) {
    return inputType;
  }
  Type* t = getIteratedTypeOrElementType(use, inputType, sentType, errorNode, true /*checkAssignability*/);
  return t != nullptr ? t : anyType_;
}

Type* Checker::getIteratedTypeOrElementType(IterationUse use, Type* inputType, Type* sentType, ast::Node* errorNode,
                                            bool checkAssignability) {
  bool allowAsyncIterables = core::hasFlag(use, IterationUse::AllowsAsyncIterablesFlag);
  if (inputType == neverType_) {
    if (errorNode != nullptr) {
      reportTypeNotIterableError(errorNode, inputType, allowAsyncIterables);
    }
    return nullptr;
  }
  bool iterableExists = getGlobalTypeCached("Iterable", 3, false) != emptyGenericType_;
  bool possibleOutOfBounds =
      core::isTrue(compilerOptions_.noUncheckedIndexedAccess) && core::hasFlag(use, IterationUse::PossiblyOutOfBounds);
  if (iterableExists || allowAsyncIterables) {
    IterationTypes iterationTypes = getIterationTypesOfIterable(inputType, use, iterableExists ? errorNode : nullptr);
    if (checkAssignability) {
      if (iterationTypes.nextType != nullptr) {
        const diagnostics::Message* diagnostic = nullptr;
        if (core::hasFlag(use, IterationUse::ForOfFlag)) {
          diagnostic =
              &diagnostics::
                  Cannot_iterate_value_because_the_next_method_of_its_iterator_expects_type_1_but_for_of_will_always_send_0;
        } else if (core::hasFlag(use, IterationUse::SpreadFlag)) {
          diagnostic =
              &diagnostics::
                  Cannot_iterate_value_because_the_next_method_of_its_iterator_expects_type_1_but_array_spread_will_always_send_0;
        } else if (core::hasFlag(use, IterationUse::DestructuringFlag)) {
          diagnostic =
              &diagnostics::
                  Cannot_iterate_value_because_the_next_method_of_its_iterator_expects_type_1_but_array_destructuring_will_always_send_0;
        } else if (core::hasFlag(use, IterationUse::YieldStarFlag)) {
          diagnostic =
              &diagnostics::
                  Cannot_delegate_iteration_to_value_because_the_next_method_of_its_iterator_expects_type_1_but_the_containing_generator_will_always_send_0;
        }
        if (diagnostic != nullptr) {
          checkTypeAssignableTo(sentType, iterationTypes.nextType, errorNode, diagnostic);
        }
      }
    }
    if (iterationTypes.yieldType != nullptr || iterableExists) {
      if (iterationTypes.yieldType == nullptr) {
        return nullptr;
      }
      if (possibleOutOfBounds) {
        return includeUndefinedInIndexSignature(iterationTypes.yieldType);
      }
      return iterationTypes.yieldType;
    }
  }
  Type* arrayType = inputType;
  bool hasStringConstituent = false;
  // If strings are permitted, remove any string-like constituents from the array type.
  // This allows us to find other non-string element types from an array unioned with
  // a string.
  if (core::hasFlag(use, IterationUse::AllowsStringInputFlag)) {
    if (core::hasFlag(arrayType->flags, TypeFlags::Union)) {
      // After we remove all types that are StringLike, we will know if there was a string constituent
      // based on whether the result of filter is a new array.
      auto arrayTypes = inputType->types();
      std::vector<Type*> filteredTypes;
      for (Type* t : arrayTypes) {
        if (!core::hasFlag(t->flags, TypeFlags::StringLike)) {
          filteredTypes.push_back(t);
        }
      }
      if (filteredTypes.size() != arrayTypes.size()) {
        arrayType = getUnionTypeEx(filteredTypes, UnionReduction::Subtype, nullptr, nullptr);
      }
    } else if (core::hasFlag(arrayType->flags, TypeFlags::StringLike)) {
      arrayType = neverType_;
    }
    hasStringConstituent = arrayType != inputType;
    if (hasStringConstituent) {
      // Now that we've removed all the StringLike types, if no constituents remain, then the entire
      // arrayOrStringType was a string.
      if (core::hasFlag(arrayType->flags, TypeFlags::Never)) {
        if (possibleOutOfBounds) {
          return includeUndefinedInIndexSignature(stringType_);
        }
        return stringType_;
      }
    }
  }
  if (!isArrayLikeType(arrayType)) {
    if (errorNode != nullptr) {
      // Which error we report depends on whether we allow strings or if there was a
      // string constituent. For example, if the input type is number | string, we
      // want to say that number is not an array type. But if the input was just
      // number and string input is allowed, we want to say that number is not an
      // array type or a string type.
      bool allowsStrings = core::hasFlag(use, IterationUse::AllowsStringInputFlag) && !hasStringConstituent;
      auto [defaultDiagnostic, maybeMissingAwait] = getIterationDiagnosticDetails(use, inputType, allowsStrings);
      errorAndMaybeSuggestAwait(errorNode, maybeMissingAwait && getAwaitedTypeOfPromise(arrayType) != nullptr,
                                *defaultDiagnostic, {typeToString(arrayType)});
    }
    if (hasStringConstituent) {
      if (possibleOutOfBounds) {
        return includeUndefinedInIndexSignature(stringType_);
      }
      return stringType_;
    }
    return nullptr;
  }
  Type* arrayElementType = getIndexTypeOfType(arrayType, numberType_);
  if (hasStringConstituent && arrayElementType != nullptr) {
    // This is just an optimization for the case where arrayOrStringType is string | string[]
    if (core::hasFlag(arrayElementType->flags, TypeFlags::StringLike) &&
        !core::isTrue(compilerOptions_.noUncheckedIndexedAccess)) {
      return stringType_;
    }
    if (possibleOutOfBounds) {
      std::array<Type*, 3> parts = {arrayElementType, stringType_, undefinedType_};
      return getUnionTypeEx(parts, UnionReduction::Subtype, nullptr, nullptr);
    }
    std::array<Type*, 2> parts = {arrayElementType, stringType_};
    return getUnionTypeEx(parts, UnionReduction::Subtype, nullptr, nullptr);
  }
  if (core::hasFlag(use, IterationUse::PossiblyOutOfBounds)) {
    return includeUndefinedInIndexSignature(arrayElementType);
  }
  return arrayElementType;
}

// Gets the requested "iteration type" from a type that is either `Iterable`-like, `Iterator`-like,
// `IterableIterator`-like, or `Generator`-like (for a non-async generator); or `AsyncIterable`-like,
// `AsyncIterator`-like, `AsyncIterableIterator`-like, or `AsyncGenerator`-like (for an async generator).
Type* Checker::getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind typeKind, Type* returnType,
                                                             bool isAsyncGenerator) {
  if (isTypeAny(returnType)) {
    return nullptr;
  }
  IterationTypes iterationTypes = getIterationTypesOfGeneratorFunctionReturnType(returnType, isAsyncGenerator);
  switch (typeKind) {
    case IterationTypeKind::Yield:
      return iterationTypes.yieldType;
    case IterationTypeKind::Return:
      return iterationTypes.returnType;
    case IterationTypeKind::Next:
      return iterationTypes.nextType;
  }
  core::fatal("Unhandled case in getType(IterationTypeKind)");
}

IterationTypes Checker::getIterationTypesOfGeneratorFunctionReturnType(Type* t, bool isAsyncGenerator) {
  if (isTypeAny(t)) {
    return IterationTypes{anyType_, anyType_, anyType_};
  }
  IterationUse use = isAsyncGenerator ? IterationUse::AsyncGeneratorReturnType : IterationUse::GeneratorReturnType;
  const IterationTypesResolver& resolver =
      isAsyncGenerator ? kAsyncIterationTypesResolver : kSyncIterationTypesResolver;
  IterationTypes result = getIterationTypesOfIterable(t, use, nullptr /*errorNode*/);
  if (result.hasTypes()) {
    return result;
  }
  return getIterationTypesOfIterator(t, resolver, nullptr /*errorNode*/, nullptr /*diagnosticOutput*/);
}

// Gets the requested "iteration type" from an `Iterable`-like or `AsyncIterable`-like type.
Type* Checker::getIterationTypeOfIterable(IterationUse use, IterationTypeKind typeKind, Type* inputType,
                                          ast::Node* errorNode) {
  if (isTypeAny(inputType)) {
    return nullptr;
  }
  IterationTypes iterationTypes = getIterationTypesOfIterable(inputType, use, errorNode);
  switch (typeKind) {
    case IterationTypeKind::Yield:
      return iterationTypes.yieldType;
    case IterationTypeKind::Return:
      return iterationTypes.returnType;
    case IterationTypeKind::Next:
      return iterationTypes.nextType;
  }
  core::fatal("Unhandled case in getType(IterationTypeKind)");
}

// Gets the *yield*, *return*, and *next* types from an `Iterable`-like or `AsyncIterable`-like type.
IterationTypes Checker::getIterationTypesOfIterable(Type* t, IterationUse use, ast::Node* errorNode) {
  t = getReducedType(t);
  if (isTypeAny(t)) {
    return IterationTypes{anyType_, anyType_, anyType_};
  }
  IterationTypesKey key{t->id, use & IterationUse::CacheFlags};
  // If we are reporting errors and encounter a cached `noIterationTypes`, we should ignore the cached value and
  // continue as if nothing was cached. In addition, we should not cache any new results for this call.
  bool noCache = false;
  if (auto it = iterationTypesCache_.find(key); it != iterationTypesCache_.end()) {
    if (errorNode == nullptr || it->second.hasTypes()) {
      return it->second;
    }
    noCache = true;
  }
  IterationTypes result = getIterationTypesOfIterableWorker(t, use, errorNode);
  if (!noCache) {
    iterationTypesCache_[key] = result;
  }
  return result;
}

IterationTypes Checker::getIterationTypesOfIterableWorker(Type* t, IterationUse use, ast::Node* errorNode) {
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    std::vector<IterationTypes> allIterationTypes;
    allIterationTypes.reserve(t->types().size());
    for (Type* constituent : t->types()) {
      IterationTypes iterationTypes = getIterationTypesOfIterableWorker(constituent, use, nullptr);
      if (!iterationTypes.hasTypes()) {
        if (errorNode != nullptr) {
          bool allowAsync = core::hasFlag(use, IterationUse::AllowsAsyncIterablesFlag);
          deferredDiagnosticCallbacks_.push_back(
              [this, errorNode, t, allowAsync]() { reportTypeNotIterableError(errorNode, t, allowAsync); });
        }
        return IterationTypes{};
      }
      allIterationTypes.push_back(iterationTypes);
    }
    return combineIterationTypes(allIterationTypes);
  }
  std::vector<ast::DiagnosticPtr> diags;
  if (core::hasFlag(use, IterationUse::AllowsAsyncIterablesFlag)) {
    IterationTypes iterationTypes = getIterationTypesOfIterableFast(t, kAsyncIterationTypesResolver);
    if (iterationTypes.hasTypes()) {
      if (core::hasFlag(use, IterationUse::ForOfFlag)) {
        return getAsyncFromSyncIterationTypes(iterationTypes, errorNode);
      }
      return iterationTypes;
    }
    iterationTypes = getIterationTypesOfIterableSlow(t, kAsyncIterationTypesResolver, errorNode, &diags);
    if (iterationTypes.hasTypes()) {
      for (ast::DiagnosticPtr& d : diags) {
        addDiagnostic(std::move(d));
      }
      return iterationTypes;
    }
  }
  if (core::hasFlag(use, IterationUse::AllowsSyncIterablesFlag)) {
    IterationTypes iterationTypes = getIterationTypesOfIterableFast(t, kSyncIterationTypesResolver);
    if (iterationTypes.hasTypes()) {
      if (core::hasFlag(use, IterationUse::AllowsAsyncIterablesFlag)) {
        return getAsyncFromSyncIterationTypes(iterationTypes, errorNode);
      }
      return iterationTypes;
    }
    iterationTypes = getIterationTypesOfIterableSlow(t, kSyncIterationTypesResolver, errorNode, &diags);
    if (iterationTypes.hasTypes()) {
      for (ast::DiagnosticPtr& d : diags) {
        addDiagnostic(std::move(d));
      }
      if (core::hasFlag(use, IterationUse::AllowsAsyncIterablesFlag)) {
        return getAsyncFromSyncIterationTypes(iterationTypes, errorNode);
      }
      return iterationTypes;
    }
  }
  if (errorNode != nullptr) {
    // We defer the diagnostic because TypeToString may attempt to resolve symbols that are already being
    // resolved, possibly causing circularities.
    bool allowAsync = core::hasFlag(use, IterationUse::AllowsAsyncIterablesFlag);
    auto related = std::make_shared<std::vector<ast::DiagnosticPtr>>(std::move(diags));
    deferredDiagnosticCallbacks_.push_back([this, errorNode, t, allowAsync, related]() {
      ast::DiagnosticPtr diagnostic = reportTypeNotIterableError(errorNode, t, allowAsync);
      for (ast::DiagnosticPtr& d : *related) {
        diagnostic->addRelatedInfo(d);
      }
    });
  }
  return IterationTypes{};
}

IterationTypes Checker::getIterationTypesOfIterableFast(Type* t, const IterationTypesResolver& r) {
  // As an optimization, if the type is an instantiation of the following global type, then
  // just grab its related type arguments:
  // - `Iterable<T, TReturn, TNext>` or `AsyncIterable<T, TReturn, TNext>`
  // - `IteratorObject<T, TReturn, TNext>` or `AsyncIteratorObject<T, TReturn, TNext>`
  // - `IterableIterator<T, TReturn, TNext>` or `AsyncIterableIterator<T, TReturn, TNext>`
  // - `Generator<T, TReturn, TNext>` or `AsyncGenerator<T, TReturn, TNext>`
  if (isReferenceToType(t, getGlobalTypeCached(r.iterableTypeName, 3, false)) ||
      isReferenceToType(t, getGlobalTypeCached(r.iteratorObjectTypeName, 3, false)) ||
      isReferenceToType(t, getGlobalTypeCached(r.iterableIteratorTypeName, 3, false)) ||
      isReferenceToType(t, getGlobalTypeCached(r.generatorTypeName, 3, false))) {
    std::span<Type* const> typeArguments = getTypeArguments(t);
    return getResolvedIterationTypes(r, typeArguments[0], typeArguments[1], typeArguments[2]);
  }
  // As an optimization, if the type is an instantiation of one of the following global types, then
  // just grab the related type argument:
  // - `ArrayIterator<T>`
  // - `MapIterator<T>`
  // - `SetIterator<T>`
  // - `StringIterator<T>`
  // - `ReadableStreamAsyncIterator<T>`
  if (isReferenceToSomeType(t, r.builtinIteratorTypeNames)) {
    return getResolvedIterationTypes(r, getTypeArguments(t)[0], getBuiltinIteratorReturnType(), unknownType_);
  }
  return IterationTypes{};
}

IterationTypes Checker::getResolvedIterationTypes(const IterationTypesResolver& r, Type* yieldType, Type* returnType,
                                                  Type* nextType) {
  Type* resolvedYield = resolveIterationType(r, yieldType, nullptr /*errorNode*/);
  Type* resolvedReturn = resolveIterationType(r, returnType, nullptr /*errorNode*/);
  return IterationTypes{resolvedYield != nullptr ? resolvedYield : yieldType,
                        resolvedReturn != nullptr ? resolvedReturn : returnType, nextType};
}

Type* Checker::resolveIterationType(const IterationTypesResolver& r, Type* t, ast::Node* errorNode) {
  if (r.isAsync) {
    return getAwaitedTypeEx(
        t, errorNode,
        &diagnostics::Type_of_await_operand_must_either_be_a_valid_promise_or_must_not_contain_a_callable_then_member,
        {});
  }
  return t;
}

bool Checker::isReferenceToType(Type* t, Type* target) {
  return t != nullptr && core::hasFlag(t->objectFlags, ObjectFlags::Reference) && t->target() == target;
}

bool Checker::isReferenceToSomeType(Type* t, std::span<std::string_view const> targetNames) {
  if (t == nullptr || !core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {
    return false;
  }
  return std::ranges::any_of(targetNames,
                             [&](std::string_view name) { return t->target() == getGlobalTypeCached(name, 1, false); });
}

Type* Checker::getBuiltinIteratorReturnType() { return strictBuiltinIteratorReturn_ ? undefinedType_ : anyType_; }

IterationTypes Checker::combineIterationTypes(std::span<IterationTypes const> iterationTypes) {
  return IterationTypes{
      getIterationTypeUnion(iterationTypes, &IterationTypes::yieldType),
      getIterationTypeUnion(iterationTypes, &IterationTypes::returnType),
      getIterationTypeUnion(iterationTypes, &IterationTypes::nextType),
  };
}

Type* Checker::getIterationTypeUnion(std::span<IterationTypes const> iterationTypes, Type* IterationTypes::* field) {
  std::vector<Type*> types;
  for (const IterationTypes& t : iterationTypes) {
    if (t.*field != nullptr) {
      types.push_back(t.*field);
    }
  }
  if (types.empty()) {
    return nullptr;
  }
  return getUnionType(types);
}

IterationTypes Checker::getAsyncFromSyncIterationTypes(IterationTypes iterationTypes, ast::Node* errorNode) {
  if (!iterationTypes.hasTypes() || (iterationTypes.yieldType == anyType_ && iterationTypes.returnType == anyType_ &&
                                     iterationTypes.nextType == anyType_)) {
    return iterationTypes;
  }
  // if we're requesting diagnostics, report errors for a missing `Awaited<T>`.
  if (errorNode != nullptr) {
    getGlobalTypeAliasSymbolCached("Awaited", 1, true);
  }
  Type* yieldType = getAwaitedTypeEx(iterationTypes.yieldType, errorNode, nullptr, {});
  Type* returnType = getAwaitedTypeEx(iterationTypes.returnType, errorNode, nullptr, {});
  return IterationTypes{yieldType != nullptr ? yieldType : anyType_, returnType != nullptr ? returnType : anyType_,
                        iterationTypes.nextType};
}

// Gets the *yield*, *return*, and *next* types of an `Iterable`-like or `AsyncIterable`-like
// type from its members.
IterationTypes Checker::getIterationTypesOfIterableSlow(Type* t, const IterationTypesResolver& r, ast::Node* errorNode,
                                                        std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  ast::Symbol* method = getPropertyOfType(t, getPropertyNameForKnownSymbolName(r.iteratorSymbolName));
  if (method != nullptr && !core::hasFlag(method->flags(), ast::SymbolFlags::Optional)) {
    Type* methodType = getTypeOfSymbol(method);
    if (isTypeAny(methodType)) {
      return IterationTypes{anyType_, anyType_, anyType_};
    }
    std::span<Signature* const> allSignatures = getSignaturesOfType(methodType, SignatureKind::Call);
    std::vector<Signature*> validSignatures;
    for (Signature* sig : allSignatures) {
      if (getMinArgumentCount(sig) == 0) {
        validSignatures.push_back(sig);
      }
    }
    if (!validSignatures.empty()) {
      std::vector<Type*> returnTypes;
      for (Signature* sig : validSignatures) {
        returnTypes.push_back(getReturnTypeOfSignature(sig));
      }
      Type* iteratorType = getIntersectionType(returnTypes);
      return getIterationTypesOfIteratorWorker(iteratorType, r, errorNode, diagnosticOutput);
    }
    if (errorNode != nullptr && !allSignatures.empty()) {
      checkTypeAssignableToEx(t, getGlobalTypeCached(r.iterableTypeName, 3, true), errorNode, nullptr,
                              diagnosticOutput);
    }
  }
  return IterationTypes{};
}

// Gets the *yield*, *return*, and *next* types from an `Iterator`-like or `AsyncIterator`-like type.
IterationTypes Checker::getIterationTypesOfIterator(Type* t, const IterationTypesResolver& r, ast::Node* errorNode,
                                                    std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  return getIterationTypesOfIteratorWorker(t, r, errorNode, diagnosticOutput);
}

IterationTypes Checker::getIterationTypesOfIteratorWorker(Type* t, const IterationTypesResolver& r,
                                                          ast::Node* errorNode,
                                                          std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  if (isTypeAny(t)) {
    return IterationTypes{anyType_, anyType_, anyType_};
  }
  IterationTypes iterationTypes = getIterationTypesOfIteratorFast(t, r);
  if (iterationTypes.hasTypes()) {
    return iterationTypes;
  }
  return getIterationTypesOfIteratorSlow(t, r, errorNode, diagnosticOutput);
}

IterationTypes Checker::getIterationTypesOfIteratorFast(Type* t, const IterationTypesResolver& r) {
  // As an optimization, if the type is an instantiation of the following global type, then
  // just grab its related type arguments:
  // - `Iterable<T, TReturn, TNext>` or `AsyncIterable<T, TReturn, TNext>`
  // - `IteratorObject<T, TReturn, TNext>` or `AsyncIteratorObject<T, TReturn, TNext>`
  // - `IterableIterator<T, TReturn, TNext>` or `AsyncIterableIterator<T, TReturn, TNext>`
  // - `Generator<T, TReturn, TNext>` or `AsyncGenerator<T, TReturn, TNext>`
  if (isReferenceToType(t, getGlobalTypeCached(r.iteratorTypeName, 3, false)) ||
      isReferenceToType(t, getGlobalTypeCached(r.iteratorObjectTypeName, 3, false)) ||
      isReferenceToType(t, getGlobalTypeCached(r.iterableIteratorTypeName, 3, false)) ||
      isReferenceToType(t, getGlobalTypeCached(r.generatorTypeName, 3, false))) {
    std::span<Type* const> typeArguments = getTypeArguments(t);
    return getResolvedIterationTypes(r, typeArguments[0], typeArguments[1], typeArguments[2]);
  }
  // As an optimization, if the type is an instantiation of one of the following global types, then
  // just grab the related type argument:
  // - `ArrayIterator<T>`
  // - `MapIterator<T>`
  // - `SetIterator<T>`
  // - `StringIterator<T>`
  // - `ReadableStreamAsyncIterator<T>`
  if (isReferenceToSomeType(t, r.builtinIteratorTypeNames)) {
    return getResolvedIterationTypes(r, getTypeArguments(t)[0], getBuiltinIteratorReturnType(), unknownType_);
  }
  return IterationTypes{};
}

IterationTypes Checker::getIterationTypesOfIteratorSlow(Type* t, const IterationTypesResolver& r, ast::Node* errorNode,
                                                        std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  std::array<IterationTypes, 3> parts = {
      getIterationTypesOfMethod(t, r, "next", errorNode, diagnosticOutput),
      getIterationTypesOfMethod(t, r, "return", errorNode, diagnosticOutput),
      getIterationTypesOfMethod(t, r, "throw", errorNode, diagnosticOutput),
  };
  return combineIterationTypes(parts);
}

IterationTypes Checker::getIterationTypesOfMethod(Type* t, const IterationTypesResolver& resolver,
                                                  std::string_view methodName, ast::Node* errorNode,
                                                  std::vector<ast::DiagnosticPtr>* diagnosticOutput) {
  ast::Symbol* method = getPropertyOfType(t, methodName);
  // Ignore 'return' or 'throw' if they are missing.
  if (method == nullptr && methodName != "next") {
    return IterationTypes{};
  }
  Type* methodType = nullptr;
  if (method != nullptr && !(methodName == "next" && core::hasFlag(method->flags(), ast::SymbolFlags::Optional))) {
    if (methodName == "next") {
      methodType = getTypeOfSymbol(method);
    } else {
      methodType = getTypeWithFacts(getTypeOfSymbol(method), TypeFacts::NEUndefinedOrNull);
    }
  }
  if (methodType != nullptr && isTypeAny(methodType)) {
    return IterationTypes{anyType_, anyType_, anyType_};
  }
  // Both async and non-async iterators *must* have a `next` method.
  std::span<Signature* const> methodSignatures;
  if (methodType != nullptr) {
    methodSignatures = getSignaturesOfType(methodType, SignatureKind::Call);
  }
  if (methodSignatures.empty()) {
    if (errorNode != nullptr) {
      const diagnostics::Message& diagnostic =
          methodName == "next" ? *resolver.mustHaveANextMethodDiagnostic : *resolver.mustBeAMethodDiagnostic;
      reportDiagnostic(newDiagnosticForNode(errorNode, diagnostic, {std::string(methodName)}), diagnosticOutput);
    }
    return IterationTypes{};
  }
  // If the method signature comes exclusively from the global iterator or generator type,
  // create iteration types from its type arguments like `getIterationTypesOfIteratorFast`
  // does (so as to remove `undefined` from the next and return types). We arrive here when
  // a contextual type for a generator was not a direct reference to one of those global types,
  // but looking up `methodType` referred to one of them (and nothing else). E.g., in
  // `interface SpecialIterator extends Iterator<number> {}`, `SpecialIterator` is not a
  // reference to `Iterator`, but its `next` member derives exclusively from `Iterator`.
  if (methodSignatures.size() == 1 && methodType->symbol != nullptr) {
    Type* globalGeneratorType = getGlobalTypeCached(resolver.generatorTypeName, 3, false);
    Type* globalIteratorType = getGlobalTypeCached(resolver.iteratorTypeName, 3, false);
    bool isGeneratorMethod =
        globalGeneratorType->symbol != nullptr &&
        ast::symbolTableGet(globalGeneratorType->symbol->members(), methodName) == methodType->symbol;
    bool isIteratorMethod =
        !isGeneratorMethod && globalIteratorType->symbol != nullptr &&
        ast::symbolTableGet(globalIteratorType->symbol->members(), methodName) == methodType->symbol;
    if (isGeneratorMethod || isIteratorMethod) {
      std::span<Type* const> typeParameters =
          (isGeneratorMethod ? globalGeneratorType : globalIteratorType)->asInterfaceType()->typeParameters();
      TypeMapper* mapper = methodType->asObjectType()->mapper;
      Type* nextType = nullptr;
      if (methodName == "next") {
        nextType = getMappedType(*this, typeParameters[2], mapper);
      }
      return IterationTypes{getMappedType(*this, typeParameters[0], mapper),
                            getMappedType(*this, typeParameters[1], mapper), nextType};
    }
  }
  // Extract the first parameter and return type of each signature.
  std::vector<Type*> methodParameterTypes;
  std::vector<Type*> methodReturnTypes;
  for (Signature* signature : methodSignatures) {
    if (methodName != "throw" && !signature->parameters.empty()) {
      methodParameterTypes.push_back(getTypeAtPosition(signature, 0));
    }
    methodReturnTypes.push_back(getReturnTypeOfSignature(signature));
  }
  // Resolve the *next* or *return* type from the first parameter of a `next()` or
  // `return()` method, respectively.
  std::vector<Type*> returnTypes;
  Type* nextType = nullptr;
  if (methodName != "throw") {
    Type* methodParameterType = !methodParameterTypes.empty() ? getUnionType(methodParameterTypes) : unknownType_;
    if (methodName == "next") {
      // The value of `next(value)` is *not* awaited by async generators
      nextType = methodParameterType;
    } else if (methodName == "return") {
      // The value of `return(value)` *is* awaited by async generators
      Type* resolvedMethodParameterType = resolveIterationType(resolver, methodParameterType, errorNode);
      returnTypes.push_back(resolvedMethodParameterType != nullptr ? resolvedMethodParameterType : anyType_);
    }
  }
  // Resolve the *yield* and *return* types from the return type of the method (i.e. `IteratorResult`)
  Type* yieldType = nullptr;
  Type* methodReturnType = nullptr;
  if (methodReturnTypes.empty()) {
    methodReturnType = neverType_;
  } else {
    methodReturnType = getIntersectionType(methodReturnTypes);
  }
  Type* resolvedMethodReturnType = resolveIterationType(resolver, methodReturnType, errorNode);
  IterationTypes iterationTypes =
      getIterationTypesOfIteratorResult(resolvedMethodReturnType != nullptr ? resolvedMethodReturnType : anyType_);
  if (!iterationTypes.hasTypes()) {
    if (errorNode != nullptr) {
      reportDiagnostic(newDiagnosticForNode(errorNode, *resolver.mustHaveAValueDiagnostic, {std::string(methodName)}),
                       diagnosticOutput);
    }
    yieldType = anyType_;
    returnTypes.push_back(anyType_);
  } else {
    yieldType = iterationTypes.yieldType;
    returnTypes.push_back(iterationTypes.returnType);
  }
  // An IteratorYieldResult-only method result leaves its return type nil. tsgo's getUnionType returns a single nil
  // entry unchanged but panics on a nil among several; fail the same way instead of dereferencing it.
  TSPP_ASSERT(returnTypes.size() < 2 || std::ranges::find(returnTypes, nullptr) == returnTypes.end(),
              "getIterationTypesOfMethod: nil return type");
  return IterationTypes{yieldType, getUnionType(returnTypes), nextType};
}

// Gets the *yield* and *return* types of an `IteratorResult`-like type.
IterationTypes Checker::getIterationTypesOfIteratorResult(Type* t) {
  if (isTypeAny(t)) {
    return IterationTypes{anyType_, anyType_, anyType_};
  }
  // As an optimization, if the type is an instantiation of one of the global `IteratorYieldResult<T>`
  // or `IteratorReturnResult<TReturn>` types, then just grab its type argument.
  if (isReferenceToType(t, getGlobalTypeCached("IteratorYieldResult", 1, false))) {
    return IterationTypes{getTypeArguments(t)[0], nullptr, nullptr};
  }
  if (isReferenceToType(t, getGlobalTypeCached("IteratorReturnResult", 1, false))) {
    return IterationTypes{nullptr, getTypeArguments(t)[0], nullptr};
  }
  // Choose any constituents that can produce the requested iteration type.
  Type* yieldIteratorResult = filterType(t, [this](Type* m) { return isIteratorResult(m, IterationTypeKind::Yield); });
  Type* yieldType = nullptr;
  if (yieldIteratorResult != neverType_) {
    yieldType = getTypeOfPropertyOfType(yieldIteratorResult, "value");
  }
  Type* returnIteratorResult =
      filterType(t, [this](Type* m) { return isIteratorResult(m, IterationTypeKind::Return); });
  Type* returnType = nullptr;
  if (returnIteratorResult != neverType_) {
    returnType = getTypeOfPropertyOfType(returnIteratorResult, "value");
  }
  if (yieldType == nullptr && returnType == nullptr) {
    return IterationTypes{};
  }
  // From https://tc39.github.io/ecma262/#sec-iteratorresult-interface
  // > ... If the iterator does not have a return value, `value` is `undefined`. In that case, the
  // > `value` property may be absent from the conforming object if it does not inherit an explicit
  // > `value` property.
  return IterationTypes{yieldType, returnType != nullptr ? returnType : voidType_, nullptr};
}

bool Checker::isIteratorResult(Type* t, IterationTypeKind kind) {
  // From https://tc39.github.io/ecma262/#sec-iteratorresult-interface:
  // > [done] is the result status of an iterator `next` method call. If the end of the iterator was reached `done`
  // > is `true`. If the end was not reached `done` is `false` and a value is available. If a `done` property
  // > (either own or inherited) does not exist, it is consider to have the value `false`.
  Type* doneType = getTypeOfPropertyOfType(t, "done");
  if (doneType == nullptr) {
    doneType = falseType_;
  }
  return isTypeAssignableTo(kind == IterationTypeKind::Yield ? falseType_ : trueType_, doneType);
}

ast::DiagnosticPtr Checker::reportTypeNotIterableError(ast::Node* errorNode, Type* t, bool allowAsyncIterables) {
  const diagnostics::Message& message =
      allowAsyncIterables ? diagnostics::Type_0_must_have_a_Symbol_asyncIterator_method_that_returns_an_async_iterator
                          : diagnostics::Type_0_must_have_a_Symbol_iterator_method_that_returns_an_iterator;
  bool suggestAwait = getAwaitedTypeOfPromise(t) != nullptr;
  if (!suggestAwait && !allowAsyncIterables && ast::isForOfStatement(errorNode->parent) &&
      errorNode->parent->expression() == errorNode) {
    Type* asyncIterable = getGlobalTypeCached("AsyncIterable", 3, false);
    if (asyncIterable != emptyGenericType_) {
      std::array<Type*, 3> args = {anyType_, anyType_, anyType_};
      suggestAwait = isTypeAssignableTo(t, createTypeFromGenericGlobalType(asyncIterable, args));
    }
  }
  return errorAndMaybeSuggestAwait(errorNode, suggestAwait, message, {typeToString(t)});
}

std::pair<const diagnostics::Message*, bool> Checker::getIterationDiagnosticDetails(IterationUse use, Type* inputType,
                                                                                    bool allowsStrings) {
  Type* yieldType = getIterationTypeOfIterable(use, IterationTypeKind::Yield, inputType, nullptr /*errorNode*/);
  if (yieldType != nullptr) {
    return {
        &diagnostics::
            Type_0_can_only_be_iterated_through_when_using_the_downlevelIteration_flag_or_with_a_target_of_es2015_or_higher,
        false};
  }
  if (inputType->symbol != nullptr && isES2015OrLaterIterable(inputType->symbol->name())) {
    return {
        &diagnostics::
            Type_0_can_only_be_iterated_through_when_using_the_downlevelIteration_flag_or_with_a_target_of_es2015_or_higher,
        true};
  }
  if (allowsStrings) {
    return {&diagnostics::Type_0_is_not_an_array_type_or_a_string_type, true};
  }
  return {&diagnostics::Type_0_is_not_an_array_type, true};
}

void Checker::checkInterfaceDeclaration(ast::Node* node) {
  if (!checkGrammarModifiers(node)) {
    checkGrammarInterfaceDeclaration(node->asInterfaceDeclaration());
  }
  if (!containerAllowsBlockScopedVariable(node->parent)) {
    grammarErrorOnNode(node, diagnostics::X_0_declarations_can_only_be_declared_inside_a_block, {"interface"});
  }
  checkTypeParameters(node->typeParameters());
  checkTypeNameIsReserved(node->name(), diagnostics::Interface_name_cannot_be_0);
  checkExportsOnMergedDeclarations(node);
  ast::Symbol* symbol = getSymbolOfDeclaration(node);
  checkTypeParameterListsIdentical(symbol);
  DeclaredTypeLinks* links = declaredTypeLinks_.get(symbol);
  if (!std::atomic_ref(links->interfaceChecked).exchange(true, std::memory_order_acq_rel)) {
#ifdef TSPP_CENSUS
    censusCheckOnceSymbol(symbol);
#endif
    ast::Node* firstInterfaceDeclaration = ast::getDeclarationOfKind(symbol, ast::Kind::InterfaceDeclaration);
    Type* t = getDeclaredTypeOfSymbol(symbol);
    Type* typeWithThis = getTypeWithThisArgument(t, nullptr, false);
    if (checkInheritedPropertiesAreIdentical(t, firstInterfaceDeclaration->name())) {
      for (Type* baseType : getBaseTypes(t)) {
        const diagnostics::Message& message = core::hasFlag(baseType->flags, TypeFlags::TypeParameter)
                                                  ? diagnostics::Interface_0_cannot_extend_type_parameter_1
                                                  : diagnostics::Interface_0_incorrectly_extends_interface_1;
        checkTypeAssignableTo(typeWithThis,
                              getTypeWithThisArgument(baseType, interfaceThisType(t->asInterfaceType()), false),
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
  registerForUnusedIdentifiersCheck(node);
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
  ast::SymbolTable* declared = interfaceDeclaredMembers(resolveDeclaredMembers(t));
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
    auto properties =
        getPropertiesOfType(getTypeWithThisArgument(base, interfaceThisType(t->asInterfaceType()), false));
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

Type* Checker::getGlobalImportAttributesTypeChecked() {
  if (globalImportAttributesType_ == nullptr) {
    globalImportAttributesType_ = getGlobalType("ImportAttributes", 0 /*arity*/, true /*reportErrors*/);
  }
  return globalImportAttributesType_;
}

Type* Checker::getGlobalAbstractModuleSourceType() {
  if (globalAbstractModuleSourceType_ == nullptr) {
    globalAbstractModuleSourceType_ = getGlobalType("AbstractModuleSource", 0 /*arity*/, true /*reportErrors*/);
  }
  return globalAbstractModuleSourceType_;
}

void Checker::checkEnumDeclaration(ast::Node* node) {
  checkGrammarModifiers(node);
  checkCollisionsForDeclarationName(node, node->name());
  checkExportsOnMergedDeclarations(node);
  checkSourceElements(node->members());
  if (shouldCheckErasableSyntax(node) && !core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
    error(node, diagnostics::This_syntax_is_not_allowed_when_erasableSyntaxOnly_is_enabled);
  }
  computeEnumMemberValues(node);
  ast::Symbol* enumSymbol = getSymbolOfDeclaration(node);
  DeclaredTypeLinks* links = declaredTypeLinks_.get(enumSymbol);
  if (!std::atomic_ref(links->enumChecked).exchange(true, std::memory_order_acq_rel)) {
#ifdef TSPP_CENSUS
    censusCheckOnceSymbol(enumSymbol);
#endif
    if (enumSymbol->declarations().size() > 1) {
      ast::Node* firstEnumDeclaration = ast::getDeclarationOfKind(enumSymbol, ast::Kind::EnumDeclaration);
      bool enumIsConst = firstEnumDeclaration != nullptr && ast::isEnumConst(firstEnumDeclaration);
      for (ast::Node* decl : enumSymbol->declarations()) {
        if (ast::isEnumDeclaration(decl) && ast::isEnumConst(decl) != enumIsConst) {
          error(ast::getNameOfDeclaration(decl), diagnostics::Enum_declarations_must_all_be_const_or_non_const);
        }
      }
    }
    bool seenEnumMissingInitialInitializer = false;
    for (ast::Node* declaration : enumSymbol->declarations()) {
      if (declaration->kind != ast::Kind::EnumDeclaration) {
        continue;
      }
      auto members = declaration->members();
      if (members.empty()) {
        continue;
      }
      ast::Node* firstEnumMember = members[0];
      if (firstEnumMember->initializer() == nullptr) {
        if (seenEnumMissingInitialInitializer) {
          error(
              firstEnumMember->name(),
              diagnostics::
                  In_an_enum_with_multiple_declarations_only_one_declaration_can_omit_an_initializer_for_its_first_enum_element);
        } else {
          seenEnumMissingInitialInitializer = true;
        }
      }
    }
  }
}

void Checker::checkEnumMember(ast::Node* node) {
  if (ast::isPrivateIdentifier(node->name())) {
    error(node, diagnostics::An_enum_member_cannot_be_named_with_a_private_identifier);
  }
  if (ast::isComputedPropertyName(node->name())) {
    checkExpression(node->name()->expression());
  }
  if (node->initializer() != nullptr) {
    checkExpression(node->initializer());
  }
}

void Checker::checkModuleDeclaration(ast::Node* node) {
  if (ast::Node* body = node->body(); body != nullptr) {
    checkSourceElement(body);
    if (!ast::isGlobalScopeAugmentation(node)) {
      registerForUnusedIdentifiersCheck(node);
    }
  }
  bool isGlobalAugmentation = ast::isGlobalScopeAugmentation(node);
  bool inAmbientContext = core::hasFlag(node->flags, ast::NodeFlags::Ambient);
  if (isGlobalAugmentation && !inAmbientContext) {
    error(
        node->name(),
        diagnostics::
            Augmentations_for_the_global_scope_should_have_declare_modifier_unless_they_appear_in_already_ambient_context);
  }
  ast::Node* attributes = node->asModuleDeclaration()->attributes;
  if (attributes != nullptr) {
    checkImportAttributesType(attributes);
  }
  bool isAmbientExternalModule = ast::isAmbientModule(node);
  const diagnostics::Message& contextErrorMessage =
      isAmbientExternalModule
          ? diagnostics::An_ambient_module_declaration_is_only_allowed_at_the_top_level_in_a_file
          : diagnostics::A_namespace_declaration_is_only_allowed_at_the_top_level_of_a_namespace_or_module;
  if (checkGrammarModuleElementContext(node, contextErrorMessage)) {
    return;
  }
  if (!checkGrammarModifiers(node)) {
    if (!inAmbientContext && ast::isStringLiteral(node->name())) {
      grammarErrorOnNode(node->name(), diagnostics::Only_ambient_modules_can_use_quoted_names);
    }
  }
  if (ast::isIdentifier(node->name())) {
    checkCollisionsForDeclarationName(node, node->name());
    if (node->asModuleDeclaration()->keyword == ast::Kind::ModuleKeyword) {
      error(
          node->name(),
          diagnostics::
              A_namespace_declaration_should_not_be_declared_using_the_module_keyword_Please_use_the_namespace_keyword_instead);
    }
  }
  checkExportsOnMergedDeclarations(node);
  ast::Symbol* symbol = getSymbolOfDeclaration(node);
  if (symbol != nullptr && core::hasFlag(symbol->flags(), ast::SymbolFlags::ValueModule) && !inAmbientContext &&
      ast::isInstantiatedModule(node, core::shouldPreserveConstEnums(compilerOptions_))) {
    if (shouldCheckErasableSyntax(node)) {
      error(node, diagnostics::This_syntax_is_not_allowed_when_erasableSyntaxOnly_is_enabled);
    }
    if (core::getIsolatedModules(compilerOptions_) &&
        ast::getSourceFileOfNode(node)->externalModuleIndicator == nullptr) {
      error(
          node->name(),
          diagnostics::
              Namespaces_are_not_allowed_in_global_script_files_when_0_is_enabled_If_this_file_is_not_intended_to_be_a_global_script_set_moduleDetection_to_force_or_add_an_empty_export_statement,
          {std::string(getIsolatedModulesLikeFlagName())});
    }
    if (symbol->declarations().size() > 1) {
      ast::Node* firstNonAmbientClassOrFunc = nullptr;
      for (ast::Node* decl : symbol->declarations()) {
        if ((ast::isClassDeclaration(decl) || (ast::isFunctionDeclaration(decl) && ast::nodeIsPresent(decl->body()))) &&
            !core::hasFlag(decl->flags, ast::NodeFlags::Ambient)) {
          firstNonAmbientClassOrFunc = decl;
          break;
        }
      }
      if (firstNonAmbientClassOrFunc != nullptr) {
        if (ast::getSourceFileOfNode(node) != ast::getSourceFileOfNode(firstNonAmbientClassOrFunc)) {
          error(
              node->name(),
              diagnostics::
                  A_namespace_declaration_cannot_be_in_a_different_file_from_a_class_or_function_with_which_it_is_merged);
        } else if (node->pos() < firstNonAmbientClassOrFunc->pos()) {
          error(node->name(),
                diagnostics::
                    A_namespace_declaration_cannot_be_located_prior_to_a_class_or_function_with_which_it_is_merged);
        }
      }
    }
    if (core::isTrue(compilerOptions_.verbatimModuleSyntax) && ast::isSourceFile(node->parent) &&
        core::hasFlag(node->modifierFlags(), ast::ModifierFlags::Export) &&
        program_.getEmitModuleFormatOfFile(node->parent->asSourceFile()) == core::ModuleKind::CommonJS) {
      for (ast::Node* m : node->modifierNodes()) {
        if (m->kind == ast::Kind::ExportKeyword) {
          error(
              m,
              diagnostics::
                  A_top_level_export_modifier_cannot_be_used_on_value_declarations_in_a_CommonJS_module_when_verbatimModuleSyntax_is_enabled);
          break;
        }
      }
    }
  }
  if (isAmbientExternalModule) {
    if (ast::isExternalModuleAugmentation(node)) {
      if (attributes != nullptr) {
        error(attributes, diagnostics::Import_attributes_are_not_allowed_on_a_module_augmentation);
      }
      bool checkBody =
          isGlobalAugmentation || (symbol != nullptr && core::hasFlag(symbol->flags(), ast::SymbolFlags::Transient));
      if (checkBody && node->body() != nullptr) {
        for (ast::Node* statement : node->body()->statements()) {
          checkModuleAugmentationElement(statement);
        }
      }
    } else if (ast::isGlobalSourceFile(node->parent)) {
      if (isGlobalAugmentation) {
        error(
            node->name(),
            diagnostics::
                Augmentations_for_the_global_scope_can_only_be_directly_nested_in_external_modules_or_ambient_module_declarations);
      } else if (tspath::isExternalModuleNameRelative(node->name()->text())) {
        error(node->name(), diagnostics::Ambient_module_declaration_cannot_specify_relative_module_name);
      }
    } else {
      if (isGlobalAugmentation) {
        error(
            node->name(),
            diagnostics::
                Augmentations_for_the_global_scope_can_only_be_directly_nested_in_external_modules_or_ambient_module_declarations);
      } else {
        error(node->name(), diagnostics::Ambient_modules_cannot_be_nested_in_other_modules_or_namespaces);
      }
    }
  }
}

void Checker::checkImportAttributesType(ast::Node* attributes) {
  checkGrammarImportAttributesType(attributes->asTypeLiteralNode());
  checkSourceElement(attributes);
  Type* importAttributesType = getGlobalImportAttributesTypeChecked();
  Type* moduleAttributesType = getTypeOfModuleDeclarationImportAttributes(attributes);
  if (importAttributesType != emptyObjectType_) {
    checkTypeAssignableTo(moduleAttributesType, importAttributesType, attributes, nullptr);
  }
}

Type* Checker::getTypeOfModuleDeclarationImportAttributes(ast::Node* attributes) {
  if (attributes == nullptr) {
    return emptyObjectType_;
  }
  return getTypeFromTypeNode(attributes);
}

Type* Checker::getTypeOfModuleImportAttributes(ast::Symbol* symbol) {
  if (auto found = interns_->moduleImportAttributesTypes_.find(symbol); found != nullptr) {
    return found;
  }
  ast::Node* moduleDecl = nullptr;
  for (ast::Node* d : symbol->declarations()) {
    if (ast::isModuleWithStringLiteralName(d)) {
      moduleDecl = d;
      break;
    }
  }
  Type* result = moduleDecl == nullptr
                     ? emptyObjectType_
                     : getTypeOfModuleDeclarationImportAttributes(moduleDecl->asModuleDeclaration()->attributes);
  result = interns_->moduleImportAttributesTypes_.insert(symbol, result);
  return result;
}

std::string_view Checker::getIsolatedModulesLikeFlagName() const {
  return core::isTrue(compilerOptions_.verbatimModuleSyntax) ? "verbatimModuleSyntax" : "isolatedModules";
}

void Checker::checkModuleAugmentationElement(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::VariableStatement:
      for (ast::Node* decl :
           node->asVariableStatement()->declarationList->asVariableDeclarationList()->declarations->nodes) {
        checkModuleAugmentationElement(decl);
      }
      break;
    case ast::Kind::ExportAssignment:
    case ast::Kind::ExportDeclaration:
      grammarErrorOnFirstToken(node,
                               diagnostics::Exports_and_export_assignments_are_not_permitted_in_module_augmentations);
      break;
    case ast::Kind::ImportEqualsDeclaration:
      if (ast::isInternalModuleImportEqualsDeclaration(node)) {
        break;
      }
      [[fallthrough]];
    case ast::Kind::ImportDeclaration:
    case ast::Kind::JSImportDeclaration:
      grammarErrorOnFirstToken(
          node,
          diagnostics::
              Imports_are_not_permitted_in_module_augmentations_Consider_moving_them_to_the_enclosing_external_module);
      break;
    case ast::Kind::BindingElement:
    case ast::Kind::VariableDeclaration:
      if (ast::Node* name = node->name(); name != nullptr && ast::isBindingPattern(name)) {
        for (ast::Node* el : name->elements()) {
          checkModuleAugmentationElement(el);
        }
      }
      break;
    default:
      break;
  }
}

void Checker::checkImportDeclaration(ast::Node* node) {
  const diagnostics::Message& diagnostic =
      ast::isInJSFile(node)
          ? diagnostics::An_import_declaration_can_only_be_used_at_the_top_level_of_a_module
          : diagnostics::An_import_declaration_can_only_be_used_at_the_top_level_of_a_namespace_or_module;
  if (checkGrammarModuleElementContext(node, diagnostic)) {
    checkExternalModuleNameInGlobalScope(node);
    return;
  }
  auto* imp = node->asImportDeclaration();
  if (!checkGrammarModifiers(node) && imp->modifiers() != nullptr) {
    grammarErrorOnFirstToken(node, diagnostics::An_import_declaration_cannot_have_modifiers);
  }
  if (checkExternalImportOrExportDeclaration(node)) {
    ast::Node* attributes = ast::getImportAttributes(node);
    ast::Symbol* resolvedModule = nullptr;
    ast::Node* importClause = imp->importClause;
    ast::Node* moduleSpecifier = imp->moduleSpecifier;
    if (importClause != nullptr && !checkGrammarImportClause(importClause->asImportClause())) {
      if (importClause->name() != nullptr) {
        checkImportBinding(importClause);
      }
      bool needsImportStar = false;
      ast::Node* namedBindings = importClause->asImportClause()->namedBindings;
      if (namedBindings != nullptr) {
        if (ast::isNamespaceImport(namedBindings)) {
          checkImportBinding(namedBindings);
          if (program_.getEmitModuleFormatOfFile(ast::getSourceFileOfNode(node)) == core::ModuleKind::CommonJS) {
            // import * as ns from "foo";
            needsImportStar = true;
            checkExternalEmitHelpers(node, ExternalEmitHelpers::ImportStar);
          }
        } else {
          resolvedModule =
              resolveExternalModuleName(node, moduleSpecifier, false, getTypeFromImportAttributes(attributes));
          if (resolvedModule != nullptr) {
            for (ast::Node* binding : namedBindings->elements()) {
              checkImportBinding(binding);
            }
          }
        }
      }
      if (importClause->name() != nullptr && !needsImportStar &&
          program_.getEmitModuleFormatOfFile(ast::getSourceFileOfNode(node)) == core::ModuleKind::CommonJS) {
        // import d from "foo";
        checkExternalEmitHelpers(node, ExternalEmitHelpers::ImportDefault);
      }
      auto hasTypeJsonAttr = [](ast::ImportDeclaration* d) {
        if (d->attributes == nullptr || d->attributes->asImportAttributes()->attributes == nullptr) {
          return false;
        }
        for (ast::Node* attr : d->attributes->asImportAttributes()->attributes->nodes) {
          auto* ia = attr->asImportAttribute();
          if (ia->name()->text() == "type" && ast::isStringLiteralLike(ia->value) && ia->value->text() == "json") {
            return true;
          }
        }
        return false;
      };
      if (!importClause->asImportClause()->isTypeOnly() && core::ModuleKind::Node18 <= moduleKind_ &&
          moduleKind_ <= core::ModuleKind::NodeNext &&
          isOnlyImportableAsDefault(moduleSpecifier, resolvedModule, getTypeFromImportAttributes(attributes)) &&
          !hasTypeJsonAttr(imp)) {
        error(
            moduleSpecifier,
            diagnostics::
                Importing_a_JSON_file_into_an_ECMAScript_module_requires_a_type_Colon_json_import_attribute_when_module_is_set_to_0,
            {core::toString(moduleKind_)});
      }
    } else if (core::isTrueOrUnknown(compilerOptions_.noUncheckedSideEffectImports) && importClause == nullptr) {
      bool ignoreErrors = core::isTrue(compilerOptions_.noCheck);
      const diagnostics::Message* errorMessage =
          ignoreErrors ? nullptr : &diagnostics::Cannot_find_module_or_type_declarations_for_side_effect_import_of_0;
      resolveExternalModuleNameWorker(node, moduleSpecifier, errorMessage, ignoreErrors, false /*isForAugmentation*/,
                                      getTypeFromImportAttributes(attributes));
    }
  }
  checkImportAttributes(node);
}

bool Checker::checkExternalImportOrExportDeclaration(ast::Node* node) {
  ast::Node* moduleName = ast::getExternalModuleName(node);
  if (moduleName == nullptr || ast::nodeIsMissing(moduleName)) {
    return false;
  }
  if (!ast::isStringLiteral(moduleName)) {
    error(moduleName, diagnostics::String_literal_expected);
    return false;
  }
  bool inAmbientExternalModule =
      node->parent != nullptr && ast::isModuleBlock(node->parent) && ast::isAmbientModule(node->parent->parent);
  if (!ast::isSourceFile(node->parent) && !inAmbientExternalModule) {
    error(moduleName, ast::isExportDeclaration(node)
                          ? diagnostics::Export_declarations_are_not_permitted_in_a_namespace
                          : diagnostics::Import_declarations_in_a_namespace_cannot_reference_a_module);
    return false;
  }
  if (inAmbientExternalModule && tspath::isExternalModuleNameRelative(moduleName->text())) {
    if (!isTopLevelInExternalModuleAugmentation(node)) {
      error(
          node,
          diagnostics::
              Import_or_export_declaration_in_an_ambient_module_declaration_cannot_reference_module_through_relative_module_name);
      return false;
    }
  }
  if (!ast::isImportEqualsDeclaration(node)) {
    if (ast::Node* attributes = ast::getImportAttributes(node); attributes != nullptr) {
      if (checkGrammarImportAttributeValues(attributes->asImportAttributes())) {
        return false;
      }
    }
  }
  return true;
}

void Checker::checkImportBinding(ast::Node* node) {
  checkCollisionsForDeclarationName(node, node->name());
  checkAliasSymbol(node);
  if (ast::isImportSpecifier(node)) {
    checkModuleExportName(node->asImportSpecifier()->propertyName, true /*allowStringLiteral*/);
    if (ast::moduleExportNameIsDefault(node->propertyNameOrName()) &&
        program_.getEmitModuleFormatOfFile(ast::getSourceFileOfNode(node)) == core::ModuleKind::CommonJS) {
      checkExternalEmitHelpers(node, ExternalEmitHelpers::ImportDefault);
    }
  }
}

void Checker::checkModuleExportName(ast::Node* name, bool allowStringLiteral) {
  if (name == nullptr || name->kind != ast::Kind::StringLiteral) {
    return;
  }
  if (!allowStringLiteral) {
    grammarErrorOnNode(name, diagnostics::Identifier_expected);
  } else if (moduleKind_ == core::ModuleKind::ES2015 || moduleKind_ == core::ModuleKind::ES2020) {
    if (!ast::getSourceFileOfNode(name)->isDeclarationFile) {
      grammarErrorOnNode(
          name,
          diagnostics::
              String_literal_import_and_export_names_are_not_supported_when_the_module_flag_is_set_to_es2015_or_es2020);
    }
  }
}

void Checker::checkImportAttributes(ast::Node* declaration) {
  ast::Node* node = ast::getImportAttributes(declaration);
  if (node == nullptr) {
    return;
  }
  Type* importAttributesType = getGlobalImportAttributesTypeChecked();
  if (importAttributesType != emptyObjectType_) {
    checkTypeAssignableTo(getTypeFromImportAttributes(node),
                          getNullableType(importAttributesType, TypeFlags::Undefined), node, nullptr);
  }
  bool isTypeOnly = ast::isExclusivelyTypeOnlyImportOrExport(declaration) || ast::isImportTypeNode(declaration);
  core::ResolutionMode overrideMode = getResolutionModeOverride(node, isTypeOnly);
  if (isTypeOnly) {
    return;
  }
  if (!core::supportsImportAttributes(moduleKind_)) {
    grammarErrorOnNode(
        node,
        diagnostics::
            Import_attributes_are_only_supported_when_the_module_option_is_set_to_esnext_node18_node20_nodenext_or_preserve);
    return;
  }
  if (ast::Node* moduleSpecifier = ast::getExternalModuleName(declaration); moduleSpecifier != nullptr) {
    if (getEmitSyntaxForModuleSpecifierExpression(moduleSpecifier) == core::ModuleKind::CommonJS) {
      grammarErrorOnNode(
          node, diagnostics::Import_attributes_are_not_allowed_on_statements_that_compile_to_CommonJS_require_calls);
      return;
    }
  }
  if (overrideMode != core::resolutionModeNone) {
    grammarErrorOnNode(node, diagnostics::X_resolution_mode_can_only_be_set_for_type_only_imports);
  }
}

Type* Checker::getTypeFromImportAttributes(ast::Node* node) {
  if (node == nullptr) {
    return nullptr;
  }
  if (ast::isImportAttributes(node)) {
    return checkImportAttributesExpression(node);
  }
  return checkExpressionCached(node);
}

Type* Checker::checkImportAttributesExpression(ast::Node* node) {
  TypeNodeLinks* links = typeNodeLinks_.get(node);
  if (loadField(links->resolvedType) == nullptr) {
    TSPP_CENSUS_NODE_MISS(ExprType, node);
    ast::Symbol* symbol = newSymbol(ast::SymbolFlags::ObjectLiteral, ast::internalSymbolNameImportAttributes);
    ast::SymbolTable* members = ast::newSymbolTable(arena_);
    if (node->asImportAttributes()->attributes != nullptr) {
      for (ast::Node* attribute : node->asImportAttributes()->attributes->nodes) {
        auto* attr = attribute->asImportAttribute();
        ast::Symbol* member = newSymbol(ast::SymbolFlags::Property, attr->name()->text());
        valueSymbolLinks_.get(member)->resolvedType = getRegularTypeOfLiteralType(checkExpressionCached(attr->value));
        members->set(arena_, member->name(), member);
      }
    }
    Type* t = newAnonymousType(symbol, members, {}, {}, {});
    t->objectFlags |= ObjectFlags::ObjectLiteral | ObjectFlags::NonInferrableType;
    // Store tasks resolving modules that re-export the same declaration can reach this node at once; all go on
    // with the first type published.
    return publishOnce(links->resolvedType, t);
  }
  return loadField(links->resolvedType);
}

Type* Checker::getImportAttributesTypeForModuleSpecifier(ast::Node* moduleSpecifier) {
  ast::Node* parent = moduleSpecifier->parent;
  if (parent == nullptr) {
    return nullptr;
  }
  if (ast::isImportDeclarationOrJSImportDeclaration(parent) || ast::isExportDeclaration(parent)) {
    return getTypeFromImportAttributes(ast::getImportAttributes(parent));
  }
  if (ast::isLiteralTypeNode(parent) && parent->parent != nullptr && ast::isLiteralImportTypeNode(parent->parent)) {
    return getTypeFromImportAttributes(ast::getImportAttributes(parent->parent));
  }
  if (ast::isImportCall(parent) && parent->arguments().size() > 1) {
    ast::Node* options = parent->arguments()[1];
    return getTypeOfPropertyOfType(checkExpressionCached(options), "with");
  }
  return nullptr;
}

void Checker::checkImportEqualsDeclaration(ast::Node* node) {
  const diagnostics::Message& diagnostic =
      ast::isInJSFile(node)
          ? diagnostics::An_import_declaration_can_only_be_used_at_the_top_level_of_a_module
          : diagnostics::An_import_declaration_can_only_be_used_at_the_top_level_of_a_namespace_or_module;
  if (checkGrammarModuleElementContext(node, diagnostic)) {
    checkExternalModuleNameInGlobalScope(node);
    return;
  }
  checkGrammarModifiers(node);
  if (shouldCheckErasableSyntax(node) && !core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
    error(node, diagnostics::This_syntax_is_not_allowed_when_erasableSyntaxOnly_is_enabled);
  }
  if (ast::isInternalModuleImportEqualsDeclaration(node) || checkExternalImportOrExportDeclaration(node)) {
    checkImportBinding(node);
    markLinkedReferences(node, ReferenceHint::ExportImportEquals, nullptr /*propSymbol*/, nullptr /*parentType*/);
    auto* ieq = node->asImportEqualsDeclaration();
    ast::Node* moduleReference = ieq->moduleReference;
    if (!ast::isExternalModuleReference(moduleReference)) {
      ast::Symbol* target = resolveAlias(getSymbolOfDeclaration(node));
      if (target != unknownSymbol_) {
        ast::SymbolFlags targetFlags = getSymbolFlags(target);
        if (core::hasFlag(targetFlags, ast::SymbolFlags::Value)) {
          ast::Node* moduleName = ast::getFirstIdentifier(moduleReference);
          ast::Symbol* resolved = resolveEntityName(moduleName, ast::SymbolFlags::Value | ast::SymbolFlags::Namespace,
                                                    false, false, nullptr);
          if (resolved != nullptr && !core::hasFlag(resolved->flags(), ast::SymbolFlags::Namespace)) {
            error(moduleName, diagnostics::Module_0_is_hidden_by_a_local_declaration_with_the_same_name,
                  {scanner::declarationNameToString(moduleName)});
          }
        }
        if (core::hasFlag(targetFlags, ast::SymbolFlags::Type)) {
          checkTypeNameIsReserved(node->name(), diagnostics::Import_name_cannot_be_0);
        }
      }
      if (ieq->isTypeOnly) {
        grammarErrorOnNode(node, diagnostics::An_import_alias_cannot_use_import_type);
      }
    } else {
      if (core::ModuleKind::ES2015 <= moduleKind_ && moduleKind_ <= core::ModuleKind::ESNext && !ieq->isTypeOnly &&
          !core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
        grammarErrorOnNode(
            node,
            diagnostics::
                Import_assignment_cannot_be_used_when_targeting_ECMAScript_modules_Consider_using_import_Asterisk_as_ns_from_mod_import_a_from_mod_import_d_from_mod_or_another_module_format_instead);
      }
    }
  }
}

void Checker::checkExportDeclaration(ast::Node* node) {
  const diagnostics::Message& diagnostic =
      ast::isInJSFile(node)
          ? diagnostics::An_export_declaration_can_only_be_used_at_the_top_level_of_a_module
          : diagnostics::An_export_declaration_can_only_be_used_at_the_top_level_of_a_namespace_or_module;
  if (checkGrammarModuleElementContext(node, diagnostic)) {
    checkExternalModuleNameInGlobalScope(node);
    return;
  }
  auto* exportDecl = node->asExportDeclaration();
  if (!checkGrammarModifiers(node) && exportDecl->modifiers() != nullptr) {
    grammarErrorOnFirstToken(node, diagnostics::An_export_declaration_cannot_have_modifiers);
  }
  checkGrammarExportDeclaration(exportDecl);
  if (exportDecl->moduleSpecifier == nullptr || checkExternalImportOrExportDeclaration(node)) {
    if (exportDecl->exportClause != nullptr && !ast::isNamespaceExport(exportDecl->exportClause)) {
      for (ast::Node* binding : exportDecl->exportClause->elements()) {
        checkExportSpecifier(binding);
      }
      bool inAmbientExternalModule =
          node->parent != nullptr && ast::isModuleBlock(node->parent) && ast::isAmbientModule(node->parent->parent);
      bool inAmbientNamespaceDeclaration = !inAmbientExternalModule && node->parent != nullptr &&
                                           ast::isModuleBlock(node->parent) && exportDecl->moduleSpecifier == nullptr &&
                                           core::hasFlag(node->flags, ast::NodeFlags::Ambient);
      if (!ast::isSourceFile(node->parent) && !inAmbientExternalModule && !inAmbientNamespaceDeclaration) {
        error(node, diagnostics::Export_declarations_are_not_permitted_in_a_namespace);
      }
    } else {
      ast::Symbol* moduleSymbol = resolveExternalModuleName(
          node, exportDecl->moduleSpecifier, false, getTypeFromImportAttributes(ast::getImportAttributes(node)));
      if (moduleSymbol != nullptr && hasExportAssignmentSymbol(moduleSymbol)) {
        error(exportDecl->moduleSpecifier, diagnostics::Module_0_uses_export_and_cannot_be_used_with_export_Asterisk,
              {symbolToString(moduleSymbol)});
      } else if (exportDecl->exportClause != nullptr) {
        checkAliasSymbol(exportDecl->exportClause);
        checkModuleExportName(exportDecl->exportClause->name(), true /*allowStringLiteral*/);
      }
      if (program_.getEmitModuleFormatOfFile(ast::getSourceFileOfNode(node)) == core::ModuleKind::CommonJS) {
        if (exportDecl->exportClause != nullptr) {
          // export * as ns from "foo";
          checkExternalEmitHelpers(node, ExternalEmitHelpers::ImportStar);
        } else {
          // export * from "foo"
          checkExternalEmitHelpers(node, ExternalEmitHelpers::ExportStar);
        }
      }
    }
  }
  checkImportAttributes(node);
}

void Checker::checkExternalModuleNameInGlobalScope(ast::Node* node) {
  ast::Node* container = getEnclosingContainer(node);
  if (container == nullptr || container->kind != ast::Kind::SourceFile ||
      (ast::isImportDeclarationOrJSImportDeclaration(node) && node->asImportDeclaration()->importClause == nullptr)) {
    return;
  }
  if (ast::Node* moduleName = ast::getExternalModuleName(node); moduleName != nullptr) {
    ast::Node* attributes = ast::hasImportAttributes(node) ? ast::getImportAttributes(node) : nullptr;
    resolveExternalModuleName(node, moduleName, false, getTypeFromImportAttributes(attributes));
  }
}

void Checker::checkExportSpecifier(ast::Node* node) {
  checkAliasSymbol(node);
  bool hasModuleSpecifier = node->parent->parent->asExportDeclaration()->moduleSpecifier != nullptr;
  checkModuleExportName(node->asExportSpecifier()->propertyName, hasModuleSpecifier);
  checkModuleExportName(node->name(), true /*allowStringLiteral*/);
  if (!hasModuleSpecifier) {
    ast::Node* exportedName = node->propertyNameOrName();
    if (exportedName->kind == ast::Kind::StringLiteral) {
      return;
    }
    ast::Symbol* symbol = resolveName(
        exportedName, exportedName->text(),
        ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace | ast::SymbolFlags::Alias,
        nullptr, true /*isUse*/, false);
    if (symbol != nullptr && (symbol == undefinedSymbol_ || symbol == globalThisSymbol_ ||
                              (!symbol->declarations().empty() &&
                               ast::isGlobalSourceFile(getDeclarationContainer(symbol->declarations()[0]))))) {
      error(exportedName, diagnostics::Cannot_export_0_Only_local_declarations_can_be_exported_from_a_module,
            {std::string(exportedName->text())});
    } else {
      markLinkedReferences(node, ReferenceHint::ExportSpecifier, nullptr /*propSymbol*/, nullptr /*parentType*/);
    }
  } else if (program_.getEmitModuleFormatOfFile(ast::getSourceFileOfNode(node)) == core::ModuleKind::CommonJS &&
             ast::moduleExportNameIsDefault(node->propertyNameOrName())) {
    checkExternalEmitHelpers(node, ExternalEmitHelpers::ImportDefault);
  }
}

void Checker::checkExportAssignment(ast::Node* node) {
  auto* assign = node->asExportAssignment();
  bool isExportEquals = assign->isExportEquals;
  Type* exprType = checkExpressionCached(assign->expression);
  const diagnostics::Message& illegalContextMessage =
      isExportEquals ? diagnostics::An_export_assignment_must_be_at_the_top_level_of_a_file_or_module_declaration
                     : diagnostics::A_default_export_must_be_at_the_top_level_of_a_file_or_module_declaration;
  if (checkGrammarModuleElementContext(node, illegalContextMessage)) {
    return;
  }
  if (shouldCheckErasableSyntax(node) && isExportEquals && !core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
    error(node, diagnostics::This_syntax_is_not_allowed_when_erasableSyntaxOnly_is_enabled);
  }
  if (isContainedByNamespace(node)) {
    if (isExportEquals) {
      error(node, diagnostics::An_export_assignment_cannot_be_used_in_a_namespace);
    } else {
      error(node, diagnostics::A_default_export_can_only_be_used_in_an_ECMAScript_style_module);
    }
    return;
  }
  if (!checkGrammarModifiers(node) && assign->modifiers() != nullptr) {
    grammarErrorOnFirstToken(node, diagnostics::An_export_assignment_cannot_have_modifiers);
  }
  bool isIllegalExportDefaultInCJS =
      !isExportEquals && !core::hasFlag(node->flags, ast::NodeFlags::Ambient) &&
      core::isTrue(compilerOptions_.verbatimModuleSyntax) &&
      program_.getEmitModuleFormatOfFile(ast::getSourceFileOfNode(node)) == core::ModuleKind::CommonJS;
  if (ast::isIdentifier(assign->expression)) {
    ast::Node* id = assign->expression;
    ast::Symbol* sym = getExportSymbolOfValueSymbolIfExported(
        resolveEntityName(id, ast::SymbolFlags::All, true /*ignoreErrors*/, true /*dontResolveAlias*/, node));
    if (sym != nullptr) {
      markLinkedReferences(node, ReferenceHint::ExportAssignment, nullptr /*propSymbol*/, nullptr /*parentType*/);
      ast::Node* typeOnlyDeclaration = getTypeOnlyAliasDeclarationEx(sym, ast::SymbolFlags::Value);
      if (core::hasFlag(getSymbolFlags(sym), ast::SymbolFlags::Value)) {
        if (!isIllegalExportDefaultInCJS && !core::hasFlag(node->flags, ast::NodeFlags::Ambient) &&
            core::isTrue(compilerOptions_.verbatimModuleSyntax) && typeOnlyDeclaration != nullptr) {
          const diagnostics::Message& message =
              isExportEquals
                  ? diagnostics::
                        An_export_declaration_must_reference_a_real_value_when_verbatimModuleSyntax_is_enabled_but_0_resolves_to_a_type_only_declaration
                  : diagnostics::
                        An_export_default_must_reference_a_real_value_when_verbatimModuleSyntax_is_enabled_but_0_resolves_to_a_type_only_declaration;
          error(id, message, {std::string(id->text())});
        }
      } else if (!isIllegalExportDefaultInCJS && !core::hasFlag(node->flags, ast::NodeFlags::Ambient) &&
                 core::isTrue(compilerOptions_.verbatimModuleSyntax)) {
        const diagnostics::Message& message =
            isExportEquals
                ? diagnostics::
                      An_export_declaration_must_reference_a_value_when_verbatimModuleSyntax_is_enabled_but_0_only_refers_to_a_type
                : diagnostics::
                      An_export_default_must_reference_a_value_when_verbatimModuleSyntax_is_enabled_but_0_only_refers_to_a_type;
        error(id, message, {std::string(id->text())});
      }
      if (!isIllegalExportDefaultInCJS && !core::hasFlag(node->flags, ast::NodeFlags::Ambient) &&
          core::getIsolatedModules(compilerOptions_) && !core::hasFlag(sym->flags(), ast::SymbolFlags::Value)) {
        ast::SymbolFlags nonLocalMeanings =
            getSymbolFlagsEx(sym, false /*excludeTypeOnlyMeanings*/, true /*excludeLocalMeanings*/);
        if (core::hasFlag(sym->flags(), ast::SymbolFlags::Alias) &&
            core::hasFlag(nonLocalMeanings, ast::SymbolFlags::Type) &&
            !core::hasFlag(nonLocalMeanings, ast::SymbolFlags::Value) &&
            (typeOnlyDeclaration == nullptr ||
             ast::getSourceFileOfNode(typeOnlyDeclaration) != ast::getSourceFileOfNode(node))) {
          const diagnostics::Message& message =
              isExportEquals
                  ? diagnostics::
                        X_0_resolves_to_a_type_and_must_be_marked_type_only_in_this_file_before_re_exporting_when_1_is_enabled_Consider_using_import_type_where_0_is_imported
                  : diagnostics::
                        X_0_resolves_to_a_type_and_must_be_marked_type_only_in_this_file_before_re_exporting_when_1_is_enabled_Consider_using_export_type_0_as_default;
          error(id, message, {std::string(id->text()), std::string(getIsolatedModulesLikeFlagName())});
        } else if (typeOnlyDeclaration != nullptr &&
                   ast::getSourceFileOfNode(typeOnlyDeclaration) != ast::getSourceFileOfNode(node)) {
          const diagnostics::Message& message =
              isExportEquals
                  ? diagnostics::
                        X_0_resolves_to_a_type_only_declaration_and_must_be_marked_type_only_in_this_file_before_re_exporting_when_1_is_enabled_Consider_using_import_type_where_0_is_imported
                  : diagnostics::
                        X_0_resolves_to_a_type_only_declaration_and_must_be_marked_type_only_in_this_file_before_re_exporting_when_1_is_enabled_Consider_using_export_type_0_as_default;
          addTypeOnlyDeclarationRelatedInfo(
              error(id, message, {std::string(id->text()), std::string(getIsolatedModulesLikeFlagName())}),
              typeOnlyDeclaration, id->text());
        }
      }
    }
  }
  if (isIllegalExportDefaultInCJS) {
    error(node, getVerbatimModuleSyntaxErrorMessage(node));
  }
  ast::Node* container = node->parent;
  if (container != nullptr && !ast::isSourceFile(container)) {
    container = container->parent;
  }
  if (container != nullptr) {
    checkExternalModuleExports(container);
  }
  if (assign->type != nullptr) {
    Type* t = getTypeFromTypeNode(assign->type);
    checkTypeAssignableToAndOptionallyElaborate(exprType, t, assign->expression, assign->expression, nullptr, nullptr);
  }
  if (core::hasFlag(node->flags, ast::NodeFlags::Ambient) && !ast::isEntityNameExpression(assign->expression)) {
    grammarErrorOnNode(
        assign->expression,
        diagnostics::
            The_expression_of_an_export_assignment_must_be_an_identifier_or_qualified_name_in_an_ambient_context);
  }
  if (isExportEquals) {
    core::ModuleKind implied = program_.getImpliedNodeFormatForEmit(ast::getSourceFileOfNode(node));
    bool inAmbient = core::hasFlag(node->flags, ast::NodeFlags::Ambient);
    if (moduleKind_ >= core::ModuleKind::ES2015 && moduleKind_ != core::ModuleKind::Preserve &&
        ((inAmbient && implied == core::ModuleKind::ESNext) || (!inAmbient && implied != core::ModuleKind::CommonJS))) {
      grammarErrorOnNode(
          node,
          diagnostics::
              Export_assignment_cannot_be_used_when_targeting_ECMAScript_modules_Consider_using_export_default_or_another_module_format_instead);
    } else if (moduleKind_ == core::ModuleKind::System && !inAmbient) {
      grammarErrorOnNode(node, diagnostics::Export_assignment_is_not_supported_when_module_flag_is_system);
    }
  }
}

void Checker::checkExternalModuleExports(ast::Node* node) {
  ast::Symbol* moduleSymbol = getSymbolOfDeclaration(node);
  if (moduleSymbol == nullptr) {
    return;
  }
  ModuleSymbolLinks* links = moduleSymbolLinks_.get(moduleSymbol);
  // A module and an export assignment in another declaration can reach this
  // check together. Only the first task needs to report the diagnostics.
  if (!std::atomic_ref(links->exportsChecked).exchange(true, std::memory_order_acq_rel)) {
#ifdef TSPP_CENSUS
    censusCheckOnceSymbol(moduleSymbol);
#endif
    ast::Symbol* exportEqualsSymbol = ast::symbolTableGet(moduleSymbol->exports(), ast::internalSymbolNameExportEquals);
    if (exportEqualsSymbol != nullptr &&
        (hasExportedMembersOfKind(moduleSymbol, ast::SymbolFlags::Value) || hasShadowedNamespace(exportEqualsSymbol))) {
      ast::Node* declaration = getDeclarationOfAliasSymbol(exportEqualsSymbol);
      if (declaration == nullptr) {
        declaration = exportEqualsSymbol->valueDeclaration();
      }
      if (declaration != nullptr && !isTopLevelInExternalModuleAugmentation(declaration)) {
        error(declaration, diagnostics::An_export_assignment_cannot_be_used_in_a_module_with_other_exported_elements);
      }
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
        if (exportedDeclarationsCount > 1 && !std::ranges::all_of(symbol->declarations(), [](ast::Node* d) {
              return ast::getAssignmentDeclarationKind(d) == ast::JSDeclarationKind::ExportsProperty;
            })) {
          for (ast::Node* declaration : symbol->declarations()) {
            if (isNotOverload(declaration)) {
              error(declaration, diagnostics::Cannot_redeclare_exported_variable_0, {std::string(id)});
            }
          }
        }
      }
    }
  }
}

bool Checker::hasExportedMembersOfKind(ast::Symbol* moduleSymbol, ast::SymbolFlags kind) {
  if (moduleSymbol == nullptr || moduleSymbol->exports() == nullptr) {
    return false;
  }
  for (size_t i = 0; i < moduleSymbol->exports()->size(); ++i) {
    ast::Symbol* sym = moduleSymbol->exports()->symbolAt(i);
    if (sym->name() != ast::internalSymbolNameExportEquals && core::hasFlag(getSymbolFlags(sym), kind)) {
      return true;
    }
  }
  return false;
}

bool Checker::hasShadowedNamespace(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::NamespaceModule) &&
      core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
    ast::Symbol* target = resolveAlias(symbol);
    if (target != nullptr && core::hasFlag(target->flags(), ast::SymbolFlags::Namespace) &&
        hasExportedMembersOfKind(target, ast::SymbolFlags::Type | ast::SymbolFlags::Namespace)) {
      return true;
    }
  }
  return false;
}

void Checker::checkAliasSymbol(ast::Node* node) {
  ast::Symbol* symbol = getSymbolOfDeclaration(node);
  if (symbol == nullptr) {
    return;
  }
  ast::Symbol* target = resolveAlias(symbol);
  if (target == unknownSymbol_) {
    return;
  }
  symbol = getMergedSymbol(symbol->exportSymbol() != nullptr ? symbol->exportSymbol() : symbol);
  ast::SymbolFlags targetFlags = getSymbolFlags(target);
  if (ast::isInJSFile(node) && !core::hasFlag(targetFlags, ast::SymbolFlags::Value) &&
      !ast::isTypeOnlyImportOrExportDeclaration(node)) {
    ast::Node* errorNode = node->propertyNameOrName();
    if (errorNode == nullptr) {
      errorNode = node;
    }
    if (ast::isExportSpecifier(node)) {
      ast::DiagnosticPtr diag =
          error(errorNode, diagnostics::Types_cannot_appear_in_export_declarations_in_JavaScript_files);
      ast::SourceFile* sf = ast::getSourceFileOfNode(node);
      if (sf->symbol != nullptr) {
        ast::Symbol* alreadyExported = ast::symbolTableGet(sf->symbol->exports(), node->propertyNameOrName()->text());
        if (alreadyExported == target) {
          for (ast::Node* d : alreadyExported->declarations()) {
            if (ast::isJSTypeAliasDeclaration(d)) {
              diag->addRelatedInfo(newDiagnosticForNode(d, diagnostics::X_0_is_automatically_exported_here,
                                                        {std::string(alreadyExported->name())}));
              break;
            }
          }
        }
      }
    } else {
      std::string identifierText =
          ast::isIdentifier(errorNode) ? std::string(errorNode->text()) : std::string(symbol->name());
      std::string specifierText = "...";
      if (ast::Node* impDecl = ast::findAncestor(
              node,
              [](ast::Node* n) { return ast::isImportOrImportEqualsDeclaration(n) || ast::isVariableDeclaration(n); });
          impDecl != nullptr) {
        ast::Node* modSpec = ast::isVariableDeclaration(impDecl) ? getExternalModuleRequireArgument(impDecl)
                                                                 : ast::getExternalModuleName(impDecl);
        if (modSpec != nullptr && ast::isStringLiteralLike(modSpec)) {
          specifierText = std::string(modSpec->text());
        }
      }
      std::string importText = "import(\"" + specifierText + "\")";
      if (ast::isImportSpecifier(node)) {
        importText += "." + identifierText;
      }
      error(errorNode,
            diagnostics::X_0_is_a_type_and_cannot_be_imported_in_JavaScript_files_Use_1_in_a_JSDoc_type_annotation,
            {identifierText, importText});
    }
    return;
  }
  ast::SymbolFlags excludedMeanings =
      (core::hasFlag(symbol->flags(), ast::SymbolFlags::Value | ast::SymbolFlags::ExportValue)
           ? ast::SymbolFlags::Value
           : ast::SymbolFlags::None) |
      (core::hasFlag(symbol->flags(), ast::SymbolFlags::Type) ? ast::SymbolFlags::Type : ast::SymbolFlags::None) |
      (core::hasFlag(symbol->flags(), ast::SymbolFlags::Namespace) ? ast::SymbolFlags::Namespace
                                                                   : ast::SymbolFlags::None);
  if (core::hasFlag(targetFlags, excludedMeanings)) {
    const diagnostics::Message& message = ast::isExportSpecifier(node)
                                              ? diagnostics::Export_declaration_conflicts_with_exported_declaration_of_0
                                              : diagnostics::Import_declaration_conflicts_with_local_declaration_of_0;
    error(node, message, {symbolToString(symbol)});
  } else if (!ast::isExportSpecifier(node)) {
    bool appearsValuey =
        core::isTrue(compilerOptions_.isolatedModules) &&
        ast::findAncestor(node, [](ast::Node* n) { return ast::isTypeOnlyImportOrExportDeclaration(n); }) == nullptr;
    if (appearsValuey && core::hasFlag(symbol->flags(), ast::SymbolFlags::Value | ast::SymbolFlags::ExportValue)) {
      error(
          node,
          diagnostics::
              Import_0_conflicts_with_local_value_so_must_be_declared_with_a_type_only_import_when_isolatedModules_is_enabled,
          {symbolToString(symbol), std::string(getIsolatedModulesLikeFlagName())});
    }
  }
  if (core::getIsolatedModules(compilerOptions_) && !ast::isTypeOnlyImportOrExportDeclaration(node) &&
      !core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
    ast::Node* typeOnlyAlias = getTypeOnlyAliasDeclaration(symbol);
    bool isType = !core::hasFlag(targetFlags, ast::SymbolFlags::Value);
    if (isType || typeOnlyAlias != nullptr) {
      switch (node->kind) {
        case ast::Kind::ImportClause:
        case ast::Kind::ImportSpecifier:
        case ast::Kind::ImportEqualsDeclaration:
          if (core::isTrue(compilerOptions_.verbatimModuleSyntax)) {
            const diagnostics::Message* message = nullptr;
            if (ast::isInternalModuleImportEqualsDeclaration(node)) {
              message =
                  &diagnostics::
                      An_import_alias_cannot_resolve_to_a_type_or_type_only_declaration_when_verbatimModuleSyntax_is_enabled;
            } else if (isType) {
              message =
                  &diagnostics::
                      X_0_is_a_type_and_must_be_imported_using_a_type_only_import_when_verbatimModuleSyntax_is_enabled;
            } else {
              message =
                  &diagnostics::
                      X_0_resolves_to_a_type_only_declaration_and_must_be_imported_using_a_type_only_import_when_verbatimModuleSyntax_is_enabled;
            }
            std::string_view name = node->propertyNameOrName()->text();
            addTypeOnlyDeclarationRelatedInfo(error(node, *message, {std::string(name)}),
                                              isType ? nullptr : typeOnlyAlias, name);
          }
          if (isType && node->kind == ast::Kind::ImportEqualsDeclaration &&
              ast::hasModifier(node, ast::ModifierFlags::Export)) {
            error(node, diagnostics::Cannot_use_export_import_on_a_type_or_type_only_namespace_when_0_is_enabled,
                  {std::string(getIsolatedModulesLikeFlagName())});
          }
          break;
        case ast::Kind::ExportSpecifier:
          // Don't allow re-exporting an export that will be elided when `--isolatedModules` is set.
          // The exception is that `import type { A } from './a'; export { A }` is allowed
          // because single-file analysis can determine that the export should be dropped.
          if (core::isTrue(compilerOptions_.verbatimModuleSyntax) ||
              (typeOnlyAlias == nullptr ? nullptr : ast::getSourceFileOfNode(typeOnlyAlias)) !=
                  ast::getSourceFileOfNode(node)) {
            std::string_view name = node->propertyNameOrName()->text();
            ast::DiagnosticPtr diag;
            if (isType) {
              diag = error(node, diagnostics::Re_exporting_a_type_when_0_is_enabled_requires_using_export_type,
                           {std::string(getIsolatedModulesLikeFlagName())});
            } else {
              diag = error(
                  node,
                  diagnostics::
                      X_0_resolves_to_a_type_only_declaration_and_must_be_re_exported_using_a_type_only_re_export_when_1_is_enabled,
                  {std::string(name), std::string(getIsolatedModulesLikeFlagName())});
            }
            addTypeOnlyDeclarationRelatedInfo(std::move(diag), isType ? nullptr : typeOnlyAlias, name);
          }
          break;
        default:
          break;
      }
    }
    if (core::isTrue(compilerOptions_.verbatimModuleSyntax) && !ast::isImportEqualsDeclaration(node) &&
        !ast::isInJSFile(node) &&
        program_.getEmitModuleFormatOfFile(ast::getSourceFileOfNode(node)) == core::ModuleKind::CommonJS) {
      error(node, getVerbatimModuleSyntaxErrorMessage(node));
    } else if (moduleKind_ == core::ModuleKind::Preserve && !ast::isImportEqualsDeclaration(node) &&
               !ast::isVariableDeclaration(node) && !ast::isBindingElement(node) &&
               program_.getEmitModuleFormatOfFile(ast::getSourceFileOfNode(node)) == core::ModuleKind::CommonJS) {
      error(node,
            diagnostics::ECMAScript_module_syntax_is_not_allowed_in_a_CommonJS_module_when_module_is_set_to_preserve);
    }
    if (core::isTrue(compilerOptions_.verbatimModuleSyntax) && !ast::isTypeOnlyImportOrExportDeclaration(node) &&
        !core::hasFlag(node->flags, ast::NodeFlags::Ambient) &&
        core::hasFlag(targetFlags, ast::SymbolFlags::ConstEnum)) {
      ast::Node* constEnumDecl = target->valueDeclaration();
      if (constEnumDecl != nullptr && core::hasFlag(constEnumDecl->flags, ast::NodeFlags::Ambient)) {
        auto* redirect =
            program_.getProjectReferenceFromOutputDts(ast::getSourceFileOfNode(constEnumDecl)->parseOptions.pathKey);
        if (redirect == nullptr || !core::shouldPreserveConstEnums(*redirect->resolved->compilerOptions())) {
          error(node, diagnostics::Cannot_access_ambient_const_enums_when_0_is_enabled,
                {std::string(getIsolatedModulesLikeFlagName())});
        }
      }
    }
  }
  if (ast::isImportSpecifier(node)) {
    ast::Symbol* targetSymbol = resolveAliasWithDeprecationCheck(symbol, node);
    if (isDeprecatedSymbol(targetSymbol) && !targetSymbol->declarations().empty()) {
      addDeprecatedSuggestion(node, targetSymbol->declarations(), targetSymbol->name());
    }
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
  checkTypeParameters(typeParameters);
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
  registerForUnusedIdentifiersCheck(node);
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
  // Even if another task made the type, an explicit reference here establishes that
  // it predates types we make later in this file. Inference uses this in invokeOnce.
  if (sharesClaims() && activeTask_ != nullptr && core::hasFlag(t->objectFlags, ObjectFlags::Reference) &&
      !madeInCurrentFile(t)) {
    checkedReferences_.try_emplace(t, storeTypeIds_.next);
  }
  if (!isErrorType(t)) {
    if (!node->typeArguments().empty()) {
      std::span<Type* const> typeParameters = getTypeParametersForTypeReferenceOrImport(node);
      if (!typeParameters.empty()) {
        checkTypeArgumentConstraints(node, typeParameters);
      }
    }
    if (ast::Symbol* symbol = getResolvedSymbolOrNil(node); symbol != nullptr) {
      if (std::ranges::any_of(symbol->declarations(),
                              [&](ast::Node* d) { return ast::isTypeDeclaration(d) && isDeprecatedDeclaration(d); })) {
        addDeprecatedSuggestion(getDeprecatedSuggestionNode(node), symbol->declarations(), symbol->name());
      }
    }
  }
}

void Checker::checkArrayType(ast::Node* node) { checkSourceElement(node->asArrayTypeNode()->elementType); }

void Checker::checkTupleType(ast::Node* node) {
  bool seenOptionalElement = false;
  bool seenRestElement = false;
  std::span<ast::Node* const> elements = node->elements();
  for (ast::Node* e : elements) {
    ElementFlags flags = getTupleElementFlags(e);
    if (core::hasFlag(flags, ElementFlags::Variadic)) {
      Type* t = getTypeFromTypeNode(e->type());
      if (!isArrayLikeType(t)) {
        error(e, diagnostics::A_rest_element_type_must_be_an_array_type);
        break;
      }
      if (isArrayType(t) ||
          (isTupleType(t) && core::hasFlag(t->target()->asTupleType()->combinedFlags, ElementFlags::Rest))) {
        flags |= ElementFlags::Rest;
      }
    }
    if (core::hasFlag(flags, ElementFlags::Rest)) {
      if (seenRestElement) {
        grammarErrorOnNode(e, diagnostics::A_rest_element_cannot_follow_another_rest_element);
        break;
      }
      seenRestElement = true;
    } else if (core::hasFlag(flags, ElementFlags::Optional)) {
      if (seenRestElement) {
        grammarErrorOnNode(e, diagnostics::An_optional_element_cannot_follow_a_rest_element);
        break;
      }
      seenOptionalElement = true;
    } else if (core::hasFlag(flags, ElementFlags::Required) && seenOptionalElement) {
      grammarErrorOnNode(e, diagnostics::A_required_element_cannot_follow_an_optional_element);
      break;
    }
  }
  checkSourceElements(elements);
  getTypeFromTypeNode(node);
}

void Checker::checkThisType(ast::Node* node) { getTypeFromThisTypeNode(node); }

void Checker::checkTypeOperator(ast::Node* node) {
  checkGrammarTypeOperatorNode(node);
  checkSourceElement(node->type());
}

void Checker::checkConditionalType(ast::Node* node) {
  node->forEachChild([this](ast::Node* child) { return checkSourceElement(child); });
}

void Checker::checkInferType(ast::Node* node) {
  if (ast::findAncestor(node, [](ast::Node* n) {
        return n->parent != nullptr && n->parent->kind == ast::Kind::ConditionalType &&
               n->parent->asConditionalTypeNode()->extendsType == n;
      }) == nullptr) {
    grammarErrorOnNode(
        node, diagnostics::X_infer_declarations_are_only_permitted_in_the_extends_clause_of_a_conditional_type);
  }
  ast::Node* typeParameterDeclarationNode = node->asInferTypeNode()->typeParameter;
  checkSourceElement(typeParameterDeclarationNode);
  ast::Symbol* symbol = getSymbolOfDeclaration(typeParameterDeclarationNode);
  if (symbol->declarations().size() > 1) {
    DeclaredTypeLinks* links = declaredTypeLinks_.get(symbol);
    if (!links->typeParametersChecked) {
      links->typeParametersChecked = true;
#ifdef TSPP_CENSUS
      censusCheckOnceSymbol(symbol);
#endif
      Type* typeParameter = getDeclaredTypeOfSymbol(symbol);
      std::vector<ast::Node*> declarations;
      for (ast::Node* d : symbol->declarations()) {
        if (d->kind == ast::Kind::TypeParameter) {
          declarations.push_back(d);
        }
      }
      Type* targetParameters[] = {typeParameter};
      if (!areTypeParametersIdentical(declarations, targetParameters,
                                      [](ast::Node* decl) { return std::vector<ast::Node*>{decl}; })) {
        // Report an error on every conflicting declaration.
        std::string name = symbolToString(symbol);
        for (ast::Node* declaration : declarations) {
          error(declaration->name(), diagnostics::All_declarations_of_0_must_have_identical_constraints, {name});
        }
      }
    }
  }
  registerForUnusedIdentifiersCheck(node);
}

void Checker::checkUnionOrIntersectionType(ast::Node* node) {
  node->forEachChild([this](ast::Node* child) { return checkSourceElement(child); });
  getTypeFromTypeNode(node);
}

void Checker::checkNamedTupleMember(ast::Node* node) {
  auto* tupleMember = node->asNamedTupleMember();
  if (tupleMember->dotDotDotToken != nullptr && tupleMember->questionToken != nullptr) {
    grammarErrorOnNode(node, diagnostics::A_tuple_member_cannot_be_both_optional_and_rest);
  }
  if (tupleMember->type->kind == ast::Kind::OptionalType) {
    grammarErrorOnNode(
        tupleMember->type,
        diagnostics::
            A_labeled_tuple_element_is_declared_as_optional_with_a_question_mark_after_the_name_and_before_the_colon_rather_than_after_the_type);
  }
  if (tupleMember->type->kind == ast::Kind::RestType) {
    grammarErrorOnNode(
        tupleMember->type,
        diagnostics::A_labeled_tuple_element_is_declared_as_rest_with_a_before_the_name_rather_than_before_the_type);
  }
  checkSourceElement(node->type());
  getTypeFromTypeNode(node);
}

}  // namespace tspp::checker

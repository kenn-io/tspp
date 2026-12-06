#pragma once

// Port of tsc/internal/checker (checker.go and companions).
//
// In M3, each Program owns one Checker (single-threaded, matching tsc --singleThreaded). Lazy cached fields on
// Type structs stay inline behind accessor methods here (D2) so M4 can redirect them to shared tables without
// changing call sites. Functions that are not yet ported call recordNotPorted("fn") so the conformance runner
// fails only the affected test and ranks the highest-impact unported functions across the corpus (D4).

#include <ankerl/unordered_dense.h>

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ast/ast.hpp"
#include "binder/nameresolver.hpp"
#include "checker/links.hpp"
#include "checker/mapper.hpp"
#include "checker/types.hpp"
#include "core/arena.hpp"
#include "core/linkstore.hpp"
#include "core/options.gen.hpp"
#include "diagnostics/diagnostics.hpp"
#include "jsnum/jsnum.hpp"
#include "jsnum/pseudobigint.hpp"
#include "scanner/scanner.hpp"

namespace tspp::checker {

// Port of checker.Program interface in checker.go.
class CheckerHost {
 public:
  virtual ~CheckerHost() = default;
  virtual const core::CompilerOptions& options() const = 0;
  virtual std::span<ast::SourceFile* const> sourceFiles() const = 0;
  virtual void bindSourceFiles() = 0;
  virtual ast::SourceFileMetaData getSourceFileMetaData(const tspath::PathKey& path) const = 0;
  virtual core::ModuleKind getEmitModuleFormatOfFile(const ast::SourceFile* file) const = 0;
};

struct UnionOfUnionKey {
  TypeId id1 = 0;
  TypeId id2 = 0;
  UnionReduction reduction = UnionReduction::None;
  CacheHashKey aliasKey;

  friend bool operator==(const UnionOfUnionKey&, const UnionOfUnionKey&) = default;
};

struct UnionOfUnionKeyHash {
  using is_avalanching = void;
  uint64_t operator()(const UnionOfUnionKey& k) const noexcept {
    uint64_t h = (uint64_t{k.id1} << 32) | k.id2;
    h ^= static_cast<uint64_t>(k.reduction) * 0x9e3779b97f4a7c15ULL;
    h ^= CacheHashKeyHash{}(k.aliasKey) * 0xbf58476d1ce4e5b9ULL;
    return h;
  }
};

struct NumberHash {
  using is_avalanching = void;
  uint64_t operator()(jsnum::Number n) const noexcept {
    // Normalize -0.0 and +0.0 to the same hash so Number(0.0) == Number(-0.0) agrees with hash.
    double v = (n.value == 0.0) ? 0.0 : n.value;
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return ankerl::unordered_dense::hash<uint64_t>{}(bits);
  }
};

struct BigIntKeyHash {
  using is_avalanching = void;
  uint64_t operator()(BigIntValue v) const noexcept {
    uint64_t h = ankerl::unordered_dense::hash<std::string_view>{}(v.base10Value);
    return v.negative ? ~h : h;
  }
};

struct FlowType {
  Type* t = nullptr;
  bool incomplete = false;

  bool isNil() const { return t == nullptr; }
};

struct SharedFlow {
  ast::FlowNode* flow = nullptr;
  FlowType flowType;
};

struct FlowState {
  ast::Node* reference = nullptr;
  Type* declaredType = nullptr;
  Type* initialType = nullptr;
  ast::Node* flowContainer = nullptr;
  CacheHashKey refKey;
  int32_t depth = 0;
  size_t sharedFlowStart = 0;
  std::vector<ast::FlowReduceLabelData*> reduceLabels;
  FlowState* next = nullptr;
};

struct FeatureMapEntry {
  std::string_view lib;
  std::span<const std::string_view> props;
};

class Relater;
struct RelaterDeleter {
  void operator()(Relater* r) const;
};

// utilities.go
ast::DiagnosticPtr newDiagnosticForNode(ast::Node* node, const diagnostics::Message& message,
                                        std::vector<std::string> args = {});
bool isTypeAlias(const ast::Node* node);
bool isReservedMemberName(std::string_view name);
bool isThisTypeParameter(const Type* t);
Type* getNonDistributedTypeParameter(Type* t);
bool isFreshLiteralType(Type* t);
bool isLiteralType(Type* t);
bool isUnitType(const Type* t);
bool isTypeAny(const Type* t);
bool isObjectLiteralType(const Type* t);
std::string_view getStringLiteralValue(Type* t);
jsnum::Number getNumberLiteralValue(Type* t);
BigIntValue getBigIntLiteralValue(Type* t);
bool getBooleanLiteralValue(Type* t);
AssignmentKind getAssignmentTargetKind(ast::Node* node);
bool isInCompoundLikeAssignment(ast::Node* node);
bool isConstTypeReferenceName(ast::Node* node);
bool isExportAssignmentExpressionName(ast::Node* node);
bool isTypeReferenceIdentifier(ast::Node* node);
bool isInTypeQuery(ast::Node* node);
bool isOptionalDeclaration(ast::Node* declaration);
bool isDeclarationReadonly(ast::Node* declaration);
bool isEmptyArrayLiteral(ast::Node* node);
std::string entityNameToString(ast::Node* node);
ast::Node* getTypeReferenceName(ast::Node* node);
std::string_view visibilityToString(ast::ModifierFlags flags);
std::string_view getSuggestedLibForFeature(std::string_view name);
ast::FlowNode* getFlowNodeOfNode(ast::Node* node);

class Checker {
 public:
  explicit Checker(CheckerHost& program);
  ~Checker();
  Checker(const Checker&) = delete;
  Checker& operator=(const Checker&) = delete;

  std::vector<ast::DiagnosticPtr> getDiagnostics(ast::SourceFile* sourceFile);
  std::vector<ast::DiagnosticPtr> getGlobalDiagnostics();

  bool hasUnported() const { return !unportedFunctions_.empty(); }
  std::span<const std::string_view> unportedFunctions() const { return unportedFunctions_; }

  uint32_t typeCount() const { return typeCount_; }
  uint32_t symbolCount() const { return symbolCount_; }
  uint32_t signatureCount() const { return signatureCount_; }
  const ast::SymbolTable* globals() const { return globals_; }

  // Called by TypeMapper::map for CompositeTypeMapper.
  Type* instantiateType(Type* t, TypeMapper* mapper);

  // D2 lazy-field accessors: M3 reads/writes struct fields directly; M4 redirects these to shared tables.
  Type* resolvedBaseConstraint(ConstrainedType* t) const { return t->resolvedBaseConstraint; }
  void setResolvedBaseConstraint(ConstrainedType* t, Type* v) { t->resolvedBaseConstraint = v; }
  std::span<Type* const> resolvedTypeArguments(TypeReference* t) const { return t->resolvedTypeArguments; }
  void setResolvedTypeArguments(TypeReference* t, std::span<Type* const> v) { t->resolvedTypeArguments = v; }
  InstantiationMap* instantiations(ObjectType* t) const { return t->instantiations; }
  InstantiationMap& ensureInstantiations(ObjectType* t) {
    if (t->instantiations == nullptr) {
      t->instantiations = &instantiationMaps_.emplace_back();
    }
    return *t->instantiations;
  }
  ast::SymbolTable* structuredMembers(StructuredType* t) const { return t->members; }
  void setStructuredMembers(StructuredType* t, ast::SymbolTable* v) { t->members = v; }
  std::span<ast::Symbol*> structuredProperties(StructuredType* t) const { return t->properties; }
  void setStructuredProperties(StructuredType* t, std::span<ast::Symbol*> v) { t->properties = v; }
  StructuredTypeExtra* structuredExtra(StructuredType* t) const { return t->extra; }
  StructuredTypeExtra* ensureStructuredExtra(StructuredType* t) {
    if (t->extra == nullptr) {
      t->extra = arena_.make<StructuredTypeExtra>();
    }
    return t->extra;
  }
  Type* unionRegularType(UnionType* t) const { return t->regularType; }
  void setUnionRegularType(UnionType* t, Type* v) { t->regularType = v; }
  Type* unionReducedType(UnionType* t) const { return t->resolvedReducedType; }
  void setUnionReducedType(UnionType* t, Type* v) { t->resolvedReducedType = v; }

  // Signature extra helpers (types.go).
  SignatureExtra* ensureSignatureExtra(Signature* s);
  void setSignatureTypeParameters(Signature* s, std::span<Type* const> types);
  void setSignatureThisParameter(Signature* s, ast::Symbol* parameter);
  TypePredicate* getSignatureResolvedTypePredicate(Signature* s) const;
  void setSignatureResolvedTypePredicate(Signature* s, TypePredicate* predicate);

  // utilities.go comparisons (member of Checker so Type carries no Checker* back-pointer).
  int compareSymbols(ast::Symbol* s1, ast::Symbol* s2);
  int compareNodes(ast::Node* n1, ast::Node* n2);
  int compareTypes(Type* t1, Type* t2);
  int compareTypeNames(Type* t1, Type* t2);
  int compareTypeLists(std::span<Type* const> s1, std::span<Type* const> s2);
  int compareTypeMappers(const TypeMapper* m1, const TypeMapper* m2);

 private:
  friend class Relater;

  void recordNotPorted(std::string_view fn);

  // checker_1.cpp (checker.go lines 1..~5900: init, NameResolver, getSymbol, checkSourceFile, type node checks)
  Type* getGlobalType(std::string_view name, size_t arity, bool reportErrors);
  ast::Symbol* getGlobalSymbol(std::string_view name, ast::SymbolFlags meaning, const diagnostics::Message* diagnostic);
  void initializeChecker();
  void mergeGlobalSymbol(ast::Symbol* symbol);
  void mergePatternAmbientModules();
  void mergeModuleAugmentation(ast::Node* moduleName);
  void addUndefinedToGlobalsOrErrorOnRedeclaration();
  binder::NameResolver createNameResolver();
  binder::NameResolver createNameResolverForSuggestion();
  ast::Symbol* resolveName(ast::Node* location, std::string_view name, ast::SymbolFlags meaning,
                           const diagnostics::Message* nameNotFoundMessage, bool isUse, bool excludeGlobals);
  ast::Symbol* resolveNameForSymbolSuggestion(ast::Node* location, std::string_view name, ast::SymbolFlags meaning,
                                              const diagnostics::Message* nameNotFoundMessage, bool isUse,
                                              bool excludeGlobals);
  void symbolReferenced(ast::Symbol* symbol, ast::SymbolFlags meaning);
  core::Tristate getRequiresScopeChangeCache(ast::Node* node);
  void setRequiresScopeChangeCache(ast::Node* node, core::Tristate value);
  bool checkAndReportErrorForInvalidInitializer(ast::Node* errorLocation, std::string_view name,
                                                ast::Node* propertyWithInvalidInitializer, ast::Symbol* result);
  bool checkAndReportErrorForMissingPrefix(ast::Node* errorLocation, std::string_view name);
  void onFailedToResolveSymbol(ast::Node* errorLocation, std::string_view name, ast::SymbolFlags meaning,
                               const diagnostics::Message* nameNotFoundMessage);
  bool checkAndReportErrorForUsingTypeAsNamespace(ast::Node* errorLocation, std::string_view name,
                                                  ast::SymbolFlags meaning);
  bool checkAndReportErrorForExportingPrimitiveType(ast::Node* errorLocation, std::string_view name);
  bool checkAndReportErrorForUsingNamespaceAsTypeOrValue(ast::Node* errorLocation, std::string_view name,
                                                         ast::SymbolFlags meaning);
  bool checkAndReportErrorForUsingTypeAsValue(ast::Node* errorLocation, std::string_view name,
                                              ast::SymbolFlags meaning);
  bool maybeMappedType(ast::Node* node, ast::Symbol* symbol);
  bool checkAndReportErrorForUsingValueAsType(ast::Node* errorLocation, std::string_view name,
                                              ast::SymbolFlags meaning);
  std::string_view getSuggestedLibForNonExistentName(std::string_view name);
  ast::Symbol* getSuggestedSymbolForNonexistentSymbol(ast::Node* location, std::string_view outerName,
                                                      ast::SymbolFlags meaning);
  ast::Symbol* getSuggestionForSymbolNameLookup(const ast::SymbolTable* symbols, std::string_view name,
                                                ast::SymbolFlags meaning);
  ast::Symbol* getSpellingSuggestionForName(std::string_view name, std::span<ast::Symbol* const> symbols,
                                            ast::SymbolFlags meaning);
  void onSuccessfullyResolvedSymbol(ast::Node* errorLocation, ast::Symbol* result, ast::SymbolFlags meaning,
                                    ast::Node* lastLocation,
                                    ast::Node* associatedDeclarationForContainingInitializerOrBindingName,
                                    bool withinDeferredContext);
  void checkResolvedBlockScopedVariable(ast::Symbol* result, ast::Node* errorLocation);
  bool isBlockScopedNameDeclaredBeforeUse(ast::Node* declaration, ast::Node* usage);
  bool isUsedInFunctionOrInstanceProperty(ast::Node* usage, ast::Node* declaration, ast::Node* declContainer);
  ast::Symbol* getSymbol(const ast::SymbolTable* symbols, std::string_view name, ast::SymbolFlags meaning);
  void checkSourceFile(ast::SourceFile* sourceFile, bool checkUnused);
  void checkSourceElements(std::span<ast::Node* const> nodes);
  bool checkSourceElement(ast::Node* node);
  void checkSourceElementWorker(ast::Node* node);
  bool checkSourceElementUnreachable(ast::Node* node);
  bool isSourceElementUnreachable(ast::Node* node);
  void checkDeferredNodes(ast::SourceFile* sourceFile);
  void checkNodeDeferred(ast::Node* node);
  void checkBlock(ast::Node* node);
  void checkTypeReferenceNode(ast::Node* node);
  void checkTypeReferenceOrImport(ast::Node* node);
  void checkUnionOrIntersectionType(ast::Node* node);

  // checker_2.cpp (checker.go lines ~5900..~14260: variables, expressions, binary/unary/conditional, identifiers)
  void checkVariableStatement(ast::Node* node);
  void checkVariableDeclarationList(ast::Node* node);
  void checkVariableDeclaration(ast::Node* node);
  void checkVariableLikeDeclaration(ast::Node* node);
  void errorNextVariableOrPropertyDeclarationMustHaveSameType(ast::Node* firstDeclaration, Type* firstType,
                                                              ast::Node* nextDeclaration, Type* nextType);
  void checkVarDeclaredNamesNotShadowed(ast::Node* node);
  bool areDeclarationFlagsIdentical(ast::Node* left, ast::Node* right);
  void checkExportsOnMergedDeclarations(ast::Node* node);
  void checkExpressionStatement(ast::Node* node);
  Type* getTypeOfExpression(ast::Node* node);
  Type* getQuickTypeOfExpression(ast::Node* node);
  Type* checkNonNullExpression(ast::Node* node);
  Type* checkNonNullType(Type* t, ast::Node* node);
  Type* checkNonNullNonVoidType(Type* t, ast::Node* node);
  void reportObjectPossiblyNullOrUndefinedError(ast::Node* node, TypeFacts facts);
  Type* checkExpressionCached(ast::Node* node);
  Type* checkExpressionCachedEx(ast::Node* node, CheckMode checkMode);
  Type* checkExpression(ast::Node* node);
  Type* checkExpressionEx(ast::Node* node, CheckMode checkMode);
  Type* checkExpressionWorker(ast::Node* node, CheckMode checkMode);
  Type* checkTemplateExpression(ast::Node* node);
  Type* checkRegularExpressionLiteral(ast::Node* node);
  Type* checkParenthesizedExpression(ast::Node* node, CheckMode checkMode);
  void checkCollisionsForDeclarationName(ast::Node* node, ast::Node* name);
  void checkCollisionWithRequireExportsInGeneratedCode(ast::Node* node, ast::Node* name);
  void checkCollisionWithGlobalObjectInGeneratedCode(ast::Node* node, ast::Node* name);
  bool needCollisionCheckForIdentifier(ast::Node* node, ast::Node* identifier, std::string_view name);
  Type* checkTypeOfExpression(ast::Node* node);
  Type* checkNonNullAssertion(ast::Node* node);
  Type* checkVoidExpression(ast::Node* node);
  Type* checkPrefixUnaryExpression(ast::Node* node);
  Type* checkPostfixUnaryExpression(ast::Node* node);
  Type* getUnaryResultType(Type* operandType);
  Type* checkConditionalExpression(ast::Node* node, CheckMode checkMode);
  Type* checkTruthinessExpression(ast::Node* node, CheckMode checkMode);
  Type* checkIdentifier(ast::Node* node, CheckMode checkMode);
  bool checkAndReportErrorForExtendingInterface(ast::Node* errorLocation);
  ast::Node* getEntityNameForExtendingInterface(ast::Node* node);
  Type* checkBinaryExpression(ast::Node* node, CheckMode checkMode);
  Type* checkBinaryLikeExpression(ast::Node* left, ast::Node* operatorToken, ast::Node* right, CheckMode checkMode,
                                  ast::Node* errorNode);
  void reportOperatorError(Type* leftType, ast::Kind op, Type* rightType, ast::Node* errorNode,
                           const std::function<bool(Type*, Type*)>& isRelated);
  void reportOperatorErrorUnless(Type* leftType, ast::Kind op, Type* rightType, ast::Node* errorNode,
                                 const std::function<bool(Type*, Type*)>& typesAreCompatible);
  std::pair<Type*, Type*> getBaseTypesIfUnrelated(Type* leftType, Type* rightType,
                                                  const std::function<bool(Type*, Type*)>& isRelated);
  void checkAssignmentOperator(ast::Node* left, ast::Kind op, ast::Node* right, Type* leftType, Type* rightType);
  bool bothAreBigIntLike(Type* left, Type* right);
  ast::Kind getSuggestedBooleanOperator(ast::Kind op);
  bool checkArithmeticOperandType(ast::Node* operand, Type* t, const diagnostics::Message& diagnostic,
                                  bool isAwaitValid);
  bool checkForDisallowedESSymbolOperand(ast::Node* left, ast::Node* right, Type* leftType, Type* rightType,
                                         ast::Kind op);
  void checkNaNEquality(ast::Node* errorNode, ast::Kind op, ast::Node* left, ast::Node* right);
  bool isGlobalNaN(ast::Node* expr);
  ast::Symbol* getGlobalNaNSymbolOrNil();
  bool isTypeEqualityComparableTo(Type* source, Type* target);
  Type* checkTruthinessOfType(Type* t, ast::Node* node);
  PredicateSemantics getSyntacticTruthySemantics(ast::Node* node);
  bool checkReferenceExpression(ast::Node* expr, const diagnostics::Message& invalidReferenceMessage,
                                const diagnostics::Message& invalidOptionalChainMessage);
  ast::Symbol* getResolvedSymbol(ast::Node* node);
  ast::Symbol* getResolvedSymbolOrNil(ast::Node* node);
  const diagnostics::Message* getCannotFindNameDiagnosticForName(ast::Node* node);

  // checker_3.cpp (checker.go lines ~14260..~23700: diagnostics, merging, entity resolution, symbol types, widening)
  void produceDeferredDiagnostics();
  ast::DiagnosticPtr addDiagnostic(ast::DiagnosticPtr diagnostic);
  ast::DiagnosticPtr addSuggestionDiagnostic(ast::DiagnosticPtr diagnostic);
  ast::DiagnosticPtr error(ast::Node* location, const diagnostics::Message& message,
                           std::vector<std::string> args = {});
  ast::DiagnosticPtr errorSkippedOnNoEmit(ast::Node* location, const diagnostics::Message& message,
                                          std::vector<std::string> args = {});
  void errorOrSuggestion(bool isError, ast::Node* location, const diagnostics::Message& message,
                         std::vector<std::string> args = {});
  void addErrorOrSuggestion(bool isError, ast::DiagnosticPtr diagnostic);
  bool hasParseDiagnostics(const ast::SourceFile* sourceFile) const;
  ast::Symbol* newSymbol(ast::SymbolFlags flags, std::string_view name);
  ast::Symbol* newSymbolEx(ast::SymbolFlags flags, std::string_view name, ast::CheckFlags checkFlags);
  void mergeSymbolTable(ast::SymbolTable* target, const ast::SymbolTable* source, bool unidirectional,
                        ast::Symbol* mergedParent);
  ast::Symbol* mergeSymbol(ast::Symbol* target, ast::Symbol* source, bool unidirectional);
  void reportMergeSymbolError(ast::Symbol* target, ast::Symbol* source);
  void addDuplicateDeclarationErrorsForSymbols(ast::Symbol* target, const diagnostics::Message& message,
                                               std::string_view symbolName, ast::Symbol* source);
  void addDuplicateDeclarationError(ast::Node* node, const diagnostics::Message& message, std::string_view symbolName,
                                    std::span<ast::Node* const> relatedNodes);
  ast::DiagnosticPtr lookupOrIssueError(ast::Node* location, const diagnostics::Message& message,
                                        std::vector<std::string> args = {});
  ast::Symbol* cloneSymbol(ast::Symbol* symbol);
  ast::Symbol* getMergedSymbol(ast::Symbol* symbol);
  void recordMergedSymbol(ast::Symbol* target, ast::Symbol* source);
  ast::Symbol* getExportSymbolOfValueSymbolIfExported(ast::Symbol* symbol);
  ast::Symbol* getSymbolOfDeclaration(ast::Node* node);
  ast::Symbol* getLateBoundSymbol(ast::Symbol* symbol);
  ast::Symbol* resolveSymbol(ast::Symbol* symbol);
  ast::Symbol* resolveSymbolEx(ast::Symbol* symbol, bool dontResolveAlias);
  ast::Symbol* resolveEntityName(ast::Node* name, ast::SymbolFlags meaning, bool ignoreErrors, bool dontResolveAlias,
                                 ast::Node* location);
  ast::Symbol* resolveQualifiedName(ast::Node* name, ast::Node* left, ast::Node* right, ast::SymbolFlags meaning,
                                    bool ignoreErrors, ast::Node* location);
  ast::SymbolFlags getSymbolFlags(ast::Symbol* symbol);
  Type* getTypeOfSymbol(ast::Symbol* symbol);
  Type* getTypeOfVariableOrParameterOrProperty(ast::Symbol* symbol);
  Type* getTypeOfVariableOrParameterOrPropertyWorker(ast::Symbol* symbol);
  Type* getWidenedTypeForVariableLikeDeclaration(ast::Node* declaration, bool reportErrors);
  Type* getTypeForVariableLikeDeclaration(ast::Node* declaration, bool includeOptionality, CheckMode checkMode);
  Type* checkDeclarationInitializer(ast::Node* declaration, CheckMode checkMode);
  Type* widenTypeInferredFromInitializer(ast::Node* declaration, Type* t);
  Type* getWidenedLiteralTypeForInitializer(ast::Node* declaration, Type* t);
  Type* tryGetTypeFromTypeNode(ast::Node* declaration);
  Type* getDeclaredTypeOfClassOrInterface(ast::Symbol* symbol);
  bool isThislessInterface(ast::Symbol* symbol);
  std::span<ast::Symbol*> getNamedMembers(const ast::SymbolTable* members);
  bool isNamedMember(ast::Symbol* symbol, std::string_view id);
  bool symbolIsValue(ast::Symbol* symbol);
  Type* getDeclaredTypeOfSymbol(ast::Symbol* symbol);
  Type* tryGetDeclaredTypeOfSymbol(ast::Symbol* symbol);
  std::vector<Type*> getOuterTypeParametersOfClassOrInterface(ast::Symbol* symbol);
  ast::Node* getClassOrInterfaceLikeDeclaration(ast::Symbol* symbol);
  std::vector<Type*> getOuterTypeParameters(ast::Node* node, bool includeThisTypes);
  std::vector<Type*> appendLocalTypeParametersOfClassOrInterfaceOrTypeAlias(std::vector<Type*> types,
                                                                            ast::Symbol* symbol);
  std::vector<Type*> appendTypeParameters(std::vector<Type*> typeParameters, std::span<ast::Node* const> declarations);
  Type* getDeclaredTypeOfTypeParameter(ast::Symbol* symbol);
  Type* createTypeFromGenericGlobalType(Type* genericGlobalType, std::span<Type* const> typeArguments);
  Type* getGlobalStrictFunctionType(std::string_view name);
  Type* createArrayType(Type* elementType);
  Type* createArrayTypeEx(Type* elementType, bool readonly);
  bool isGenericIndexType(Type* t);
  ObjectFlags getGenericObjectFlags(Type* t);
  Type* widenTypeForVariableLikeDeclaration(Type* t, ast::Node* declaration, bool reportErrors);
  void reportImplicitAny(ast::Node* declaration, Type* t, WideningKind wideningKind);
  Type* getWidenedType(Type* t);
  Type* getNonNullableType(Type* t);
  Type* getOptionalType(Type* t, bool isProperty);
  Type* addOptionality(Type* t);
  Type* addOptionalityEx(Type* t, bool isProperty, bool isOptional);
  Type* getNullableType(Type* t, TypeFlags flags);
  bool containsUndefinedType(Type* t);
  bool pushTypeResolution(TypeSystemEntity target, TypeSystemPropertyName propertyName);
  bool popTypeResolution();
  int findResolutionCycleStartIndex(TypeSystemEntity target, TypeSystemPropertyName propertyName);
  bool typeResolutionHasProperty(const TypeResolution& r);
  Type* reportCircularityError(ast::Symbol* symbol);
  void reportErrorsFromWidening(ast::Node* declaration, Type* t, WideningKind wideningKind);

  // checker_4.cpp (checker.go lines ~23700..33343: getTypeFromTypeNode, type ctors, literals, unions, TypeFacts)
  Type* getTypeFromTypeNode(ast::Node* node);
  Type* getTypeFromTypeNodeWorker(ast::Node* node);
  Type* getTypeFromLiteralTypeNode(ast::Node* node);
  Type* getTypeFromTypeReference(ast::Node* node);
  ast::Symbol* getSymbolFromTypeReference(ast::Node* node);
  ast::Symbol* resolveTypeReferenceName(ast::Node* typeReference, ast::SymbolFlags meaning, bool ignoreErrors);
  ast::Symbol* getUnresolvedSymbolForEntityName(ast::Node* name);
  Type* getTypeReferenceType(ast::Node* node, ast::Symbol* symbol);
  Type* getTypeFromClassOrInterfaceReference(ast::Node* node, ast::Symbol* symbol);
  bool checkNoTypeArguments(ast::Node* node, ast::Symbol* symbol);
  Type* getTypeFromUnionTypeNode(ast::Node* node);
  Type* newType(TypeFlags flags, ObjectFlags objectFlags, Type* t, TypeKind kind);
  Type* newIntrinsicType(TypeFlags flags, std::string_view intrinsicName);
  Type* newIntrinsicTypeEx(TypeFlags flags, std::string_view intrinsicName, ObjectFlags objectFlags);
  Type* createWideningType(Type* nonWideningType);
  Type* createUnknownUnionType();
  Type* newLiteralType(TypeFlags flags, LiteralValue value, Type* regularType);
  Type* newObjectType(ObjectFlags objectFlags, ast::Symbol* symbol);
  Type* newAnonymousType(ast::Symbol* symbol, ast::SymbolTable* members, std::span<Signature* const> callSignatures,
                         std::span<Signature* const> constructSignatures, std::span<IndexInfo* const> indexInfos);
  Type* createTypeReference(Type* target, std::span<Type* const> typeArguments);
  Type* createTypeReferenceEx(Type* target, std::span<Type* const> typeArguments, ObjectFlags objectFlags);
  void setStructuredTypeMembers(Type* t, ast::SymbolTable* members, std::span<Signature* const> callSignatures,
                                std::span<Signature* const> constructSignatures,
                                std::span<IndexInfo* const> indexInfos);
  void setStructuredTypeSignatures(StructuredType* data, std::span<Signature* const> callSignatures,
                                   std::span<Signature* const> constructSignatures,
                                   std::span<IndexInfo* const> indexInfos);
  Type* newTypeParameter(ast::Symbol* symbol);
  ObjectFlags getPropagatingFlagsOfTypes(std::span<Type* const> types, TypeFlags excludeKinds);
  Type* newUnionType(ObjectFlags objectFlags, std::span<Type* const> types);
  Type* newIntersectionType(ObjectFlags objectFlags, std::span<Type* const> types);
  Type* newTemplateLiteralType(std::span<std::string_view const> texts, std::span<Type* const> types);
  Signature* newSignature(SignatureFlags flags, ast::Node* declaration, std::span<Type* const> typeParameters,
                          ast::Symbol* thisParameter, std::span<ast::Symbol* const> parameters,
                          Type* resolvedReturnType, TypePredicate* resolvedTypePredicate, int32_t minArgumentCount);
  Type* getRegularTypeOfLiteralType(Type* t);
  Type* getFreshTypeOfLiteralType(Type* t);
  Type* getStringLiteralType(std::string_view value);
  Type* getNumberLiteralType(jsnum::Number value);
  Type* getBigIntLiteralType(BigIntValue value);
  Type* getBaseTypeOfLiteralType(Type* t);
  Type* getBaseTypeOfLiteralTypeForComparison(Type* t);
  Type* getBaseTypeOfLiteralTypeUnion(Type* t);
  Type* getWidenedLiteralType(Type* t);
  bool isErrorType(const Type* t) const { return t == errorType_; }
  Type* getUnionType(std::span<Type* const> types);
  Type* getUnionTypeEx(std::span<Type* const> types, UnionReduction unionReduction, TypeAlias* alias, Type* origin);
  Type* getUnionTypeWorker(std::span<Type* const> types, UnionReduction unionReduction, TypeAlias* alias, Type* origin);
  Type* getUnionTypeFromSortedList(std::span<Type* const> types, ObjectFlags precomputedObjectFlags, TypeAlias* alias,
                                   Type* origin);
  std::pair<std::vector<Type*>, TypeFlags> addTypesToUnion(std::span<Type* const> sourceTypes);
  std::vector<Type*> addNamedUnions(std::vector<Type*> namedUnions, std::span<Type* const> types);
  void removeRedundantLiteralTypes(std::vector<Type*>& types, TypeFlags includes, bool reduceVoidUndefined);
  bool isPatternLiteralPlaceholderType(Type* t);
  bool isPatternLiteralType(Type* t);
  bool isTypeAssignableToKind(Type* source, TypeFlags kind);
  bool isTypeAssignableToKindEx(Type* source, TypeFlags kind, bool strict);
  bool maybeTypeOfKind(Type* t, TypeFlags flags);
  bool maybeTypeOfKindConsideringBaseConstraint(Type* t, TypeFlags flags);
  Type* removeDefinitelyFalsyTypes(Type* t);
  Type* extractDefinitelyFalsyTypes(Type* t);
  Type* getTemplateLiteralType(std::span<std::string_view const> texts, std::span<Type* const> types);
  std::string getTemplateStringForType(Type* t);
  Type* mapType(Type* t, const std::function<Type*(Type*)>& mapper);
  Type* filterType(Type* t, const std::function<bool(Type*)>& predicate);
  Type* extractTypesOfKind(Type* t, TypeFlags kind);
  Type* convertAutoToAny(Type* t);
  Type* getNormalizedType(Type* t, bool writing);
  bool isUnknownLikeUnionType(Type* t);
  bool isEmptyObjectType(Type* t);
  bool isEmptyAnonymousObjectType(Type* t);
  TypeFacts getTypeFacts(Type* t, TypeFacts mask);
  bool hasTypeFacts(Type* t, TypeFacts mask);
  TypeFacts getTypeFactsWorker(Type* t, TypeFacts callerOnlyNeeds);
  Type* getTypeWithFacts(Type* t, TypeFacts include);
  bool containsType(std::span<Type* const> types, Type* t);
  void insertType(std::vector<Type*>& types, Type* t);

  // flow.cpp
  FlowState* getFlowState();
  void putFlowState(FlowState* f);
  FlowType newFlowType(Type* t, bool incomplete);
  Type* getFlowTypeOfReference(ast::Node* reference, Type* declaredType);
  Type* getFlowTypeOfReferenceEx(ast::Node* reference, Type* declaredType, Type* initialType, ast::Node* flowContainer,
                                 ast::FlowNode* flowNode);
  FlowType getTypeAtFlowNode(FlowState* f, ast::FlowNode* flow);
  FlowType getTypeAtFlowAssignment(FlowState* f, ast::FlowNode* flow);
  bool isMatchingReference(ast::Node* source, ast::Node* target);
  bool isReachableFlowNode(ast::FlowNode* flow);
  bool isReachableFlowNodeWorker(FlowState* f, ast::FlowNode* flow, bool noCacheCheck);
  bool isFalseExpression(ast::Node* expr);

  // grammarchecks.cpp
  bool grammarErrorOnFirstToken(ast::Node* node, const diagnostics::Message& message,
                                std::vector<std::string> args = {});
  bool grammarErrorAtPos(ast::Node* nodeForSourceFile, int32_t start, int32_t length,
                         const diagnostics::Message& message, std::vector<std::string> args = {});
  bool grammarErrorOnNode(ast::Node* node, const diagnostics::Message& message, std::vector<std::string> args = {});
  bool grammarErrorOnNodeSkippedOnNoEmit(ast::Node* node, const diagnostics::Message& message,
                                         std::vector<std::string> args = {});
  bool checkGrammarRegularExpressionLiteral(ast::RegularExpressionLiteral* node);
  bool checkGrammarModifiers(ast::Node* node);
  bool reportObviousModifierErrors(ast::Node* node);
  ast::Node* findFirstModifierExcept(ast::Node* node, ast::Kind allowedModifier);
  ast::Node* findFirstIllegalModifier(ast::Node* node);
  bool reportObviousDecoratorErrors(ast::Node* node);
  ast::Node* findFirstIllegalDecorator(ast::Node* node);
  bool checkGrammarAsyncModifier(ast::Node* node, ast::Node* asyncModifier);
  bool checkGrammarForDisallowedTrailingComma(ast::NodeList* list, const diagnostics::Message& diag);
  bool checkGrammarForAtLeastOneTypeArgument(ast::Node* node, ast::NodeList* typeArguments);
  bool checkGrammarTypeArguments(ast::Node* node, ast::NodeList* typeArguments);
  bool checkGrammarTopLevelElementForRequiredDeclareModifier(ast::Node* node);
  bool checkGrammarTopLevelElementsForRequiredDeclareModifier(ast::SourceFile* file);
  bool checkGrammarSourceFile(ast::SourceFile* node);
  bool checkGrammarVariableDeclaration(ast::VariableDeclaration* node);
  bool checkGrammarForEsModuleMarkerInBindingName(ast::Node* name);
  bool checkGrammarNameInLetOrConstDeclarations(ast::Node* name);
  bool checkGrammarVariableDeclarationList(ast::VariableDeclarationList* declarationList);
  bool checkGrammarForDisallowedBlockScopedVariableStatement(ast::VariableStatement* node);
  bool containerAllowsBlockScopedVariable(ast::Node* parent);
  bool checkAmbientInitializer(ast::Node* node);
  bool checkGrammarStatementInAmbientContext(ast::Node* node);
  void checkGrammarNumericLiteral(ast::NumericLiteral* node);
  bool checkGrammarBigIntLiteral(ast::BigIntLiteral* node);

  // relater.cpp
  bool isTypeIdenticalTo(Type* source, Type* target);
  bool isTypeAssignableTo(Type* source, Type* target);
  bool isTypeSubtypeOf(Type* source, Type* target);
  bool isTypeStrictSubtypeOf(Type* source, Type* target);
  bool isTypeComparableTo(Type* source, Type* target);
  bool areTypesComparable(Type* type1, Type* type2);
  bool isTypeRelatedTo(Type* source, Type* target, Relation* relation);
  bool isSimpleTypeRelatedTo(Type* source, Type* target, Relation* relation);
  bool isSimpleTypeRelatedToWorker(Type* source, Type* target, Relation* relation);
  bool checkTypeAssignableTo(Type* source, Type* target, ast::Node* errorNode, const diagnostics::Message* headMessage);
  bool checkTypeAssignableToEx(Type* source, Type* target, ast::Node* errorNode,
                               const diagnostics::Message* headMessage,
                               std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  bool checkTypeComparableTo(Type* source, Type* target, ast::Node* errorNode, const diagnostics::Message* headMessage);
  bool checkTypeRelatedTo(Type* source, Type* target, Relation* relation, ast::Node* errorNode);
  bool checkTypeRelatedToEx(Type* source, Type* target, Relation* relation, ast::Node* errorNode,
                            const diagnostics::Message* headMessage, std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  void reportDiagnostic(ast::DiagnosticPtr diagnostic, std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  bool checkTypeAssignableToAndOptionallyElaborate(Type* source, Type* target, ast::Node* errorNode, ast::Node* expr,
                                                   const diagnostics::Message* headMessage,
                                                   std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  bool checkTypeRelatedToAndOptionallyElaborate(Type* source, Type* target, Relation* relation, ast::Node* errorNode,
                                                ast::Node* expr, const diagnostics::Message* headMessage,
                                                std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  bool elaborateError(ast::Node* node, Type* source, Type* target, Relation* relation,
                      const diagnostics::Message* headMessage, std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  std::pair<std::string, std::string> getTypeNamesForErrorDisplay(Type* left, Type* right);
  std::string getTypeNameForErrorDisplay(Type* t);
  bool typeCouldHaveTopLevelSingletonTypes(Type* t);
  Relater* getRelater();
  void putRelater(Relater* r);

  // printer.cpp
  std::string typeToString(Type* t, ast::Node* enclosingDeclaration = nullptr);
  std::string typeToStringEx(Type* t, ast::Node* enclosingDeclaration, TypeFormatFlags flags);
  std::string symbolToString(ast::Symbol* symbol);
  std::vector<Type*> formatUnionTypes(std::span<Type* const> types, bool expandingEnum);

  // utilities.cpp (Checker member helpers)
  bool isUncheckedJSSuggestion(ast::Node* node, ast::Symbol* suggestion, bool excludeClasses);
  ast::NodeFlags getCombinedNodeFlagsCached(ast::Node* node);
  ast::ModifierFlags getCombinedModifierFlagsCached(ast::Node* node);
  bool isInAmbientOrTypeNode(ast::Node* node);
  bool isVarConstLike(ast::Node* node);
  bool isConstantVariable(ast::Symbol* symbol);
  bool isReadonlySymbol(ast::Symbol* symbol);
  bool isNullOrUndefined(ast::Node* node);
  bool isMutableLocalVariableDeclaration(ast::Node* node);
  bool isParameterOrMutableLocalVariable(ast::Symbol* symbol);
  ast::Node* getControlFlowContainer(ast::Node* node);
  bool isSideEffectFree(ast::Node* node);
  bool isIndirectCall(ast::Node* node);

  // Unported telemetry (D4)
  ankerl::unordered_dense::set<std::string_view> unportedSet_;
  std::vector<std::string_view> unportedFunctions_;

  uint32_t id_ = 0;
  CheckerHost& program_;
  const core::CompilerOptions& compilerOptions_;
  std::span<ast::SourceFile* const> files_;
  ankerl::unordered_dense::map<const ast::SourceFile*, int32_t> fileIndexMap_;

  core::Arena arena_;
  // Non-trivially-destructible maps referenced by pointer from arena-allocated Types.
  std::deque<InstantiationMap> instantiationMaps_;
  std::deque<ConstituentMap> constituentMaps_;
  std::deque<FlowState> flowStatePool_;
  FlowState* freeFlowState_ = nullptr;
  std::vector<SharedFlow> sharedFlows_;
  std::deque<std::unique_ptr<Relater, RelaterDeleter>> relaterPool_;
  Relater* freeRelater_ = nullptr;

  uint32_t typeCount_ = 0;
  uint32_t symbolCount_ = 0;
  uint32_t signatureCount_ = 0;
  uint32_t instantiationCount_ = 0;
  int32_t serializationLevel_ = 0;
  uint32_t flowInvocationCount_ = 0;

  core::ScriptTarget languageVersion_ = core::ScriptTarget::ES2025;
  core::ModuleKind moduleKind_ = core::ModuleKind::None;
  core::ModuleResolutionKind moduleResolutionKind_ = core::ModuleResolutionKind::Unknown;
  bool legacyDecorators_ = false;
  bool emitStandardClassFields_ = false;
  bool strictNullChecks_ = false;
  bool strictFunctionTypes_ = false;
  bool strictBindCallApply_ = false;
  bool strictPropertyInitialization_ = false;
  bool strictBuiltinIteratorReturn_ = false;
  bool noImplicitAny_ = false;
  bool noImplicitThis_ = false;
  bool useUnknownInCatchVariables_ = false;
  bool exactOptionalPropertyTypes_ = false;
  bool canCollectSymbolAliasAccessibilityData_ = false;

  ast::SymbolTable* globals_ = nullptr;
  ast::Symbol* undefinedSymbol_ = nullptr;
  ast::Symbol* argumentsSymbol_ = nullptr;
  ast::Symbol* requireSymbol_ = nullptr;
  ast::Symbol* unknownSymbol_ = nullptr;
  ast::Symbol* globalThisSymbol_ = nullptr;
  ast::Symbol* globalNaNSymbol_ = nullptr;
  bool globalNaNSymbolResolved_ = false;

  binder::NameResolver nameResolver_;
  binder::NameResolver nameResolverForSuggestion_;
  std::array<std::pair<std::string_view, ast::Symbol*>, 6> primitiveTypeAliasSuggestions_{};

  ast::DiagnosticsCollection diagnostics_;
  ast::DiagnosticsCollection suggestionDiagnostics_;

  // Link stores (D3)
  SymbolLinkStore<ast::Symbol*> mergedSymbols_;
  SymbolLinkStore<SymbolReferenceLinks> symbolReferenceLinks_;
  core::LinkStore<ast::Node*, NodeLinks> nodeLinks_;
  NodeLinkStore<SignatureLinks> signatureLinks_;
  NodeLinkStore<SymbolNodeLinks> symbolNodeLinks_;
  NodeLinkStore<TypeNodeLinks> typeNodeLinks_;
  SymbolLinkStore<ValueSymbolLinks> valueSymbolLinks_;
  SymbolLinkStore<AliasSymbolLinks> aliasSymbolLinks_;
  core::LinkStore<ast::Symbol*, LateBoundLinks> lateBoundLinks_;
  core::LinkStore<ast::Symbol*, TypeAliasLinks> typeAliasLinks_;
  core::LinkStore<ast::Symbol*, DeclaredTypeLinks> declaredTypeLinks_;
  core::LinkStore<ast::SourceFile*, SourceFileLinks> sourceFileLinks_;

  // Relations
  Relation identityRelation_;
  Relation subtypeRelation_;
  Relation strictSubtypeRelation_;
  Relation assignableRelation_;
  Relation comparableRelation_;
  RelationComparisonResult reliabilityFlags_ = RelationComparisonResult::None;

  // Resolution cycle detection
  std::vector<TypeResolution> typeResolutions_;
  size_t resolutionStart_ = 0;

  // Intern & cache tables
  ankerl::unordered_dense::map<std::string_view, Type*> stringLiteralTypes_;
  ankerl::unordered_dense::map<jsnum::Number, Type*, NumberHash> numberLiteralTypes_;
  Type* nanType_ = nullptr;
  ankerl::unordered_dense::map<BigIntValue, Type*, BigIntKeyHash> bigintLiteralTypes_;
  ankerl::unordered_dense::map<CacheHashKey, Type*, CacheHashKeyHash> templateLiteralTypes_;
  ankerl::unordered_dense::map<CacheHashKey, Type*, CacheHashKeyHash> unionTypes_;
  ankerl::unordered_dense::map<UnionOfUnionKey, Type*, UnionOfUnionKeyHash> unionOfUnionTypes_;
  ankerl::unordered_dense::map<CacheHashKey, Type*, CacheHashKeyHash> intersectionTypes_;
  ankerl::unordered_dense::map<CachedTypeKey, Type*, CachedTypeKeyHash> cachedTypes_;
  ankerl::unordered_dense::map<std::string, ast::Symbol*> unresolvedSymbols_;
  ankerl::unordered_dense::map<ast::Node*, Type*> flowTypeCache_;
  ankerl::unordered_dense::map<ast::FlowNode*, bool> flowNodeReachable_;
  ast::FlowNode* lastFlowNode_ = nullptr;
  bool lastFlowNodeReachable_ = false;
  ankerl::unordered_dense::set<ast::Symbol*> mergedExportsChecked_;
  std::unique_ptr<scanner::Scanner> regExpScanner_;

  // Built-in types
  Type* anyType_ = nullptr;
  Type* autoType_ = nullptr;
  Type* wildcardType_ = nullptr;
  Type* blockedStringType_ = nullptr;
  Type* errorType_ = nullptr;
  Type* unresolvedType_ = nullptr;
  Type* nonInferrableAnyType_ = nullptr;
  Type* intrinsicMarkerType_ = nullptr;
  Type* unknownType_ = nullptr;
  Type* undefinedType_ = nullptr;
  Type* undefinedWideningType_ = nullptr;
  Type* missingType_ = nullptr;
  Type* undefinedOrMissingType_ = nullptr;
  Type* optionalType_ = nullptr;
  Type* nullType_ = nullptr;
  Type* nullWideningType_ = nullptr;
  Type* stringType_ = nullptr;
  Type* numberType_ = nullptr;
  Type* bigintType_ = nullptr;
  Type* regularFalseType_ = nullptr;
  Type* falseType_ = nullptr;
  Type* regularTrueType_ = nullptr;
  Type* trueType_ = nullptr;
  Type* booleanType_ = nullptr;
  Type* esSymbolType_ = nullptr;
  Type* voidType_ = nullptr;
  Type* neverType_ = nullptr;
  Type* silentNeverType_ = nullptr;
  Type* implicitNeverType_ = nullptr;
  Type* unreachableNeverType_ = nullptr;
  Type* nonPrimitiveType_ = nullptr;
  Type* stringOrNumberType_ = nullptr;
  Type* stringNumberSymbolType_ = nullptr;
  Type* numberOrBigIntType_ = nullptr;
  Type* numericStringType_ = nullptr;
  Type* templateConstraintType_ = nullptr;
  Type* uniqueLiteralType_ = nullptr;
  Type* emptyObjectType_ = nullptr;
  Type* emptyJsxObjectType_ = nullptr;
  Type* emptyFreshJsxObjectType_ = nullptr;
  Type* emptyTypeLiteralType_ = nullptr;
  Type* unknownEmptyObjectType_ = nullptr;
  Type* unknownUnionType_ = nullptr;
  Type* emptyGenericType_ = nullptr;
  Type* anyFunctionType_ = nullptr;
  Type* noConstraintType_ = nullptr;
  Type* circularConstraintType_ = nullptr;
  Type* resolvingDefaultType_ = nullptr;
  Type* markerSuperType_ = nullptr;
  Type* markerSubType_ = nullptr;
  Type* markerOtherType_ = nullptr;
  Type* markerSuperTypeForCheck_ = nullptr;
  Type* markerSubTypeForCheck_ = nullptr;
  TypePredicate* noTypePredicate_ = nullptr;
  Signature* anySignature_ = nullptr;
  Signature* unknownSignature_ = nullptr;
  Signature* resolvingSignature_ = nullptr;
  Signature* silentNeverSignature_ = nullptr;
  IndexInfo* enumNumberIndexInfo_ = nullptr;
  IndexInfo* anyBaseTypeIndexInfo_ = nullptr;
  Type* emptyStringType_ = nullptr;
  Type* zeroType_ = nullptr;
  Type* zeroBigIntType_ = nullptr;
  Type* typeofType_ = nullptr;

  // Global types initialized by initializeChecker
  std::vector<ast::PatternAmbientModule> patternAmbientModules_;
  Type* globalObjectType_ = nullptr;
  Type* globalFunctionType_ = nullptr;
  Type* globalCallableFunctionType_ = nullptr;
  Type* globalNewableFunctionType_ = nullptr;
  Type* globalArrayType_ = nullptr;
  Type* globalReadonlyArrayType_ = nullptr;
  Type* globalStringType_ = nullptr;
  Type* globalNumberType_ = nullptr;
  Type* globalBooleanType_ = nullptr;
  Type* globalRegExpType_ = nullptr;
  Type* globalThisType_ = nullptr;
  Type* anyArrayType_ = nullptr;
  Type* autoArrayType_ = nullptr;
  Type* anyReadonlyArrayType_ = nullptr;

  // Active walk state
  ast::Node* currentNode_ = nullptr;
  bool withinUnreachableCode_ = false;
  bool flowAnalysisDisabled_ = false;
  ast::Node* lastGetCombinedNodeFlagsNode_ = nullptr;
  ast::NodeFlags lastGetCombinedNodeFlagsResult_ = ast::NodeFlags::None;
  ast::Node* lastGetCombinedModifierFlagsNode_ = nullptr;
  ast::ModifierFlags lastGetCombinedModifierFlagsResult_ = ast::ModifierFlags::None;
  ankerl::unordered_dense::set<ast::Node*> reportedUnreachableNodes_;
  std::vector<std::function<void()>> deferredDiagnosticCallbacks_;
};

}  // namespace tspp::checker

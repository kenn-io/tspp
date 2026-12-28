#pragma once

// Port of tsc/internal/checker (checker.go and companions).
//
// In M3, each Program owns one Checker (single-threaded, matching tsc --singleThreaded). Lazy cached fields on
// Type structs stay inline behind accessor methods here (D2) so M4 can redirect them to shared tables without
// changing call sites. Functions that are not yet ported call recordNotPorted("fn") so the conformance runner
// fails only the affected test and ranks the highest-impact unported functions across the corpus (D4).

#include <ankerl/unordered_dense.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "ast/ast.hpp"
#include "binder/nameresolver.hpp"
#include "checker/census.hpp"
#include "checker/checker_store.hpp"
#include "checker/links.hpp"
#include "checker/mapper.hpp"
#include "checker/prelude.hpp"
#include "checker/types.hpp"
#include "core/arena.hpp"
#include "core/compileroptions.hpp"
#include "core/intern_map.hpp"
#include "core/linkstore.hpp"
#include "core/options.gen.hpp"
#include "core/tristate.hpp"
#include "diagnostics/diagnostics.hpp"
#include "evaluator/evaluator.hpp"
#include "jsnum/jsnum.hpp"
#include "jsnum/pseudobigint.hpp"
#include "jsnum/string.hpp"
#include "module/module.hpp"
#include "nodebuilder/types.hpp"
#include "printer/emitresolver.hpp"
#include "pseudochecker/checker.hpp"
#include "scanner/scanner.hpp"
#include "store/dense_pages.hpp"
#include "store/query_frame.hpp"
#include "store/task.hpp"
#include "tsoptions/tsoptions.hpp"

namespace tspp::printer {
class EmitContext;
}

namespace tspp::modulespecifiers {
class ModuleSpecifierGenerationHost;
}

namespace tspp::checker {

using core::InternMap;
using core::MemoMap;

class NodeBuilder;
struct VerbosityContext;

// Port of checker.Program interface in checker.go.
class CheckerHost {
 public:
  virtual ~CheckerHost() = default;
  virtual modulespecifiers::ModuleSpecifierGenerationHost& moduleSpecifierGenerationHost() = 0;
  virtual const core::CompilerOptions& options() const = 0;
  virtual std::span<ast::SourceFile* const> sourceFiles() const = 0;
  virtual void bindSourceFiles() = 0;
  virtual const ast::SourceFileMetaData& getSourceFileMetaData(const tspath::PathKey& path) const = 0;
  virtual core::ModuleKind getEmitModuleFormatOfFile(const ast::SourceFile* file) const = 0;
  virtual bool isSourceFileDefaultLibrary(const tspath::PathKey& path) const = 0;
  virtual bool isSourceFileFromExternalLibrary(const ast::SourceFile* file) const = 0;
  virtual module::ResolvedModulePtr getResolvedModule(ast::SourceFile* file, std::string_view moduleReference,
                                                      core::ModuleKind mode) const = 0;
  virtual ast::SourceFile* getSourceFileForResolvedModule(const module::ResolvedModule& resolved) const = 0;
  virtual core::ModuleKind getModeForUsageLocation(ast::SourceFile* file, ast::Node* location) const = 0;
  virtual core::ModuleKind getDefaultResolutionModeForFile(ast::SourceFile* file) const = 0;
  virtual core::ModuleKind getEmitSyntaxForUsageLocation(ast::SourceFile* file, ast::Node* location) const = 0;
  virtual core::ModuleKind getImpliedNodeFormatForEmit(const ast::SourceFile* file) const = 0;
  virtual bool fileExists(const tspath::RootedFilePath& fileName) const = 0;
  virtual tspath::CaseSensitivity caseSensitivity() const = 0;
  virtual tsoptions::SourceOutputAndProjectReference* getProjectReferenceFromSource(
      const tspath::PathKey& path) const = 0;
  virtual tsoptions::SourceOutputAndProjectReference* getProjectReferenceFromOutputDts(
      const tspath::PathKey& path) const = 0;
  virtual tsoptions::ParsedCommandLine* getRedirectForResolution(const ast::SourceFile* file) const = 0;
  virtual const ankerl::unordered_dense::map<std::string, bool>& getPackagesMap() = 0;
  virtual tspath::RootedDirectoryPath commonSourceDirectory() = 0;
  virtual bool sourceFileMayBeEmitted(const ast::SourceFile* file, bool forceDtsEmit) const = 0;
  // Go GetJSXRuntimeImportSpecifier: the module reference (empty when none) and its specifier node.
  virtual std::pair<std::string_view, ast::Node*> getJSXRuntimeImportSpecifier(const tspath::PathKey& path) const = 0;
  virtual ast::Node* getImportHelpersImportSpecifier(const tspath::PathKey& path) const = 0;
  virtual const DenseLayout& denseLayout() = 0;
  virtual const CheckerPrelude* checkerPrelude() { return nullptr; }
  virtual CheckerStore* checkerStore() { return nullptr; }
  virtual bool onlyImportedByLaterFiles(const ast::SourceFile* file) const = 0;
  // Store mode: whether tasks write the prelude's lazy fields in place. Under --store-recheck a discarded checker
  // must stay isolated, so the prelude keeps per-checker overlays there.
  virtual bool storeSharesPrelude() { return checkerStore() != nullptr; }
#ifdef TSPP_CENSUS
  uint64_t censusProgramId() const { return censusProgramId_; }

 private:
  uint64_t censusProgramId_ = census::nextProgramId();
#endif
};

struct EnumMemberLinks {
  evaluator::Result value;
};

struct EnumRelationKey {
  ast::Symbol* source = nullptr;
  ast::Symbol* target = nullptr;

  friend bool operator==(EnumRelationKey, EnumRelationKey) = default;
};

struct EnumRelationKeyHash {
  using is_avalanching = void;
  uint64_t operator()(EnumRelationKey k) const noexcept {
    uint64_t h = ankerl::unordered_dense::hash<ast::Symbol*>{}(k.source);
    return h ^ (ankerl::unordered_dense::hash<ast::Symbol*>{}(k.target) * 0x9e3779b97f4a7c15ULL);
  }
};

struct EnumLiteralKey {
  ast::Symbol* enumSymbol = nullptr;
  // Tag: 0 = string, 1 = number (canonicalized so -0.0 == +0.0, NaN handled separately).
  uint8_t tag = 0;
  std::string_view stringValue;
  double numberValue = 0.0;

  friend bool operator==(const EnumLiteralKey& a, const EnumLiteralKey& b) {
    return a.enumSymbol == b.enumSymbol && a.tag == b.tag &&
           (a.tag == 0 ? a.stringValue == b.stringValue : a.numberValue == b.numberValue);
  }
};

struct EnumLiteralKeyHash {
  using is_avalanching = void;
  uint64_t operator()(const EnumLiteralKey& k) const noexcept {
    uint64_t h = ankerl::unordered_dense::hash<ast::Symbol*>{}(k.enumSymbol);
    if (k.tag == 0) {
      h ^= ankerl::unordered_dense::hash<std::string_view>{}(k.stringValue) * 0x9e3779b97f4a7c15ULL;
    } else {
      double v = k.numberValue == 0.0 ? 0.0 : k.numberValue;
      uint64_t bits = 0;
      std::memcpy(&bits, &v, sizeof(bits));
      h ^= ankerl::unordered_dense::hash<uint64_t>{}(bits) * 0xbf58476d1ce4e5b9ULL;
    }
    return h ^ k.tag;
  }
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
    return ankerl::unordered_dense::hash<uint64_t>{}(h);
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
  // Not in tsgo; see Checker::skipUnrelatedFlowNodes. The names an assigned declaration must have to match
  // the reference or a root of its access chain, computed on first use.
  std::vector<std::string_view> matchableNames;
  bool matchableNamesComputed = false;
  FlowState* next = nullptr;
};

// Not in tsgo; see Checker::skipUnrelatedFlowNodes. A stretch of a flow graph in which each node is the antecedent of
// the next and is either the assignment of a declaration with a plain name or a call.
struct FlowRun {
  std::vector<ast::FlowNode*> nodes;  // oldest first
  ankerl::unordered_dense::map<std::string_view, std::vector<uint32_t>> positionsByName;
  std::vector<uint32_t> callPositions;
  // Indexed like callPositions: the index itself while the call may still have an effect, otherwise an earlier
  // index from which to keep looking (-1 for none). A call only ever goes from the first state to the second.
  std::vector<int32_t> earlierCall;
};

struct FlowLoopKey {
  ast::FlowNode* flowNode = nullptr;
  CacheHashKey refKey;

  friend bool operator==(const FlowLoopKey&, const FlowLoopKey&) = default;
};

struct FlowLoopKeyHash {
  using is_avalanching = void;
  uint64_t operator()(const FlowLoopKey& k) const noexcept {
    return ankerl::unordered_dense::hash<uint64_t>{}(reinterpret_cast<uintptr_t>(k.flowNode) ^ k.refKey.lo ^
                                                     (k.refKey.hi * 0x9e3779b97f4a7c15ULL));
  }
};

struct FlowLoopInfo {
  FlowLoopKey key;
  std::vector<Type*> types;
};

struct FeatureMapEntry {
  std::string_view lib;
  std::span<const std::string_view> props;
};

enum class SignatureKeyKind : uint8_t {
  Erased = 0,
  Canonical,
  Base,
  Inner,
  Outer,
};

struct CachedSignatureKey {
  Signature* sig = nullptr;
  SignatureKeyKind key = SignatureKeyKind::Erased;

  friend bool operator==(CachedSignatureKey, CachedSignatureKey) = default;
};

// Go CachedSignatureKey with a type list key: a signature instantiated with given type arguments.
struct SignatureInstantiationKey {
  Signature* sig = nullptr;
  CacheHashKey key;

  friend bool operator==(const SignatureInstantiationKey&, const SignatureInstantiationKey&) = default;
};

struct SignatureInstantiationKeyHash {
  using is_avalanching = void;
  uint64_t operator()(const SignatureInstantiationKey& k) const noexcept {
    return CacheHashKeyHash{}(k.key) ^ ankerl::unordered_dense::hash<uint64_t>{}(reinterpret_cast<uintptr_t>(k.sig));
  }
};

struct CachedSignatureKeyHash {
  using is_avalanching = void;
  uint64_t operator()(CachedSignatureKey k) const noexcept {
    uint64_t p = reinterpret_cast<uintptr_t>(k.sig);
    return ankerl::unordered_dense::hash<uint64_t>{}(p ^ (uint64_t{static_cast<uint8_t>(k.key)} << 56));
  }
};

struct ResolvingObjectType {
  Type* t = nullptr;
  TypeMapper* mapper = nullptr;
  std::span<Type* const> baseTypes;
  ast::SymbolTable* resolvedMembers = nullptr;
};

// The depth of nested typeToString calls at which printing stops and reported diagnostics are discarded.
inline constexpr int32_t maxSerializationLevel = 2;

struct InferenceContextInfo {
  ast::Node* node = nullptr;
  InferenceContext* context = nullptr;
};

// symbolaccessibility.go
// Identifies a symbol table by its owning AST node or symbol and table kind without mutating node/symbol ids.
struct SymbolTableID {
  const void* owner = nullptr;
  uint8_t kind = 0;

  friend bool operator==(SymbolTableID, SymbolTableID) = default;
};

struct SymbolTableIDHash {
  using is_avalanching = void;
  uint64_t operator()(SymbolTableID id) const noexcept {
    uint64_t h = ankerl::unordered_dense::hash<const void*>{}(id.owner);
    return ankerl::unordered_dense::hash<uint64_t>{}(h ^ (uint64_t{id.kind} * 0x9e3779b97f4a7c15ULL));
  }
};

using VisitedSymbolTablesMap =
    ankerl::unordered_dense::map<ast::Symbol*, ankerl::unordered_dense::set<SymbolTableID, SymbolTableIDHash>>;

struct AccessibleSymbolChainContext {
  ast::Symbol* symbol = nullptr;
  ast::Node* enclosingDeclaration = nullptr;
  ast::SymbolFlags meaning = ast::SymbolFlags::None;
  bool useOnlyExternalAliasing = false;
  VisitedSymbolTablesMap* visitedSymbolTablesMap = nullptr;
};

struct AccessibleChainCacheKey {
  bool useOnlyExternalAliasing = false;
  ast::Node* location = nullptr;
  ast::SymbolFlags meaning = ast::SymbolFlags::None;
  bool operator==(const AccessibleChainCacheKey&) const = default;
};

struct AccessibleChainCacheKeyHash {
  uint64_t operator()(const AccessibleChainCacheKey& k) const noexcept {
    uint64_t h = ankerl::unordered_dense::hash<ast::Node*>{}(k.location);
    h ^= (static_cast<uint64_t>(k.meaning) << 1) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h ^ static_cast<uint64_t>(k.useOnlyExternalAliasing);
  }
};

// Go DeclarationLinks (emitResolverLinks.declarationLinks)
struct DeclarationLinks {
  core::Tristate isVisible = core::Tristate::Unknown;  // if declaration is visible
};

struct DeclarationFileLinks {
  bool aliasesMarked = false;  // if file has had alias visibility marked
};

struct ContainingSymbolLinks {
  // Tasks on several threads look up and fill these caches; they are used under mu.
  core::CopyableMutex mu;
  // Symbols of nodes which which logically contain this one, cached by file the request is made within
  ankerl::unordered_dense::map<ast::SourceFile*, std::vector<ast::Symbol*>> extendedContainersByFile;
  // Containers (other than the parent) which this symbol is aliased in
  std::optional<std::vector<ast::Symbol*>> extendedContainers;
  ankerl::unordered_dense::map<AccessibleChainCacheKey, std::vector<ast::Symbol*>, AccessibleChainCacheKeyHash>
      accessibleChainCache;
};

struct ExternalModuleContainerIndex {
  bool complete = false;
  ankerl::unordered_dense::map<ast::Symbol*, std::vector<ast::Symbol*>> containersByTarget;
  ankerl::unordered_dense::map<ast::Symbol*, int32_t> moduleOrder;
};

using SymbolTableInScopeCallback =
    std::function<bool(const ast::SymbolTable* symbolTable, SymbolTableID tableId, bool ignoreQualification,
                       bool isLocalNameLookup, ast::Node* scopeNode)>;

enum class ThisAssignmentDeclarationKind : int32_t {
  None,         // not (all) this.property assignments
  Typed,        // typed; use the type annotation
  Constructor,  // at least one in the constructor; use control flow
  Method,       // methods only; look in base first, and if not found, union all declaration types plus undefined
};

struct ContextualInfo {
  ast::Node* node = nullptr;
  Type* t = nullptr;
  bool isCache = false;
};

struct CallState {
  ast::Node* node = nullptr;
  std::span<ast::Node* const> typeArguments;
  std::vector<ast::Node*> args;
  std::vector<Signature*> candidates;
  CheckMode argCheckMode = CheckMode::Normal;
  bool isSingleNonGenericCandidate = false;
  bool signatureHelpTrailingComma = false;
  bool recursiveResolution = false;
  std::vector<Signature*> candidatesForArgumentError;
  Signature* candidateForArgumentArityError = nullptr;
  Signature* candidateForTypeArgumentError = nullptr;
};

struct WideningContext {
  WideningContext* parent = nullptr;
  std::string_view propertyName;
  std::vector<Type*> siblings;
  bool siblingsResolved = false;
  std::vector<ast::Symbol*> resolvedProperties;
  bool propertiesResolved = false;
  ankerl::unordered_dense::map<std::string_view, std::unique_ptr<WideningContext>> childContexts;
  ankerl::unordered_dense::map<Type*, Type*> widenedTypes;
};

struct NonExistentPropertyKey {
  ast::Node* propNode = nullptr;
  Type* containingType = nullptr;
  bool isUncheckedJS = false;

  friend bool operator==(NonExistentPropertyKey, NonExistentPropertyKey) = default;
};

struct NonExistentPropertyKeyHash {
  using is_avalanching = void;
  uint64_t operator()(NonExistentPropertyKey k) const noexcept {
    uint64_t h = ankerl::unordered_dense::hash<uintptr_t>{}(reinterpret_cast<uintptr_t>(k.propNode));
    h ^= ankerl::unordered_dense::hash<uintptr_t>{}(reinterpret_cast<uintptr_t>(k.containingType)) *
         0x9e3779b97f4a7c15ULL;
    return k.isUncheckedJS ? ~h : h;
  }
};

using ErrorReporter = std::function<void(const diagnostics::Message*, std::vector<std::string>)>;
using TypeComparer = std::function<Ternary(Type*, Type*, bool)>;
using SimpleTypeComparer = std::function<Ternary(Type*, Type*)>;

struct InferenceState;
class Relater;
struct RelaterDeleter {
  void operator()(Relater* r) const;
};

// utilities.go
ast::DiagnosticPtr newDiagnosticForNode(ast::Node* node, const diagnostics::Message& message,
                                        std::vector<std::string> args = {});
ast::DiagnosticPtr newDiagnosticChainForNode(ast::DiagnosticPtr next, ast::Node* node,
                                             const diagnostics::Message& message, std::vector<std::string> args = {});
void clearCachedInferences(std::span<InferenceInfo* const> inferences);
void resetInferenceInfo(InferenceInfo* info);
bool hasInferenceCandidates(const InferenceInfo* info);
bool hasInferenceCandidatesOrDefault(const InferenceInfo* info);
bool hasTypeParameterDefaultDeclaration(Type* tp);
bool hasOverlappingInferences(std::span<InferenceInfo* const> a, std::span<InferenceInfo* const> b);
void mergeInferences(std::span<InferenceInfo*> target, std::span<InferenceInfo* const> source);
bool isLocalTypeAlias(ast::Symbol* symbol);
bool isTypeAlias(const ast::Node* node);
bool isUnaryTupleTypeNode(ast::Node* node);
bool expressionResultIsUnused(ast::Node* node);
bool forEachYieldExpression(ast::Node* body, core::FunctionRef<bool(ast::Node*)> visitor);
bool hasTypeParameterByName(std::span<Type* const> typeParameters, std::string_view name);
std::string getUniqueTypeParameterName(std::span<Type* const> typeParameters, std::string_view baseName);
CacheHashKey getConditionalTypeKey(std::span<Type* const> typeArguments, TypeAlias* alias, bool forConstraint);
bool isReservedMemberName(std::string_view name);
ast::Node* getContainingClassExcludingClassDecorators(ast::Node* node);
enum class UnusedKind : int32_t {
  Local,
  Parameter,
};
bool isIdentifierThatStartsWithUnderscore(ast::Node* node);
ast::Node* importClauseFromImported(ast::Node* node);
core::TextRange rangeOfTypeParameters(ast::SourceFile* sourceFile, ast::NodeList* typeParameters);
bool allDeclarationsInSameSourceFile(ast::Symbol* symbol);
bool isSpreadArgument(const ast::Node* arg);
bool isValidNumberString(std::string_view s, bool roundTripOnly);
bool isValidBigIntString(std::string_view s, bool roundTripOnly);
bool isThisTypeParameter(const Type* t);
Type* getNonDistributedTypeParameter(Type* t);
enum class MappedTypeModifiers : uint32_t {
  None = 0,
  IncludeReadonly = 1U << 0,
  ExcludeReadonly = 1U << 1,
  IncludeOptional = 1U << 2,
  ExcludeOptional = 1U << 3,
};
TSPP_BITMASK(MappedTypeModifiers)

enum class MappedTypeNameTypeKind : uint8_t {
  None = 0,
  Filtering,
  Remapping,
};

Type* getMappedType(Checker& c, Type* t, TypeMapper* mapper);
MappedTypeModifiers getMappedTypeModifiers(Type* t);
int32_t getMappedTypeOptionality(Type* t);
bool isPartialMappedType(Type* t);
bool getModifiedReadonlyState(bool state, MappedTypeModifiers modifiers);
TypeMapper* prependTypeMapping(core::Arena& arena, Type* source, Type* target, TypeMapper* mapper);
TypeMapper* appendTypeMapping(core::Arena& arena, TypeMapper* mapper, Type* source, Type* target);
CacheHashKey getActiveMapperCacheKey(Type* t, TypeAlias* alias);
CacheHashKey getTypeInstantiationKey(std::span<Type* const> typeArguments, TypeAlias* alias, bool singleSignature);
bool isSimpleIdentifierTypeReference(ast::Node* node);
ast::Node* getLastIdentifierOfEntityName(ast::Node* name);
ast::Node* getIdentifierFromEntityNameExpression(ast::Node* node);
bool isHeritageTypeReference(ast::Node* node);
ast::SymbolFlags getMeaningOfEntityNameReference(ast::Node* entityName);
bool isModuleWrapperSymbol(ast::Symbol* symbol);
bool isPrototypeProperty(ast::Symbol* symbol);
bool isExclamationToken(ast::Node* node);
ast::Node* walkUpOuterExpressions(ast::Node* node);
ast::Node* getSetAccessorValueParameter(ast::Node* accessor);
ast::Node* getEffectiveSetAccessorTypeAnnotationNode(ast::Node* node);
std::string quotedAndCommaSeparated(std::span<const std::string> items);
ast::Node* getBaseTypeNodeOfClass(Type* t);
bool isInheritedMember(const ast::SymbolTable* symbols, ast::Symbol* base);
bool isFreshLiteralType(Type* t);
bool isLiteralType(Type* t);
bool isUnitType(const Type* t);
int32_t countTypes(Type* t);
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
bool shouldMarkIdentifierAliasReferenced(ast::Node* node);
bool isOptionalDeclaration(ast::Node* declaration);
bool isDeclarationReadonly(ast::Node* declaration);
bool isEmptyArrayLiteral(ast::Node* node);
std::string entityNameToString(ast::Node* node);
std::string tryGetPropertyAccessOrIdentifierToString(ast::Node* expr);
ast::Node* getTypeReferenceName(ast::Node* node);
std::string_view visibilityToString(ast::ModifierFlags flags);
std::string_view getSuggestedLibForFeature(std::string_view name);
ast::FlowNode* getFlowNodeOfNode(ast::Node* node);
ast::ModifierFlags getDeclarationModifierFlagsFromSymbol(ast::Symbol* s);
ast::ModifierFlags getDeclarationModifierFlagsFromSymbolEx(ast::Symbol* s, bool isWrite);
bool isThisProperty(ast::Node* node);
ast::Node* getThisParameterFromNodeContext(ast::Node* node);
bool isClassInstanceProperty(ast::Node* node);
bool isThisInitializedObjectBindingExpression(ast::Node* node);
bool isThisInitializedDeclaration(ast::Node* node);
bool hasOnlyExpressionInitializer(ast::Node* node);
bool isCoercibleUnderDoubleEquals(Type* source, Type* target);
bool indexTypeLessThan(Type* indexType, int32_t limit);
bool isEvolvingArrayTypeList(std::span<Type* const> types);
bool isNeitherUnitTypeNorNever(Type* t);
bool isObjectOrInstantiableNonPrimitive(Type* t);
bool hasDotDotDotToken(ast::Node* node);
bool isSpreadIntoCallOrNew(ast::Node* node);
bool tupleTypesDefinitelyUnrelated(Type* source, Type* target);
int32_t getConstituentCount(Type* t);
bool isConflictingPrivateProperty(ast::Symbol* prop);
int32_t getConstituentCountOfTypes(std::span<Type* const> types);
bool isRestParameter(ast::Node* param);
bool hasRestParameter(ast::Node* signature);
bool isPrivateWithinAmbient(ast::Node* node);
bool isTypeAssertion(ast::Node* node);
ast::Node* getContainingFunctionOrClassStaticBlock(ast::Node* node);
bool isTypeUsableAsPropertyName(const Type* t);
std::string getPropertyNameFromType(Type* t);
bool isLateBoundName(std::string_view name);
bool hasNonGlobalAugmentationExternalModuleSymbol(ast::Node* declaration);
bool containsNonMissingUndefinedType(Checker* c, Type* t);
ast::SymbolFlags getQualifiedLeftMeaning(ast::SymbolFlags rightMeaning);
void setValueSymbolNameType(core::Arena& arena, ValueSymbolLinks* links, Type* t);
bool isNonNullAccess(ast::Node* node);
bool isDeleteTarget(ast::Node* node);
ast::Node* getIndexNodeForAccessExpression(ast::Node* accessNode);
ast::Node* getBindingElementPropertyName(ast::Node* node);
bool isCallChain(const ast::Node* node);
bool isSuperCall(ast::Node* n);
ast::Node* getEnclosingContainer(ast::Node* node);
bool isConstEnumObjectType(const Type* t);
bool isVariableDeclarationInVariableStatement(ast::Node* node);
bool hasReadonlyModifier(ast::Node* node);
bool isStaticPrivateIdentifierProperty(const ast::Symbol* s);
std::string getNameFromIndexInfo(const IndexInfo* info);
Type* getTargetType(Type* t);
bool isExcessPropertyCheckTarget(const Type* t);
bool isHyphenatedJsxName(std::string_view name);
bool isNotOverload(ast::Node* node);
bool mayReturnNever(const ast::Node* fn);
IndexInfo* findIndexInfo(std::span<IndexInfo* const> indexInfos, Type* keyType);
bool isInRightSideOfImportOrExportAssignment(ast::Node* node);
ast::Node* isImportTypeQualifierPart(ast::Node* node);
bool isInvalidComputedPropertyName(ast::Node* node);
bool isInNameOfExpressionWithTypeArgumentsOrHeritageTypeReference(ast::Node* node);
bool isJsxIntrinsicTagName(ast::Node* tagName);
bool nodeStartsNewLexicalEnvironment(ast::Node* node);
ast::Node* getAnyImportSyntax(ast::Node* node);
bool isLateVisibilityPaintedStatement(ast::Node* node);
ast::Node* getContainingObjectLiteral(ast::Node* f);
ast::Node* getSuperContainer(ast::Node* node, bool stopOnFunctions);
bool isInstancePropertyWithInitializerOrPrivateIdentifierProperty(ast::Node* n);
bool superCallIsRootLevelInConstructor(ast::Node* superCall, ast::Node* body);
bool nodeImmediatelyReferencesSuperOrThis(ast::Node* node);
ast::Node* getDeclarationContainer(ast::Node* node);
ast::Node* getAliasDeclarationFromName(ast::Node* node);
ast::Node* getContainingQualifiedNameNode(ast::Node* node);
bool isSideEffectImport(ast::Node* node);
ast::Node* getExternalModuleRequireArgument(ast::Node* node);
bool isRightSideOfAccessExpression(ast::Node* node);
bool isTopLevelInExternalModuleAugmentation(ast::Node* node);
bool isSyntacticDefault(ast::Node* node);
bool hasExportAssignmentSymbol(ast::Symbol* moduleSymbol);
ast::Node* getModuleSpecifierFromNode(ast::Node* node);
bool isContainedByNamespace(ast::Node* node);
const diagnostics::Message& getVerbatimModuleSyntaxErrorMessage(ast::Node* node);

// Go exports.go IsDistributedTypeParameter.
inline bool isDistributedTypeParameter(Type* t) {
  return core::hasFlag(t->flags, TypeFlags::TypeParameter) && t->asTypeParameter()->isDistributed;
}

inline bool isTupleType(Type* t) {
  return t != nullptr && core::hasFlag(t->objectFlags, ObjectFlags::Reference) &&
         core::hasFlag(t->target()->objectFlags, ObjectFlags::Tuple);
}

inline bool isObjectOrArrayLiteralType(Type* t) {
  return core::hasFlag(t->objectFlags, ObjectFlags::ObjectLiteral | ObjectFlags::ArrayLiteral);
}

inline bool signatureHasRestParameter(const Signature* s) {
  return s != nullptr && core::hasFlag(s->flags, SignatureFlags::HasRestParameter);
}

inline bool hasType(ast::Node* node) { return node != nullptr && node->type() != nullptr; }

template <typename Fn>
bool someType(Type* t, Fn&& predicate) {
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    for (Type* m : t->types()) {
      if (predicate(m)) {
        return true;
      }
    }
    return false;
  }
  return predicate(t);
}

template <typename Fn>
bool everyType(Type* t, Fn&& predicate) {
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    for (Type* m : t->types()) {
      if (!predicate(m)) {
        return false;
      }
    }
    return true;
  }
  return predicate(t);
}

template <typename Fn>
bool someContainedType(Type* t, Fn&& predicate) {
  if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
    for (Type* m : t->types()) {
      if (predicate(m)) {
        return true;
      }
    }
    return false;
  }
  return predicate(t);
}

// The identity-defining intern tables (M4 step 4b). A checker owns its own; in store mode every task shares the
// store's, so equal types that different tasks make are one object.
struct StringMappingKeyHash {
  using is_avalanching = void;
  uint64_t operator()(const std::pair<ast::Symbol*, Type*>& k) const noexcept {
    return ankerl::unordered_dense::hash<uint64_t>{}(reinterpret_cast<uintptr_t>(k.first) * 31 ^
                                                     reinterpret_cast<uintptr_t>(k.second));
  }
};

struct InternTables {
  InternMap<std::string_view, Type*> stringLiteralTypes_;
  InternMap<jsnum::Number, Type*, NumberHash> numberLiteralTypes_;
  InternMap<BigIntValue, Type*, BigIntKeyHash> bigintLiteralTypes_;
  InternMap<EnumLiteralKey, Type*, EnumLiteralKeyHash> enumLiteralTypes_;
  InternMap<ast::Symbol*, Type*> enumNaNLiteralTypes_;
  InternMap<ast::Symbol*, Type*> moduleImportAttributesTypes_;
  InternMap<std::pair<ast::Symbol*, Type*>, Type*, StringMappingKeyHash> stringMappingTypes_;
  InternMap<CacheHashKey, Type*, CacheHashKeyHash> templateLiteralTypes_;
  InternMap<CacheHashKey, Type*, CacheHashKeyHash> unionTypes_;
  InternMap<CacheHashKey, Type*, CacheHashKeyHash> errorTypes_;
  InternMap<CacheHashKey, Type*, CacheHashKeyHash> tupleTypes_;
  MemoMap<PropertiesTypesKey, Type*, PropertiesTypesKeyHash> propertiesTypes_;
  InternMap<CacheHashKey, Type*, CacheHashKeyHash> indexedAccessTypes_;
  InternMap<SubstitutionTypeKey, Type*, SubstitutionTypeKeyHash> substitutionTypes_;
  MemoMap<ReverseMappedTypeKey, Type*, ReverseMappedTypeKeyHash> reverseMappedCache_;
  MemoMap<ReverseMappedTypeKey, Type*, ReverseMappedTypeKeyHash> reverseHomomorphicMappedCache_;
  InternMap<UnionOfUnionKey, Type*, UnionOfUnionKeyHash> unionOfUnionTypes_;
  InternMap<CacheHashKey, Type*, CacheHashKeyHash> intersectionTypes_;
  MemoMap<CachedTypeKey, Type*, CachedTypeKeyHash> cachedTypes_;
  InternMap<std::string, ast::Symbol*> unresolvedSymbols_;
  InternMap<SignatureInstantiationKey, Signature*, SignatureInstantiationKeyHash> signatureInstantiations_;
  MemoMap<CachedSignatureKey, Signature*, CachedSignatureKeyHash> cachedSignatures_;
  InternMap<ast::Symbol*, ast::Symbol*> undefinedProperties_;
  InternMap<ast::Symbol*, Type*> uniqueESSymbolTypes_;
  InternMap<CacheHashKey, MemberLayout*, CacheHashKeyHash> memberLayoutCache_;
  InternMap<DiscriminatedContextualTypeKey, Type*, DiscriminatedContextualTypeKeyHash> instantiationExpressionTypes_;
  // Facts about a type object that any task reaching the type must see: the binding pattern it was made from, and
  // whether it is a variance marker (a marker maps to itself).
  InternMap<Type*, ast::Node*> patternForType_;
  InternMap<Type*, Type*> markerTypes_;
  // Store mode: the place of an object type among those that spreading unions made for one literal (SpreadOrder).
  InternMap<const Type*, const uint32_t*> spreadOrders_;
  // First read of an instantiated method or callback, in file order and then in expression order.
  InternMap<Type*, std::atomic<uint64_t>*> functionReads_;
  // The next MemberLayout id. Layout ids are part of memberLayoutCache_'s keys, so they come from whoever owns the
  // cache: two tasks sharing it must never give one id to different layouts.
  std::atomic<uint32_t> memberLayoutCount_{0};
  // Spreads every table over locked shards, before any entry exists, for tasks on several threads.
  void setShared() {
    stringLiteralTypes_.setShared();
    numberLiteralTypes_.setShared();
    bigintLiteralTypes_.setShared();
    enumLiteralTypes_.setShared();
    enumNaNLiteralTypes_.setShared();
    moduleImportAttributesTypes_.setShared();
    stringMappingTypes_.setShared();
    templateLiteralTypes_.setShared();
    unionTypes_.setShared();
    errorTypes_.setShared();
    tupleTypes_.setShared();
    propertiesTypes_.setShared();
    indexedAccessTypes_.setShared();
    substitutionTypes_.setShared();
    reverseMappedCache_.setShared();
    reverseHomomorphicMappedCache_.setShared();
    unionOfUnionTypes_.setShared();
    intersectionTypes_.setShared();
    cachedTypes_.setShared();
    unresolvedSymbols_.setShared();
    signatureInstantiations_.setShared();
    cachedSignatures_.setShared();
    undefinedProperties_.setShared();
    uniqueESSymbolTypes_.setShared();
    memberLayoutCache_.setShared();
    instantiationExpressionTypes_.setShared();
    patternForType_.setShared();
    markerTypes_.setShared();
    spreadOrders_.setShared();
    functionReads_.setShared();
  }
};

class Checker;

// TupleNormalizer normalizes the element list of a tuple type (createNormalizedTupleTypeEx).
struct TupleNormalizer {
  Checker* c_ = nullptr;
  std::vector<Type*> types;
  std::vector<TupleElementInfo> infos;
  int32_t lastRequiredIndex = -1;
  int32_t firstRestIndex = -1;
  int32_t lastOptionalOrRestIndex = -1;

  bool normalize(Checker* c, std::span<Type* const> elementTypes, std::span<TupleElementInfo const> elementInfos);
  void add(Type* t, TupleElementInfo info);
};

int32_t getStartElementCount(const TupleType* t, ElementFlags flags);
int32_t getEndElementCount(const TupleType* t, ElementFlags flags);
int32_t getTotalFixedElementCount(const TupleType* t);

inline bool isMutableTupleType(Type* t) { return isTupleType(t) && !t->target()->asTupleType()->readonly; }

inline bool isGenericTupleType(Type* t) {
  return isTupleType(t) && core::hasFlag(t->target()->asTupleType()->combinedFlags, ElementFlags::Variadic);
}

inline bool isSingleElementGenericTupleType(Type* t) {
  return isGenericTupleType(t) && t->target()->asTupleType()->elementInfos.size() == 1;
}

enum class ReferenceHint : uint8_t {
  Unspecified = 0,
  Identifier,
  Property,
  ExportAssignment,
  Jsx,
  ExportImportEquals,
  ExportSpecifier,
  Decorator,
};

class Checker {
 public:
  // A lone store task publishes its results but can keep its links and intern tables private.
  // A discarded task (--store-recheck) never publishes anything.
  enum class StoreRole { Single, Shared, Discard };
  explicit Checker(CheckerHost& program, StoreRole role = StoreRole::Single);
  ~Checker();
  Checker(const Checker&) = delete;
  Checker& operator=(const Checker&) = delete;

  std::vector<ast::DiagnosticPtr> getDiagnostics(ast::SourceFile* sourceFile);
  std::vector<ast::DiagnosticPtr> getSuggestionDiagnostics(ast::SourceFile* sourceFile);
  // The suggestions already reported in sourceFile, without checking it.
  std::vector<ast::DiagnosticPtr> reportedSuggestions(ast::SourceFile* sourceFile) {
    return suggestionDiagnostics_.getDiagnosticsForFile(sourceFile);
  }
  std::vector<ast::DiagnosticPtr> getGlobalDiagnostics();
  // Store mode: the link stores of another task's objects (see CheckerStore::registerTask).
  template <auto Member>
  static auto ownerDenseLinks(const void* context, uint32_t uid)
      -> std::remove_reference_t<decltype(std::declval<Checker&>().*Member)>* {
    Checker* owner = static_cast<const CheckerStore*>(context)->taskForUid(uid);
    return owner != nullptr ? &(owner->*Member) : nullptr;
  }
  template <auto Member, class K>
  static auto ownerKeyedLinks(const void* context, K* const& key)
      -> std::remove_reference_t<decltype(std::declval<Checker&>().*Member)>* {
    const auto* store = static_cast<const CheckerStore*>(context);
    uint64_t raw = key->id.load(std::memory_order_relaxed);
    Checker* owner = ast::isDenseKey(raw) ? store->taskForUid(ast::denseKeyFileUid(raw)) : nullptr;
    if (owner == nullptr) {
      owner = store->programOwner();
    }
    return owner != nullptr ? &(owner->*Member) : nullptr;
  }

  void wireStoreLinkOwners();
  // Only the first parallel pass may stop before a file is complete. On a retry the
  // program discards all its workers, their pending writes and their diagnostics.
  void checkStoreFile(ast::SourceFile* sourceFile);
  // Call only after all tasks have finished.
  static bool storeObservationsAgree(const CheckerStore& store);
  // Store mode: takes in the diagnostics other tasks committed since this checker last looked.
  void syncStoreDiagnostics() { drainCommittedStoreDiagnostics(); }
  // Checks sourceFile on a fresh store::Task and discards it without committing (M4 step 3b verification).
  void checkSourceFileDiscarded(ast::SourceFile* sourceFile, bool checkUnused);

  // The specifier and import attributes to name a module from an enclosing declaration.
  struct ModuleSpecifierResult {
    tspath::ModuleSpecifier specifier;
    Type* importAttributesType = nullptr;
  };
  ModuleSpecifierResult getSpecifierForModuleSymbol(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                                    core::ModuleKind overrideImportMode = core::ModuleKind::None);
  bool hasUnported() const { return !unportedFunctions_.empty(); }
  std::span<const std::string_view> unportedFunctions() const { return unportedFunctions_; }

  uint32_t typeCount() const { return typeCount_; }
  uint32_t symbolCount() const { return symbolCount_; }
  uint32_t totalInstantiationCount() const { return totalInstantiationCount_; }
  uint32_t signatureCount() const { return signatureCount_; }
  size_t linkStoreBytes() const;
  const ast::SymbolTable* globals() const { return globals_; }

  // Called by TypeMapper::map for CompositeTypeMapper.
  Type* instantiateType(Type* t, TypeMapper* mapper);

#ifdef TSPP_CENSUS
  uint64_t censusProgramId() const { return program_.censusProgramId(); }
#endif

  // D2 lazy-field accessors: read/write struct fields directly for checker-owned objects, and redirect frozen
  // prelude types (usesOverlay(t)) and signatures (SignatureFlags::Prelude) to per-checker overlays via out-of-line
  // cold helpers so hot functions avoid I-cache bloat and extra Checker-field loads.
  bool isPreludeType(const Type* t) const { return t->isPrelude(); }
  // Whether this checker reads and writes t's lazy fields in an overlay: the frozen prelude's types, and a type whose
  // members this task resolved privately because waiting for the task resolving them would never end.
  // Inlined into every lazy-field accessor: one byte says whether any overlay is involved, and the rare
  // private-overlay lookup stays out of line.
  [[gnu::always_inline]] bool usesOverlay(const Type* t) const {
    uint8_t bits = t->loadOverlayBits();
    if (bits == 0) [[likely]] {
      return false;
    }
    return (bits & Type::kPreludeOverlay) != 0 || hasPrivateOverlaySlow(t);
  }
  [[gnu::noinline, gnu::cold]] bool hasPrivateOverlaySlow(const Type* t) const;
  bool isPreludeSignature(const Signature* s) const { return core::hasFlag(s->flags, SignatureFlags::Prelude); }
  bool isPreludeSymbol(const ast::Symbol* s) const {
    if (preludeUid_ == 0 || s == nullptr) {
      return false;
    }
    uint64_t raw = s->id.load(std::memory_order_relaxed);
    return ast::isDenseKey(raw) && ast::denseKeyFileUid(raw) == preludeUid_;
  }
  [[gnu::noinline, gnu::cold]] const PreludeTypeOverlay* preludeOverlaySlow(const Type* t) const;
  [[gnu::noinline, gnu::cold]] PreludeTypeOverlay* ensurePreludeOverlay(Type* t);
  [[gnu::noinline, gnu::cold]] const PreludeSignatureOverlay* preludeSigOverlaySlow(const Signature* s) const;
  [[gnu::noinline, gnu::cold]] PreludeSignatureOverlay* ensurePreludeSigOverlay(Signature* s);
  [[gnu::noinline, gnu::cold]] ObjectFlags preludeObjectFlagsSlow(const Type* t) const;
  [[gnu::noinline, gnu::cold]] void addPreludeObjectFlagsSlow(Type* t, ObjectFlags flags);
  [[gnu::noinline, gnu::cold]] void clearPreludeObjectFlagsSlow(Type* t, ObjectFlags flags);
  [[gnu::noinline, gnu::cold]] const StructuredTypeExtra* preludeStructuredExtraSlow(const StructuredType* t) const;
  [[gnu::noinline, gnu::cold]] StructuredTypeExtra* ensurePreludeStructuredExtraSlow(StructuredType* t);
  [[gnu::noinline, gnu::cold]] ast::SymbolTable* preludeStructuredMembersSlow(const StructuredType* t) const;
  [[gnu::noinline, gnu::cold]] std::span<ast::Symbol*> preludeStructuredPropertiesSlow(const StructuredType* t) const;
  [[gnu::noinline, gnu::cold]] std::span<ast::Symbol*> ensureMutablePreludeStructuredPropertiesSlow(StructuredType* t);
  [[gnu::noinline, gnu::cold]] std::span<Type* const> preludeResolvedTypeArgumentsSlow(const TypeReference* t) const;
  [[gnu::noinline, gnu::cold]] LazyState* preludeTypeRefLazySlow(const TypeReference* t) const;
  [[gnu::noinline, gnu::cold]] LazyState* ensureMutablePreludeTypeRefLazySlow(TypeReference* t);
  [[gnu::noinline, gnu::cold]] const InstantiationMap* preludeInstantiationsSlow(const ObjectType* t) const;
  [[gnu::noinline, gnu::cold]] InstantiationMap& ensurePreludeInstantiationsSlow(ObjectType* t);
  [[gnu::noinline, gnu::cold]] ast::SymbolTable* ensurePreludeUnionPropertyCacheSlow(UnionOrIntersectionType* t,
                                                                                     bool withoutAugment);
  [[gnu::noinline, gnu::cold]] InstantiationMap& ensurePreludeConditionalInstantiationsSlow(ConditionalRoot* root);
  [[gnu::noinline, gnu::cold]] SignatureFlags preludeSignatureFlagsSlow(const Signature* s) const;
  [[gnu::noinline, gnu::cold]] Type* preludeSignatureResolvedReturnTypeSlow(const Signature* s) const;
  [[gnu::noinline, gnu::cold]] int32_t preludeSignatureResolvedMinArgumentCountSlow(const Signature* s) const;
  [[gnu::noinline, gnu::cold]] const SignatureExtra* preludeSignatureExtraSlow(const Signature* s) const;

  // A lazily computed field that store-mode tasks on other threads may be writing: a word-size field is read and
  // written atomically, so a reader sees either nothing or what the writer finished before publishing.
  template <class F>
  static constexpr bool kAtomicField = std::is_trivially_copyable_v<F> && sizeof(F) <= sizeof(void*) &&
                                       std::atomic_ref<F>::required_alignment <= alignof(F);
  template <class F>
  [[gnu::always_inline]] static F loadField(const F& f) {
    if constexpr (kAtomicField<F>) {
      return std::atomic_ref(const_cast<F&>(f)).load(std::memory_order_acquire);
    } else {
      return f;
    }
  }
  template <class F>
  [[gnu::always_inline]] static void storeField(F& f, F v) {
    if constexpr (kAtomicField<F>) {
      std::atomic_ref(f).store(v, std::memory_order_release);
    } else {
      f = v;
    }
  }
  static void storeField(StoredMapper& f, TypeMapper* m) {
    StoredMapper kept;
    kept = m;
    storeField<StoredMapper>(f, kept);
  }

  template <class T, class Field, class OvField>
  [[gnu::always_inline]] Field readTypeField(const T* t, Field T::* direct,
                                             OvField PreludeTypeOverlay::* ovMember) const {
    if (!usesOverlay(t)) [[likely]] {
      return loadField(t->*direct);
    }
    if (const PreludeTypeOverlay* ov = preludeOverlaySlow(t); ov != nullptr) {
      return ov->*ovMember;
    }
    return t->*direct;
  }

  [[gnu::always_inline]] ObjectFlags typeObjectFlags(const Type* t) const {
    return !usesOverlay(t) ? t->allObjectFlags() : preludeObjectFlagsSlow(t);
  }
  void addTypeObjectFlags(Type* t, ObjectFlags flags) {
    if (!usesOverlay(t)) [[likely]] {
      ObjectFlags early = flags & ~Type::kLazyObjectFlagsMask;
      if (early != ObjectFlags::None) [[unlikely]] {
        t->objectFlags |= early;
      }
      t->lazyObjectFlags.fetch_or(lazyObjectFlagBits(flags), std::memory_order_relaxed);
    } else {
      addPreludeObjectFlagsSlow(t, flags);
    }
  }
  void clearTypeObjectFlags(Type* t, ObjectFlags flags) {
    if (!usesOverlay(t)) [[likely]] {
      ObjectFlags early = flags & ~Type::kLazyObjectFlagsMask;
      if (early != ObjectFlags::None) [[unlikely]] {
        t->objectFlags &= ~early;
      }
      // Clearing MembersResolved asks for the members to be resolved again (getBaseTypes, after circular base
      // types), so they are no longer complete either. TODO(M4 4c): re-resolving members other tasks may be reading
      // is not yet safe on threads; it only follows a circular base type.
      if (core::hasFlag(flags, ObjectFlags::MembersResolved)) {
        flags |= ObjectFlags::MembersComplete;
      }
      t->lazyObjectFlags.fetch_and(static_cast<uint16_t>(~lazyObjectFlagBits(flags)), std::memory_order_relaxed);
    } else {
      clearPreludeObjectFlagsSlow(t, flags);
    }
  }
  // Whether t's members are resolved for a reader that does not go through resolveStructuredTypeMembers. On a
  // shared type the task holding the members claim sets MembersResolved before it fills the members, so other tasks
  // read them only once that claim is let go.
  bool membersResolvedForReader(const Type* t) const {
    if (!core::hasFlag(typeObjectFlags(t), ObjectFlags::MembersResolved)) {
      return false;
    }
    if (!shareInstantiationMaps_ || usesOverlay(t)) {
      return true;
    }
    // A type made with its members (never claimed) is as good as complete.
    uint16_t lazy = t->lazyObjectFlags.load(std::memory_order_acquire);
    return (lazy & lazyObjectFlagBits(ObjectFlags::MembersComplete)) != 0 ||
           (lazy & lazyObjectFlagBits(ObjectFlags::MembersClaimed)) == 0 || holdsClaim(t);
  }
  static constexpr uint16_t lazyObjectFlagBits(ObjectFlags flags) {
    return static_cast<uint16_t>(static_cast<uint32_t>(flags & Type::kLazyObjectFlagsMask) >>
                                 Type::kLazyObjectFlagsShift);
  }

  Type* literalFreshType(const LiteralType* t) const {
    return readTypeField(t, &LiteralType::freshType, &PreludeTypeOverlay::freshType);
  }
  void setLiteralFreshType(LiteralType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->freshType, v);
    } else {
      ensurePreludeOverlay(t)->freshType = v;
    }
  }

  Type* resolvedBaseConstraint(const ConstrainedType* t) const {
    return readTypeField(t, &ConstrainedType::resolvedBaseConstraint, &PreludeTypeOverlay::resolvedBaseConstraint);
  }
  void setResolvedBaseConstraint(ConstrainedType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedBaseConstraint, v);
    } else {
      ensurePreludeOverlay(t)->resolvedBaseConstraint = v;
    }
  }

  [[gnu::always_inline]] std::span<Type* const> resolvedTypeArguments(const TypeReference* t) const {
    if (usesOverlay(t)) [[unlikely]] {
      return preludeResolvedTypeArgumentsSlow(t);
    }
    // A deferred type reference's arguments are resolved later, by getTypeArguments, as a group that tasks claim;
    // until that is complete they are not there for anyone to read.
    if (t->node != nullptr &&
        (t->lazyObjectFlags.load(std::memory_order_acquire) & Type::kTypeArgumentsCompleteBit) == 0) {
      return {};
    }
    return t->resolvedTypeArguments;
  }
  void setResolvedTypeArguments(TypeReference* t, std::span<Type* const> v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedTypeArguments, v);
    } else {
      ensurePreludeOverlay(t)->resolvedTypeArguments = v;
    }
  }
  [[gnu::always_inline]] LazyState* typeRefLazy(const TypeReference* t) const {
    return !usesOverlay(t) ? t->lazy : preludeTypeRefLazySlow(t);
  }
  void setTypeRefLazy(TypeReference* t, LazyState* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->lazy, v);
    } else {
      ensurePreludeOverlay(t)->lazy = v;
    }
  }
  LazyState* ensureMutableTypeRefLazy(TypeReference* t) {
    return !usesOverlay(t) ? t->lazy : ensureMutablePreludeTypeRefLazySlow(t);
  }

  const InstantiationMap* instantiations(const ObjectType* t) const {
    return !usesOverlay(t) ? std::atomic_ref(const_cast<ObjectType*>(t)->instantiations).load(std::memory_order_acquire)
                           : preludeInstantiationsSlow(t);
  }
  InstantiationMap& ensureInstantiations(ObjectType* t) {
    return ensureInstantiations(t, [](InstantiationMap&) {});
  }
  // As above; seed fills a new map before any other task can see it.
  template <class Seed>
  InstantiationMap& ensureInstantiations(ObjectType* t, Seed&& seed) {
    if (!usesOverlay(t)) [[likely]] {
      return installInstantiationMap(t->instantiations, seed);
    }
    InstantiationMap& map = ensurePreludeInstantiationsSlow(t);
    seed(map);
    return map;
  }
  // A new instantiation map; in store mode tasks on several threads may add to it, so its insert takes a lock.
  InstantiationMap* newInstantiationMap() {
    InstantiationMap& map = instantiationMaps_.emplace_back();
    if (shareInstantiationMaps_) {
      map.setShared(1);
    }
    return &map;
  }
  // The map in slot, installed once: two tasks that find it empty at once both use the first one installed.
  InstantiationMap& installInstantiationMap(InstantiationMap*& slot) {
    return installInstantiationMap(slot, [](InstantiationMap&) {});
  }
  template <class Seed>
  InstantiationMap& installInstantiationMap(InstantiationMap*& slot, Seed&& seed) {
    std::atomic_ref ref(slot);
    InstantiationMap* cur = ref.load(std::memory_order_acquire);
    if (cur == nullptr) {
      InstantiationMap* fresh = newInstantiationMap();
      seed(*fresh);
      cur = ref.compare_exchange_strong(cur, fresh, std::memory_order_acq_rel, std::memory_order_acquire) ? fresh : cur;
    }
    return *cur;
  }

  ast::SymbolTable* structuredMembers(const StructuredType* t) const {
    return !usesOverlay(t) ? loadField(t->members) : preludeStructuredMembersSlow(t);
  }
  void setStructuredMembers(StructuredType* t, ast::SymbolTable* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->members, v);
    } else {
      ensurePreludeOverlay(t)->members = v;
    }
  }
  [[gnu::always_inline]] std::span<ast::Symbol*> structuredProperties(const StructuredType* t) const {
    return !usesOverlay(t) ? t->properties : preludeStructuredPropertiesSlow(t);
  }
  void setStructuredProperties(StructuredType* t, std::span<ast::Symbol*> v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->properties, v);
    } else {
      ensurePreludeOverlay(t)->properties = v;
    }
  }
  std::span<ast::Symbol*> ensureMutableStructuredProperties(StructuredType* t) {
    return !usesOverlay(t) ? t->properties : ensureMutablePreludeStructuredPropertiesSlow(t);
  }
  const StructuredTypeExtra* structuredExtra(const StructuredType* t) const {
    return !usesOverlay(t) ? t->extra : preludeStructuredExtraSlow(t);
  }
  StructuredTypeExtra* ensureStructuredExtra(StructuredType* t) {
    if (!usesOverlay(t)) [[likely]] {
      if (t->extra == nullptr) {
        t->extra = arena_.make<StructuredTypeExtra>();
      }
      return t->extra;
    }
    return ensurePreludeStructuredExtraSlow(t);
  }
  std::span<Signature* const> structuredCallSignatures(const StructuredType* t) const {
    const StructuredTypeExtra* e = structuredExtra(t);
    return e == nullptr ? std::span<Signature* const>{}
                        : e->signatures.subspan(0, static_cast<size_t>(e->callSignatureCount));
  }
  std::span<Signature* const> structuredConstructSignatures(const StructuredType* t) const {
    const StructuredTypeExtra* e = structuredExtra(t);
    return e == nullptr ? std::span<Signature* const>{}
                        : e->signatures.subspan(static_cast<size_t>(e->callSignatureCount));
  }
  std::span<Signature* const> structuredSignatures(const StructuredType* t) const {
    const StructuredTypeExtra* e = structuredExtra(t);
    return e == nullptr ? std::span<Signature* const>{} : e->signatures;
  }
  std::span<IndexInfo* const> structuredIndexInfos(const StructuredType* t) const {
    const StructuredTypeExtra* e = structuredExtra(t);
    return e == nullptr ? std::span<IndexInfo* const>{} : e->indexInfos;
  }
  [[gnu::always_inline]] LazyState* structuredLazyState(StructuredType* t) const {
    if (core::hasFlag(t->objectFlags, ObjectFlags::ClassOrInterface | ObjectFlags::Reference)) {
      return typeRefLazy(t->asType()->asTypeReference());
    }
    return nullptr;
  }
  LazyState* ensureMutableStructuredLazyState(StructuredType* t) {
    if (core::hasFlag(t->objectFlags, ObjectFlags::ClassOrInterface | ObjectFlags::Reference)) {
      return ensureMutableTypeRefLazy(t->asType()->asTypeReference());
    }
    return nullptr;
  }
  bool structuredHasProperties(StructuredType* t) const {
    LazyState* lazy = structuredLazyState(t);
    // A lazy reference can still be installing the property array. Its layout already has the final size.
    return lazy != nullptr ? ast::symbolTableSize(lazy->layout->members) != 0 : !structuredProperties(t).empty();
  }

  Type* interfaceThisType(const InterfaceType* t) const {
    return readTypeField(t, &InterfaceType::thisType, &PreludeTypeOverlay::thisType);
  }
  void setInterfaceThisType(InterfaceType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->thisType, v);
    } else {
      ensurePreludeOverlay(t)->thisType = v;
    }
  }
  bool interfaceBaseTypesResolved(const InterfaceType* t) const {
    return readTypeField(t, &InterfaceType::baseTypesResolved, &PreludeTypeOverlay::baseTypesResolved);
  }
  void setInterfaceBaseTypesResolved(InterfaceType* t, bool v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->baseTypesResolved, v);
    } else {
      ensurePreludeOverlay(t)->baseTypesResolved = v;
    }
  }
  std::span<Type* const> interfaceResolvedBaseTypes(const InterfaceType* t) const {
    return readTypeField(t, &InterfaceType::resolvedBaseTypes, &PreludeTypeOverlay::resolvedBaseTypes);
  }
  void setInterfaceResolvedBaseTypes(InterfaceType* t, std::span<Type* const> v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedBaseTypes, v);
    } else {
      ensurePreludeOverlay(t)->resolvedBaseTypes = v;
    }
  }
  Type* interfaceResolvedBaseConstructorType(const InterfaceType* t) const {
    return readTypeField(t, &InterfaceType::resolvedBaseConstructorType,
                         &PreludeTypeOverlay::resolvedBaseConstructorType);
  }
  void setInterfaceResolvedBaseConstructorType(InterfaceType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedBaseConstructorType, v);
    } else {
      ensurePreludeOverlay(t)->resolvedBaseConstructorType = v;
    }
  }
  bool interfaceDeclaredMembersResolved(const InterfaceType* t) const {
    return readTypeField(t, &InterfaceType::declaredMembersResolved, &PreludeTypeOverlay::declaredMembersResolved);
  }
  void setInterfaceDeclaredMembersResolved(InterfaceType* t, bool v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->declaredMembersResolved, v);
    } else {
      ensurePreludeOverlay(t)->declaredMembersResolved = v;
    }
  }
  ast::SymbolTable* interfaceDeclaredMembers(const InterfaceType* t) const {
    return readTypeField(t, &InterfaceType::declaredMembers, &PreludeTypeOverlay::declaredMembers);
  }
  void setInterfaceDeclaredMembers(InterfaceType* t, ast::SymbolTable* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->declaredMembers, v);
    } else {
      ensurePreludeOverlay(t)->declaredMembers = v;
    }
  }
  std::span<Signature* const> interfaceDeclaredCallSignatures(const InterfaceType* t) const {
    return readTypeField(t, &InterfaceType::declaredCallSignatures, &PreludeTypeOverlay::declaredCallSignatures);
  }
  void setInterfaceDeclaredCallSignatures(InterfaceType* t, std::span<Signature* const> v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->declaredCallSignatures, v);
    } else {
      ensurePreludeOverlay(t)->declaredCallSignatures = v;
    }
  }
  std::span<Signature* const> interfaceDeclaredConstructSignatures(const InterfaceType* t) const {
    return readTypeField(t, &InterfaceType::declaredConstructSignatures,
                         &PreludeTypeOverlay::declaredConstructSignatures);
  }
  void setInterfaceDeclaredConstructSignatures(InterfaceType* t, std::span<Signature* const> v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->declaredConstructSignatures, v);
    } else {
      ensurePreludeOverlay(t)->declaredConstructSignatures = v;
    }
  }
  std::span<IndexInfo* const> interfaceDeclaredIndexInfos(const InterfaceType* t) const {
    return readTypeField(t, &InterfaceType::declaredIndexInfos, &PreludeTypeOverlay::declaredIndexInfos);
  }
  void setInterfaceDeclaredIndexInfos(InterfaceType* t, std::span<IndexInfo* const> v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->declaredIndexInfos, v);
    } else {
      ensurePreludeOverlay(t)->declaredIndexInfos = v;
    }
  }

  const ast::SymbolTable* unionPropertyCache(const UnionOrIntersectionType* t, bool withoutAugment) const {
    if (!usesOverlay(t)) [[likely]] {
      return withoutAugment ? t->propertyCacheWithoutFunctionPropertyAugment : t->propertyCache;
    }
    if (const PreludeTypeOverlay* ov = preludeOverlaySlow(t); ov != nullptr) {
      return withoutAugment ? ov->propertyCacheWithoutFunctionPropertyAugment : ov->propertyCache;
    }
    return withoutAugment ? t->propertyCacheWithoutFunctionPropertyAugment : t->propertyCache;
  }
  ast::SymbolTable* ensureUnionPropertyCache(UnionOrIntersectionType* t, bool withoutAugment) {
    if (!usesOverlay(t)) [[likely]] {
      ast::SymbolTable*& slot = withoutAugment ? t->propertyCacheWithoutFunctionPropertyAugment : t->propertyCache;
      if (slot == nullptr) {
        slot = ast::newSymbolTable(arena_);
      }
      return slot;
    }
    return ensurePreludeUnionPropertyCacheSlow(t, withoutAugment);
  }
  std::span<ast::Symbol* const> unionResolvedProperties(const UnionOrIntersectionType* t) const {
    return readTypeField(t, &UnionOrIntersectionType::resolvedProperties, &PreludeTypeOverlay::resolvedProperties);
  }
  void setUnionResolvedProperties(UnionOrIntersectionType* t, std::span<ast::Symbol* const> v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedProperties, v);
    } else {
      ensurePreludeOverlay(t)->resolvedProperties = v;
    }
  }
  Type* unionRegularType(const UnionType* t) const {
    return readTypeField(t, &UnionType::regularType, &PreludeTypeOverlay::unionRegularType);
  }
  void setUnionRegularType(UnionType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->regularType, v);
    } else {
      ensurePreludeOverlay(t)->unionRegularType = v;
    }
  }
  Type* unionReducedType(const UnionType* t) const {
    return readTypeField(t, &UnionType::resolvedReducedType, &PreludeTypeOverlay::resolvedReducedType);
  }
  void setUnionReducedType(UnionType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedReducedType, v);
    } else {
      ensurePreludeOverlay(t)->resolvedReducedType = v;
    }
  }
  std::string_view unionKeyPropertyName(const UnionType* t) const {
    return readTypeField(t, &UnionType::keyPropertyName, &PreludeTypeOverlay::keyPropertyName);
  }
  void setUnionKeyPropertyName(UnionType* t, std::string_view v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->keyPropertyName, v);
    } else {
      ensurePreludeOverlay(t)->keyPropertyName = v;
    }
  }
  const ConstituentMap* unionConstituentMap(const UnionType* t) const {
    if (!usesOverlay(t)) [[likely]] {
      return t->constituentMap;
    }
    if (const PreludeTypeOverlay* ov = preludeOverlaySlow(t); ov != nullptr && ov->constituentMap != nullptr) {
      return ov->constituentMap;
    }
    return t->constituentMap;
  }
  void setUnionConstituentMap(UnionType* t, ConstituentMap* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->constituentMap, v);
    } else {
      ensurePreludeOverlay(t)->constituentMap = v;
    }
  }
  Type* intersectionResolvedApparentType(const IntersectionType* t) const {
    return readTypeField(t, &IntersectionType::resolvedApparentType, &PreludeTypeOverlay::resolvedApparentType);
  }
  void setIntersectionResolvedApparentType(IntersectionType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedApparentType, v);
    } else {
      ensurePreludeOverlay(t)->resolvedApparentType = v;
    }
  }
  Type* intersectionUniqueLiteralFilled(const IntersectionType* t) const {
    return readTypeField(t, &IntersectionType::uniqueLiteralFilledInstantiation,
                         &PreludeTypeOverlay::uniqueLiteralFilledInstantiation);
  }
  void setIntersectionUniqueLiteralFilled(IntersectionType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->uniqueLiteralFilledInstantiation, v);
    } else {
      ensurePreludeOverlay(t)->uniqueLiteralFilledInstantiation = v;
    }
  }

  Type* typeParameterConstraint(const TypeParameter* t) const {
    return readTypeField(t, &TypeParameter::constraint, &PreludeTypeOverlay::tpConstraint);
  }
  void setTypeParameterConstraint(TypeParameter* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->constraint, v);
    } else {
      ensurePreludeOverlay(t)->tpConstraint = v;
    }
  }
  Type* typeParameterResolvedDefaultType(const TypeParameter* t) const {
    return readTypeField(t, &TypeParameter::resolvedDefaultType, &PreludeTypeOverlay::resolvedDefaultType);
  }
  void setTypeParameterResolvedDefaultType(TypeParameter* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedDefaultType, v);
    } else {
      ensurePreludeOverlay(t)->resolvedDefaultType = v;
    }
  }
  Type* typeParameterDistributedType(const TypeParameter* t) const {
    return readTypeField(t, &TypeParameter::distributedType, &PreludeTypeOverlay::distributedType);
  }
  void setTypeParameterDistributedType(TypeParameter* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->distributedType, v);
    } else {
      ensurePreludeOverlay(t)->distributedType = v;
    }
  }

  Type* mappedTypeParameter(const MappedType* t) const {
    return readTypeField(t, &MappedType::typeParameter, &PreludeTypeOverlay::mappedTypeParameter);
  }
  void setMappedTypeParameter(MappedType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->typeParameter, v);
    } else {
      ensurePreludeOverlay(t)->mappedTypeParameter = v;
    }
  }
  Type* mappedConstraintType(const MappedType* t) const {
    return readTypeField(t, &MappedType::constraintType, &PreludeTypeOverlay::mappedConstraintType);
  }
  void setMappedConstraintType(MappedType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->constraintType, v);
    } else {
      ensurePreludeOverlay(t)->mappedConstraintType = v;
    }
  }
  Type* mappedNameType(const MappedType* t) const {
    return readTypeField(t, &MappedType::nameType, &PreludeTypeOverlay::mappedNameType);
  }
  void setMappedNameType(MappedType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->nameType, v);
    } else {
      ensurePreludeOverlay(t)->mappedNameType = v;
    }
  }
  Type* mappedTemplateType(const MappedType* t) const {
    return readTypeField(t, &MappedType::templateType, &PreludeTypeOverlay::mappedTemplateType);
  }
  void setMappedTemplateType(MappedType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->templateType, v);
    } else {
      ensurePreludeOverlay(t)->mappedTemplateType = v;
    }
  }
  Type* mappedModifiersType(const MappedType* t) const {
    return readTypeField(t, &MappedType::modifiersType, &PreludeTypeOverlay::mappedModifiersType);
  }
  void setMappedModifiersType(MappedType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->modifiersType, v);
    } else {
      ensurePreludeOverlay(t)->mappedModifiersType = v;
    }
  }
  Type* mappedResolvedApparentType(const MappedType* t) const {
    return readTypeField(t, &MappedType::resolvedApparentType, &PreludeTypeOverlay::resolvedApparentType);
  }
  void setMappedResolvedApparentType(MappedType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedApparentType, v);
    } else {
      ensurePreludeOverlay(t)->resolvedApparentType = v;
    }
  }
  bool mappedContainsError(const MappedType* t) const {
    return readTypeField(t, &MappedType::containsError, &PreludeTypeOverlay::containsError);
  }
  void setMappedContainsError(MappedType* t, bool v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->containsError, v);
    } else {
      ensurePreludeOverlay(t)->containsError = v;
    }
  }

  Type* evolvingFinalArrayType(const EvolvingArrayType* t) const {
    return readTypeField(t, &EvolvingArrayType::finalArrayType, &PreludeTypeOverlay::finalArrayType);
  }
  void setEvolvingFinalArrayType(EvolvingArrayType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->finalArrayType, v);
    } else {
      ensurePreludeOverlay(t)->finalArrayType = v;
    }
  }

  Type* indexedAccessResolvedConstraint(const IndexedAccessType* t) const {
    return readTypeField(t, &IndexedAccessType::resolvedConstraint, &PreludeTypeOverlay::resolvedConstraint);
  }
  void setIndexedAccessResolvedConstraint(IndexedAccessType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedConstraint, v);
    } else {
      ensurePreludeOverlay(t)->resolvedConstraint = v;
    }
  }

  Type* conditionalResolvedTrueType(const ConditionalType* t) const {
    return readTypeField(t, &ConditionalType::resolvedTrueType, &PreludeTypeOverlay::resolvedTrueType);
  }
  void setConditionalResolvedTrueType(ConditionalType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedTrueType, v);
    } else {
      ensurePreludeOverlay(t)->resolvedTrueType = v;
    }
  }
  Type* conditionalResolvedFalseType(const ConditionalType* t) const {
    return readTypeField(t, &ConditionalType::resolvedFalseType, &PreludeTypeOverlay::resolvedFalseType);
  }
  void setConditionalResolvedFalseType(ConditionalType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedFalseType, v);
    } else {
      ensurePreludeOverlay(t)->resolvedFalseType = v;
    }
  }
  Type* conditionalResolvedInferredTrueType(const ConditionalType* t) const {
    return readTypeField(t, &ConditionalType::resolvedInferredTrueType, &PreludeTypeOverlay::resolvedInferredTrueType);
  }
  void setConditionalResolvedInferredTrueType(ConditionalType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedInferredTrueType, v);
    } else {
      ensurePreludeOverlay(t)->resolvedInferredTrueType = v;
    }
  }
  Type* conditionalResolvedDefaultConstraint(const ConditionalType* t) const {
    return readTypeField(t, &ConditionalType::resolvedDefaultConstraint,
                         &PreludeTypeOverlay::resolvedDefaultConstraint);
  }
  void setConditionalResolvedDefaultConstraint(ConditionalType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedDefaultConstraint, v);
    } else {
      ensurePreludeOverlay(t)->resolvedDefaultConstraint = v;
    }
  }
  Type* conditionalResolvedConstraintOfDistributive(const ConditionalType* t) const {
    return readTypeField(t, &ConditionalType::resolvedConstraintOfDistributive,
                         &PreludeTypeOverlay::resolvedConstraintOfDistributive);
  }
  void setConditionalResolvedConstraintOfDistributive(ConditionalType* t, Type* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->resolvedConstraintOfDistributive, v);
    } else {
      ensurePreludeOverlay(t)->resolvedConstraintOfDistributive = v;
    }
  }
  TypeMapper* conditionalCombinedMapper(const ConditionalType* t) const {
    return readTypeField(t, &ConditionalType::combinedMapper, &PreludeTypeOverlay::combinedMapper);
  }
  void setConditionalCombinedMapper(ConditionalType* t, TypeMapper* v) {
    if (!usesOverlay(t)) [[likely]] {
      storeField(t->combinedMapper, v);
    } else {
      ensurePreludeOverlay(t)->combinedMapper = v;
    }
  }
  InstantiationMap& ensureConditionalInstantiations(ConditionalRoot* root) {
    if (prelude_ != nullptr && prelude_->hasConditionalRoots() && !prelude_->shared() &&
        prelude_->ownsConditionalRoot(root)) [[unlikely]] {
      return ensurePreludeConditionalInstantiationsSlow(root);
    }
    return installInstantiationMap(root->instantiations);
  }

  // Signature lazy-field accessors and extra helpers (types.go).
  SignatureFlags signatureFlags(const Signature* s) const {
    return !isPreludeSignature(s) ? s->flags : preludeSignatureFlagsSlow(s);
  }
  void addSignatureFlags(Signature* s, SignatureFlags flags) {
    if (!isPreludeSignature(s)) [[likely]] {
      s->flags |= flags;
    } else {
      ensurePreludeSigOverlay(s)->flags |= flags;
    }
  }
  void clearSignatureFlags(Signature* s, SignatureFlags flags) {
    if (!isPreludeSignature(s)) [[likely]] {
      s->flags &= ~flags;
    } else {
      ensurePreludeSigOverlay(s)->flags &= ~flags;
    }
  }
  Type* signatureResolvedReturnType(const Signature* s) const {
    return !isPreludeSignature(s) ? loadField(s->resolvedReturnType) : preludeSignatureResolvedReturnTypeSlow(s);
  }
  void setSignatureResolvedReturnType(Signature* s, Type* v) {
    if (!isPreludeSignature(s)) [[likely]] {
      storeField(s->resolvedReturnType, v);
    } else {
      ensurePreludeSigOverlay(s)->resolvedReturnType = v;
    }
  }
  int32_t signatureResolvedMinArgumentCount(const Signature* s) const {
    return !isPreludeSignature(s) ? loadField(s->resolvedMinArgumentCount)
                                  : preludeSignatureResolvedMinArgumentCountSlow(s);
  }
  void setSignatureResolvedMinArgumentCount(Signature* s, int32_t v) {
    if (!isPreludeSignature(s)) [[likely]] {
      storeField(s->resolvedMinArgumentCount, v);
    } else {
      ensurePreludeSigOverlay(s)->resolvedMinArgumentCount = v;
    }
  }
  const SignatureExtra* signatureExtra(const Signature* s) const {
    return !isPreludeSignature(s) ? loadField(s->extra) : preludeSignatureExtraSlow(s);
  }
  std::span<Type* const> signatureTypeParameters(const Signature* s) const {
    const SignatureExtra* extra = signatureExtra(s);
    return extra == nullptr ? std::span<Type* const>{} : extra->typeParameters;
  }
  ast::Symbol* signatureThisParameter(const Signature* s) const {
    const SignatureExtra* extra = signatureExtra(s);
    return extra == nullptr ? nullptr : extra->thisParameter;
  }
  bool someSignature(std::span<Signature* const> signatures, core::FunctionRef<bool(Signature*)> f) const;
  CompositeSignature* signatureComposite(const Signature* s) const {
    const SignatureExtra* extra = signatureExtra(s);
    return extra == nullptr ? nullptr : extra->composite;
  }
  SignatureExtra* ensureSignatureExtra(Signature* s);
  void setSignatureTypeParameters(Signature* s, std::span<Type* const> types);
  void setSignatureThisParameter(Signature* s, ast::Symbol* parameter);
  TypePredicate* getSignatureResolvedTypePredicate(Signature* s) const;
  void setSignatureResolvedTypePredicate(Signature* s, TypePredicate* predicate);

  // utilities.go comparisons (member of Checker so Type carries no Checker* back-pointer).
  struct TypeRank {
    static constexpr uint32_t kUncomputed = ~uint32_t{0};
    static constexpr uint32_t kInProgress = ~uint32_t{1};
    uint32_t height = kUncomputed;
    uint64_t lastSyntax = 0;
    uint64_t contentHash = 0;
  };
  int compareSymbols(ast::Symbol* s1, ast::Symbol* s2);
  int compareNodes(ast::Node* n1, ast::Node* n2);
  int compareTypes(Type* t1, Type* t2);
  int compareTypeNames(Type* t1, Type* t2);
  int compareTypeLists(std::span<Type* const> s1, std::span<Type* const> s2);
  int compareTypeMappers(const TypeMapper* m1, const TypeMapper* m2);
  TypeRank typeRank(Type* t);

  // The checker API the test runner's typesfirst check order queries (Go GetSymbolAtLocation, GetTypeAtLocation,
  // GetContextualType, GetResolvedSignature and the printers).
  ast::Symbol* getSymbolAtLocation(ast::Node* node);
  // Go GetConstantValue: the value an enum member or a const enum member access inlines to, or none.
  evaluator::Value getConstantValue(ast::Node* node);
  Type* getTypeAtLocation(ast::Node* node);
  Type* getContextualType(ast::Node* node, ContextFlags contextFlags);
  Signature* getResolvedSignature(ast::Node* node, std::vector<Signature*>* candidatesOutArray, CheckMode checkMode);
  Type* getTypeOfVariableOrParameterOrPropertyInStore(ast::Symbol* symbol);
  Type* getTypeOfSymbolWorker(ast::Symbol* symbol);
  Type* getTypeOfSymbolInStore(ast::Symbol* symbol);
  void recordFunctionRead(Type* t, bool indirect);
  Type* getReturnTypeOfSignatureWorker(Signature* sig);
  ast::Symbol* structuredGetPropertyAtShared(StructuredType* t, size_t index, LazyState* lazy);
  Signature* getResolvedSignatureWorker(ast::Node* node, std::vector<Signature*>* candidatesOutArray,
                                        CheckMode checkMode);
  std::string typeToString(Type* t, ast::Node* enclosingDeclaration = nullptr);
  std::string symbolToString(ast::Symbol* symbol);
  std::string signatureToString(Signature* s);

  // The checker API the language service's hover, signature help and inlay hints use (Go's exported methods in
  // exports.go, services.go, checker.go and printer.go).
  Type* getNonOptionalType(Type* t) { return removeOptionalTypeMarker(t); }  // Go services.go GetNonOptionalType
  ast::Symbol* getUnknownSymbol() const { return unknownSymbol_; }           // Go exports.go GetUnknownSymbol
  ast::Symbol* getAliasedSymbol(ast::Symbol* symbol) { return resolveAlias(symbol); }  // Go checker.go
  // Go checker.go GetTypeAliasTypeParameters.
  std::span<Type* const> getTypeAliasTypeParameters(ast::Symbol* symbol) {
    TSPP_ASSERT(core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeAlias),
                "Attempted to fetch type alias parameters for non-type-alias symbol");
    getDeclaredTypeOfSymbol(symbol);
    return cachedTypeAliasParameters(symbol);
  }
  Type* getTypeOfSymbolAtLocation(ast::Symbol* symbol, ast::Node* location);
  // Go checker.go ResolveAlias: the alias's target, and whether it resolved to a known symbol.
  std::pair<ast::Symbol*, bool> resolveAliasExported(ast::Symbol* symbol) {
    if (symbol == nullptr) {
      return {nullptr, false};
    }
    ast::Symbol* resolved = resolveAlias(symbol);
    return {resolved, resolved != unknownSymbol_};
  }
  std::vector<ast::Node*> getIndexSignaturesAtLocation(ast::Node* node);
  // Go exports.go GetIndexInfosOfIndexSymbol: the index infos of an index symbol, among its parent's members.
  std::span<IndexInfo* const> getIndexInfosOfIndexSymbol(ast::Symbol* symbol) {
    std::vector<ast::Symbol*> siblingSymbols;
    if (symbol->parent() != nullptr) {
      ast::SymbolTable* members = getMembersOfSymbol(symbol->parent());
      for (size_t i = 0; i < members->size(); i++) {
        siblingSymbols.push_back(members->symbolAt(i));
      }
    }
    return getIndexInfosOfIndexSymbol(symbol, siblingSymbols);
  }
  std::span<Signature* const> getCallSignatures(Type* t);
  // Go's exported GetContextualType, which also honors IgnoreNodeInferences. Named apart from the internal
  // getContextualType, which takes the same parameters.
  Type* getContextualTypeExported(ast::Node* node, ContextFlags contextFlags);
  std::pair<Signature*, std::vector<Signature*>> getResolvedSignatureForSignatureHelp(ast::Node* node,
                                                                                      int argumentCount);
  std::vector<ast::Symbol*> getRootSymbols(ast::Symbol* symbol);
  bool isTypeInvalidDueToUnionDiscriminant(Type* contextualType, ast::Node* obj);
  std::vector<ast::Symbol*> getPropertySymbolsFromContextualType(ast::Node* node, Type* contextualType,
                                                                 bool unionSymbolOk);
  ast::Node* typeToTypeNode(Type* t, ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                            printer::EmitContext& emitContext);
  ast::Node* typePredicateToTypePredicateNode(TypePredicate* t, ast::Node* enclosingDeclaration,
                                              nodebuilder::Flags flags, printer::EmitContext& emitContext);
  bool isLibSymbolForHoverVerbosity(ast::Symbol* symbol);
  bool isLibTypeForHoverVerbosity(Type* t);

  ast::Symbol* getResolvedSymbol(ast::Node* node);
  ast::Symbol* getPropertyOfType(Type* t, std::string_view name);
  std::string typeToStringEx(Type* t, ast::Node* enclosingDeclaration, TypeFormatFlags flags,
                             VerbosityContext* vc = nullptr);
  std::string signatureToStringEx(Signature* signature, ast::Node* enclosingDeclaration, TypeFormatFlags flags,
                                  VerbosityContext* vc = nullptr);
  std::string symbolToStringEx(ast::Symbol* symbol, ast::Node* enclosingDeclaration, ast::SymbolFlags meaning,
                               SymbolFormatFlags flags);
  Type* getConstraintOfTypeParameter(Type* typeParameter);
  Type* getDefaultFromTypeParameter(Type* t);
  Type* getDeclaredTypeOfSymbol(ast::Symbol* symbol);
  Type* getTypeOfSymbol(ast::Symbol* symbol);
  Signature* getSignatureFromDeclaration(ast::Node* declaration);
  TypePredicate* getTypePredicateOfSignature(Signature* sig);
  Type* getReturnTypeOfSignature(Signature* sig);
  std::string valueToString(const evaluator::Value& value);
  Type* getApparentType(Type* t);
  Type* getBaseConstructorTypeOfClass(Type* t);
  std::span<Type* const> getBaseTypes(Type* t);
  std::span<Type* const> getBaseTypesWorker(Type* t);
  Type* getNonNullableType(Type* t);
  std::span<Signature* const> getSignaturesOfType(Type* t, SignatureKind kind);
  std::vector<Type*> getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(ast::Symbol* symbol);
  std::string typePredicateToString(TypePredicate* typePredicate);
  Type* removeMissingOrUndefinedType(Type* t);
  std::vector<std::vector<ast::Symbol*>> getExpandedParameters(Signature* sig, bool skipUnionExpanding);
  bool hasEffectiveRestParameter(Signature* signature);
  Type* getContextualTypeForObjectLiteralElement(ast::Node* element, ContextFlags contextFlags);

 private:
  template <class F>
  std::invoke_result_t<F> runWithInferenceBlockedFromSourceNode(ast::Node* node, F&& fn);
  template <class F>
  std::invoke_result_t<F> runWithoutResolvedSignatureCaching(ast::Node* node, F&& fn);
  std::vector<ast::Symbol*> getImmediateRootSymbols(ast::Symbol* symbol);
  ast::Symbol* tryGetTarget(ast::Symbol* symbol);
  std::pair<Signature*, std::vector<Signature*>> getResolvedSignatureWorker(ast::Node* node, CheckMode checkMode,
                                                                            int argumentCount);

  friend class CheckerPrelude;
  friend class Relater;
  friend class ObjectLiteralDiscriminator;
  struct PreludeBuildTag {};
  static std::unique_ptr<Checker> createPrelude(CheckerHost& program, std::vector<Type*>& typesOut,
                                                std::vector<Signature*>& signaturesOut);
  Checker(CheckerHost& program, PreludeBuildTag, std::vector<Type*>& typesOut, std::vector<Signature*>& signaturesOut);
  void initCommonOptions();
  void initVarianceMarkers();
  void initStandalone();
  void initFromPrelude(const CheckerPrelude& prelude);
  void registerCensusDupStats();

  const ankerl::unordered_dense::map<const ast::SourceFile*, int32_t>& fileIndexMap() const {
    return *fileIndexMapPtr_;
  }
  friend class TypeDiscriminator;
  friend struct TypePrinter;
  friend class TypeNodeWriter;
  friend class EmitResolver;
  friend class ScopedInferenceContext;
  friend class NodeBuilderImpl;
  friend bool isClassInstanceSide(Checker* c, Type* t);
  friend ast::Symbol* getTypeAliasForTypeLiteral(Checker* c, Type* t);
  friend bool containsNonMissingUndefinedType(Checker* c, Type* t);
  friend class NodeBuilder;
  friend struct DeferredTypeMapper;
  friend struct InferenceTypeMapper;
  friend struct TupleNormalizer;

  void recordNotPorted(std::string_view fn);

  // Classes (slice 5)
  Type* getBaseTypeVariableOfClass(ast::Symbol* symbol);
  bool isConstructorType(Type* t);
  bool isMixinConstructorType(Type* t);
  void resolveBaseTypesOfClass(Type* t);
  Signature* getSignatureInstantiation(Signature* sig, std::span<Type* const> typeArguments, bool isJavaScript,
                                       std::span<Type* const> inferredTypeParameters);
  Signature* getSignatureInstantiationWithoutFillingInTypeArguments(Signature* sig,
                                                                    std::span<Type* const> typeArguments);
  Signature* createSignatureInstantiation(Signature* sig, std::span<Type* const> typeArguments);
  TypeMapper* createSignatureTypeMapper(Signature* sig, std::span<Type* const> typeArguments);
  std::span<Type* const> getTypeParametersForMapper(Signature* sig);
  std::vector<Signature*> getInstantiatedConstructorsForTypeArguments(Type* t,
                                                                      std::span<ast::Node* const> typeArgumentNodes,
                                                                      ast::Node* location);
  std::vector<Signature*> getConstructorsForTypeArguments(Type* t, std::span<ast::Node* const> typeArgumentNodes,
                                                          ast::Node* location);
  bool areAllOuterTypeParametersApplied(Type* t);
  ast::SymbolTable* addInheritedMembers(ast::SymbolTable* symbols, std::span<ast::Symbol* const> baseSymbols);
  Type* getElementTypeOfArrayType(Type* t);
  ast::DiagnosticPtr elaborateNeverIntersection(ast::DiagnosticPtr chain, ast::Node* node, Type* t);
  int32_t getMinTypeArgumentCount(std::span<Type* const> typeParameters);
  bool hasTypeParameterDefault(Type* t);
  std::vector<Type*> fillMissingTypeArguments(std::span<Type* const> typeArguments,
                                              std::span<Type* const> typeParameters, int32_t minTypeArgumentCount,
                                              bool isJavaScriptImplicitAny);
  Type* getDefaultTypeArgumentType(bool isInJavaScriptFile);
  Type* getDefaultOrUnknownFromTypeParameter(Type* t);
  Type* getResolvedTypeParameterDefault(Type* t);
  Type* resolveTypeParameterDefaultShared(Type* t);
  std::vector<Type*> getTypeArgumentsFromNode(ast::Node* node);
  std::vector<Signature*> getDefaultConstructSignatures(Type* classType);

  void checkClassDeclaration(ast::Node* node);
  void checkConstructorDeclaredProperties(ast::Node* node);
  void checkClassLikeDeclaration(ast::Node* node);
  void checkClassForStaticPropertyNameConflicts(ast::Node* node);
  void checkBaseTypeAccessibility(Type* t, ast::Node* node);
  void issueMemberSpecificError(ast::Node* node, Type* typeWithThis, Type* baseWithThis,
                                const diagnostics::Message& broadDiag);
  Type* getTypeWithoutSignatures(Type* t);
  void checkKindsOfPropertyMemberOverrides(Type* t, Type* baseType);
  bool arePropertiesAbstractOrInterface(ast::Symbol* base, ast::ModifierFlags baseDeclarationFlags);
  bool isPropertyAbstractOrInterface(ast::Node* declaration, ast::ModifierFlags baseDeclarationFlags);
  void checkMembersForOverrideModifier(ast::Node* node, Type* t, Type* typeWithThis, Type* staticType);
  void checkMemberForOverrideModifier(ast::Node* node, Type* staticType, Type* baseStaticType, Type* baseWithThis,
                                      Type* t, Type* typeWithThis, ast::Node* member);
  MemberOverrideStatus checkMemberForOverrideModifierWorker(ast::Node* node, Type* staticType, Type* baseStaticType,
                                                            Type* baseWithThis, Type* t, Type* typeWithThis,
                                                            bool memberHasOverrideModifier,
                                                            bool memberHasAbstractModifier, bool memberIsStatic,
                                                            bool memberIsParameterProperty, ast::Symbol* member,
                                                            ast::Node* errorNode);
  ast::Symbol* getSuggestedSymbolForNonexistentClassMember(std::string_view name, Type* baseType);
  void checkPropertyInitialization(ast::Node* node);
  bool isPropertyWithoutInitializer(ast::Node* node);
  bool isPropertyInitializedInStaticBlocks(ast::Node* propName, Type* propType,
                                           std::span<ast::Node* const> staticBlocks, int32_t startPos, int32_t endPos);
  bool isPropertyInitializedInConstructor(ast::Node* propName, Type* propType, ast::Node* constructor);
  void checkTypeParameters(std::span<ast::Node* const> typeParameterDeclarations);
  void checkTypeParametersNotReferenced(ast::Node* root, std::span<ast::Node* const> typeParameters, size_t index);
  void registerForUnusedIdentifiersCheck(ast::Node* node);
  void checkDecorators(ast::Node* node);
  void checkDecorator(ast::Node* node);
  Type* checkIteratedTypeOrElementType(IterationUse use, Type* inputType, Type* sentType, ast::Node* errorNode);
  Type* getIteratedTypeOrElementType(IterationUse use, Type* inputType, Type* sentType, ast::Node* errorNode,
                                     bool checkAssignability);
  Type* getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind typeKind, Type* returnType,
                                                      bool isAsyncGenerator);
  IterationTypes getIterationTypesOfGeneratorFunctionReturnType(Type* t, bool isAsyncGenerator);
  Type* getIterationTypeOfIterable(IterationUse use, IterationTypeKind typeKind, Type* inputType, ast::Node* errorNode);
  IterationTypes getIterationTypesOfIterable(Type* t, IterationUse use, ast::Node* errorNode);
  IterationTypes getIterationTypesOfIterableWorker(Type* t, IterationUse use, ast::Node* errorNode);
  IterationTypes getIterationTypesOfIterableFast(Type* t, const IterationTypesResolver& r);
  IterationTypes getResolvedIterationTypes(const IterationTypesResolver& r, Type* yieldType, Type* returnType,
                                           Type* nextType);
  Type* resolveIterationType(const IterationTypesResolver& r, Type* t, ast::Node* errorNode);
  bool isReferenceToType(Type* t, Type* target);
  bool isReferenceToSomeType(Type* t, std::span<std::string_view const> targetNames);
  Type* getBuiltinIteratorReturnType();
  IterationTypes combineIterationTypes(std::span<IterationTypes const> iterationTypes);
  Type* getIterationTypeUnion(std::span<IterationTypes const> iterationTypes, Type* IterationTypes::* field);
  IterationTypes getAsyncFromSyncIterationTypes(IterationTypes iterationTypes, ast::Node* errorNode);
  IterationTypes getIterationTypesOfIterableSlow(Type* t, const IterationTypesResolver& r, ast::Node* errorNode,
                                                 std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  IterationTypes getIterationTypesOfIterator(Type* t, const IterationTypesResolver& r, ast::Node* errorNode,
                                             std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  IterationTypes getIterationTypesOfIteratorWorker(Type* t, const IterationTypesResolver& r, ast::Node* errorNode,
                                                   std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  IterationTypes getIterationTypesOfIteratorFast(Type* t, const IterationTypesResolver& r);
  IterationTypes getIterationTypesOfIteratorSlow(Type* t, const IterationTypesResolver& r, ast::Node* errorNode,
                                                 std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  IterationTypes getIterationTypesOfMethod(Type* t, const IterationTypesResolver& resolver, std::string_view methodName,
                                           ast::Node* errorNode, std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  IterationTypes getIterationTypesOfIteratorResult(Type* t);
  bool isIteratorResult(Type* t, IterationTypeKind kind);
  ast::DiagnosticPtr reportTypeNotIterableError(ast::Node* errorNode, Type* t, bool allowAsyncIterables);
  std::pair<const diagnostics::Message*, bool> getIterationDiagnosticDetails(IterationUse use, Type* inputType,
                                                                             bool allowsStrings);
  ast::DiagnosticPtr errorAndMaybeSuggestAwait(ast::Node* location, bool maybeMissingAwait,
                                               const diagnostics::Message& message, std::vector<std::string> args);
  std::string getPropertyNameForKnownSymbolName(std::string_view symbolName);
  Type* includeUndefinedInIndexSignature(Type* t);
  bool checkGrammarClassLikeDeclaration(ast::Node* node);
  bool checkGrammarClassDeclarationHeritageClauses(ast::Node* node);
  ast::Symbol* getTargetSymbol(ast::Symbol* s);
  struct ConstructorAccessibilityError {
    ast::ModifierFlags kind;
    Type* declaringClass;
  };
  std::optional<ConstructorAccessibilityError> getConstructorAccessibilityError(ast::Node* node,
                                                                                std::span<Signature* const> signatures,
                                                                                ast::ModifierFlags modifiersMask);
  bool typeHasProtectedAccessibleBase(ast::Symbol* target, Type* t);
  bool isNonBindableDynamicName(ast::Node* node);
  bool checkTypeArgumentConstraints(ast::Node* node, std::span<Type* const> typeParameters);
  ast::Node* getDeprecatedSuggestionNode(ast::Node* node);
  void checkCollisionWithGlobalPromiseInGeneratedCode(ast::Node* node, ast::Node* name);
  void setNodeLinksForPrivateIdentifierScope(ast::Node* node);
  void recordPotentialCollisionWithWeakMapSetInGeneratedCode(ast::Node* node, ast::Node* name);
  void checkWeakMapSetCollision(ast::Node* node);
  void recordPotentialCollisionWithReflectInGeneratedCode(ast::Node* node, ast::Node* name);
  void checkReflectCollision(ast::Node* node);
  void checkClassNameCollisionWithObject(ast::Node* name);
  bool typeHasStaticProperty(std::string_view propName, Type* containingType);
  bool containerSeemsToBeEmptyDomElement(Type* containingType);
  bool isInPropertyInitializerOrClassStaticBlock(ast::Node* node, bool ignoreArrowFunctions);
  bool isUncalledFunctionReference(ast::Node* node, ast::Symbol* symbol);
  void checkPropertyNotUsedBeforeDeclaration(ast::Symbol* prop, ast::Node* node, ast::Node* right);
  bool isOptionalPropertyDeclaration(ast::Node* node);
  bool isPropertyDeclaredInAncestorClass(ast::Symbol* prop);
  bool checkPropertyAccessibility(ast::Node* node, bool isSuper, bool writing, Type* t, ast::Symbol* prop);
  bool checkPropertyAccessibilityEx(ast::Node* node, bool isSuper, bool writing, Type* t, ast::Symbol* prop,
                                    bool reportError);
  bool checkPropertyAccessibilityAtLocation(ast::Node* location, bool isSuper, bool writing, Type* containingType,
                                            ast::Symbol* prop, ast::Node* errorNode);
  Type* getConstraintOfType(Type* t);
  bool hasNonCircularBaseConstraint(Type* t);
  Type* getConstraintOrUnknownFromTypeParameter(Type* t);
  Type* getConstraintFromTypeParameter(Type* t);
  Type* getInferredTypeParameterConstraint(Type* t, bool omitTypeReferences);
  std::span<Type* const> getTypeParametersForTypeReferenceOrImport(ast::Node* node);
  std::span<Type* const> getTypeParametersForTypeAndSymbol(Type* t, ast::Symbol* symbol);
  Type* getContextualThisParameterType(ast::Node* fn);
  bool symbolHasNonMethodDeclaration(ast::Symbol* symbol);
  bool isNodeUsedDuringClassInitialization(ast::Node* node);
  bool isNodeWithinClass(ast::Node* node, ast::Node* classDeclaration);
  bool forEachEnclosingClass(ast::Node* node, core::FunctionRef<bool(ast::Node*)> callback);
  Type* getDeclaringClass(ast::Symbol* prop);
  bool isClassDerivedFromDeclaringClasses(Type* checkClass, ast::Symbol* prop, bool writing);
  Type* getEnclosingClassFromThisParameter(ast::Node* node);
  bool forEachProperty(ast::Symbol* prop, core::FunctionRef<bool(ast::Symbol*)> callback);
  bool isValidOverrideOf(ast::Symbol* sourceProp, ast::Symbol* targetProp);
  bool isPropertyInClassDerivedFrom(ast::Symbol* prop, Type* baseClass);
  bool isThisPropertyAccessInConstructor(ast::Node* node, ast::Symbol* prop);
  bool isAutoTypedProperty(ast::Symbol* symbol);
  ast::Node* getDeclaringConstructor(ast::Symbol* symbol);
  void markPropertyAsReferenced(ast::Symbol* prop, ast::Node* nodeForCheckWriteOnly, bool isSelfTypeAccess);
  bool isSelfTypeAccess(ast::Node* name, ast::Symbol* parent);

  // checker_5.cpp (checker.go ~21380..~23700: type instantiation; mapper.go helpers that need the checker)
  TypeMapper* combineTypeMappers(TypeMapper* m1, TypeMapper* m2);
  Type* mapTypeWithCompositeMapper(Type* t, TypeMapper* m1, TypeMapper* m2);
  Type* addOptionalTypeMarker(Type* t);
  Signature* instantiateSignature(Signature* sig, TypeMapper* m);
  Signature* instantiateSignatureEx(Signature* sig, TypeMapper* m, bool eraseTypeParameters);
  IndexInfo* instantiateIndexInfo(IndexInfo* info, TypeMapper* m);
  ast::SymbolTable* createInstantiatedSymbolTable(std::span<ast::Symbol* const> symbols, TypeMapper* m);
  Type* instantiateTypeWithAlias(Type* t, TypeMapper* m, TypeAlias* alias);
  std::vector<std::string> getCircularTypeNames();
  void pushActiveMapper(TypeMapper* mapper);
  void popActiveMapper();
  int32_t findActiveMapper(TypeMapper* mapper);
  void clearActiveMapperCaches();
  bool couldContainTypeVariables(Type* t);
  bool isNonGenericTopLevelType(Type* t);
  Type* instantiateTypeWorker(Type* t, TypeMapper* m, TypeAlias* alias);
  Type* getObjectTypeInstantiation(Type* t, TypeMapper* m, TypeAlias* alias);
  bool isTypeParameterPossiblyReferenced(Type* tp, ast::Node* node);
  Type* instantiateAnonymousType(Type* t, TypeMapper* m, TypeAlias* alias);
  Type* cloneTypeParameter(Type* tp);
  TypeAlias* instantiateTypeAlias(TypeAlias* alias, TypeMapper* m);
  std::span<Type* const> instantiateTypes(std::span<Type* const> types, TypeMapper* m, std::span<Type*> scratch = {});
  std::span<ast::Symbol* const> instantiateSymbols(std::span<ast::Symbol* const> symbols, TypeMapper* m);
  std::span<Signature* const> instantiateSignatures(std::span<Signature* const> signatures, TypeMapper* m);
  std::span<IndexInfo* const> instantiateIndexInfos(std::span<IndexInfo* const> indexInfos, TypeMapper* m);
  Type* getDistributedTypeParameter(ast::Node* node, Type* t);
  bool isInDistributiveContext(ast::Node* node, ast::Symbol* symbol);
  Type* getDistributedTypeFromTypeParameter(Type* t);
  Type* createDeferredTypeReference(Type* target, ast::Node* node, TypeMapper* mapper, TypeAlias* alias);

  // checker_1.cpp (checker.go lines 1..~5900: init, NameResolver, getSymbol, checkSourceFile, type node checks)
  Type* getGlobalType(std::string_view name, size_t arity, bool reportErrors);
  // Go getGlobalTypeResolver: resolves a global type once per (name, arity, reportErrors).
  Type* getGlobalTypeCached(std::string_view name, size_t arity, bool reportErrors);
  ast::Symbol* getGlobalTypeAliasSymbol(std::string_view name, size_t arity, bool reportErrors);
  ast::Symbol* getGlobalTypeAliasSymbolCached(std::string_view name, size_t arity, bool reportErrors);
  ast::Symbol* getGlobalNonNullableTypeAliasOrNil();
  ast::Symbol* getGlobalRecordSymbol();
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
  ast::Node* getTypeOnlyAliasDeclaration(ast::Symbol* symbol);
  ast::Node* getTypeOnlyAliasDeclarationEx(ast::Symbol* symbol, ast::SymbolFlags meaning);
  ast::Symbol* getImmediateAliasedSymbol(ast::Symbol* symbol);
  ast::DiagnosticPtr addTypeOnlyDeclarationRelatedInfo(ast::DiagnosticPtr diagnostic, ast::Node* typeOnlyDeclaration,
                                                       std::string_view name);
  void checkSourceFile(ast::SourceFile* sourceFile, bool suggestions, const CheckerStore* firstPass);
  void checkSourceFileBody(ast::SourceFile* sourceFile, SourceFileLinks* links, bool checkUnused,
                           const CheckerStore* firstPass);
  void drainCommittedStoreDiagnostics();

  // Store-mode helpers (M4 step 3b).
  Type* storeTypeById(uint32_t id) const { return store_->types().get(id); }
  Signature* storeSignatureById(uint32_t id) const { return store_->signatures().get(id); }
  uint32_t storeEncodeSymbol(ast::Symbol* sym) {
    TSPP_ASSERT(sym != nullptr, "checker store: cannot encode null symbol");
    if (sym == unknownSymbol_) {
      return kExtraSymbolBit;
    }
    if (StoreKey sk = store_->symbolKey(sym); sk.valid()) {
      TSPP_ASSERT(sk.key + 1 < kExtraSymbolBit, "checker store: AST symbol key overflow");
      store_->setAstSymbol(sk.key, sym);
      return sk.key + 1;
    }
    auto [it, inserted] = extraSymbolIds_.try_emplace(sym, 0);
    if (inserted) {
      it->second = store_->extraSymbolIndex(sym);
      TSPP_ASSERT(it->second < kExtraSymbolBit, "checker store: extra symbol id overflow");
    }
    return kExtraSymbolBit | it->second;
  }
  ast::Symbol* storeDecodeSymbol(uint32_t encoded) const {
    TSPP_ASSERT(encoded != 0, "checker store: cannot decode 0 symbol");
    if ((encoded & kExtraSymbolBit) != 0) [[unlikely]] {
      uint32_t idx = encoded & ~kExtraSymbolBit;
      return idx == 0 ? unknownSymbol_ : store_->extraSymbol(idx);
    }
    return store_->astSymbol(encoded - 1);
  }
  uint32_t readStoreCell(const store::SharedTable& table, StoreKey sk) {
    if (activeTask_ != nullptr) {
      return activeTask_->read(table, sk.file, sk.key);
    }
    if (hasCommittedToStore_) {
      return store::cellValue(table.load(sk.key));
    }
    return 0;
  }
  bool isStoreResolvedSignatureBypassed(const ast::Node* node) const {
    if (!storeBypassResolvedSignatures_.empty()) [[unlikely]] {
      return std::ranges::find(storeBypassResolvedSignatures_, node) != storeBypassResolvedSignatures_.end();
    }
    return false;
  }
  bool isStoreValueSymbolTypeBypassed(const ast::Symbol* symbol) const {
    if (!storeBypassValueSymbolTypes_.empty()) [[unlikely]] {
      return std::ranges::find(storeBypassValueSymbolTypes_, symbol) != storeBypassValueSymbolTypes_.end();
    }
    return false;
  }
  Type* tryGetCachedValueSymbolType(ast::Symbol* symbol) {
    if ((activeTask_ != nullptr || hasCommittedToStore_) && !isStoreValueSymbolTypeBypassed(symbol)) {
      if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
        if (uint32_t id = readStoreCell(store_->valueSymbolTypes(), sk); id != 0) {
          return storeTypeById(id);
        }
      }
    }
    const ValueSymbolLinks* links = valueSymbolLinks_.tryGet(symbol);
    return links != nullptr ? loadField(links->resolvedType) : nullptr;
  }
  // The task declaring a generic alias publishes its instantiation map after the parameter list.
  // Recursive aliases can reach this lookup before that task has finished.
  std::span<Type* const> cachedTypeAliasParameters(ast::Symbol* symbol) const {
    const TypeAliasLinks* links = typeAliasLinks_.tryGet(symbol);
    return links != nullptr && loadField(links->instantiations) != nullptr ? links->typeParameters
                                                                           : std::span<Type* const>{};
  }
  Type* tryGetCachedTypeAliasType(ast::Symbol* symbol) {
    if (activeTask_ != nullptr || hasCommittedToStore_) {
      if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
        if (uint32_t id = readStoreCell(store_->typeAliases(), sk); id != 0) {
          return storeTypeById(id);
        }
      }
    }
    const TypeAliasLinks* links = typeAliasLinks_.tryGet(symbol);
    return links != nullptr ? loadField(links->declaredType) : nullptr;
  }
  ast::Symbol* tryGetCachedAliasTarget(ast::Symbol* symbol) {
    if (activeTask_ != nullptr || hasCommittedToStore_) {
      if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
        if (uint32_t id = readStoreCell(store_->aliasTargets(), sk); id != 0) {
          return storeDecodeSymbol(id);
        }
      }
    }
    const AliasSymbolLinks* links = aliasSymbolLinks_.tryGet(symbol);
    return links != nullptr ? loadField(links->aliasTarget) : nullptr;
  }
  // Records in the task's table a result this task found on the links instead of computing it. Store tasks that share
  // links skip this: the result may come from another task that has not committed yet, and an entry here with no
  // diagnostics could reach the store first and drop the diagnostics the computing task recorded.
  void recordLinkedResult(store::SharedTable& table, store::FileId file, store::Key key, uint32_t id) {
    if (!shareInstantiationMaps_) {
      activeTask_->writeWithPayloads(table, file, key, id, {});
    }
  }
  Type* tryGetCachedTypeNode(ast::Node* node) {
    if (activeTask_ != nullptr || hasCommittedToStore_) {
      if (StoreKey sk = store_->nodeKey(node); sk.valid()) {
        if (uint32_t id = readStoreCell(store_->typeNodes(), sk); id != 0) {
          return storeTypeById(id);
        }
      }
    }
    TypeNodeLinks* links = typeNodeLinks_.tryGet(node);
    if (links == nullptr) {
      return nullptr;
    }
    if (shareInstantiationMaps_) {
      // Another task may be computing it; its result is published before it lets go of the claim.
      if (Type* t = std::atomic_ref(links->resolvedType).load(std::memory_order_acquire); t != nullptr) {
        return t;
      }
      if (links->claim.load(std::memory_order_acquire) != 0 && !holdsClaim(&links->claim)) {
        waitForClaim(&links->claim, [&] { return links->claim.load(std::memory_order_acquire) == 0; });
      }
      return std::atomic_ref(links->resolvedType).load(std::memory_order_acquire);
    }
    return links->resolvedType;
  }
  Type* tryGetCachedExprType(ast::Node* node) {
    if (activeTask_ != nullptr || hasCommittedToStore_) {
      if (StoreKey sk = store_->nodeKey(node); sk.valid()) {
        if (uint32_t id = readStoreCell(store_->exprTypes(), sk); id != 0) {
          return storeTypeById(id);
        }
      }
    }
    const TypeNodeLinks* links = typeNodeLinks_.tryGet(node);
    return links != nullptr ? loadField(links->resolvedType) : nullptr;
  }
  store::SharedTable& resolvedSymbolTableFor(const ast::Node* node) {
    uint64_t raw = node->id.load(std::memory_order_relaxed);
    return ast::denseKeyClass(raw) == static_cast<uint8_t>(ast::DenseNodeClass::TypeNodes)
               ? store_->typeReferenceSymbols()
               : store_->resolvedSymbols();
  }
  ast::Symbol* tryGetCachedResolvedSymbol(ast::Node* node) {
    if (activeTask_ != nullptr || hasCommittedToStore_) {
      if (StoreKey sk = store_->nodeKey(node); sk.valid()) {
        if (uint32_t id = readStoreCell(resolvedSymbolTableFor(node), sk); id != 0) {
          return storeDecodeSymbol(id);
        }
      }
    }
    const SymbolNodeLinks* links = symbolNodeLinks_.tryGet(node);
    return links != nullptr ? loadField(links->resolvedSymbol) : nullptr;
  }
  template <class Compute>
  Type* cachedTypeNode(ast::Node* node, Compute&& compute) {
    if (shareInstantiationMaps_ && activeTask_ != nullptr && store_->nodeKey(node).valid()) {
      TypeNodeLinks* links = typeNodeLinks_.get(node);
      // If waiting would never end, compute without the claim and do not publish.
      return withClaimOr(
          links->claim,
          [&] {
            Type* t = cachedTypeNodeInStore(node, compute);
            Type* expected = nullptr;
            std::atomic_ref(links->resolvedType)
                .compare_exchange_strong(expected, t, std::memory_order_acq_rel, std::memory_order_acquire);
            return t;
          },
          [&] { return cachedTypeNodeInStore(node, compute); });
    }
    return cachedTypeNodeInStore(node, compute);
  }
  template <class Compute>
  Type* cachedTypeNodeInStore(ast::Node* node, Compute&& compute) {
    if (activeTask_ != nullptr) {
      if (StoreKey sk = store_->nodeKey(node); sk.valid()) {
        if (uint32_t id = activeTask_->read(store_->typeNodes(), sk.file, sk.key); id != 0) {
          return storeTypeById(id);
        }
        if (const TypeNodeLinks* links = typeNodeLinks_.tryGet(node); links != nullptr) {
          if (Type* published = loadField(links->resolvedType); published != nullptr) {
            recordLinkedResult(store_->typeNodes(), sk.file, sk.key, published->id);
            return published;
          }
        }
        TSPP_CENSUS_NODE_MISS(TypeNode, node);
        store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
        Type* t = compute();
        if (uint32_t existing = activeTask_->read(store_->typeNodes(), sk.file, sk.key); existing != 0) {
          return storeTypeById(existing);
        }
        activeTask_->writeWithPayloads(store_->typeNodes(), sk.file, sk.key, t->id, frame.peek());
        frame.commitAndDrop();
        return t;
      }
    } else if (hasCommittedToStore_) [[unlikely]] {
      if (StoreKey sk = store_->nodeKey(node); sk.valid()) {
        if (uint32_t id = store::cellValue(store_->typeNodes().load(sk.key)); id != 0) {
          return storeTypeById(id);
        }
      }
    }
    TypeNodeLinks* links = typeNodeLinks_.get(node);
    if (links->resolvedType == nullptr) {
      TSPP_CENSUS_NODE_MISS(TypeNode, node);
      links->resolvedType = compute();
    }
    return links->resolvedType;
  }
  template <class Compute>
  Type* cachedValueSymbolType(ast::Symbol* symbol, Compute&& compute) {
    return cachedValueSymbolTypeInStore(symbol, compute);
  }
  template <class Compute>
  Type* cachedValueSymbolTypeInStore(ast::Symbol* symbol, Compute&& compute) {
    if (!isStoreValueSymbolTypeBypassed(symbol)) {
      if (activeTask_ != nullptr) {
        if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
          if (uint32_t id = activeTask_->read(store_->valueSymbolTypes(), sk.file, sk.key); id != 0) {
            return storeTypeById(id);
          }
          if (const ValueSymbolLinks* links = valueSymbolLinks_.tryGet(symbol); links != nullptr) {
            if (Type* published = loadField(links->resolvedType); published != nullptr) {
              recordLinkedResult(store_->valueSymbolTypes(), sk.file, sk.key, published->id);
              return published;
            }
          }
          store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
          Type* t = compute();
          if (uint32_t existing = activeTask_->read(store_->valueSymbolTypes(), sk.file, sk.key); existing != 0) {
            return storeTypeById(existing);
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
      links->resolvedType = compute();
    }
    return links->resolvedType;
  }
  template <class Compute>
  Type* cachedDeclaredType(ast::Symbol* symbol, Compute&& compute) {
    if (activeTask_ != nullptr) {
      if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
        if (uint32_t id = activeTask_->read(store_->declaredTypes(), sk.file, sk.key); id != 0) {
          return storeTypeById(id);
        }
        if (DeclaredTypeLinks* links = declaredTypeLinks_.tryGet(symbol); links != nullptr) {
          if (Type* published = loadPublished(links->declaredType); published != nullptr) {
            recordLinkedResult(store_->declaredTypes(), sk.file, sk.key, published->id);
            return published;
          }
        }
        TSPP_CENSUS_SYMBOL_MISS(DeclaredType, symbol);
        store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
        Type* t = compute();
        if (uint32_t existing = activeTask_->read(store_->declaredTypes(), sk.file, sk.key); existing != 0) {
          return storeTypeById(existing);
        }
        if (shareInstantiationMaps_) {
          // Other tasks' tables have the type only once this task commits; publish it so they reuse it (a type
          // parameter made twice is two types).
          t = publishOnce(declaredTypeLinks_.get(symbol)->declaredType, t);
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
      links->declaredType = compute();
    }
    return links->declaredType;
  }
  template <class Compute>
  ast::Symbol* cachedResolvedSymbol(ast::Node* node, store::SharedTable& table, Compute&& compute) {
    if (activeTask_ != nullptr) {
      if (StoreKey sk = store_->nodeKey(node); sk.valid()) {
        if (uint32_t id = activeTask_->read(table, sk.file, sk.key); id != 0) {
          return storeDecodeSymbol(id);
        }
        if (const SymbolNodeLinks* links = symbolNodeLinks_.tryGet(node)) {
          if (ast::Symbol* sym = loadField(links->resolvedSymbol)) {
            recordLinkedResult(table, sk.file, sk.key, storeEncodeSymbol(sym));
            return sym;
          }
        }
        TSPP_CENSUS_NODE_MISS(ResolvedSymbol, node);
        store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
        ast::Symbol* sym = compute();
        if (sym != nullptr) {
          if (uint32_t existing = activeTask_->read(table, sk.file, sk.key); existing != 0) {
            return storeDecodeSymbol(existing);
          }
          if (shareInstantiationMaps_) {
            // This task's table reaches the others only when it commits, but they can already see the type this
            // symbol leads to. Without the symbol they would skip checks on the node, such as its type arguments'
            // constraints.
            sym = publishOnce(symbolNodeLinks_.get(node)->resolvedSymbol, sym);
          }
          activeTask_->writeWithPayloads(table, sk.file, sk.key, storeEncodeSymbol(sym), frame.peek());
          frame.commitAndDrop();
        }
        return sym;
      }
    } else if (hasCommittedToStore_) [[unlikely]] {
      if (StoreKey sk = store_->nodeKey(node); sk.valid()) {
        if (uint32_t id = store::cellValue(table.load(sk.key)); id != 0) {
          return storeDecodeSymbol(id);
        }
      }
    }
    SymbolNodeLinks* links = symbolNodeLinks_.get(node);
    if (ast::Symbol* sym = loadField(links->resolvedSymbol)) {
      return sym;
    }
    TSPP_CENSUS_NODE_MISS(ResolvedSymbol, node);
    ast::Symbol* sym = compute();
    storeField(links->resolvedSymbol, sym);
    return sym;
  }
  void checkSourceElements(std::span<ast::Node* const> nodes);
  bool checkSourceElement(ast::Node* node);
  void checkSourceElementWorker(ast::Node* node);
  bool checkSourceElementUnreachable(ast::Node* node);
  bool isSourceElementUnreachable(ast::Node* node);
  void checkDeferredNodes(ast::SourceFile* sourceFile, const CheckerStore* firstPass);
  void checkJSDocComments(ast::Node* node);
  void checkJSDocComment(ast::Node* node);
  ast::Symbol* resolveJSDocMemberName(ast::Node* name);
  void checkNodeDeferred(ast::Node* node);
  void checkJSDocType(ast::Node* node);
  void checkJSDocTypeIsInJsFile(ast::Node* node);
  void checkTypeParameter(ast::Node* node);
  void checkTypeParameterDeferred(ast::Node* node);
  bool shouldCheckErasableSyntax(ast::Node* node);
  void checkParameter(ast::Node* node);
  void checkPropertyDeclaration(ast::Node* node);
  void checkPropertySignature(ast::Node* node);
  void checkSignatureDeclaration(ast::Node* node);
  void checkMethodDeclaration(ast::Node* node);
  void checkClassStaticBlockDeclaration(ast::Node* node);
  void checkConstructorDeclaration(ast::Node* node);
  void checkAccessorDeclaration(ast::Node* node);
  ast::Node* findFirstSuperCall(ast::Node* node);
  void checkTypeQuery(ast::Node* node);
  void checkTypeLiteral(ast::Node* node);
  void checkTemplateLiteralType(ast::Node* node);
  void checkImportType(ast::Node* node);
  core::ResolutionMode getResolutionModeOverride(ast::Node* node, bool reportErrors);
  void checkObjectTypeForDuplicateDeclarations(ast::Node* node, bool checkPrivateNames);
  void reportDuplicateMemberErrors(ast::Node* node, std::string_view name, bool checkStatic, bool isStatic,
                                   const diagnostics::Message& message);
  void checkFunctionDeclaration(ast::Node* node);
  void checkFunctionOrMethodDeclaration(ast::Node* node);
  void checkFunctionOrConstructorSymbol(ast::Symbol* symbol);
  void checkFunctionOrConstructorSymbolWorker(ast::Symbol* symbol);
  ast::ModifierFlags getEffectiveDeclarationFlags(ast::Node* n, ast::ModifierFlags flagsToCheck);
  bool isImplementationCompatibleWithOverload(Signature* implementation, Signature* overload);
  void checkAllCodePathsInNonVoidFunctionReturnOrThrow(ast::Node* fn, Type* returnType);
  bool isUnwrappedReturnTypeUndefinedVoidOrAny(ast::Node* fn, Type* returnType);
  void checkBlock(ast::Node* node);
  void checkIfStatement(ast::Node* node);
  void checkTestingKnownTruthyCallableOrAwaitableOrEnumMemberType(ast::Node* condExpr, Type* condType, ast::Node* body);
  void checkDoStatement(ast::Node* node);
  void checkWhileStatement(ast::Node* node);
  void checkForStatement(ast::Node* node);
  void checkForOfStatement(ast::Node* node);
  void checkBreakOrContinueStatement(ast::Node* node);
  void checkReturnStatement(ast::Node* node);
  void checkReturnExpression(ast::Node* container, Type* unwrappedReturnType, ast::Node* node, ast::Node* expr,
                             Type* exprType, bool inConditionalExpression);
  void checkWithStatement(ast::Node* node);
  void checkSwitchStatement(ast::Node* node);
  void checkLabeledStatement(ast::Node* node);
  void checkThrowStatement(ast::Node* node);
  void checkTryStatement(ast::Node* node);
  void checkCatchClause(ast::Node* node);
  void checkTypeParameterListsIdentical(ast::Symbol* symbol);
  void checkIndexConstraints(Type* t, ast::Symbol* symbol, bool isStaticIndex);
  void checkIndexConstraintForProperty(Type* t, ast::Symbol* prop, Type* propNameType, Type* propType);
  void checkIndexConstraintForIndexSignature(Type* t, IndexInfo* checkInfo);
  void checkClassOrInterfaceForDuplicateIndexSignatures(ast::Node* node);
  void checkTypeForDuplicateIndexSignatures(ast::Node* node);
  void checkInterfaceDeclaration(ast::Node* node);
  bool checkInheritedPropertiesAreIdentical(Type* t, ast::Node* typeNode);
  bool isPropertyIdenticalTo(ast::Symbol* sourceProp, ast::Symbol* targetProp);
  void checkEnumDeclaration(ast::Node* node);
  void checkEnumMember(ast::Node* node);
  void checkModuleDeclaration(ast::Node* node);
  void checkImportAttributesType(ast::Node* attributes);
  Type* getTypeOfModuleDeclarationImportAttributes(ast::Node* attributes);
  Type* getTypeOfModuleImportAttributes(ast::Symbol* symbol);
  std::string_view getIsolatedModulesLikeFlagName() const;
  void checkModuleAugmentationElement(ast::Node* node);
  void checkImportDeclaration(ast::Node* node);
  bool checkExternalImportOrExportDeclaration(ast::Node* node);
  void checkImportBinding(ast::Node* node);
  void checkModuleExportName(ast::Node* name, bool allowStringLiteral);
  void checkImportAttributes(ast::Node* declaration);
  Type* getTypeFromImportAttributes(ast::Node* node);
  Type* checkImportAttributesExpression(ast::Node* node);
  Type* checkMetaPropertyKeyword(ast::Node* node);
  Type* getImportAttributesTypeForModuleSpecifier(ast::Node* moduleSpecifier);
  void checkImportEqualsDeclaration(ast::Node* node);
  void checkExportDeclaration(ast::Node* node);
  void checkExternalModuleNameInGlobalScope(ast::Node* node);
  void checkExportSpecifier(ast::Node* node);
  void checkExportAssignment(ast::Node* node);
  void checkExternalModuleExports(ast::Node* node);
  bool hasExportedMembersOfKind(ast::Symbol* moduleSymbol, ast::SymbolFlags kind);
  bool hasShadowedNamespace(ast::Symbol* symbol);
  void checkNamespaceExportDeclaration(ast::Node* node);
  void checkAliasSymbol(ast::Node* node);
  Type* getGlobalImportAttributesTypeChecked();
  Type* getGlobalAbstractModuleSourceType();
  void checkTypeReferenceNode(ast::Node* node);
  void checkTypeReferenceOrImport(ast::Node* node);
  void checkArrayType(ast::Node* node);
  void checkThisType(ast::Node* node);
  void checkTypeOperator(ast::Node* node);
  void checkUnionOrIntersectionType(ast::Node* node);
  void checkTypeAliasDeclaration(ast::Node* node);
  void checkTypeNameIsReserved(ast::Node* name, const diagnostics::Message& message);

  // checker_2.cpp (checker.go lines ~5900..~14260: variables, expressions, binary/unary/conditional, identifiers)
  void checkMissingDeclaration(ast::Node* node);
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
  // Promises and awaited types.
  Type* getPromisedTypeOfPromise(Type* t);
  Type* getPromisedTypeOfPromiseEx(Type* t, ast::Node* errorNode, Type** thisTypeForErrorOut);
  Type* getTypeOfFirstParameterOfSignature(Signature* signature);
  Type* getTypeOfFirstParameterOfSignatureWithFallback(Signature* signature, Type* fallbackType);
  Type* checkAwaitedType(Type* t, bool withAlias, ast::Node* errorNode, const diagnostics::Message* diagnosticMessage);
  Type* getAwaitedType(Type* t);
  Type* getAwaitedTypeEx(Type* t, ast::Node* errorNode, const diagnostics::Message* diagnosticMessage,
                         const std::vector<std::string>& args);
  Type* getAwaitedTypeNoAlias(Type* t);
  Type* getAwaitedTypeNoAliasEx(Type* t, ast::Node* errorNode, const diagnostics::Message* diagnosticMessage,
                                const std::vector<std::string>& args);
  bool isAwaitedTypeInstantiation(Type* t);
  bool isAwaitedTypeNeeded(Type* t);
  Type* createAwaitedTypeIfNeeded(Type* t);
  Type* tryCreateAwaitedType(Type* t);
  Type* unwrapAwaitedType(Type* t);
  bool isThenableType(Type* t);
  Type* getAwaitedTypeOfPromise(Type* t);
  Type* getAwaitedTypeOfPromiseEx(Type* t, ast::Node* errorNode, const diagnostics::Message* diagnosticMessage,
                                  const std::vector<std::string>& args);
  Type* createPromiseType(Type* promisedType);
  Type* createPromiseLikeType(Type* promisedType);
  Type* createPromiseReturnType(ast::Node* fn, Type* promisedType);
  ast::Symbol* getGlobalPromiseConstructorSymbol();
  Type* getNarrowableTypeForReference(Type* t, ast::Node* reference, CheckMode checkMode);
  bool isConstraintPosition(Type* t, ast::Node* node);
  bool isGenericTypeWithUnionConstraint(Type* t);
  bool isGenericTypeWithoutNullableConstraint(Type* t);
  bool hasContextualTypeWithNoGenericTypes(ast::Node* node, CheckMode checkMode);
  Type* getQuickTypeOfExpression(ast::Node* node);
  Type* getReturnTypeOfSingleNonGenericSignatureOfCallChain(ast::Node* expr);
  Type* getReturnTypeOfSingleNonGenericSignature(Type* funcType, SignatureKind kind);
  Type* checkNonNullExpression(ast::Node* node);
  Type* checkNonNullType(Type* t, ast::Node* node);
  Type* checkNonNullTypeWithReporter(Type* t, ast::Node* node, void (Checker::*reportError)(ast::Node*, TypeFacts));
  Type* checkNonNullNonVoidType(Type* t, ast::Node* node);
  void reportObjectPossiblyNullOrUndefinedError(ast::Node* node, TypeFacts facts);
  void reportCannotInvokePossiblyNullOrUndefinedError(ast::Node* node, TypeFacts facts);
  Type* checkExpressionCached(ast::Node* node);
  Type* checkExpressionCachedEx(ast::Node* node, CheckMode checkMode);
  Type* checkExpressionWithContextualType(ast::Node* node, Type* contextualType, InferenceContext* inferenceContext,
                                          CheckMode checkMode);
  ast::Node* getContextNode(ast::Node* node);
  Type* checkExpression(ast::Node* node);
  Type* checkExpressionEx(ast::Node* node, CheckMode checkMode);
  void checkConstEnumAccess(ast::Node* node, Type* t);
  Type* checkExpressionWorker(ast::Node* node, CheckMode checkMode);
  Type* checkTemplateExpression(ast::Node* node);
  bool isTemplateLiteralContextualType(Type* t);
  Type* checkRegularExpressionLiteral(ast::Node* node);
  Type* checkQualifiedName(ast::Node* node, CheckMode checkMode);
  Type* checkIndexedAccess(ast::Node* node, CheckMode checkMode);
  Type* checkElementAccessChain(ast::Node* node, CheckMode checkMode);
  Type* checkElementAccessExpression(ast::Node* node, Type* exprType, CheckMode checkMode);
  Type* checkImportCallExpression(ast::Node* node);
  void checkDynamicImportExtensionRewriting(ast::Node* node);
  Type* checkCallExpression(ast::Node* node, CheckMode checkMode);
  void checkDeprecatedSignature(Signature* sig, ast::Node* node);
  ast::DiagnosticPtr addDeprecatedSuggestionWithSignature(ast::Node* location, ast::Node* declaration,
                                                          std::string_view deprecatedEntity,
                                                          const std::string& signatureString);
  bool isSymbolOrSymbolForCall(ast::Node* node);
  Signature* resolveSignature(ast::Node* node, std::vector<Signature*>* candidatesOutArray, CheckMode checkMode);
  Signature* resolveCallExpression(ast::Node* node, std::vector<Signature*>* candidatesOutArray, CheckMode checkMode);
  Signature* resolveNewExpression(ast::Node* node, std::vector<Signature*>* candidatesOutArray, CheckMode checkMode);
  Signature* resolveUntypedCall(ast::Node* node);
  Signature* resolveErrorCall(ast::Node* node);
  bool isUntypedFunctionCall(Type* funcType, Type* apparentType, size_t numCallSignatures,
                             size_t numConstructSignatures);
  ast::DiagnosticPtr invocationErrorDetails(ast::Node* errorTarget, Type* apparentType, SignatureKind kind);
  void invocationError(ast::Node* errorTarget, Type* apparentType, SignatureKind kind,
                       ast::DiagnosticPtr relatedInfo = nullptr);
  void invocationErrorRecovery(Type* apparentType, SignatureKind kind, const ast::DiagnosticPtr& diagnostic);
  Signature* resolveCall(ast::Node* node, std::span<Signature* const> signatures,
                         std::vector<Signature*>* candidatesOutArray, CheckMode checkMode,
                         SignatureFlags callChainFlags, const diagnostics::Message* headMessage);
  Signature* getOptionalCallSignature(Signature* signature, SignatureFlags callChainFlags);
  std::vector<Signature*> reorderCandidates(std::span<Signature* const> signatures, SignatureFlags callChainFlags);
  Signature* chooseOverload(CallState& s, Relation* relation);
  bool hasCorrectTypeArgumentArity(Signature* candidate, std::span<ast::Node* const> typeArguments);
  std::optional<std::vector<Type*>> checkTypeArguments(Signature* signature,
                                                       std::span<ast::Node* const> typeArgumentNodes, bool reportErrors,
                                                       const diagnostics::Message* headMessage);
  bool hasCorrectArity(ast::Node* node, std::span<ast::Node* const> args, Signature* signature,
                       bool signatureHelpTrailingComma);
  bool isSignatureApplicable(ast::Node* node, std::span<ast::Node* const> args, Signature* signature,
                             Relation* relation, CheckMode checkMode, bool reportErrors,
                             std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  void maybeAddMissingAwaitInfo(ast::Node* errorNode, Type* source, Type* target, Relation* relation, bool reportErrors,
                                std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  ast::Node* getThisArgumentOfCall(ast::Node* node);
  Type* getThisArgumentType(ast::Node* node);
  ast::Node* getEffectiveCheckNode(ast::Node* argument);
  Signature* getCandidateForOverloadFailure(ast::Node* node, std::span<Signature*> candidates,
                                            std::span<ast::Node* const> args, bool hasCandidatesOutArray,
                                            CheckMode checkMode);
  std::vector<Type*> inferTypeArguments(ast::Node* node, Signature* signature, std::span<ast::Node* const> args,
                                        CheckMode checkMode, InferenceContext* context);
  Signature* inferSignatureInstantiationForOverloadFailure(ast::Node* node, std::span<Type* const> typeParameters,
                                                           Signature* candidate, std::span<ast::Node* const> args,
                                                           CheckMode checkMode);
  Signature* createUnionOfSignaturesForOverloadFailure(std::span<Signature* const> candidates);
  ast::Symbol* createCombinedSymbolFromTypes(std::span<ast::Symbol* const> sources, std::span<Type* const> types);
  ast::Symbol* createCombinedSymbolForOverloadFailure(std::span<ast::Symbol* const> sources, Type* t);
  Type* tryGetRestTypeOfSignature(Signature* signature);
  Signature* pickLongestCandidateSignature(ast::Node* node, std::span<Signature*> candidates,
                                           std::span<ast::Node* const> args, CheckMode checkMode);
  int32_t getLongestCandidateIndex(std::span<Signature* const> candidates, int32_t argsCount);
  std::vector<Type*> getTypeArgumentsFromNodes(std::span<ast::Node* const> typeArgumentNodes,
                                               std::span<Type* const> typeParameters);
  void reportCallResolutionErrors(ast::Node* node, CallState& s, std::span<Signature* const> signatures,
                                  const diagnostics::Message* headMessage);
  void addImplementationSuccessElaboration(CallState& s, Signature* failed, ast::DiagnosticPtr& diagnostic);
  ast::DiagnosticPtr getArgumentArityError(ast::Node* node, std::span<Signature* const> signatures,
                                           std::span<ast::Node* const> args, const diagnostics::Message* headMessage);
  bool isPromiseResolveArityError(ast::Node* node);
  ast::Symbol* getGlobalPromiseConstructorSymbolOrNil();
  ast::DiagnosticPtr getTypeArgumentArityError(ast::Node* node, std::span<Signature* const> signatures,
                                               std::span<ast::Node* const> typeArguments,
                                               const diagnostics::Message* headMessage);
  Type* checkFunctionExpressionOrObjectLiteralMethod(ast::Node* node, CheckMode checkMode);
  void contextuallyCheckFunctionExpressionOrObjectLiteralMethod(ast::Node* node, CheckMode checkMode);
  void checkFunctionExpressionOrObjectLiteralMethodDeferred(ast::Node* node);
  void inferFromAnnotatedParametersAndReturn(Signature* sig, Signature* context, InferenceContext* inferenceContext);
  Signature* getContextualSignature(ast::Node* node);
  Signature* createUnionSignature(Signature* sig, std::span<Signature* const> unionSignatures);
  Signature* getContextualCallSignature(Type* t, ast::Node* node);
  Signature* getIntersectedSignatures(std::span<Signature* const> signatures);
  bool isAritySmaller(Signature* signature, ast::Node* target);
  void assignContextualParameterTypes(Signature* sig, Signature* context);
  void assignNonContextualParameterTypes(Signature* signature);
  void assignParameterType(ast::Symbol* parameter, Type* contextualType);
  bool isContextSensitive(ast::Node* node);
  bool isContextSensitiveFunctionOrObjectLiteralMethod(ast::Node* node);
  Type* checkPropertyAccessChain(ast::Node* node, CheckMode checkMode);
  Type* checkPropertyAccessExpression(ast::Node* node, CheckMode checkMode, bool writeOnly);
  Type* checkPropertyAccessExpressionOrQualifiedName(ast::Node* node, ast::Node* left, Type* leftType, ast::Node* right,
                                                     CheckMode checkMode, bool writeOnly);
  Type* getFlowTypeOfAccessExpression(ast::Node* node, ast::Symbol* prop, Type* propType, ast::Node* errorNode,
                                      CheckMode checkMode);
  Type* getFlowTypeOfProperty(ast::Node* reference, ast::Symbol* prop);
  Type* getTypeOfPropertyInBaseClass(ast::Symbol* property);
  bool isMethodAccessForCall(ast::Node* node);
  ast::Symbol* lookupSymbolForPrivateIdentifierDeclaration(std::string_view propName, ast::Node* location);
  ast::Symbol* getPrivateIdentifierPropertyOfType(Type* leftType, ast::Symbol* lexicallyScopedIdentifier);
  bool checkPrivateIdentifierPropertyAccess(Type* leftType, ast::Node* right, ast::Symbol* lexicallyScopedIdentifier);
  void reportNonexistentProperty(ast::Node* propNode, Type* containingType, bool isUncheckedJS);
  std::string_view getSuggestedLibForNonExistentProperty(std::string_view missingProperty, Type* containingType);
  ast::Symbol* getSuggestedSymbolForNonexistentProperty(ast::Node* name, Type* containingType);
  Type* checkObjectLiteral(ast::Node* node, CheckMode checkMode);
  void checkContextualDeprecations(ast::Node* node);
  void checkDeprecatedProperty(ast::Node* name, Type* contextualType);
  void checkSpreadPropOverrides(Type* t, ast::SymbolTable* props, ast::Node* spread);
  Type* getSpreadType(Type* left, Type* right, ast::Symbol* symbol, ObjectFlags objectFlags, bool readonly);
  IndexInfo* getIndexInfoWithReadonly(IndexInfo* info, bool readonly);
  bool isValidSpreadType(Type* t);
  bool isNonGenericObjectType(Type* t);
  Type* tryMergeUnionOfObjectTypeAndEmptyObject(Type* t, bool readonly);
  bool isSpreadableProperty(ast::Symbol* prop);
  ast::Symbol* getSpreadSymbol(ast::Symbol* prop, bool readonly);
  bool isEmptyObjectTypeOrSpreadsIntoEmptyObject(Type* t);
  Type* checkPropertyAssignment(ast::Node* node, CheckMode checkMode);
  Type* checkShorthandPropertyAssignment(ast::Node* node, bool inDestructuringPattern, CheckMode checkMode);
  Type* checkObjectLiteralMethod(ast::Node* node, CheckMode checkMode);
  Type* checkExpressionForMutableLocation(ast::Node* node, CheckMode checkMode);
  Type* checkArrayLiteral(ast::Node* node, CheckMode checkMode);
  Type* createArrayLiteralType(Type* t);
  Type* cloneTypeReference(Type* source);
  Type* getTypeOfPropertyOfContextualType(Type* t, std::string_view name);
  Type* getTypeOfPropertyOfContextualTypeEx(Type* t, std::string_view name, Type* nameType);
  Type* getTypeOfPropertyOfContextualTypeWorker(Type* t, std::string_view name, Type* nameType);
  Type* getTypeOfConcretePropertyOfContextualType(Type* t, std::string_view name);
  Type* getTypeFromIndexInfosOfContextualType(Type* t, std::string_view name, Type* nameType);
  void appendContextualPropertyTypeConstituent(std::vector<Type*>& types, Type* t);
  Type* getLiteralTypeFromPropertyName(ast::Node* name);
  Type* getContextualTypeForElementExpression(Type* t, int32_t index, int32_t length, int32_t firstSpreadIndex,
                                              int32_t lastSpreadIndex);
  std::pair<int32_t, int32_t> getSpreadIndices(ast::Node* node);
  Type* checkParenthesizedExpression(ast::Node* node, CheckMode checkMode);
  void checkCollisionsForDeclarationName(ast::Node* node, ast::Node* name);
  void checkCollisionWithRequireExportsInGeneratedCode(ast::Node* node, ast::Node* name);
  void checkCollisionWithGlobalObjectInGeneratedCode(ast::Node* node, ast::Node* name);
  bool needCollisionCheckForIdentifier(ast::Node* node, ast::Node* identifier, std::string_view name);
  Type* checkTypeOfExpression(ast::Node* node);
  Type* checkNonNullChain(ast::Node* node);
  Type* checkMetaProperty(ast::Node* node);
  Type* checkNewTargetMetaProperty(ast::Node* node);
  Type* checkImportMetaProperty(ast::Node* node);
  Type* checkNonNullAssertion(ast::Node* node);
  Type* checkVoidExpression(ast::Node* node);
  Type* checkPrefixUnaryExpression(ast::Node* node);
  Type* checkPostfixUnaryExpression(ast::Node* node);
  Type* getUnaryResultType(Type* operandType);
  Type* checkConditionalExpression(ast::Node* node, CheckMode checkMode);
  Type* checkTruthinessExpression(ast::Node* node, CheckMode checkMode);
  Type* checkExpressionWithTypeArguments(ast::Node* node);
  Type* getInstantiationExpressionType(Type* exprType, ast::Node* node);
  Type* checkSatisfiesExpression(ast::Node* node);
  Type* checkPrivateIdentifierExpression(ast::Node* node);
  ast::Symbol* getSymbolForPrivateIdentifierExpression(ast::Node* node);
  Type* checkSuperExpression(ast::Node* node);
  bool isInConstructorArgumentInitializer(ast::Node* node, ast::Node* constructorDecl);
  Type* checkThisExpression(ast::Node* node);
  Type* tryGetThisTypeAt(ast::Node* node);
  Type* tryGetThisTypeAtEx(ast::Node* node, bool includeGlobalThis, ast::Node* container);
  bool isInParameterInitializerBeforeContainingFunction(ast::Node* node);
  void checkThisInStaticClassFieldInitializerInDecoratedClass(ast::Node* thisExpression, ast::Node* container);
  void checkThisBeforeSuper(ast::Node* node, ast::Node* container, const diagnostics::Message& diagnosticMessage);
  bool classDeclarationExtendsNull(ast::Node* classDecl);
  Type* checkAssertion(ast::Node* node, CheckMode checkMode);
  void checkAssertionDeferred(ast::Node* node);
  bool isValidConstAssertionArgument(ast::Node* node);
  bool isInlineImportAttributes(ast::Node* node);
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
  bool isDeprecatedDeclaration(ast::Node* declaration);
  ast::DiagnosticPtr addDeprecatedSuggestion(ast::Node* location, std::span<ast::Node* const> declarations,
                                             std::string_view deprecatedEntity);
  ast::DiagnosticPtr addDeprecatedSuggestionWorker(std::span<ast::Node* const> declarations,
                                                   ast::DiagnosticPtr diagnostic);
  bool isDeprecatedSymbol(ast::Symbol* symbol);
  bool hasParseDiagnostics(const ast::SourceFile* sourceFile) const;
  ast::Symbol* newSymbol(ast::SymbolFlags flags, std::string_view name);
  ast::Symbol* newSymbolEx(ast::SymbolFlags flags, std::string_view name, ast::CheckFlags checkFlags);
  ast::Symbol* newParameter(std::string_view name, Type* t);
  ast::Symbol* newProperty(std::string_view name, Type* t);
  ast::Symbol* newSharedDataSymbol(ast::Symbol* source);
  ast::Symbol* createSymbolWithType(ast::Symbol* source, Type* t);
  ast::SymbolTable* getExportsOfSymbol(ast::Symbol* symbol);
  ast::SymbolTable* getMembersOfSymbol(ast::Symbol* symbol);
  ast::SymbolTable* getResolvedMembersOrExportsOfSymbol(ast::Symbol* symbol,
                                                        MembersOrExportsResolutionKind resolutionKind);
  ast::Symbol* lateBindMember(ast::Symbol* parent, ast::SymbolTable* earlySymbols, ast::SymbolTable* lateSymbols,
                              ast::Node* decl);
  void lateBindIndexSignature(ast::Symbol* parent, ast::SymbolTable* earlySymbols, ast::SymbolTable* lateSymbols,
                              ast::Node* decl);
  void addDeclarationToLateBoundSymbol(ast::Symbol* symbol, ast::Node* member, ast::SymbolFlags symbolFlags);
  ast::SymbolTable* combineSymbolTables(ast::SymbolTable* first, ast::SymbolTable* second);
  bool hasLateBindableName(ast::Node* node);
  bool isLateBindableName(ast::Node* node);
  bool hasLateBindableIndexSignature(ast::Node* node);
  bool isLateBindableIndexSignature(ast::Node* node);
  bool isTypeUsableAsIndexSignatureDeclaration(Type* t);
  Type* checkComputedPropertyName(ast::Node* node);
  Type* checkComputedPropertyNameWorker(ast::Node* node, TypeNodeLinks* links);
  void resolveUnionTypeMembers(Type* t);
  std::vector<Signature*> getArrayMemberCallSignatures(Type* t);
  bool isArrayOrTupleSymbol(ast::Symbol* symbol);
  bool isReadonlyArraySymbol(ast::Symbol* symbol);
  std::vector<Signature*> getUnionSignatures(std::span<const std::span<Signature* const>> signatureLists);
  Signature* combineUnionOrIntersectionMemberSignatures(Signature* left, Signature* right, bool isUnion);
  std::vector<ast::Symbol*> combineUnionOrIntersectionParameters(Signature* left, Signature* right, TypeMapper* mapper,
                                                                 bool isUnion);
  ast::Symbol* combineUnionOrIntersectionThisParam(ast::Symbol* left, ast::Symbol* right, TypeMapper* mapper,
                                                   bool isUnion);
  void resolveIntersectionTypeMembers(Type* t);
  void appendSignatures(std::vector<Signature*>& signatures, std::span<Signature* const> newSignatures);
  void appendIndexInfo(std::vector<IndexInfo*>& indexInfos, IndexInfo* newInfo, bool isUnion);
  std::pair<std::vector<bool>, int32_t> findMixins(std::span<Type* const> types);
  Type* includeMixinType(Type* t, std::span<Type* const> types, const std::vector<bool>& mixinFlags, size_t index);
  std::vector<IndexInfo*> getUnionIndexInfos(std::span<Type* const> types);
  ast::Symbol* getTargetOfImportEqualsDeclaration(ast::Node* node);
  Type* resolveExternalModuleTypeByLiteral(ast::Node* name);
  ast::Symbol* getSymbolOfPartOfRightHandSideOfImportEquals(ast::Node* entityName);
  void checkAndReportErrorForResolvingImportAliasToTypeOnlySymbol(ast::Node* node, ast::Symbol* resolved);
  ast::Node* getTypeOnlyDeclarationOfEntityName(ast::Node* name);
  ast::Symbol* getTargetOfImportClause(ast::Node* node);
  ast::Symbol* getTargetOfModuleDefault(ast::Symbol* moduleSymbol, ast::Node* node, bool dontResolveAlias);
  void reportNonDefaultExport(ast::Symbol* moduleSymbol, ast::Node* node);
  ast::Symbol* resolveExportByName(ast::Symbol* moduleSymbol, std::string_view name, ast::Node* sourceNode,
                                   bool dontResolveAlias);
  ast::Symbol* getTargetOfNamespaceImport(ast::Node* node, bool dontRecursivelyResolve);
  ast::Symbol* getTargetOfNamespaceExport(ast::Node* node, bool dontRecursivelyResolve);
  ast::Symbol* getTargetOfImportSpecifier(ast::Node* node);
  ast::Symbol* getExternalModuleMember(ast::Node* node, ast::Node* specifier, bool dontResolveAlias);
  ast::Symbol* getPropertyOfVariable(ast::Symbol* symbol, std::string_view name);
  ast::Symbol* combineValueAndTypeSymbols(ast::Symbol* valueSymbol, ast::Symbol* typeSymbol);
  ast::Symbol* getExportOfModule(ast::Symbol* symbol, std::string_view nameText, ast::Node* specifier,
                                 bool dontResolveAlias);
  bool isOnlyImportableAsDefault(ast::Node* usage, ast::Symbol* resolvedModule, Type* importAttributesType);
  bool canHaveSyntheticDefault(ast::Node* file, ast::Symbol* moduleSymbol, bool dontResolveAlias, ast::Node* usage);
  core::ResolutionMode getEmitSyntaxForModuleSpecifierExpression(ast::Node* usage);
  void errorNoModuleMemberSymbol(ast::Symbol* moduleSymbol, ast::Symbol* targetSymbol, ast::Node* node,
                                 ast::Node* name);
  void reportNonExportedMember(ast::Node* name, std::string_view declarationName, ast::Symbol* moduleSymbol,
                               std::string_view moduleName);
  void reportInvalidImportEqualsExportMember(ast::Node* name, std::string_view declarationName,
                                             std::string_view moduleName);
  ast::Symbol* getTargetOfExportSpecifier(ast::Node* node, ast::SymbolFlags meaning, bool dontResolveAlias);
  ast::Symbol* getTargetOfExportAssignment(ast::Node* node);
  ast::Symbol* getTargetOfBinaryExpression(ast::Node* node);
  ast::Symbol* getTargetOfAliasLikeExpression(ast::Node* expression);
  ast::Symbol* getTargetOfNamespaceExportDeclaration(ast::Node* node);
  ast::Symbol* getTargetOfAccessExpression(ast::Node* node);
  ast::Node* getModuleSpecifierForImportOrExport(ast::Node* node);
  bool markSymbolOfAliasDeclarationIfTypeOnly(ast::Node* aliasDeclaration, ast::Node* exportStarDeclaration);
  ast::Symbol* resolveExternalModuleName(ast::Node* location, ast::Node* moduleReferenceExpression, bool ignoreErrors,
                                         Type* importAttributesType);
  const diagnostics::Message* getCannotResolveModuleNameErrorForSpecificModule(ast::Node* moduleName);
  ast::SourceFile* getExternalModuleFileFromDeclaration(ast::Node* declaration);
  ast::Symbol* resolveExternalModuleNameWorker(ast::Node* location, ast::Node* moduleReferenceExpression,
                                               const diagnostics::Message* moduleNotFoundError, bool ignoreErrors,
                                               bool isForAugmentation, Type* importAttributesType);
  ast::Symbol* resolveExternalModule(ast::Node* location, std::string_view moduleReference,
                                     const diagnostics::Message* moduleNotFoundError, ast::Node* errorNode,
                                     bool isForAugmentation, Type* importAttributesType);
  ast::Symbol* tryResolvePatternAmbientModule(ast::Symbol* resolvedSymbol, std::string_view moduleReference,
                                              Type* importAttributesType);
  std::string getSuggestedImportSource(std::string_view moduleReference, std::string_view tsExtension,
                                       core::ResolutionMode mode);
  std::string_view getSuggestedImportExtension(const tspath::RootedFilePath& extensionlessImportPath);
  void errorOnImplicitAnyModule(bool isError, ast::Node* errorNode, core::ResolutionMode mode,
                                const module::ResolvedModule& resolvedModule, std::string_view moduleReference);
  ast::DiagnosticPtr createModuleNotFoundChain(const module::ResolvedModule& resolvedModule, ast::Node* errorNode,
                                               std::string_view moduleReference, core::ResolutionMode mode,
                                               std::string_view packageName);
  ast::DiagnosticPtr createModeMismatchDetails(ast::SourceFile* sourceFile, ast::Node* errorNode);
  ast::Symbol* tryFindAmbientModule(std::string_view moduleName, bool withAugmentations);
  ast::Symbol* resolveExternalModuleSymbol(ast::Symbol* moduleSymbol, bool dontResolveAlias);
  ast::Symbol* resolveESModuleSymbol(ast::Symbol* moduleSymbol, ast::Node* node, ast::Node* moduleSpecifier,
                                     bool dontRecursivelyResolve);
  bool hasSignatures(Type* t);
  Type* getTypeWithSyntheticDefaultOnly(Type* t, ast::Symbol* symbol, ast::Symbol* originalSymbol,
                                        ast::Node* moduleSpecifier, Type* importAttributesType);
  Type* getTypeWithSyntheticDefaultImportType(Type* t, ast::Symbol* symbol, ast::Symbol* originalSymbol,
                                              ast::Node* moduleSpecifier);
  bool isCommonJSRequire(ast::Node* node);
  Type* createDefaultPropertyWrapperForModule(ast::Symbol* symbol, ast::Symbol* originalSymbol,
                                              ast::Symbol* anonymousSymbol);
  ast::Symbol* cloneTypeAsModuleType(ast::Symbol* symbol, Type* moduleType, ast::Node* referenceParent);
  ast::Symbol* getTargetOfAliasDeclaration(ast::Node* node, bool dontRecursivelyResolve);
  ast::Symbol* tryGetQualifiedNameAsValue(ast::Node* node);
  ast::Symbol* getSuggestedSymbolForNonexistentModule(ast::Node* name, ast::Symbol* targetModule);
  std::string getFullyQualifiedName(ast::Symbol* symbol, ast::Node* containingLocation);
  ast::SymbolTable* getExportsOfModule(ast::Symbol* moduleSymbol);
  std::pair<ast::SymbolTable*, ankerl::unordered_dense::map<std::string, ast::Node*>> getExportsOfModuleWorker(
      ast::Symbol* moduleSymbol);
  ast::Symbol* resolveAlias(ast::Symbol* symbol);
  ast::Symbol* resolveIndirectionAlias(ast::Symbol* source, ast::Symbol* target);
  ast::Symbol* tryResolveAlias(ast::Symbol* symbol);
  ast::Symbol* resolveAliasWithDeprecationCheck(ast::Symbol* symbol, ast::Node* location);
  ast::SymbolFlags getSymbolFlags(ast::Symbol* symbol);
  ast::SymbolFlags getSymbolFlagsEx(ast::Symbol* symbol, bool excludeTypeOnlyMeanings, bool excludeLocalMeanings);
  ast::Node* getDeclarationOfAliasSymbol(ast::Symbol* symbol);
  ast::Symbol* getResolvedTarget(ast::Symbol* symbol);
  ast::Symbol* getSymbolIfSameReference(ast::Symbol* s1, ast::Symbol* s2);
  Type* getTypeOfEnumMember(ast::Symbol* symbol);
  Type* getTypeOfAccessors(ast::Symbol* symbol);
  Type* getWriteTypeOfAccessors(ast::Symbol* symbol);
  Type* getTypeOfAlias(ast::Symbol* symbol);
  ast::Symbol* getParentOfSymbol(ast::Symbol* symbol);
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
  [[gnu::noinline, gnu::cold]] ast::Symbol* getMergedSymbolSlow(ast::Symbol* symbol);
  void recordMergedSymbol(ast::Symbol* target, ast::Symbol* source);
  ast::Symbol* getExportSymbolOfValueSymbolIfExported(ast::Symbol* symbol);
  ast::Symbol* getSymbolOfDeclaration(ast::Node* node);
  ast::Symbol* getSymbolOfNode(ast::Node* node);
  ast::Symbol* getLateBoundSymbol(ast::Symbol* symbol);
  ast::Symbol* resolveSymbol(ast::Symbol* symbol);
  ast::Symbol* resolveSymbolEx(ast::Symbol* symbol, bool dontResolveAlias);
  ast::Symbol* resolveEntityName(ast::Node* name, ast::SymbolFlags meaning, bool ignoreErrors, bool dontResolveAlias,
                                 ast::Node* location);
  ast::Symbol* resolveQualifiedName(ast::Node* name, ast::Node* left, ast::Node* right, ast::SymbolFlags meaning,
                                    bool ignoreErrors, ast::Node* location);
  Type* getTypeOfParameter(ast::Symbol* symbol);
  Type* getNonMissingTypeOfSymbol(ast::Symbol* symbol);
  Type* getWriteTypeOfSymbol(ast::Symbol* symbol);
  Type* removeMissingType(Type* t, bool isOptional);
  Type* getTypeOfFuncClassEnumModule(ast::Symbol* symbol);
  Type* getTypeOfFuncClassEnumModuleWorker(ast::Symbol* symbol);
  Type* getWriteTypeOfInstantiatedSymbol(ast::Symbol* symbol);
  Type* getTypeOfVariableOrParameterOrProperty(ast::Symbol* symbol);
  Type* getTypeOfVariableOrParameterOrPropertyWorker(ast::Symbol* symbol);
  Type* getWidenedTypeForVariableLikeDeclaration(ast::Node* declaration, bool reportErrors);
  Type* checkRightHandSideOfForOf(ast::Node* statement);
  Type* getTypeForVariableLikeDeclaration(ast::Node* declaration, bool includeOptionality, CheckMode checkMode);
  Type* checkDeclarationInitializer(ast::Node* declaration, CheckMode checkMode, Type* contextualType = nullptr);
  Type* widenTypeInferredFromInitializer(ast::Node* declaration, Type* t);
  Type* getWidenedLiteralTypeForInitializer(ast::Node* declaration, Type* t);
  Type* tryGetTypeFromTypeNode(ast::Node* declaration);
  Type* getDeclaredTypeOfClassOrInterface(ast::Symbol* symbol);
  bool isThislessInterface(ast::Symbol* symbol);
  std::span<ast::Symbol*> getNamedMembers(const ast::SymbolTable* members);
  bool isNamedMember(ast::Symbol* symbol, std::string_view id);
  bool symbolIsValue(ast::Symbol* symbol);
  bool symbolIsValueEx(ast::Symbol* symbol, bool includeTypeOnlyMembers);
  Type* tryGetDeclaredTypeOfSymbol(ast::Symbol* symbol);
  std::vector<Type*> getOuterTypeParametersOfClassOrInterface(ast::Symbol* symbol);
  ast::Node* getClassOrInterfaceLikeDeclaration(ast::Symbol* symbol);
  bool canGetTypeParametersOfClassOrInterface(ast::Symbol* symbol);
  std::vector<Type*> getOuterTypeParameters(ast::Node* node, bool includeThisTypes);
  std::vector<Type*> appendLocalTypeParametersOfClassOrInterfaceOrTypeAlias(std::vector<Type*> types,
                                                                            ast::Symbol* symbol);
  std::vector<Type*> appendTypeParameters(std::vector<Type*> typeParameters, std::span<ast::Node* const> declarations);
  Type* getDeclaredTypeOfTypeParameter(ast::Symbol* symbol);
  Type* createTypeFromGenericGlobalType(Type* genericGlobalType, std::span<Type* const> typeArguments);
  Type* getGlobalStrictFunctionType(std::string_view name);
  Type* createArrayType(Type* elementType);
  Type* createArrayTypeEx(Type* elementType, bool readonly);
  ElementFlags getTupleElementFlags(ast::Node* node);
  TupleElementInfo getTupleElementInfo(ast::Node* node);
  Type* createTupleType(std::span<Type* const> elementTypes);
  Type* createTupleTypeEx(std::span<Type* const> elementTypes, std::span<TupleElementInfo const> elementInfos,
                          bool readonly);
  Type* getTupleTargetType(std::span<TupleElementInfo const> elementInfos, bool readonly);
  Type* createTupleTargetType(std::span<TupleElementInfo const> elementInfos, bool readonly);
  Type* getElementTypeOfSliceOfTupleType(Type* t, int32_t index, int32_t endSkipCount, bool writing, bool noReductions);
  Type* getRestTypeOfTupleType(Type* t);
  Type* createNormalizedTypeReference(Type* target, std::span<Type* const> typeArguments);
  Type* createNormalizedTupleTypeEx(Type* target, std::span<Type* const> elementTypes, ObjectFlags objectFlags);
  Type* createNormalizedTupleType(Type* target, std::span<Type* const> elementTypes);
  std::span<Type* const> getElementTypes(Type* t);
  int32_t getTypeReferenceArity(Type* t);
  bool isArrayLikeType(Type* t);
  bool isTupleLikeType(Type* t);
  bool isArrayOrTupleLikeType(Type* t);
  Type* getTupleBaseType(Type* t);
  bool checkCrossProductUnion(std::span<Type* const> types);
  int64_t getCrossProductUnionSize(std::span<Type* const> types);
  Type* getIndexedAccessType(Type* objectType, Type* indexType);
  void errorIfWritingToReadonlyIndex(IndexInfo* indexInfo, Type* objectType, ast::Node* accessExpression);
  Type* getTupleElementTypeOutOfStartCount(Type* t, jsnum::Number index, Type* undefinedLikeType);
  Type* getTypeFromNamedTupleTypeNode(ast::Node* node);
  Type* getTypeFromRestTypeNode(ast::Node* node);
  Type* getTypeFromOptionalTypeNode(ast::Node* node);
  bool isVariadicTupleElement(ast::Node* node);
  void checkTupleType(ast::Node* node);
  void checkNamedTupleMember(ast::Node* node);
  bool isGenericType(Type* t);
  bool isGenericObjectType(Type* t);
  bool isGenericIndexType(Type* t);
  ObjectFlags getGenericObjectFlags(Type* t);
  bool isGenericMappedType(Type* t);
  // Mapped types.
  void resolveMappedTypeMembers(Type* t);
  Type* getTypeOfMappedSymbol(ast::Symbol* symbol);
  Type* getLowerBoundOfKeyType(Type* t);
  Type* getApparentTypeOfMappedType(Type* t);
  Type* getResolvedApparentTypeOfMappedType(Type* t);
  MappedTypeNameTypeKind getMappedTypeNameTypeKind(Type* t);
  Type* getIndexTypeForMappedType(Type* t, IndexFlags indexFlags);
  Type* getTypeFromMappedTypeNode(ast::Node* node);
  Type* getTypeFromMappedTypeNodeInStore(ast::Node* node);
  // Conditional types.
  Type* getTypeFromConditionalTypeNode(ast::Node* node);
  Type* getConditionalType(ConditionalRoot* root, TypeMapper* mapper, bool forConstraint, TypeAlias* alias,
                           InferenceContext** reusable = nullptr);
  std::pair<ConditionalRoot*, TypeMapper*> getTailRecursionRoot(Type* newType, TypeMapper* newMapper);
  bool isSimpleTupleType(ast::Node* node);
  bool isDeferredType(Type* t, bool checkTuples);
  Type* getPermissiveInstantiation(Type* t);
  Type* getRestrictiveInstantiation(Type* t);
  Type* getRestrictiveTypeParameter(Type* t);
  Type* restrictiveMapperWorker(Type* t);
  Type* permissiveMapperWorker(Type* t);
  Type* getTrueTypeFromConditionalType(Type* t);
  Type* getFalseTypeFromConditionalType(Type* t);
  Type* getInferredTrueTypeFromConditionalType(Type* t);
  Type* getTypeFromTemplateTypeNode(ast::Node* node);
  Type* getTypeFromInferTypeNode(ast::Node* node);
  Type* getTypeFromImportTypeNode(ast::Node* node);
  std::vector<ast::Node*> getIdentifierChain(ast::Node* node);
  Type* resolveImportSymbolType(ast::Node* node, ast::Symbol* symbol, ast::SymbolFlags meaning);
  Type* newConditionalType(ConditionalRoot* root, TypeMapper* mapper, TypeMapper* combinedMapper);
  Type* newSubstitutionType(Type* baseType, Type* constraint);
  Type* getConditionalFlowTypeOfType(Type* t, ast::Node* node);
  Type* getImpliedConstraint(Type* t, ast::Node* checkNode, ast::Node* extendsNode);
  Type* getNoInferType(Type* t);
  bool isNoInferTargetType(Type* t);
  Type* getSubstitutionType(Type* baseType, Type* constraint);
  Type* getOrCreateSubstitutionType(Type* baseType, Type* constraint);
  Type* getSimplifiedConditionalType(Type* t, bool writing);
  Type* getSimplifiedConditionalTypeWorker(Type* t, bool writing);
  bool isIntersectionEmpty(Type* type1, Type* type2);
  Type* getConstraintOfConditionalType(Type* t);
  Type* getConstraintFromConditionalType(Type* t);
  Type* getDefaultConstraintOfConditionalType(Type* t);
  Type* getConstraintOfDistributiveConditionalType(Type* t);
  // See tagfilter.cpp.
  struct TagFilter {
    ConditionalRoot* root = nullptr;
    Type* target = nullptr;  // the generic type the conditional extends
    size_t position = 0;     // of the tag among its type arguments
    Type* tag = nullptr;
  };
  std::optional<TagFilter> getTagFilter(ConditionalRoot* root, TypeMapper* mapper);
  Type* filterByTag(const TagFilter& filter, Type* member, core::FunctionRef<Type*(Type*)> evaluate);
  Type* getConditionalTypeInstantiation(Type* t, TypeMapper* mapper, bool forConstraint, TypeAlias* alias);
  Type* getNonDistributedConditionalType(Type* t);
  bool isDistributionDependent(ConditionalRoot* root);
  std::vector<Type*> getInferTypeParameters(ast::Node* node);
  void checkConditionalType(ast::Node* node);
  void checkInferType(ast::Node* node);
  std::vector<ast::Node*> getClassOrInterfaceDeclarationsOfSymbol(ast::Symbol* symbol);
  bool areTypeParametersIdentical(std::span<ast::Node* const> declarations, std::span<Type* const> targetParameters,
                                  core::FunctionRef<std::vector<ast::Node*>(ast::Node*)> getTypeParameterDeclarations);
  Type* getOptionalExpressionType(Type* exprType, ast::Node* expression);
  Type* removeOptionalTypeMarker(Type* t);
  Type* propagateOptionalTypeMarker(Type* t, ast::Node* node, bool wasOptional);
  int32_t getCombinedMappedTypeOptionality(Type* t);
  Type* substituteIndexedMappedType(Type* objectType, Type* index);
  bool couldAccessOptionalProperty(Type* objectType, Type* indexType);
  Type* getModifiersTypeFromMappedType(Type* t);
  Type* getIndexedMappedTypeSubstitutedTypeOfContextualType(Type* t, std::string_view name, Type* nameType);
  bool isExcludedMappedPropertyName(Type* t, Type* propertyNameType);
  bool isCircularMappedProperty(ast::Symbol* symbol);
  Type* getHomomorphicTypeVariable(Type* t);
  Type* instantiateMappedType(Type* t, std::span<Type* const> typeParameters, TypeMapper* m, TypeAlias* alias);
  Type* getMappedTypeConstituentInstantiation(Type* t, std::span<Type* const> typeParameters, Type* typeVariable,
                                              Type* s, TypeMapper* m);
  bool hasArrayOrTypeTypeConstraint(Type* typeVariable);
  Type* instantiateMappedArrayType(Type* arrayType, Type* mappedType, TypeMapper* m);
  Type* instantiateMappedTupleType(Type* tupleType, Type* mappedType, Type* typeVariable, TypeMapper* m);
  Type* instantiateMappedTypeTemplate(Type* t, Type* key, bool isOptional, TypeMapper* m);
  Type* getTypeParameterFromMappedType(Type* t);
  Type* getConstraintTypeFromMappedType(Type* t);
  Type* getNameTypeFromMappedType(Type* t);
  Type* getTemplateTypeFromMappedType(Type* t);
  bool isMappedTypeWithKeyofConstraintDeclaration(Type* t);
  ast::Node* getConstraintDeclarationForMappedType(Type* t);
  Type* getApparentMappedTypeKeys(Type* nameType, Type* targetType);
  void forEachMappedTypePropertyKeyTypeAndIndexSignatureKeyType(Type* t, TypeFlags include, bool stringsOnly,
                                                                core::FunctionRef<void(Type*)> cb);
  Type* getTypeOfPrototypeProperty(ast::Symbol* prototype);
  Type* widenTypeForVariableLikeDeclaration(Type* t, ast::Node* declaration, bool reportErrors);
  void reportImplicitAny(ast::Node* declaration, Type* t, WideningKind wideningKind);
  Type* getWidenedType(Type* t);
  Type* getWidenedTypeWithContext(Type* t, WideningContext* context);
  Type* getWidenedTypeOfObjectLiteral(Type* t, WideningContext* context);
  ast::Symbol* getWidenedProperty(ast::Symbol* prop, WideningContext* context);
  std::span<ast::Symbol* const> getPropertiesOfContext(WideningContext* context);
  std::span<Type* const> getSiblingsOfContext(WideningContext* context);
  ast::Symbol* getUndefinedProperty(ast::Symbol* prop);
  Type* getDeclaredTypeOfTypeAlias(ast::Symbol* symbol);
  // Structured type members & signatures (checker.go lines ~19390..~22750)
  ast::Symbol* structuredGetMember(StructuredType* t, std::string_view name);
  ast::Symbol* structuredGetPropertyAt(StructuredType* t, size_t index);
  std::span<ast::Symbol* const> structuredGetProperties(StructuredType* t);
  ast::SymbolTable* structuredGetMembers(StructuredType* t);
  std::span<ast::Symbol* const> getPropertiesOfType(Type* t);
  std::span<ast::Symbol* const> getPropertiesOfUnionOrIntersectionType(Type* t);
  std::span<ast::Symbol* const> resolvePropertiesOfUnionOrIntersectionType(Type* t);
  ast::Symbol* getPropertyOfUnionOrIntersectionType(Type* t, std::string_view name,
                                                    bool skipObjectFunctionPropertyAugment);
  ast::Symbol* getCachedUnionOrIntersectionProperty(UnionOrIntersectionType* data, std::string_view name,
                                                    bool skipObjectFunctionPropertyAugment);
  ast::Symbol* getUnionOrIntersectionProperty(Type* t, std::string_view name, bool skipObjectFunctionPropertyAugment);
  ast::Symbol* createUnionOrIntersectionProperty(Type* containingType, std::string_view name,
                                                 bool skipObjectFunctionPropertyAugment);
  bool hasCommonDeclaration(std::span<ast::Symbol* const> symbols);
  std::pair<ast::Symbol*, bool> getValueMemberOfResolvedObjectType(Type* t, std::string_view name,
                                                                   bool skipObjectFunctionPropertyAugment);
  Type* getTypeOfSymbolWithDeferredType(ast::Symbol* symbol);
  Type* getWriteTypeOfSymbolWithDeferredType(ast::Symbol* symbol);
  std::span<ast::Symbol* const> getPropertiesOfObjectType(Type* t);
  std::span<ast::Symbol* const> getLayoutPropertiesOfType(Type* t);
  size_t getPropertyCountOfType(Type* t);
  LazyState* getLazyStateOfType(Type* t);
  ast::Symbol* getPropertyOfTypeEx(Type* t, std::string_view name, bool skipObjectFunctionPropertyAugment,
                                   bool includeTypeOnlyMembers);
  ast::Symbol* getPropertyOfObjectType(Type* t, std::string_view name);
  ast::Symbol* getDeclaredPropertyOfResolvingType(Type* t, std::string_view name);
  Type* getTypeOfPropertyOfType(Type* t, std::string_view name);
  std::span<Signature* const> getSignaturesOfStructuredType(Type* t, SignatureKind kind);
  Signature* getSingleCallSignature(Type* t);
  Signature* getSingleCallOrConstructSignature(Type* t);
  Signature* getSingleSignature(Type* t, SignatureKind kind, bool allowMembers);
  Type* instantiateTypeWithSingleGenericCallSignature(ast::Node* node, Type* t, CheckMode checkMode);
  std::vector<Type*> getUniqueTypeParameters(InferenceContext* context, std::span<Type* const> typeParameters);
  bool isGenericFunctionReturningFunction(Signature* signature);
  void skippedGenericFunction(ast::Node* node, CheckMode checkMode);
  std::span<IndexInfo* const> getIndexInfosOfType(Type* t);
  std::span<IndexInfo* const> getIndexInfosOfStructuredType(Type* t);
  IndexInfo* getIndexInfoOfType(Type* t, Type* keyType);
  Type* getIndexTypeOfType(Type* t, Type* keyType);
  Type* getIndexTypeOfTypeEx(Type* t, Type* keyType, Type* defaultType);
  IndexInfo* getApplicableIndexInfo(Type* t, Type* keyType);
  IndexInfo* getApplicableIndexInfoForName(Type* t, std::string_view name);
  ast::Symbol* getSymbolAtLocation(ast::Node* node, bool ignoreErrors);
  ast::Symbol* getSymbolOfNameOrPropertyAccessExpression(ast::Node* name);
  Type* getTypeOfNode(ast::Node* node);
  Type* getRegularTypeOfExpression(ast::Node* expr);
  Type* getThisTypeOfObjectLiteralFromContextualType(ast::Node* containingLiteral, Type* contextualType);
  Type* getThisTypeFromContextualType(Type* t);
  Type* getThisTypeArgument(Type* t);
  std::vector<IndexInfo*> getApplicableIndexInfos(Type* t, Type* keyType);
  ast::Symbol* getApplicableIndexSymbol(Type* t, Type* keyType);
  bool containsArgumentsReference(ast::Node* node);
  IndexInfo* findApplicableIndexInfo(std::span<IndexInfo* const> indexInfos, Type* keyType);
  bool isApplicableIndexType(Type* source, Type* target);
  StructuredType* resolveStructuredTypeMembers(Type* t);
  void resolveStructuredTypeMembersWorker(Type* t);
  void resolveClaimedStructuredTypeMembers(Type* t);
  void privatizeTypeMembers(Type* t);
  void resolveDeclaredMembersWorker(Type* t);
  Type* tryGetDeclaredTypeOfSymbolWorker(ast::Symbol* symbol);
  PreludeTypeOverlay* privatizeType(Type* t);
  void snapshotOverlay(PreludeTypeOverlay* ov, Type* t);
  void resolveMembersOrExportsTable(ast::Symbol* symbol, MembersAndExportsLinks* links,
                                    MembersOrExportsResolutionKind resolutionKind);
  // Claims on lazily computed groups shared by store-mode tasks (a type's members, a symbol's resolved tables),
  // keyed by the group's address. The claimer computes the group; other tasks wait for it.
  void pushClaim(const void* key);
  void popClaim(const void* key);
  bool holdsClaim(const void* key) const;
  bool claimWouldDeadlock(const void* key) const;
  // Runs fn while holding claim (0 free, 1 held): at once if this task already holds it further up its stack, else
  // after taking it, waiting for another task to let go if need be.
  template <class Fn>
  auto withClaim(std::atomic<uint8_t>& claim, Fn&& fn) -> decltype(fn()) {
    return withClaimOr(claim, fn, []() -> decltype(fn()) { core::fatal("withClaim: tasks wait for each other"); });
  }
  // As withClaim, but if waiting would never end (tasks waiting on each other in a cycle) runs onCycle instead,
  // without the claim.
  template <class Fn, class OnCycle>
  auto withClaimOr(std::atomic<uint8_t>& claim, Fn&& fn, OnCycle&& onCycle) -> decltype(fn()) {
    if (holdsClaim(&claim)) {
      return fn();
    }
    for (;;) {
      uint8_t free = 0;
      if (claim.compare_exchange_weak(free, 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
        break;
      }
      if (free != 0 && !waitForClaim(&claim, [&] { return claim.load(std::memory_order_acquire) == 0; })) {
        return onCycle();
      }
    }
    pushClaim(&claim);
    auto result = fn();
    popClaim(&claim);
    claim.store(0, std::memory_order_release);
    return result;
  }
  // A result that store-mode tasks share through a link field: what another task published there, if anything.
  template <class T>
  static T* loadPublished(T*& field) {
    return std::atomic_ref(field).load(std::memory_order_acquire);
  }
  // Publishes value in field unless another task got there first, and returns what the field holds, so every task
  // goes on with one object.
  template <class T>
  static T* publishOnce(T*& field, T* value) {
    T* expected = nullptr;
    if (std::atomic_ref(field).compare_exchange_strong(expected, value, std::memory_order_acq_rel,
                                                       std::memory_order_acquire)) {
      return value;
    }
    return expected;
  }
  // Caches value for key in a create-on-miss memo table and returns what the table holds. A checker overwrites what
  // its own nested computation cached, as tsgo's map assignment does. A store-mode task keeps another task's entry,
  // so tasks that computed the same entry at once all go on with one object.
  template <class Map, class K, class V>
  V cacheResult(Map& map, const K& key, V value) {
    return map.publish(key, value, localUid_);
  }
  // Waits until released() says another task has completed or given up its claim on key. Returns false if waiting
  // would never end.
  template <class Released>
  bool waitForClaim(const void* key, Released&& released) {
    // The wait edge goes up before the cycle check, which runs again while waiting: two tasks that start waiting on
    // each other at once each see the other's edge (the edges are written and read sequentially consistently), so at
    // least one of them gives up instead of both spinning.
    waitingFor_.store(key, std::memory_order_seq_cst);
    constexpr uint32_t cycleCheckInterval = 64;
    constexpr uint32_t yieldLimit = 16 * cycleCheckInterval;
    uint32_t yields = 0;
    while (!released()) {
      if (yields % cycleCheckInterval == 0 && claimWouldDeadlock(key)) {
        noteOrderDependence();
        waitingFor_.store(nullptr, std::memory_order_seq_cst);
        return false;
      }
      if (yields < yieldLimit) {
        ++yields;
        std::this_thread::yield();
      } else {
        // Long resolutions can keep several cores yielding for the same result. Wake periodically
        // to check for a new wait cycle even if the claim itself hasn't changed.
        std::this_thread::sleep_for(std::chrono::microseconds{10});
      }
    }
    waitingFor_.store(nullptr, std::memory_order_release);
    return true;
  }
  // Computes a group of t's lazy fields once among tasks: claims it, or waits for the task that has, or, while this
  // task holds the claim, returns at once so the caller reads what is there, as one checker does.
  template <class Compute, class OnCycle>
  void resolveTypeGroup(Type* t, const void* key, uint16_t claimedBit, uint16_t completeBit, Compute&& compute,
                        OnCycle&& onCycle) {
    for (;;) {
      uint16_t lazy = t->lazyObjectFlags.load(std::memory_order_acquire);
      if ((lazy & completeBit) != 0) {
        return;
      }
      if ((lazy & claimedBit) != 0) {
        if (holdsClaim(key)) {
          return;
        }
        if (waitForClaim(key, [&] { return (t->lazyObjectFlags.load(std::memory_order_acquire) & claimedBit) == 0; })) {
          continue;
        }
        onCycle();
        return;
      }
      if (!t->lazyObjectFlags.compare_exchange_weak(lazy, lazy | claimedBit, std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
        continue;
      }
      pushClaim(key);
      compute();
      popClaim(key);
      releaseTypeGroup(t, claimedBit, completeBit);
      return;
    }
  }

  // Lets go of a claimed group and marks it complete (completeBit 0: incomplete, to be resolved again) in one release
  // step, so no task sees the group free and unfinished, or claims it without seeing what the claimer wrote.
  static void releaseTypeGroup(Type* t, uint16_t claimedBit, uint16_t completeBit) {
    uint16_t lazy = t->lazyObjectFlags.load(std::memory_order_relaxed);
    while (!t->lazyObjectFlags.compare_exchange_weak(lazy, static_cast<uint16_t>((lazy & ~claimedBit) | completeBit),
                                                     std::memory_order_release, std::memory_order_relaxed)) {
    }
  }
  void resolveObjectTypeMembers(Type* t);
  void propagateResolvedDeclaredMembers();
  MemberLayout* getMemberLayout(Type* t, std::span<Type* const> baseTypes);
  CacheHashKey getMemberLayoutKey(Type* t, std::span<Type* const> baseTypes);
  MemberLayout* createMemberLayout(Type* t, std::span<Type* const> baseTypes);
  void resolveBaseTypesOfInterface(Type* t);
  void reportCircularBaseType(ast::Node* node, Type* t);
  bool isValidBaseType(Type* t);
  bool hasBaseType(Type* t, Type* checkBase);
  Type* getTypeWithThisArgument(Type* t, Type* thisArgument, bool needApparentType);
  InterfaceType* resolveDeclaredMembers(Type* t);
  std::span<IndexInfo* const> getIndexInfosOfSymbol(ast::Symbol* symbol);
  std::span<IndexInfo* const> getIndexInfosOfIndexSymbol(ast::Symbol* indexSymbol,
                                                         std::span<ast::Symbol* const> siblingSymbols);
  IndexInfo* getObjectLiteralIndexInfo(bool isReadonly, std::span<ast::Symbol* const> properties, Type* keyType);
  bool isSymbolWithSymbolName(ast::Symbol* symbol);
  bool isSymbolWithNumericName(ast::Symbol* symbol);
  bool isSymbolWithComputedName(ast::Symbol* symbol);
  bool isNumericName(ast::Node* name);
  bool isNumericComputedName(ast::Node* name);
  bool isValidIndexKeyType(Type* t);
  ast::Symbol* getIndexSymbol(ast::Symbol* symbol);
  std::span<Signature* const> getSignaturesOfSymbol(ast::Symbol* symbol);
  std::vector<Type*> getTypeParametersFromDeclaration(ast::Node* declaration);
  ast::Symbol* getAnnotatedAccessorThisParameter(ast::Node* accessor);
  ast::Node* getAccessorThisParameter(ast::Node* accessor);
  bool hasBindableName(ast::Node* node);
  Type* getNonCircularReturnTypeOfSignature(Signature* sig);
  Type* getReturnTypeFromAnnotation(ast::Node* declaration);
  Signature* getSignatureOfFullSignatureType(ast::Node* node);
  Type* getParameterTypeOfFullSignature(ast::Node* node, ast::Node* parameter);
  Type* getReturnTypeOfFullSignature(ast::Node* node);
  Type* getAnnotatedAccessorType(ast::Node* accessor);
  ast::Node* getAnnotatedAccessorTypeNode(ast::Node* accessor);
  Type* getReturnTypeFromBody(ast::Node* fn, CheckMode checkMode);
  std::pair<std::vector<Type*>, std::vector<Type*>> checkAndAggregateYieldOperandTypes(ast::Node* fn,
                                                                                       CheckMode checkMode);
  std::pair<std::vector<Type*>, bool> checkAndAggregateReturnExpressionTypes(ast::Node* fn, CheckMode checkMode);
  bool functionHasImplicitReturn(ast::Node* fn);
  Type* unwrapReturnType(Type* returnType, ast::FunctionFlags functionFlags);
  void resolveAnonymousTypeMembers(Type* t);
  ast::Symbol* instantiateSymbol(ast::Symbol* symbol, TypeMapper* m);
  Signature* getErasedSignature(Signature* signature);
  Signature* cloneSignature(Signature* sig);
  Type* getApparentTypeOfIntersectionType(Type* t, Type* thisArgument);
  Type* getApparentTypeWorker(Type* t);
  Type* getReducedType(Type* t);
  Type* getReducedTypeWorker(Type* t);
  bool isMappingOfSameObjectType(std::span<Type* const> types);
  bool somePropertyReducesToNever(Type* t);
  Type* getReducedUnionType(Type* unionType);
  bool isNeverReducedProperty(ast::Symbol* prop);
  bool isDiscriminantWithNeverType(ast::Symbol* prop);
  Type* getReducedApparentType(Type* t);
  Type* getGlobalBigIntType();
  ast::Symbol* getGlobalESSymbolConstructorSymbolOrNil();
  Type* getGlobalESSymbolType();
  bool typeHasCallOrConstructSignatures(Type* t);
  Type* getLiteralTypeFromProperty(ast::Symbol* prop, TypeFlags include, bool includeNonPublic);
  std::span<Type* const> getTypeArguments(Type* t);
  std::span<Type* const> getTypeArgumentsWorker(Type* t);
  std::vector<Type*> getEffectiveTypeArguments(ast::Node* node, std::span<Type* const> typeParameters);
  Type* getEffectiveTypeArgumentAtIndex(ast::Node* node, std::span<Type* const> typeParameters, int32_t index);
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
  bool shouldReportErrorsFromWideningWithContextualSignature(ast::Node* declaration, WideningKind wideningKind);

  // checker_4.cpp (checker.go lines ~23700..33343: getTypeFromTypeNode, type ctors, literals, unions, TypeFacts)
  Type* getDeclaredTypeOfEnum(ast::Symbol* symbol);
  evaluator::Result getEnumMemberValue(ast::Node* node);
  Type* createComputedEnumType(ast::Symbol* symbol);
  Type* getDeclaredTypeOfEnumMember(ast::Symbol* symbol);
  bool computeEnumMemberValues(ast::Node* node);
  evaluator::Result computeEnumMemberValue(ast::Node* member, std::optional<jsnum::Number> autoValue,
                                           ast::Node* previous);
  evaluator::Result computeConstantEnumMemberValue(ast::Node* member);
  evaluator::Result evaluateEntity(ast::Node* expr, ast::Node* location);
  evaluator::Result evaluateEnumMember(ast::Node* expr, ast::Symbol* symbol, ast::Node* location);
  Type* getDeclaredTypeOfAlias(ast::Symbol* symbol);
  Type* getTypeFromTypeQueryNode(ast::Node* node);
  Type* getTypeFromArrayOrTupleTypeNode(ast::Node* node);
  Type* getArrayOrTupleTargetType(ast::Node* node);
  bool isReadonlyTypeOperator(ast::Node* node);
  ast::Node* getArrayElementTypeNode(ast::Node* node);
  Type* getEnumLiteralType(const evaluator::Value& value, ast::Symbol* enumSymbol, ast::Symbol* symbol);
  Type* getMatchingNonEnumLiteral(Type* t);
  Type* getBaseTypeOfEnumLikeType(Type* t);
  Type* getTypeFromTypeNode(ast::Node* node);
  Type* getTypeFromTypeNodeWorker(ast::Node* node);
  Type* getTypeFromLiteralTypeNode(ast::Node* node);
  Type* getTypeFromTypeLiteralOrFunctionOrConstructorTypeNode(ast::Node* node);
  Type* getTypeFromThisTypeNode(ast::Node* node);
  Type* getThisType(ast::Node* node);
  Type* getTypeFromTypeOperatorNode(ast::Node* node);
  Type* getESSymbolLikeTypeForNode(ast::Node* node);
  bool isGlobalSymbolConstructor(ast::Node* node);
  Type* getWidenedTypeForAssignmentDeclaration(ast::Symbol* symbol);
  Type* getAssignmentDeclarationInitializerType(ast::Node* node);
  bool hasParentWithTypeAnnotation(ast::Symbol* symbol);
  bool containsSameNamedThisProperty(ast::Node* thisProperty, ast::Node* expression);
  Type* getTypeFromPropertyDescriptor(ast::Node* node);
  std::pair<ThisAssignmentDeclarationKind, ast::Node*> isConstructorDeclaredThisProperty(ast::Symbol* symbol);
  Type* newUniqueESSymbolType(ast::Symbol* symbol, std::string_view name);
  Type* getTypeFromTypeReference(ast::Node* node);
  Type* getIntendedTypeFromJSDocTypeReference(ast::Node* node);
  ast::Symbol* getSymbolFromTypeReference(ast::Node* node);
  ast::Symbol* resolveTypeReferenceName(ast::Node* typeReference, ast::SymbolFlags meaning, bool ignoreErrors);
  ast::Symbol* getUnresolvedSymbolForEntityName(ast::Node* name);
  Type* getTypeReferenceType(ast::Node* node, ast::Symbol* symbol);
  Type* getTypeFromClassOrInterfaceReference(ast::Node* node, ast::Symbol* symbol);
  Type* getTypeFromTypeAliasReference(ast::Node* node, ast::Symbol* symbol);
  Type* getTypeAliasInstantiation(ast::Symbol* symbol, std::span<Type* const> typeArguments, TypeAlias* alias);
  TypeAlias* getAliasForTypeNode(ast::Node* node);
  ast::Symbol* getAliasSymbolForTypeNode(ast::Node* node);
  bool isDeferredTypeReferenceNode(ast::Node* node, bool hasDefaultTypeArguments);
  bool isResolvedByTypeAlias(ast::Node* node);
  bool mayResolveTypeAlias(ast::Node* node);
  bool checkNoTypeArguments(ast::Node* node, ast::Symbol* symbol);
  Type* getTypeFromUnionTypeNode(ast::Node* node);
  Type* getTypeFromIntersectionTypeNode(ast::Node* node);
  IndexInfo* newIndexInfo(Type* keyType, Type* valueType, bool isReadonly, ast::Node* declaration,
                          std::span<ast::Node* const> components);
  Type* newType(TypeFlags flags, ObjectFlags objectFlags, Type* t, TypeKind kind);
  Type* newIntrinsicType(TypeFlags flags, std::string_view intrinsicName);
  Type* newIntrinsicTypeEx(TypeFlags flags, std::string_view intrinsicName, ObjectFlags objectFlags);
  Type* createWideningType(Type* nonWideningType);
  Type* createUnknownUnionType();
  Type* newLiteralType(TypeFlags flags, LiteralValue value, Type* regularType);
  Type* newObjectType(ObjectFlags objectFlags, ast::Symbol* symbol);
  Type* newAnonymousType(ast::Symbol* symbol, ast::SymbolTable* members, std::span<Signature* const> callSignatures,
                         std::span<Signature* const> constructSignatures, std::span<IndexInfo* const> indexInfos);
  Type* tryCreateTypeReference(Type* target, std::span<Type* const> typeArguments);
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
  Type* newStringMappingType(ast::Symbol* symbol, Type* target);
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
  bool isErrorType(const Type* t) const {
    // The only 'any' types that have alias symbols are those manufactured by getTypeFromTypeAliasReference for
    // a reference to an unresolved symbol. We want those to behave like the errorType.
    return t == errorType_ || (core::hasFlag(t->flags, TypeFlags::Any) && t->alias != nullptr);
  }
  Type* getUnionType(std::span<Type* const> types);
  Type* getUnionTypeEx(std::span<Type* const> types, UnionReduction unionReduction, TypeAlias* alias, Type* origin);
  Type* getUnionTypeWorker(std::span<Type* const> types, UnionReduction unionReduction, TypeAlias* alias, Type* origin);
  Type* getUnionTypeFromSortedList(std::span<Type* const> types, ObjectFlags precomputedObjectFlags, TypeAlias* alias,
                                   Type* origin);
  std::pair<std::vector<Type*>, TypeFlags> addTypesToUnion(std::span<Type* const> sourceTypes);
  std::vector<Type*> addNamedUnions(std::vector<Type*> namedUnions, std::span<Type* const> types);
  void removeRedundantLiteralTypes(std::vector<Type*>& types, TypeFlags includes, bool reduceVoidUndefined);
  void removeStringLiteralsMatchedByTemplateLiterals(std::vector<Type*>& types);
  bool isTypeMatchedByTemplateLiteralOrStringMapping(Type* t, Type* templ);
  void removeConstrainedTypeVariables(std::vector<Type*>& types);
  bool removeSubtypes(std::vector<Type*>& types, bool hasObjectTypes);
  Type* intersectTypes(Type* type1, Type* type2);
  Type* getIntersectionType(std::span<Type* const> types);
  Type* getIntersectionTypeEx(std::span<Type* const> types, IntersectionFlags flags, TypeAlias* alias);
  TypeFlags addTypesToIntersection(std::vector<Type*>& typeSet, TypeFlags includes, std::span<Type* const> types);
  TypeFlags addTypeToIntersection(std::vector<Type*>& typeSet, TypeFlags includes, Type* t);
  void removeRedundantSupertypes(std::vector<Type*>& types, TypeFlags includes);
  bool extractRedundantTemplateLiterals(std::vector<Type*>& types);
  bool intersectUnionsOfPrimitiveTypes(std::vector<Type*>& types);
  bool eachUnionContains(std::span<Type* const> unionTypes, Type* t);
  bool unionContainsType(Type* unionType, Type* t, bool matchSymbol);
  std::vector<Type*> getCrossProductIntersections(std::span<Type* const> types, IntersectionFlags flags);
  bool isGenericStringLikeType(Type* t);
  bool isPatternLiteralPlaceholderType(Type* t);
  bool isPatternLiteralType(Type* t);
  bool isTypeAssignableToKind(Type* source, TypeFlags kind);
  bool allTypesAssignableToKindEx(Type* source, TypeFlags kind, bool strict);
  bool isTypeAssignableToKindEx(Type* source, TypeFlags kind, bool strict);
  Type* getBaseConstraintOrType(Type* t);
  Type* getBaseConstraintOfType(Type* t);
  Type* getResolvedBaseConstraint(Type* t, std::vector<BaseConstraintFrame>& stack);
  Type* computeBaseConstraint(Type* t, std::vector<BaseConstraintFrame>& stack);
  Type* getNextBaseConstraint(Type* t, std::vector<BaseConstraintFrame>& stack);
  bool maybeTypeOfKind(Type* t, TypeFlags flags);
  bool maybeTypeOfKindConsideringBaseConstraint(Type* t, TypeFlags flags);
  Type* removeDefinitelyFalsyTypes(Type* t);
  Type* extractDefinitelyFalsyTypes(Type* t);
  ast::Node* getConstraintDeclaration(Type* t);
  Type* getTemplateLiteralType(std::span<std::string_view const> texts, std::span<Type* const> types);
  std::string getTemplateStringForType(Type* t);
  Type* getStringMappingType(ast::Symbol* symbol, Type* t);
  std::string applyStringMapping(ast::Symbol* symbol, std::string_view str);
  std::pair<std::vector<std::string>, std::vector<Type*>> applyTemplateStringMapping(
      ast::Symbol* symbol, std::span<std::string_view const> texts, std::span<Type* const> types);
  Type* getStringMappingTypeForGenericType(ast::Symbol* symbol, Type* t);
  Type* mapTypeWithAlias(Type* t, core::FunctionRef<Type*(Type*)> f, TypeAlias* alias);
  Type* mapType(Type* t, core::FunctionRef<Type*(Type*)> mapper);
  Type* mapTypeEx(Type* t, core::FunctionRef<Type*(Type*)> mapper, bool noReductions);
  Type* filterType(Type* t, core::FunctionRef<bool(Type*)> predicate);
  Type* extractTypesOfKind(Type* t, TypeFlags kind);
  Type* convertAutoToAny(Type* t);
  Type* getNormalizedType(Type* t, bool writing);
  Type* getSimplifiedType(Type* t, bool writing);
  Type* getNormalizedTupleType(Type* t, bool writing);
  Type* getNormalizedUnionOrIntersectionType(Type* t, bool writing);
  bool shouldNormalizeIntersection(Type* t);
  Type* getSingleBaseForNonAugmentingSubtype(Type* t);
  bool isUnknownLikeUnionType(Type* t);
  bool isEmptyResolvedType(StructuredType* t);
  bool isEmptyObjectType(Type* t);
  bool isEmptyAnonymousObjectType(Type* t);
  TypeFacts getTypeFacts(Type* t, TypeFacts mask);
  bool hasTypeFacts(Type* t, TypeFacts mask);
  TypeFacts getTypeFactsWorker(Type* t, TypeFacts callerOnlyNeeds);
  TypeFacts getIntersectionTypeFacts(Type* t, TypeFacts callerOnlyNeeds);
  Type* getTypeWithFacts(Type* t, TypeFacts include);
  bool containsType(std::span<Type* const> types, Type* t);
  void insertType(std::vector<Type*>& types, Type* t);
  Type* getIndexedAccessTypeOrUndefined(Type* objectType, Type* indexType, AccessFlags accessFlags,
                                        ast::Node* accessNode, TypeAlias* alias);
  std::string getSuggestionForNonexistentProperty(std::string_view name, Type* containingType);
  std::string getSuggestionForNonexistentIndexSignature(Type* objectType, ast::Node* expr, Type* keyedType);
  Ternary compareProperties(ast::Symbol* sourceProp, ast::Symbol* targetProp, const SimpleTypeComparer& compareTypes);
  Type* getRegularTypeOfObjectLiteral(Type* t);
  ast::SymbolTable* transformTypeOfMembers(Type* t, core::FunctionRef<Type*(Type*)> f);
  // Contextual typing (checker.go lines ~30497..~31250)
  int32_t findContextualNode(ast::Node* node, bool includeCaches) const;
  void pushCachedContextualType(ast::Node* node);
  void pushContextualType(ast::Node* node, Type* t, bool isCache);
  void popContextualType();
  void pushInferenceContext(ast::Node* node, InferenceContext* context);
  void popInferenceContext();
  InferenceContext* getInferenceContext(ast::Node* node);
  Type* discriminateContextualTypeByObjectMembers(ast::Node* node, Type* contextualType);
  Type* getMatchingUnionConstituentForObjectLiteral(Type* unionType, ast::Node* node);
  bool isPossiblyDiscriminantValue(ast::Node* node);
  Type* instantiateContextualType(Type* contextualType, ast::Node* node, ContextFlags contextFlags);
  Type* instantiateInstantiableTypes(Type* t, TypeMapper* mapper);
  Type* getApparentTypeOfContextualType(ast::Node* node, ContextFlags contextFlags);
  Type* getContextualTypeForInitializerExpression(ast::Node* node, ContextFlags contextFlags);
  Type* getContextualTypeForVariableLikeDeclaration(ast::Node* declaration, ContextFlags contextFlags);
  Type* getContextuallyTypedParameterType(ast::Node* parameter);
  Type* getSpreadArgumentType(std::span<ast::Node* const> args, size_t index, size_t argCount, Type* restType,
                              InferenceContext* context, CheckMode checkMode);
  Type* getMutableArrayOrTupleType(Type* t);
  Type* getContextualTypeForReturnExpression(ast::Node* node, ContextFlags contextFlags);
  Signature* getContextualSignatureForFunctionLikeDeclaration(ast::Node* node);
  Type* getContextualTypeForBinaryOperand(ast::Node* node, ContextFlags contextFlags);
  Type* getContextualTypeForAssignmentExpression(ast::Node* binaryNode);
  Type* getContextualTypeForArgument(ast::Node* callTarget, ast::Node* arg);
  Type* getContextualTypeForArgumentAtIndex(ast::Node* callTarget, int32_t argIndex);
  Type* getContextualTypeForSubstitutionExpression(ast::Node* templateNode, ast::Node* substitutionExpression);
  Type* getContextualTypeForObjectLiteralMethod(ast::Node* node, ContextFlags contextFlags);
  Type* getWidenedLiteralLikeTypeForContextualType(Type* t, Type* contextualType);
  Type* getWidenedLiteralLikeTypeForContextualReturnTypeIfNeeded(Type* t, Type* contextualSignatureReturnType,
                                                                 bool isAsync);
  Type* getWidenedLiteralLikeTypeForContextualIterationTypeIfNeeded(Type* t, Type* contextualSignatureReturnType,
                                                                    IterationTypeKind kind, bool isAsyncGenerator);
  Type* createGeneratorType(Type* yieldType, Type* returnType, Type* nextType, bool isAsyncGenerator);
  const IterationTypesResolver& syncIterationTypesResolver();
  const IterationTypesResolver& asyncIterationTypesResolver();
  Type* getContextualIterationType(IterationTypeKind kind, ast::Node* functionDecl);
  Type* getContextualReturnType(ast::Node* functionDecl, ContextFlags contextFlags);
  bool checkGeneratorInstantiationAssignabilityToReturnType(Type* returnType, ast::FunctionFlags functionFlags,
                                                            ast::Node* errorNode);
  Type* getContextualTypeForYieldOperand(ast::Node* node, ContextFlags contextFlags);
  Type* getContextualTypeForAwaitOperand(ast::Node* node, ContextFlags contextFlags);
  Type* checkAwaitExpression(ast::Node* node);
  void checkAsyncFunctionReturnType(ast::Node* node, ast::Node* returnTypeNode);
  Type* checkSpreadExpression(ast::Node* node, CheckMode checkMode);
  Type* checkYieldExpression(ast::Node* node);
  Type* getYieldedTypeOfYieldExpression(ast::Node* node, Type* expressionType, Type* sentType, bool isAsync);
  bool isLiteralOfContextualType(Type* candidateType, Type* contextualType);
  bool isConstContext(ast::Node* node);

  // flow.cpp
  FlowState* getFlowState();
  void putFlowState(FlowState* f);
  FlowType newFlowType(Type* t, bool incomplete);
  Type* getFlowTypeOfReference(ast::Node* reference, Type* declaredType);
  Type* getFlowTypeOfReferenceEx(ast::Node* reference, Type* declaredType, Type* initialType, ast::Node* flowContainer,
                                 ast::FlowNode* flowNode);
  FlowType getTypeAtFlowNode(FlowState* f, ast::FlowNode* flow);
  bool isFlowRunNode(ast::FlowNode* flow);
  bool isCallWithoutEffects(ast::FlowNode* flow);
  ast::FlowNode* skipUnrelatedFlowNodes(FlowState* f, ast::FlowNode* flow);
  FlowType getTypeAtFlowAssignment(FlowState* f, ast::FlowNode* flow);
  FlowType getTypeAtFlowCall(FlowState* f, ast::FlowNode* flow);
  Signature* getEffectsSignature(ast::Node* node);
  Type* getTypeOfDottedName(ast::Node* node, ast::DiagnosticPtr diagnostic);
  Type* getExplicitTypeOfSymbol(ast::Symbol* symbol, ast::DiagnosticPtr diagnostic);
  bool hasTypePredicateOrNeverReturnType(Signature* sig);
  Type* getExplicitThisType(ast::Node* node);
  bool isMatchingReference(ast::Node* source, ast::Node* target);
  bool containsMatchingReference(ast::Node* source, ast::Node* target);
  ast::Node* newThisPropertyReference(ast::Symbol* symbol);
  Type* getFlowTypeInConstructor(ast::Symbol* symbol, ast::Node* constructor);
  Type* getFlowTypeInStaticBlocks(ast::Symbol* symbol, std::span<ast::Node* const> staticBlocks);
  bool isReachableFlowNode(ast::FlowNode* flow);
  bool isReachableFlowNodeWorker(FlowState* f, ast::FlowNode* flow, bool noCacheCheck);
  bool isFalseExpression(ast::Node* expr);
  bool isDestructuringAssignmentTarget(ast::Node* parent);
  bool isPostSuperFlowNode(ast::FlowNode* flow, bool noCacheCheck);
  bool isPostSuperFlowNodeWorker(FlowState* f, ast::FlowNode* flow, bool noCacheCheck);
  Type* narrowTypeByTypePredicate(FlowState* f, Type* t, TypePredicate* predicate, ast::Node* callExpression,
                                  bool assumeTrue);
  Type* narrowTypeByAssertion(FlowState* f, Type* t, ast::Node* expr);
  FlowType getTypeAtFlowCondition(FlowState* f, ast::FlowNode* flow);
  Type* narrowType(FlowState* f, Type* t, ast::Node* expr, bool assumeTrue);
  Type* narrowTypeByOptionality(FlowState* f, Type* t, ast::Node* expr, bool assumePresent);
  Type* narrowTypeByTruthiness(FlowState* f, Type* t, ast::Node* expr, bool assumeTrue);
  Type* narrowTypeByCallExpression(FlowState* f, Type* t, ast::Node* callExpression, bool assumeTrue);
  Type* narrowTypeByBinaryExpression(FlowState* f, Type* t, ast::Node* node, bool assumeTrue);
  Type* narrowTypeByEquality(Type* t, ast::Kind op, ast::Node* value, bool assumeTrue);
  Type* narrowTypeByTypeof(FlowState* f, Type* t, ast::Node* typeOfExpr, ast::Kind op, ast::Node* literal,
                           bool assumeTrue);
  Type* narrowTypeByLiteralExpression(Type* t, ast::Node* literal, bool assumeTrue);
  Type* narrowTypeByTypeName(Type* t, std::string_view typeName);
  Type* narrowTypeByTypeFacts(Type* t, Type* impliedType, TypeFacts facts);
  Type* narrowTypeByDiscriminantProperty(Type* t, ast::Node* access, ast::Kind op, ast::Node* value, bool assumeTrue);
  Type* narrowTypeByDiscriminant(Type* t, ast::Node* access, core::FunctionRef<Type*(Type*)> narrow);
  bool isMatchingConstructorReference(FlowState* f, ast::Node* expr);
  Type* narrowTypeByConstructor(Type* t, ast::Kind op, ast::Node* identifier, bool assumeTrue);
  bool isConstructedBy(Type* source, Type* target);
  Type* narrowTypeByBooleanComparison(FlowState* f, Type* t, ast::Node* expr, ast::Node* boolValue, ast::Kind op,
                                      bool assumeTrue);
  Type* narrowTypeByInstanceof(FlowState* f, Type* t, ast::Node* node, bool assumeTrue);
  Type* getNarrowedType(Type* t, Type* candidate, bool assumeTrue, bool checkDerived);
  Type* getNarrowedTypeWorker(Type* t, Type* candidate, bool assumeTrue, bool checkDerived);
  Type* getInstanceType(Type* constructorType);
  Type* narrowTypeByPrivateIdentifierInInExpression(FlowState* f, Type* t, ast::BinaryExpression* expr,
                                                    bool assumeTrue);
  Type* narrowTypeByInKeyword(FlowState* f, Type* t, Type* nameType, bool assumeTrue);
  bool isTypePresencePossible(Type* t, std::string_view propName, bool assumeTrue);
  Type* narrowTypeByOptionalChainContainment(FlowState* f, Type* t, ast::Kind op, ast::Node* value, bool assumeTrue);
  FlowType getTypeAtSwitchClause(FlowState* f, ast::FlowNode* flow);
  Type* narrowTypeBySwitchOnDiscriminant(Type* t, ast::FlowSwitchClauseData* data);
  Type* narrowTypeBySwitchOnTypeOf(Type* t, ast::FlowSwitchClauseData* data);
  Type* narrowTypeBySwitchOnTrue(FlowState* f, Type* t, ast::FlowSwitchClauseData* data);
  Type* narrowTypeBySwitchOptionalChainContainment(Type* t, ast::FlowSwitchClauseData* data,
                                                   core::FunctionRef<bool(Type*)> clauseCheck);
  Type* narrowTypeBySwitchOnDiscriminantProperty(Type* t, ast::Node* access, ast::FlowSwitchClauseData* data);
  FlowType getTypeAtFlowBranchLabel(FlowState* f, ast::FlowNode* flow, ast::FlowList* antecedents);
  Type* getUnionOrEvolvingArrayType(FlowState* f, std::span<Type* const> types, UnionReduction subtypeReduction);
  FlowType getTypeAtFlowLoopLabel(FlowState* f, ast::FlowNode* flow);
  FlowType getTypeAtFlowArrayMutation(FlowState* f, ast::FlowNode* flow);
  Type* getEvolvingArrayType(Type* elementType);
  Type* getElementTypeOfEvolvingArrayType(Type* t);
  bool isEvolvingArrayOperationTarget(ast::Node* node);
  Type* addEvolvingArrayElementType(Type* evolvingArrayType, ast::Node* node);
  Type* getFinalArrayType(EvolvingArrayType* t);
  Type* createFinalArrayType(Type* elementType);
  static CacheHashKey nonDottedNameCacheKey();
  CacheHashKey getFlowReferenceKey(FlowState* f);
  bool writeFlowCacheKey(KeyBuilder& b, ast::Node* node, Type* declaredType, Type* initialType,
                         ast::Node* flowContainer);
  ast::Node* getReferenceRoot(ast::Node* node);
  bool isExhaustiveSwitchStatement(ast::Node* node);
  bool computeExhaustiveSwitchStatement(ast::Node* node);
  bool eachTypeContainedIn(Type* source, std::span<Type* const> types);
  std::optional<std::span<const std::string_view>> getSwitchClauseTypeOfWitnesses(ast::Node* node);
  TypeFacts getNotEqualFactsFromTypeofSwitch(int32_t start, int32_t end, std::span<const std::string_view> witnesses);
  std::span<Type* const> getSwitchClauseTypes(ast::Node* node);
  Type* getTypeOfSwitchClause(ast::Node* clause);
  Type* extractUnitType(Type* t);
  void checkTypePredicate(ast::Node* node);
  ast::Node* getTypePredicateParent(ast::Node* node);
  bool checkIfTypePredicateVariableIsDeclaredInBindingPattern(ast::Node* pattern, ast::Node* predicateVariableNode,
                                                              std::string_view predicateVariableName);
  Signature* resolveTaggedTemplateExpression(ast::Node* node, std::vector<Signature*>* candidatesOutArray,
                                             CheckMode checkMode);
  Signature* resolveDecorator(ast::Node* node, std::vector<Signature*>* candidatesOutArray, CheckMode checkMode);
  bool isPotentiallyUncalledDecorator(ast::Node* decorator, std::span<Signature* const> signatures);
  const diagnostics::Message* getDiagnosticHeadMessageForDecoratorResolution(ast::Node* node);
  int32_t getDecoratorArgumentCount(ast::Node* node, Signature* signature);
  int32_t getLegacyDecoratorArgumentCount(ast::Node* node, Signature* signature);
  Signature* resolveInstanceofExpression(ast::Node* node, std::vector<Signature*>* candidatesOutArray,
                                         CheckMode checkMode);
  Type* checkTaggedTemplateExpression(ast::Node* node);
  Type* checkClassExpression(ast::Node* node);
  ast::Node* getFirstTransformableStaticClassElement(ast::Node* node);
  void checkClassExpressionExternalHelpers(ast::Node* node);
  void checkClassExpressionDeferred(ast::Node* node);
  Type* checkDeleteExpression(ast::Node* node);
  void checkDeleteExpressionMustBeOptional(ast::Node* expr, ast::Symbol* symbol);
  Type* checkInstanceOfExpression(ast::Node* left, ast::Node* right, Type* leftType, Type* rightType,
                                  CheckMode checkMode);
  Type* checkInExpression(ast::Node* left, ast::Node* right, Type* leftType, Type* rightType);
  bool hasEmptyObjectIntersection(Type* t);
  std::vector<ast::Node*> getEffectiveDecoratorArguments(ast::Node* node);
  Signature* getDecoratorCallSignature(ast::Node* decorator);
  Signature* getLegacyDecoratorCallSignature(ast::Node* decorator);
  Signature* getESDecoratorCallSignature(ast::Node* decorator);
  Type* newClassDecoratorContextType(Type* classType);
  Type* newClassMethodDecoratorContextType(Type* classType, Type* valueType);
  Type* newClassGetterDecoratorContextType(Type* classType, Type* valueType);
  Type* newClassSetterDecoratorContextType(Type* classType, Type* valueType);
  Type* newClassAccessorDecoratorContextType(Type* thisType, Type* valueType);
  Type* newClassFieldDecoratorContextType(Type* thisType, Type* valueType);
  Type* getClassMemberDecoratorContextOverrideType(Type* nameType, bool isPrivate, bool isStatic);
  Type* newClassMemberDecoratorContextTypeForNode(ast::Node* node, Type* thisType, Type* valueType);
  Type* newClassAccessorDecoratorTargetType(Type* thisType, Type* valueType);
  Type* newClassAccessorDecoratorResultType(Type* thisType, Type* valueType);
  Type* newClassFieldDecoratorInitializerMutatorType(Type* thisType, Type* valueType);
  Signature* newESDecoratorCallSignature(Type* targetType, Type* contextType, Type* nonOptionalReturnType);
  Type* newFunctionType(std::span<Type* const> typeParameters, ast::Symbol* thisParameter,
                        std::span<ast::Symbol* const> parameters, Type* returnType);
  Type* newGetterFunctionType(Type* t);
  Type* newSetterFunctionType(Type* t);
  Signature* newCallSignature(std::span<Type* const> typeParameters, ast::Symbol* thisParameter,
                              std::span<ast::Symbol* const> parameters, Type* returnType);
  Type* newTypedPropertyDescriptorType(Type* propertyType);
  Type* getParentTypeOfClassElement(ast::Node* node);
  Type* getClassElementPropertyKeyType(ast::Node* element);
  Type* getContextualTypeForDecorator(ast::Node* decorator);
  std::vector<ast::Node*> getEffectiveCallArguments(ast::Node* node);
  Type* getContextualTypeForStaticPropertyDeclaration(ast::Node* declaration, ContextFlags contextFlags);
  Type* getContextualTypeForBindingElement(ast::Node* declaration, ContextFlags contextFlags);
  Type* getTypeForBindingElement(ast::Node* declaration);
  Type* getTypeForBindingElementParent(ast::Node* node, CheckMode checkMode);
  Type* getBindingElementTypeFromParentType(ast::Node* declaration, Type* parentType, bool noTupleBoundsCheck);
  Type* getRestType(Type* source, std::span<ast::Node* const> properties, ast::Symbol* symbol);
  Type* getFlowTypeOfDestructuring(ast::Node* node, Type* declaredType);
  ast::Node* getSyntheticElementAccess(ast::Node* node);
  ast::Node* getParentElementAccess(ast::Node* node);
  Type* getTypeFromBindingPattern(ast::Node* pattern, bool includePatternInType, bool reportErrors);
  Type* getTypeFromObjectBindingPattern(ast::Node* pattern, bool includePatternInType, bool reportErrors);
  Type* getTypeFromArrayBindingPattern(ast::Node* pattern, bool includePatternInType, bool reportErrors);
  Type* getTypeFromBindingElement(ast::Node* element, bool includePatternInType, bool reportErrors);
  Type* padObjectLiteralType(Type* t, ast::Node* pattern);
  std::string getPropertyNameFromBindingElement(ast::Node* e);
  Type* padTupleType(Type* t, ast::Node* pattern);
  void assignBindingElementTypes(ast::Node* pattern, Type* parentType);
  Type* checkDestructuringAssignment(ast::Node* node, Type* sourceType, CheckMode checkMode, bool rightIsThis);
  Type* checkObjectLiteralAssignment(ast::Node* node, Type* sourceType, bool rightIsThis);
  Type* checkObjectLiteralDestructuringPropertyAssignment(ast::Node* node, Type* objectLiteralType,
                                                          size_t propertyIndex, ast::NodeList* allProperties,
                                                          bool rightIsThis);
  Type* checkArrayLiteralAssignment(ast::Node* node, Type* sourceType, CheckMode checkMode);
  Type* checkArrayLiteralDestructuringElementAssignment(ast::Node* node, Type* sourceType, size_t elementIndex,
                                                        Type* elementType, CheckMode checkMode);
  Type* checkReferenceAssignment(ast::Node* target, Type* sourceType, CheckMode checkMode);
  Type* getNarrowedTypeOfSymbol(ast::Symbol* symbol, ast::Node* location);
  bool hasDefaultValue(ast::Node* node);
  Type* checkSyntheticExpression(ast::Node* node);
  int32_t getSpreadArgumentIndex(std::span<ast::Node* const> args);
  ast::Node* createSyntheticExpression(ast::Node* parent, Type* t, bool isSpread, ast::Node* tupleNameSource);
  void checkUnusedIdentifiers(std::span<ast::Node* const> potentiallyUnusedIdentifiers);
  bool isReferenced(ast::Symbol* symbol);
  void reportUnusedVariable(ast::Node* location, ast::DiagnosticPtr diagnostic);
  void reportUnused(ast::Node* location, UnusedKind kind, ast::DiagnosticPtr diagnostic);
  bool unusedIsError(UnusedKind kind);
  void checkUnusedClassMembers(ast::Node* node);
  void checkUnusedLocalsAndParameters(ast::Node* node);
  void reportUnusedLocal(ast::Node* node, std::string_view name);
  void reportUnusedVariables(ast::Node* node);
  void reportUnusedParameters(ast::Node* node);
  void reportUnusedBindingElements(ast::Node* node);
  void reportUnusedVariableDeclarations(std::span<ast::Node* const> declarations);
  bool isUnreferencedVariableDeclaration(ast::Node* node);
  void reportUnusedImports(ast::Node* node, std::span<ast::Node* const> unuseds);
  void checkUnusedInferTypeParameter(ast::Node* node);
  void checkUnusedTypeParameters(ast::Node* node);
  bool isUnreferencedTypeParameter(ast::Node* typeParameter);
  void checkUnusedRenamedBindingElements();
  Type* getIndexedAccessTypeEx(Type* objectType, Type* indexType, AccessFlags accessFlags, ast::Node* accessNode,
                               TypeAlias* alias);
  ast::Symbol* getGlobalOmitSymbol();
  Type* createIterableType(Type* iteratedType);
  void checkBindingElement(ast::Node* node);
  Type* getIndexType(Type* t);
  Type* getIndexTypeEx(Type* t, IndexFlags indexFlags);
  Type* getExtractStringType(Type* t);
  Type* getLiteralTypeFromProperties(Type* t, TypeFlags include, bool includeOrigin);
  bool isKeyTypeIncluded(Type* keyType, TypeFlags include);
  Type* getSubstitutionIntersection(Type* t);
  bool shouldDeferIndexType(Type* t, IndexFlags indexFlags);
  Type* getIndexTypeForGenericType(Type* t, IndexFlags indexFlags);
  bool isStringIndexSignatureOnlyTypeWorker(Type* t);
  bool shouldDeferIndexedAccessType(Type* objectType, Type* indexType, ast::Node* accessNode);
  Type* getSimplifiedIndexType(Type* t);
  Type* getSimplifiedIndexedAccessType(Type* t, bool writing);
  Type* getSimplifiedIndexedAccessTypeWorker(Type* t, bool writing);
  Type* distributeObjectOverIndexType(Type* objectType, Type* indexType, bool writing);
  Type* distributeIndexOverObjectType(Type* objectType, Type* indexType, bool writing);
  Type* getSimplifiedTypeOrConstraint(Type* t);
  Type* newIndexedAccessType(Type* objectType, Type* indexType, AccessFlags accessFlags);
  Type* newIndexType(Type* target, IndexFlags indexFlags);
  Type* getConstraintOfIndexedAccess(Type* t);
  Type* getConstraintFromIndexedAccess(Type* t);
  Type* computeConstraintFromIndexedAccess(Type* t);
  bool isMappedTypeGenericIndexedAccess(Type* t);
  bool isGenericReducibleType(Type* t);
  bool isReducibleIntersection(Type* t);
  Type* getUniqueLiteralTypeForTypeParameter(Type* t);
  bool isForInVariableForNumericPropertyNames(ast::Node* expr);
  ast::Symbol* getForInVariableSymbol(ast::Node* node);
  bool hasNumericPropertyNames(Type* t);
  Type* checkIndexedAccessIndexType(Type* t, ast::Node* accessNode);
  ast::Symbol* getConstituentProperty(Type* objectType, std::string_view propertyName);
  void checkIndexedAccessType(ast::Node* node);
  void checkMappedType(ast::Node* node);
  Type* getTypeFromIndexedAccessTypeNode(ast::Node* node);
  ast::Symbol* getGlobalExtractSymbol();
  void checkForInStatement(ast::Node* node);
  Type* getIndexTypeOrString(Type* t);
  Type* getKnownKeysOfTupleType(Type* t);
  Type* getActualTypeVariable(Type* t);
  void inferFromContravariantTypesWithPriority(InferenceState& n, Type* source, Type* target,
                                               InferencePriority newPriority);
  Type* createEmptyObjectTypeFromStringLiteral(Type* t);
  bool checkGrammarBindingElement(ast::Node* node);
  Type* getInitialOrAssignedType(FlowState* f, ast::FlowNode* flow);
  bool isEmptyArrayAssignment(ast::Node* node);
  Type* getInitialType(ast::Node* node);
  Type* getInitialTypeOfVariableDeclaration(ast::Node* node);
  Type* getTypeOfInitializer(ast::Node* node);
  Type* getInitialTypeOfBindingElement(ast::Node* node);
  Type* getAssignedType(ast::Node* node);
  Type* getAssignedTypeOfBinaryExpression(ast::Node* node);
  Type* getAssignedTypeOfArrayLiteralElement(ast::Node* node, ast::Node* element);
  Type* getTypeOfDestructuredArrayElement(Type* t, int32_t index);
  Type* getAssignedTypeOfSpreadExpression(ast::Node* node);
  Type* getTypeOfDestructuredSpreadExpression(Type* t);
  Type* getAssignedTypeOfPropertyAssignment(ast::Node* node);
  Type* getTypeOfDestructuredProperty(Type* t, ast::Node* name);
  Type* getAssignedTypeOfShorthandPropertyAssignment(ast::Node* node);
  Type* getTypeWithDefault(Type* t, ast::Node* defaultExpression);
  Type* getAssignmentReducedType(Type* declaredType, Type* assignedType);
  Type* getAssignmentReducedTypeWorker(Type* declaredType, Type* assignedType);
  bool typeMaybeAssignableTo(Type* source, Type* target);
  bool isArrayOrTupleOrIntersection(Type* t);
  Type* getTupleElementType(Type* t, int32_t index);
  Type* getNonNullableTypeIfNeeded(Type* t);
  Type* getNonUndefinedType(Type* t);
  bool isGenericTypeWithUndefinedConstraint(Type* t);
  Type* getContextFreeTypeOfExpression(ast::Node* node);
  Type* finalizeEvolvingArrayType(Type* t);
  ast::Node* getDiscriminantPropertyAccess(FlowState* f, ast::Node* expr, Type* computedType);
  ast::Node* getCandidateDiscriminantPropertyAccess(FlowState* f, ast::Node* expr);
  std::optional<std::string> getAccessedPropertyName(ast::Node* access);
  std::optional<std::string> tryGetElementAccessExpressionName(ast::Node* node);
  std::optional<std::string> tryGetNameFromEntityNameExpression(ast::Node* node);
  std::optional<std::string> getDestructuringPropertyName(ast::Node* node);
  std::optional<std::string> getLiteralPropertyNameText(ast::Node* name);
  bool isConstantReference(ast::Node* node);
  bool optionalChainContainsReference(ast::Node* source, ast::Node* target);
  ast::Node* getReferenceCandidate(ast::Node* node);
  bool hasMatchingArgument(ast::Node* expression, ast::Node* reference);
  bool isOrContainsMatchingReference(ast::Node* source, ast::Node* target);
  Type* replacePrimitivesWithLiterals(Type* typeWithPrimitives, Type* typeWithLiterals);
  Type* getSymbolHasInstanceMethodOfObjectType(Type* t);
  ast::Node* getTypePredicateArgument(TypePredicate* predicate, ast::Node* callExpression);
  bool isSymbolAssignedDefinitely(ast::Symbol* symbol);
  bool isSymbolAssigned(ast::Symbol* symbol);
  bool isPastLastAssignment(ast::Symbol* symbol, ast::Node* location);
  void ensureAssignmentsMarked(ast::Symbol* symbol);
  bool hasParentWithAssignmentsMarked(ast::Node* node);
  bool markNodeAssignmentsWorker(ast::Node* node);
  int32_t extendAssignmentPosition(ast::Node* node, ast::Node* declaration);

  // Type predicates and discriminants (relater.cpp)
  TypePredicate* getUnionOrIntersectionTypePredicate(std::span<Signature* const> signatures, bool isUnion);
  bool typePredicateKindsMatch(TypePredicate* a, TypePredicate* b);
  TypePredicate* createTypePredicateFromTypePredicateNode(ast::Node* node, Signature* signature);
  TypePredicate* instantiateTypePredicate(TypePredicate* predicate, TypeMapper* mapper);
  TypePredicate* newTypePredicate(TypePredicateKind kind, std::string_view parameterName, int32_t parameterIndex,
                                  Type* t);
  Ternary compareTypePredicateRelatedTo(TypePredicate* source, TypePredicate* target, bool reportErrors,
                                        const ErrorReporter& errorReporter, const TypeComparer& compareTypes);
  Ternary compareTypePredicatesIdentical(TypePredicate* source, TypePredicate* target,
                                         const SimpleTypeComparer& compareTypes);
  bool isTypeDerivedFrom(Type* source, Type* target);
  Type* findMatchingDiscriminantType(Type* source, Type* target, const SimpleTypeComparer& isRelatedTo);
  std::vector<ast::Symbol*> findDiscriminantProperties(std::span<ast::Symbol* const> sourceProperties, Type* target);
  bool isDiscriminantProperty(Type* t, std::string_view name);
  Type* getMatchingUnionConstituentForType(Type* unionType, Type* t);
  std::string_view getKeyPropertyName(Type* t);
  Type* getConstituentTypeForKeyType(Type* t, Type* keyType);
  void computeKeyPropertyNameAndMap(Type* t);
  std::string_view getKeyPropertyCandidateName(std::span<Type* const> types);
  ConstituentMap* mapTypesByKeyProperty(std::span<Type* const> types, std::string_view keyPropertyName);
  TypePredicate* getTypePredicateFromBody(ast::Node* fn);
  TypePredicate* checkIfExpressionRefinesAnyParameter(ast::Node* fn, ast::Node* expr);
  Type* checkIfExpressionRefinesParameter(ast::Node* fn, ast::Node* expr, ast::Node* param, Type* initType);

  // Facts, nullability, and unions (checker_3.cpp, checker_4.cpp)
  bool isFunctionType(Type* t);
  bool isNullableType(Type* t);
  bool isUnitLikeType(Type* t);
  Type* removeType(Type* t, Type* targetType);
  bool isUniformUnionType(Type* t);
  bool computeIsUniformUnionType(std::span<Type* const> types);
  Type* getTypeOfPropertyOrIndexSignatureOfType(Type* t, std::string_view name);
  Type* getUnionOrIntersectionType(std::span<Type* const> types, bool isUnion, UnionReduction unionReduction);
  bool allTypesAssignableToKind(Type* source, TypeFlags kind);
  bool isFunctionObjectType(Type* t);
  Type* getAdjustedTypeWithFacts(Type* t, TypeFacts facts);
  Type* removeNullableByIntersection(Type* t, TypeFacts targetFacts, TypeFacts otherFacts, TypeFacts otherIncludesFacts,
                                     Type* otherType);
  Type* recombineUnknownType(Type* t);
  Type* getGlobalNonNullableTypeInstantiation(Type* t);
  bool isSomeSymbolAssigned(ast::Node* rootDeclaration);
  bool isSomeSymbolAssignedWorker(ast::Node* node);
  bool isSameScopedBindingElement(ast::Node* node, ast::Node* declaration);
  Type* removeOptionalityFromDeclaredType(Type* declaredType, ast::Node* declaration);
  bool parameterInitializerContainsUndefined(ast::Node* declaration);

  // grammarchecks.cpp
  bool grammarErrorOnFirstToken(ast::Node* node, const diagnostics::Message& message,
                                std::vector<std::string> args = {});
  bool grammarErrorAtPos(ast::Node* nodeForSourceFile, int32_t start, int32_t length,
                         const diagnostics::Message& message, std::vector<std::string> args = {});
  bool grammarErrorOnNode(ast::Node* node, const diagnostics::Message& message, std::vector<std::string> args = {});
  bool grammarErrorOnNodeSkippedOnNoEmit(ast::Node* node, const diagnostics::Message& message,
                                         std::vector<std::string> args = {});
  bool isInitializerSimpleLiteralEnumReference(ast::Node* expr);
  bool checkGrammarRegularExpressionLiteral(ast::RegularExpressionLiteral* node);
  bool checkGrammarExportDeclaration(ast::ExportDeclaration* node);
  bool checkGrammarModuleElementContext(ast::Node* node, const diagnostics::Message& errorMessage);
  bool checkGrammarImportClause(ast::ImportClause* node);
  bool checkGrammarMetaProperty(ast::Node* node);
  bool checkGrammarImportCallExpression(ast::Node* node);
  bool checkGrammarImportAttributeValues(ast::ImportAttributes* node);
  bool checkGrammarTypeOnlyNamedImportsOrExports(ast::Node* namedBindings);
  bool checkGrammarImportAttributesType(ast::TypeLiteralNode* attributes);
  bool checkGrammarPrivateIdentifierExpression(ast::Node* privId);
  bool checkGrammarMappedType(ast::MappedTypeNode* node);
  void reportTopLevelAwaitModuleOrTarget(ast::SourceFile* sourceFile, core::FunctionRef<core::TextRange()> getSpan,
                                         const diagnostics::Message& message, bool useNodeRange, ast::Node* node);
  bool checkGrammarAwaitOrAwaitUsing(ast::Node* node);
  bool checkGrammarYieldExpression(ast::Node* node);
  bool checkGrammarDecorator(ast::Decorator* decorator);
  bool checkGrammarModifiers(ast::Node* node);
  bool reportObviousModifierErrors(ast::Node* node);
  ast::Node* findFirstModifierExcept(ast::Node* node, ast::Kind allowedModifier);
  ast::Node* findFirstIllegalModifier(ast::Node* node);
  bool reportObviousDecoratorErrors(ast::Node* node);
  ast::Node* findFirstIllegalDecorator(ast::Node* node);
  bool checkGrammarAsyncModifier(ast::Node* node, ast::Node* asyncModifier);
  bool checkGrammarForDisallowedTrailingComma(ast::NodeList* list, const diagnostics::Message& diag);
  bool checkGrammarForAtLeastOneTypeArgument(ast::Node* node, ast::NodeList* typeArguments);
  bool checkGrammarTaggedTemplateChain(ast::Node* node);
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
  bool checkGrammarForInOrForOfStatement(ast::ForInOrOfStatement* forInOrOfStatement);
  void checkGrammarNumericLiteral(ast::NumericLiteral* node);
  bool checkGrammarBigIntLiteral(ast::BigIntLiteral* node);
  bool checkGrammarTypeOperatorNode(ast::Node* node);
  bool checkGrammarTypeParameterList(ast::NodeList* typeParameters, ast::SourceFile* file);
  bool checkGrammarParameterList(ast::NodeList* parameters);
  bool checkGrammarForUseStrictSimpleParameterList(ast::Node* node);
  bool checkGrammarFunctionLikeDeclaration(ast::Node* node);
  bool checkGrammarArrowFunction(ast::Node* node, ast::SourceFile* file);
  bool checkGrammarIndexSignatureParameters(ast::IndexSignatureDeclaration* node);
  bool checkGrammarIndexSignature(ast::IndexSignatureDeclaration* node);
  bool checkGrammarHeritageClause(ast::HeritageClause* node);
  bool checkGrammarExpressionWithTypeArguments(ast::Node* node);
  bool checkGrammarInterfaceDeclaration(ast::InterfaceDeclaration* node);
  bool checkGrammarComputedPropertyName(ast::Node* node);
  bool checkGrammarForGenerator(ast::Node* node);
  bool checkGrammarForInvalidQuestionMark(ast::Node* postfixToken, const diagnostics::Message& message);
  bool checkGrammarForInvalidExclamationToken(ast::Node* postfixToken, const diagnostics::Message& message);
  bool checkGrammarObjectLiteralExpression(ast::ObjectLiteralExpression* node, bool inDestructuring);
  bool checkGrammarJsxElement(ast::Node* node);
  bool checkGrammarJsxName(ast::Node* node);
  bool checkGrammarJsxExpression(ast::Node* node);
  bool checkGrammarConstructorTypeParameters(ast::Node* node);
  bool checkGrammarConstructorTypeAnnotation(ast::Node* node);
  bool checkGrammarAccessor(ast::Node* accessor);
  bool doesAccessorHaveCorrectParameterCount(ast::Node* accessor);
  bool checkGrammarForInvalidDynamicName(ast::Node* node, const diagnostics::Message& message);
  bool checkGrammarMethod(ast::Node* node);
  bool checkGrammarBreakOrContinueStatement(ast::Node* node);
  bool checkGrammarProperty(ast::Node* node);
  std::optional<std::string> getEffectivePropertyNameForPropertyNameNode(ast::Node* name);
  std::optional<std::string> tryGetNameFromType(Type* t);

  // symbolaccessibility.cpp
  bool isTypeSymbolAccessible(ast::Symbol* typeSymbol, ast::Node* enclosingDeclaration);
  bool isValueSymbolAccessible(ast::Symbol* symbol, ast::Node* enclosingDeclaration);
  std::optional<printer::SymbolAccessibilityResult> isAnySymbolAccessible(
      std::span<ast::Symbol* const> symbols, ast::Node* enclosingDeclaration, ast::Symbol* initialSymbol,
      ast::SymbolFlags meaning, bool shouldComputeAliasesToMakeVisible, bool allowModules);
  std::vector<ast::Symbol*> getWithAlternativeContainers(ast::Symbol* container, ast::Symbol* symbol,
                                                         ast::Node* enclosingDeclaration, ast::SymbolFlags meaning);
  std::vector<ast::Symbol*> getAlternativeContainingModules(ast::Symbol* symbol, ast::Node* enclosingDeclaration);
  std::vector<ast::Symbol*> getExternalModuleContainers(ast::Symbol* symbol);
  void buildExternalModuleContainerIndex();
  std::vector<ast::Symbol*> scanExternalModuleContainers(ast::Symbol* symbol);
  ast::Symbol* getVariableDeclarationOfObjectLiteral(ast::Symbol* symbol, ast::SymbolFlags meaning);
  ast::Symbol* getExternalModuleContainer(ast::Node* declaration);
  ast::Symbol* getFileSymbolIfFileSymbolExportEqualsContainer(ast::Node* d, ast::Symbol* container);
  std::vector<ast::Symbol*> getContainersOfSymbol(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                                  ast::SymbolFlags meaning);
  ast::Symbol* getAliasForSymbolInContainer(ast::Symbol* container, ast::Symbol* symbol);
  std::vector<ast::Symbol*> getAccessibleSymbolChain(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                                     ast::SymbolFlags meaning, bool useOnlyExternalAliasing);
  std::vector<ast::Symbol*> getAccessibleSymbolChainEx(const AccessibleSymbolChainContext& ctx);
  std::vector<ast::Symbol*> getAccessibleSymbolChainFromSymbolTable(const AccessibleSymbolChainContext& ctx,
                                                                    const ast::SymbolTable* t, SymbolTableID tableId,
                                                                    bool ignoreQualification, bool isLocalNameLookup);
  std::vector<ast::Symbol*> getSymbolTableAliases(const ast::SymbolTable* symbols, SymbolTableID tableId);
  std::vector<ast::Symbol*> trySymbolTable(const AccessibleSymbolChainContext& ctx, const ast::SymbolTable* symbols,
                                           SymbolTableID tableId, bool ignoreQualification, bool isLocalNameLookup);
  int compareSymbolChains(std::span<ast::Symbol* const> a, std::span<ast::Symbol* const> b);
  std::vector<ast::Symbol*> getCandidateListForSymbol(const AccessibleSymbolChainContext& ctx,
                                                      ast::Symbol* symbolFromSymbolTable,
                                                      ast::Symbol* resolvedImportedSymbol, bool ignoreQualification);
  bool isAccessible(const AccessibleSymbolChainContext& ctx, ast::Symbol* symbolFromSymbolTable,
                    ast::Symbol* resolvedAliasSymbol, bool ignoreQualification);
  bool canQualifySymbol(const AccessibleSymbolChainContext& ctx, ast::Symbol* symbolFromSymbolTable,
                        ast::SymbolFlags meaning);
  bool needsQualification(ast::Symbol* symbol, ast::Node* enclosingDeclaration, ast::SymbolFlags meaning);
  bool someSymbolTableInScope(ast::Node* enclosingDeclaration, const SymbolTableInScopeCallback& callback);
  ast::SymbolTable* getClassExpressionNameTable(ast::Node* location);
  printer::SymbolAccessibilityResult isSymbolAccessible(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                                        ast::SymbolFlags meaning,
                                                        bool shouldComputeAliasesToMakeVisible);
  bool isSymbolAccessibleByFlags(ast::Symbol* symbol, ast::Node* enclosingDeclaration, ast::SymbolFlags flags);
  printer::SymbolAccessibilityResult isSymbolAccessibleWorker(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                                              ast::SymbolFlags meaning,
                                                              bool shouldComputeAliasesToMakeVisible,
                                                              bool allowModules);

  // emitsupport.cpp
  bool isDeclarationVisible(ast::Node* node);
  bool determineIfDeclarationIsVisible(ast::Node* node);
  printer::SymbolAccessibilityResult isEntityNameVisible(ast::Node* entityName, ast::Node* enclosingDeclaration,
                                                         bool shouldComputeAliasToMakeVisible);
  std::optional<printer::SymbolAccessibilityResult> hasVisibleDeclarations(ast::Symbol* symbol,
                                                                           bool shouldComputeAliasToMakeVisible);
  bool requiresAddingImplicitUndefined(ast::Node* declaration, ast::Symbol* symbol, ast::Node* enclosingDeclaration);
  bool requiresAddingImplicitUndefinedWorker(ast::Node* parameter, ast::Node* enclosingDeclaration);
  bool declaredParameterTypeContainsUndefined(ast::Node* parameter);
  bool isOptionalUninitializedParameterProperty(ast::Node* parameter);
  bool isRequiredInitializedParameter(ast::Node* parameter, ast::Node* enclosingDeclaration);

  // nodebuilder.cpp
  NodeBuilder& getNodeBuilder();
  // The emit context of declaration emit's builders. Go makes one per file and frees its nodes once nothing references
  // them; checker caches such as the symbol chain cache key on node addresses, so tspp keeps one for the checker's
  // lifetime.
  printer::EmitContext& declarationEmitContext();
  void releaseNodeBuilder();

  // emitresolver.cpp
  pseudochecker::PseudoChecker& pseudoChecker();

  // jsdoc.cpp
  void checkUnmatchedJSDocParameters(ast::Node* node);
  void checkJSDocAugmentsTagMatchesExtends(ast::Node* node, ast::Node* baseTypeNode, Type* baseType);

  // jsx.cpp
  struct JsxElaborationElement {
    ast::Node* errorNode = nullptr;
    ast::Node* innerExpression = nullptr;
    Type* nameType = nullptr;
    // Optional: creates a custom diagnostic for this element
    std::function<ast::DiagnosticPtr(ast::Node*)> createDiagnostic;
  };
  using InvalidTextDiagnostic = std::function<std::pair<const diagnostics::Message*, std::vector<std::string>>()>;
  Type* checkJsxElement(ast::Node* node, CheckMode checkMode);
  void checkJsxElementDeferred(ast::Node* node);
  Type* checkJsxExpression(ast::Node* node, CheckMode checkMode);
  Type* checkJsxSelfClosingElement(ast::Node* node, CheckMode checkMode);
  void checkJsxSelfClosingElementDeferred(ast::Node* node);
  Type* checkJsxFragment(ast::Node* node);
  Type* checkJsxAttributes(ast::Node* node, CheckMode checkMode);
  void checkJsxOpeningLikeElementOrOpeningFragment(ast::Node* node);
  void checkJsxPreconditions(ast::Node* errorNode);
  void checkJsxReturnAssignableToAppropriateBound(JsxReferenceKind refKind, Type* elemInstanceType,
                                                  ast::Node* openingLikeElement);
  std::vector<Type*> inferJsxTypeArguments(ast::Node* node, Signature* signature, CheckMode checkMode,
                                           InferenceContext* context);
  Type* getContextualTypeForJsxExpression(ast::Node* node, ContextFlags contextFlags);
  Type* getContextualTypeForJsxAttribute(ast::Node* attribute, ContextFlags contextFlags);
  Type* getContextualJsxElementAttributesType(ast::Node* node, ContextFlags contextFlags);
  Type* getContextualTypeForChildJsxExpression(ast::Node* node, ast::Node* child, ContextFlags contextFlags);
  Type* discriminateContextualTypeByJSXAttributes(ast::Node* node, Type* contextualType);
  bool elaborateJsxComponents(ast::Node* node, Type* source, Type* target, Relation* relation,
                              std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  std::vector<JsxElaborationElement> generateJsxChildren(ast::Node* node,
                                                         const InvalidTextDiagnostic& getInvalidTextDiagnostic);
  JsxElaborationElement getElaborationElementForJsxChild(ast::Node* child, Type* nameType,
                                                         const InvalidTextDiagnostic& getInvalidTextDiagnostic);
  bool elaborateIterableOrArrayLikeTargetElementwise(std::span<const JsxElaborationElement> iterator, Type* source,
                                                     Type* target, Relation* relation,
                                                     std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  ast::Symbol* getSuggestedSymbolForNonexistentJSXAttribute(std::string_view name, Type* containingType);
  Type* getJSXFragmentType(ast::Node* node);
  Signature* resolveJsxOpeningLikeElement(ast::Node* node, std::vector<Signature*>* candidatesOutArray,
                                          CheckMode checkMode);
  ast::Symbol* getSymbolOfJsxTagName(ast::Node* tagName);
  bool checkApplicableSignatureForJsxCallLikeElement(ast::Node* node, Signature* signature, Relation* relation,
                                                     CheckMode checkMode, bool reportErrors,
                                                     std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  Type* createJsxAttributesTypeFromAttributesProperty(ast::Node* openingLikeElement, CheckMode checkMode);
  Type* checkJsxAttribute(ast::Node* node, CheckMode checkMode);
  std::vector<Type*> checkJsxChildren(ast::Node* node, CheckMode checkMode);
  std::vector<Signature*> getUninstantiatedJsxSignaturesOfType(Type* elementType, ast::Node* caller);
  Type* getEffectiveFirstArgumentForJsxSignature(Signature* signature, ast::Node* node);
  Type* getJsxPropsTypeFromCallSignature(Signature* sig, ast::Node* context);
  Type* getJsxPropsTypeFromClassType(Signature* sig, ast::Node* context);
  Type* getJsxPropsTypeForSignatureFromMember(Signature* sig, std::string_view forcedLookupLocation);
  Type* getJsxManagedAttributesFromLocatedAttributes(ast::Node* context, ast::Symbol* ns, Type* attributesType);
  Type* instantiateAliasOrInterfaceWithDefaults(ast::Symbol* managedSym, std::span<Type* const> typeArguments,
                                                bool inJavaScript);
  ast::Symbol* getJsxLibraryManagedAttributes(ast::Symbol* jsxNamespace);
  ast::Symbol* getJsxElementTypeSymbol(ast::Symbol* jsxNamespace);
  std::string_view getJsxElementPropertiesName(ast::Symbol* jsxNamespace);
  std::string_view getJsxElementChildrenPropertyName(ast::Symbol* jsxNamespace);
  std::string_view getNameFromJsxElementAttributesContainer(std::string_view nameOfAttribPropContainer,
                                                            ast::Symbol* jsxNamespace);
  Type* getStaticTypeOfReferencedJsxConstructor(ast::Node* context);
  Type* getIntrinsicAttributesTypeFromStringLiteralType(Type* t, ast::Node* location);
  JsxReferenceKind getJsxReferenceKind(ast::Node* node);
  Signature* createSignatureForJSXIntrinsic(ast::Node* node, Type* result);
  Type* getIntrinsicAttributesTypeFromJsxOpeningLikeElement(ast::Node* node);
  ast::Symbol* getIntrinsicTagSymbol(ast::Node* node);
  Type* getJsxStatelessElementTypeAt(ast::Node* location);
  Type* getJsxElementClassTypeAt(ast::Node* location);
  Type* getJsxElementTypeAt(ast::Node* location);
  Type* getJsxElementTypeTypeAt(ast::Node* location);
  Type* getJsxType(std::string_view name, ast::Node* location);
  ast::Symbol* getJsxNamespaceAt(ast::Node* location);
  std::string getJsxNamespace(ast::Node* location);
  std::string getLocalJsxNamespace(ast::SourceFile* file);
  ast::Node* getJsxFactoryEntity(ast::Node* location);
  ast::Node* getJsxFragmentFactoryEntity(ast::Node* location);
  ast::Node* parseIsolatedEntityName(std::string_view name);
  ast::Symbol* getJsxNamespaceContainerForImplicitImport(ast::Node* location);
  std::pair<std::string_view, ast::Node*> getJSXRuntimeImportSpecifier(ast::SourceFile* file);

  // relater.cpp
  bool isTypeIdenticalTo(Type* source, Type* target);
  bool isTypeAssignableTo(Type* source, Type* target);
  bool isTypeSubtypeOf(Type* source, Type* target);
  bool isTypeStrictSubtypeOf(Type* source, Type* target);
  bool isTypeComparableTo(Type* source, Type* target);
  bool areTypesComparable(Type* type1, Type* type2);
  bool isTypeRelatedTo(Type* source, Type* target, Relation* relation);
  bool isSimpleTypeRelatedTo(Type* source, Type* target, Relation* relation, const ErrorReporter& errorReporter = {});
  bool isSimpleTypeRelatedToWorker(Type* source, Type* target, Relation* relation,
                                   const ErrorReporter& errorReporter = {});
  bool isEnumTypeRelatedTo(ast::Symbol* source, ast::Symbol* target, const ErrorReporter& errorReporter);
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
  bool elaborateDidYouMeanToCallOrConstruct(ast::Node* node, Type* source, Type* target, Relation* relation,
                                            SignatureKind kind, const diagnostics::Message* headMessage,
                                            std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  bool elaborateObjectLiteral(ast::Node* node, Type* source, Type* target, Relation* relation,
                              std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  bool elaborateArrayLiteral(ast::Node* node, Type* source, Type* target, Relation* relation,
                             std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  bool elaborateElement(Type* source, Type* target, Relation* relation, ast::Node* prop, ast::Node* next,
                        Type* nameType, const diagnostics::Message* errorMessage,
                        const std::function<ast::DiagnosticPtr(ast::Node*)>& diagnosticFactory,
                        std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  Type* getBestMatchIndexedAccessTypeOrUndefined(Type* source, Type* target, Type* nameType);
  Type* checkExpressionForMutableLocationWithContextualType(ast::Node* next, Type* sourcePropType);
  bool elaborateArrowFunction(ast::Node* node, Type* source, Type* target, Relation* relation,
                              std::vector<ast::DiagnosticPtr>* diagnosticOutput);
  std::pair<std::string, std::string> getTypeNamesForErrorDisplay(Type* left, Type* right);
  std::string getTypeNameForErrorDisplay(Type* t);
  bool symbolValueDeclarationIsContextSensitive(ast::Symbol* symbol);
  bool typeCouldHaveTopLevelSingletonTypes(Type* t);
  Relater* getRelater();
  void putRelater(Relater* r);
  bool isWeakType(Type* t);
  bool hasCommonProperties(Type* source, Type* target, bool isComparingJsxAttributes);
  bool isKnownProperty(Type* targetType, std::string_view name, bool isComparingJsxAttributes);
  bool isNewerInStore(Type* t, Type* last, bool inferring, Type** previous);
  bool isDeeplyNestedType(Type* t, std::span<Type* const> stack, size_t maxDepth, Type** previous = nullptr);
  bool hasMatchingRecursionIdentity(Type* t, RecursionId identity);
  RecursionId getRecursionIdentity(Type* t);
  Type* getRecursionIdentityTarget(Type* t, bool cachedOnly = false);
  RecursionId getRecursionIdentityFromTarget(Type* t);
  Type* getTypeOfPropertyInTypes(std::span<Type* const> types, std::string_view name);
  Type* getTypeOfPropertyInType(Type* t, std::string_view name);
  Type* discriminateTypeByDiscriminableItems(Type* target, const Discriminator& discriminator);
  Type* filterPrimitivesIfContainsNonPrimitive(Type* unionType);
  bool isTypeSubsetOf(Type* source, Type* target);
  bool isTypeSubsetOfUnion(Type* source, Type* target);
  Type* getBestMatchingType(Type* source, Type* target, const SimpleTypeComparer& isRelatedTo);
  Type* findMatchingTypeReferenceOrTypeAliasReference(Type* source, Type* unionTarget);
  Type* findBestTypeForInvokable(Type* source, Type* unionTarget, SignatureKind kind);
  Type* findMostOverlappyType(Type* source, Type* unionTarget);
  Type* findBestTypeForObjectLiteral(Type* source, Type* unionTarget);
  bool shouldReportUnmatchedPropertyError(Type* source, Type* target);
  ast::Symbol* getUnmatchedProperty(Type* source, Type* target, bool requireOptionalProperties,
                                    bool matchDiscriminantProperties);
  std::vector<ast::Symbol*> getUnmatchedProperties(Type* source, Type* target, bool requireOptionalProperties,
                                                   bool matchDiscriminantProperties);
  ast::Symbol* getUnmatchedPropertiesWorker(Type* source, Type* target, bool requireOptionalProperties,
                                            bool matchDiscriminantProperties, std::vector<ast::Symbol*>* propsOut);
  bool isObjectTypeWithInferableIndex(Type* t);
  const VarianceLinks& getVariances(Type* t, bool forInference = false);
  const VarianceLinks& getAliasVariances(ast::Symbol* symbol, bool forInference = false);
  VarianceLinks& getVariancesWorker(ast::Symbol* symbol, std::span<Type* const> typeParameters);
  int getVarianceStackIndex(ast::Symbol* symbol);
  Type* createMarkerType(ast::Symbol* symbol, Type* source, Type* target);
  bool isMarkerType(Type* t);
  ast::ModifierFlags getTypeParameterModifiers(Type* tp);
  Type* getNonArrayRestType(Signature* signature);
  Type* getEffectiveRestType(Signature* signature);
  bool hasCovariantVoidArgument(std::span<Type* const> typeArguments, std::span<VarianceFlags const> variances);
  bool isSignatureAssignableTo(Signature* source, Signature* target, bool ignoreReturnTypes);
  Ternary compareSignaturesRelated(Signature* source, Signature* target, SignatureCheckMode checkMode,
                                   bool reportErrors, const ErrorReporter& errorReporter,
                                   const TypeComparer& compareTypes, TypeMapper* reportUnreliableMarkers);
  std::vector<Signature*> findMatchingSignatures(std::span<const std::span<Signature* const>> signatureLists,
                                                 Signature* signature, size_t listIndex);
  Signature* findMatchingSignature(std::span<Signature* const> signatureList, Signature* signature, bool partialMatch,
                                   bool ignoreThisTypes, bool ignoreReturnTypes);
  bool compareTypeParametersIdentical(std::span<Type* const> sourceParams, std::span<Type* const> targetParams);
  Ternary compareSignaturesIdentical(Signature* source, Signature* target, bool partialMatch, bool ignoreThisTypes,
                                     bool ignoreReturnTypes, const SimpleTypeComparer& compareTypes);
  bool isMatchingSignature(Signature* source, Signature* target, bool partialMatch);
  bool isTopSignature(Signature* s);
  int32_t getParameterCount(Signature* signature);
  int32_t getMinArgumentCount(Signature* signature);
  int32_t getMinArgumentCountEx(Signature* signature, MinArgumentCountFlags flags);
  Type* getTypeAtPosition(Signature* signature, int32_t pos);
  Type* tryGetTypeAtPosition(Signature* signature, int32_t pos);
  Type* getThisTypeOfSignature(Signature* signature);
  bool isInstantiatedGenericParameter(Signature* signature, int32_t pos);
  ast::Node* getNameableDeclarationAtPosition(Signature* signature, int32_t pos);
  bool isValidDeclarationForTupleLabel(ast::Node* d);
  Type* sliceTupleType(Type* t, int32_t index, int32_t endSkipCount);
  Type* getRestArrayTypeOfTupleType(Type* t);
  std::string getTupleElementLabel(const TupleElementInfo& elementInfo, ast::Symbol* restSymbol, int32_t index);
  std::string getTupleElementLabelFromBindingElement(ast::Node* node, int32_t index, ElementFlags elementFlags);
  std::string getParameterNameAtPosition(Signature* signature, int32_t pos);
  bool isResolvingReturnTypeOfSignature(Signature* signature);
  Type* getEffectiveConstraintOfIntersection(std::span<Type* const> types, bool targetIsUnion);
  bool templateLiteralTypesDefinitelyUnrelated(TemplateLiteralType* source, TemplateLiteralType* target);
  bool isDefinitelyNotRelatedToTemplateLiteral(Type* source, TemplateLiteralType* target, Relation* relation);
  bool isTypeMatchedByTemplateLiteralType(Type* source, TemplateLiteralType* target, const TypeComparer& compareTypes);
  std::optional<std::vector<Type*>> inferTypesFromTemplateLiteralType(Type* source, TemplateLiteralType* target,
                                                                      const TypeComparer& compareTypes);
  std::optional<std::vector<Type*>> inferFromLiteralPartsToTemplateLiteral(
      std::span<std::string_view const> sourceTexts, std::span<Type* const> sourceTypes, TemplateLiteralType* target);
  Type* getStringLikeTypeForType(Type* t);
  bool isValidTypeForTemplateLiteralPlaceholder(Type* source, Type* target, const TypeComparer& compareTypes);
  bool isMemberOfStringMapping(Type* source, Type* target);
  std::pair<Type*, Type*> applyTargetStringMappingToSource(Type* source, Type* target);
  std::pair<CacheHashKey, bool> getRelationKey(Type* source, Type* target, IntersectionState intersectionState,
                                               bool isIdentity, bool ignoreConstraints);
  bool writeGenericTypeReferences(KeyBuilder& b, Type* source, Type* target, bool ignoreConstraints);
  bool isTypeReferenceWithGenericArguments(Type* t);
  bool isEmptyArrayLiteralType(Type* t);
  bool isEmptyLiteralType(Type* t);
  bool isReadonlyArrayType(Type* t) const {
    return core::hasFlag(t->objectFlags, ObjectFlags::Reference) && t->target() == globalReadonlyArrayType_;
  }
  bool isArrayOrTupleType(Type* t) const { return isArrayType(t) || isTupleType(t); }
  Type* reportUnreliableWorker(Type* t);
  Type* reportUnmeasurableWorker(Type* t);
  Ternary compareTypesSubtypeOf(Type* source, Type* target);
  Ternary compareTypesIdentical(Type* s, Type* t);
  Ternary compareTypesAssignable(Type* s, Type* t, bool reportErrors);
  bool containsMissingType(Type* t);
  std::vector<ast::Symbol*> getExactOptionalUnassignableProperties(Type* source, Type* target);
  bool isExactOptionalPropertyMismatch(Type* source, Type* target);
  std::string getPropertyNameFromIndex(Type* indexType, ast::Node* accessNode);

  // printer.cpp
  std::string typePredicateToStringEx(TypePredicate* typePredicate, ast::Node* enclosingDeclaration,
                                      TypeFormatFlags flags);
  std::vector<Type*> formatUnionTypes(std::span<Type* const> types, bool expandingEnum);

  // Reference / alias marking (checker_4.cpp)
  void markLinkedReferences(ast::Node* location, ReferenceHint hint, ast::Symbol* propSymbol = nullptr,
                            Type* parentType = nullptr);
  void markIdentifierAliasReferenced(ast::Node* location);
  void markPropertyAliasReferenced(ast::Node* location, ast::Symbol* propSymbol, Type* parentType);
  void markExportAssignmentAliasReferenced(ast::Node* location);
  void markJsxAliasReferenced(ast::Node* node);
  void markImportEqualsAliasReferenced(ast::Node* location);
  void markExportSpecifierAliasReferenced(ast::Node* location);
  void checkExternalEmitHelpers(ast::Node* location, ExternalEmitHelpers helpers);
  bool hasSignatureWithArityGreaterThan(ast::Symbol* symbol, int32_t arity);
  std::vector<std::string_view> getHelperNames(ExternalEmitHelpers helper);
  ast::Symbol* resolveHelpersModule(ast::SourceFile* file, ast::Node* errorNode);
  void markDecoratorAliasReferenced(ast::Node* node);
  ast::Node* getParameterTypeNodeForDecoratorCheck(ast::Node* node);
  void markDecoratorMedataDataTypeNodeAsReferenced(ast::Node* node);
  ast::Node* getEntityNameForDecoratorMetadata(ast::Node* node);
  ast::Node* getEntityNameForDecoratorMetadataFromTypeList(std::span<ast::Node* const> typeNodes);
  void markEntityNameOrEntityExpressionAsReference(ast::Node* typeName, bool forDecoratorMetadata);
  void markAliasReferenced(ast::Symbol* symbol, ast::Node* location);
  void markAliasSymbolAsReferenced(ast::Symbol* symbol);
  void markExportAsReferenced(ast::Node* node);

  std::vector<ast::DiagnosticPtr> getDiagnosticsImpl(ast::SourceFile* sourceFile,
                                                     ast::DiagnosticsCollection& collection);

  // utilities.cpp (Checker member helpers)
  bool isJSLiteralType(Type* t);
  bool isUncheckedJSSuggestion(ast::Node* node, ast::Symbol* suggestion, bool excludeClasses);
  ast::NodeFlags getCombinedNodeFlagsCached(ast::Node* node);
  ast::ModifierFlags getCombinedModifierFlagsCached(ast::Node* node);
  bool isInAmbientOrTypeNode(ast::Node* node);
  bool isVarConstLike(ast::Node* node);
  bool isConstantVariable(ast::Symbol* symbol);
  bool isReadonlyAssignmentDeclaration(ast::Node* node);
  bool isReadonlySymbol(ast::Symbol* symbol);
  bool isAssignmentToReadonlyEntity(ast::Node* expr, ast::Symbol* symbol, AssignmentKind assignmentKind);
  bool isNullOrUndefined(ast::Node* node);
  bool isMutableLocalVariableDeclaration(ast::Node* node);
  bool isParameterOrMutableLocalVariable(ast::Symbol* symbol);
  ast::Node* getControlFlowContainer(ast::Node* node);
  bool isSideEffectFree(ast::Node* node);
  bool isIndirectCall(ast::Node* node);
  bool isOptionalParameter(ast::Node* node);
  bool isArrayType(Type* t) const {
    return core::hasFlag(t->objectFlags, ObjectFlags::Reference) &&
           (t->target() == globalArrayType_ || t->target() == globalReadonlyArrayType_);
  }

  // inference.cpp
  void inferTypes(std::span<InferenceInfo* const> inferences, Type* originalSource, Type* originalTarget,
                  InferencePriority priority, bool contravariant);
  void inferFromTypes(InferenceState& n, Type* source, Type* target);
  void inferFromAliasTypeArguments(InferenceState& n, Type* source, Type* target);
  void inferFromReferenceTypeArguments(InferenceState& n, Type* source, Type* target);
  void inferFromTypeArguments(InferenceState& n, std::span<Type* const> sourceTypes, std::span<Type* const> targetTypes,
                              std::span<VarianceFlags const> variances);
  void inferWithPriority(InferenceState& n, Type* source, Type* target, InferencePriority newPriority);
  void inferFromContravariantTypes(InferenceState& n, Type* source, Type* target);
  void inferFromContravariantTypesIfStrictFunctionTypes(InferenceState& n, Type* source, Type* target);
  bool arrayOfInlineType(Type* t);
  bool anyRecursionReference(Type* t, core::FunctionRef<bool(Type*)> matches);
  bool isClosedArrayMapping(Type* t);
  bool hiddenReferenceRepeat(Type* t, std::span<Type* const> stack);
  bool trackInferenceNesting(InferenceState& n, bool reference);
  bool repeatsReferenceInference(InferenceState& n, Type* source, Type* target, bool nested = false);
  void invokeOnce(InferenceState& n, Type* source, Type* target,
                  void (Checker::*action)(InferenceState&, Type*, Type*));
  std::pair<std::vector<Type*>, std::vector<Type*>> inferFromMatchingTypes(InferenceState& n,
                                                                           std::span<Type* const> sources,
                                                                           std::span<Type* const> targets,
                                                                           bool (Checker::*matches)(Type*, Type*),
                                                                           bool sort);
  int compareTypesAndDepth(Type* t1, Type* t2);
  int getTypeDepth(Type* t, int maxDepth);
  int getTypeListDepth(std::span<Type* const> types, int maxDepth);
  void inferToMultipleTypes(InferenceState& n, Type* source, std::span<Type* const> targets, TypeFlags targetFlags);
  void inferFromObjectTypes(InferenceState& n, Type* source, Type* target);
  void inferFromProperties(InferenceState& n, Type* source, Type* target);
  void inferFromSignatures(InferenceState& n, Type* source, Type* target, SignatureKind kind);
  void inferFromSignature(InferenceState& n, Signature* source, Signature* target);
  void applyToParameterTypes(Signature* source, Signature* target, core::FunctionRef<void(Type*, Type*)> callback);
  void applyToReturnTypes(Signature* source, Signature* target, core::FunctionRef<void(Type*, Type*)> callback);
  void inferFromIndexTypes(InferenceState& n, Type* source, Type* target);
  bool typesDefinitelyUnrelated(Type* source, Type* target);
  bool isTupleTypeStructureMatching(Type* t1, Type* t2);
  bool isTypeOrBaseIdenticalTo(Type* s, Type* t);
  bool isTypeCloselyMatchedBy(Type* s, Type* t);
  InferenceContext* newInferenceContext(std::span<Type* const> typeParameters, Signature* signature,
                                        InferenceFlags flags, TypeComparer compareTypes);
  InferenceContext* cloneInferenceContext(InferenceContext* n, InferenceFlags extraFlags);
  InferenceContext* cloneInferredPartOfContext(InferenceContext* n);
  // Gives n's storage back for the next context, unless a kept mapper reads it. The caller must not use n again.
  void releaseInferenceContext(InferenceContext* n);
  InferenceContext* newInferenceContextWorker(InferenceContext* n, Signature* signature, InferenceFlags flags,
                                              TypeComparer compareTypes);
  void addIntraExpressionInferenceSite(InferenceContext* n, ast::Node* node, Type* t);
  void inferFromIntraExpressionSites(InferenceContext* n);
  Type* getInferredType(InferenceContext* n, size_t index);
  std::vector<Type*> getInferredTypes(InferenceContext* n);
  TypeMapper* getMapperFromContext(InferenceContext* n);
  TypeMapper* createOuterReturnMapper(InferenceContext* context);
  Type* getCovariantInference(InferenceInfo* inference, Signature* signature);
  Type* getContravariantInference(InferenceInfo* inference);
  std::vector<Type*> unionObjectAndArrayLiteralCandidates(std::span<Type* const> candidates);
  bool hasPrimitiveConstraint(Type* t);
  bool isTypeParameterAtTopLevel(Type* t, Type* tp, int depth);
  bool isTypeParameterAtTopLevelInReturnType(Signature* signature, Type* typeParameter);
  Type* getTypeFromInference(InferenceInfo* inference);
  Type* getCommonSupertype(std::span<Type* const> types);
  Type* getSingleCommonSupertype(std::span<Type* const> types);
  Type* findLeftmostType(std::span<Type* const> types, bool (Checker::*f)(Type*, Type*));
  Type* getCommonSubtype(std::span<Type* const> types);
  TypeFlags getCombinedTypeFlags(std::span<Type* const> types);
  bool literalTypesWithSameBaseType(std::span<Type* const> types);
  bool isFromInferenceBlockedSource(Type* t);
  bool isSkipDirectInferenceNode(ast::Node* node);
  InferenceInfo* newInferenceInfo(Type* typeParameter);
  void inferToMultipleTypesWithPriority(InferenceState& n, Type* source, std::span<Type* const> targets,
                                        TypeFlags targetFlags, InferencePriority newPriority);
  void inferToConditionalType(InferenceState& n, Type* source, Type* target);
  void inferToTemplateLiteralType(InferenceState& n, Type* source, TemplateLiteralType* target);
  void inferFromGenericMappedTypes(InferenceState& n, Type* source, Type* target);
  bool inferToMappedType(InferenceState& n, Type* source, Type* target, Type* constraintType);
  Type* inferTypeForHomomorphicMappedType(Type* source, Type* target, Type* constraint);
  Type* createReverseMappedType(Type* source, Type* target, Type* constraint);
  bool isPartiallyInferableType(Type* t);
  Type* inferReverseMappedType(Type* source, Type* target, Type* constraint);
  Type* inferReverseMappedTypeWorker(Type* source, Type* target, Type* constraint);
  void resolveReverseMappedTypeMembers(Type* t);
  Type* getTypeOfReverseMappedSymbol(ast::Symbol* symbol);
  Type* getLimitedConstraint(Type* t);
  Type* replaceIndexedAccess(Type* instantiable, Type* t, Type* replacement);
  Type* instantiateReverseMappedType(Type* t, TypeMapper* m);
  InferenceInfo* cloneInferenceInfo(InferenceInfo* info);
  TypeMapper* newBackreferenceMapper(InferenceContext* context, size_t index);
  Type* getRestTypeAtPosition(Signature* source, int32_t pos, bool readonly);
  Type* getRestOrAnyTypeAtPosition(Signature* source, int32_t pos);
  Type* getOrCreateTypeFromSignature(Signature* sig);
  Signature* getCanonicalSignature(Signature* signature);
  Signature* createCanonicalSignature(Signature* signature);
  Signature* getBaseSignature(Signature* signature);
  Signature* instantiateSignatureInContextOf(Signature* signature, Signature* contextualSignature,
                                             InferenceContext* inferenceContext, TypeComparer compareTypes);
  bool isMutableArrayOrTuple(Type* t);
  bool isMutableArrayLikeType(Type* t);
  bool isConstTypeVariable(Type* t, int depth);
  bool isNoInferType(Type* t);
  InferenceStorage inferenceStorage_;

  // Unported telemetry (D4)
  ankerl::unordered_dense::set<std::string_view> unportedSet_;
  std::vector<std::string_view> unportedFunctions_;

  uint32_t id_ = 0;
  CheckerHost& program_;
  ankerl::unordered_dense::map<ast::Symbol*, module::ModeAwareCache<ModuleSpecifierResult>> specifierCache_;
  const core::CompilerOptions& compilerOptions_;
  std::span<ast::SourceFile* const> files_;
  ankerl::unordered_dense::map<const ast::SourceFile*, int32_t> ownedFileIndexMap_;
  const ankerl::unordered_dense::map<const ast::SourceFile*, int32_t>* fileIndexMapPtr_ = &ownedFileIndexMap_;

  const CheckerPrelude* prelude_ = nullptr;
  uint32_t preludeUid_ = 0;
  uint32_t preludeTypeCount_ = 0;
  uint32_t preludeSignatureCount_ = 0;
  std::vector<ObjectFlags> preludeObjectFlags_;
  std::vector<PreludeTypeOverlay*> preludeTypeOverlays_;
  // Types whose members this task resolved into an overlay of its own (privatizeTypeMembers).
  bool hasPrivateOverlays_ = false;
  ankerl::unordered_dense::map<const Type*, PreludeTypeOverlay*> privateOverlays_;
  // Calls this task resolves without the shared links because waiting for the task holding them would never end.
  ankerl::unordered_dense::set<const ast::Node*> privatelyResolvingSignatures_;
  // Member and export tables this task resolved into links of its own, keyed by the shared table's state.
  ankerl::unordered_dense::map<const void*, MembersAndExportsLinks*> privateMemberTables_;
  uint64_t privatizedTypes_ = 0;
  std::vector<PreludeSignatureOverlay*> preludeSigOverlays_;
  ankerl::unordered_dense::map<const ConditionalRoot*, InstantiationMap*> preludeConditionalInstantiations_;
  ankerl::unordered_dense::map<const IndexInfo*, ast::Symbol*> preludeIndexInfoSymbols_;
  std::vector<Type*>* recordPreludeTypes_ = nullptr;
  std::vector<Signature*>* recordPreludeSignatures_ = nullptr;
  bool isBuildingPrelude_ = false;
  // Store mode: instantiation maps this checker creates may gain entries from tasks on other threads, the prelude's
  // included when the prelude is shared.
  bool shareInstantiationMaps_ = false;
  const SymbolLinkStore<ast::Symbol*>* activeMergedSymbols_ = &mergedSymbols_;

  core::Arena arena_;
  const DenseLayout* denseLayout_ = nullptr;
  uint32_t localUid_ = 0;
  uint32_t localSymbolIndex_ = 0;
  void assignLocalSymbolDenseKey(ast::Symbol* symbol) {
    uint32_t idx = localSymbolIndex_++;
    if (idx < ast::kMaxDenseLocalIndex) {
      symbol->id.store(ast::makeDenseKey(localUid_, idx), std::memory_order_relaxed);
    }
  }
  // Go c.factory: builds the synthetic nodes the checker analyzes (e.g. `this.x` references for property
  // initialization).
  std::unique_ptr<ast::NodeFactory> factory_ = std::make_unique<ast::NodeFactory>();
  // Non-trivially-destructible maps referenced by pointer from arena-allocated Types.
  std::deque<InstantiationMap> instantiationMaps_;
  std::deque<ConstituentMap> constituentMaps_;
  std::deque<FlowState> flowStatePool_;
  FlowState* freeFlowState_ = nullptr;
  std::deque<FlowRun> flowRuns_;
  // Each indexed flow node's run and its position in it.
  ankerl::unordered_dense::map<ast::FlowNode*, std::pair<uint32_t, uint32_t>> flowRunOf_;
  std::vector<SharedFlow> sharedFlows_;
  std::deque<std::unique_ptr<Relater, RelaterDeleter>> relaterPool_;
  Relater* freeRelater_ = nullptr;

  uint32_t typeCount_ = 0;
#ifdef TSPP_CENSUS
  // The file whose check is running, for census::record.
  const ast::SourceFile* censusFile_ = nullptr;
  // Types with ids up to this one were made before the first file's check started.
  uint32_t censusStartupTypeCount_ = 0;
  census::CheckerDupStats censusDup_;
  void censusCheckOnceSymbol(ast::Symbol* symbol) const;
  void censusCheckDiagnostic(const ast::DiagnosticPtr& diagnostic) const;
#endif
  uint32_t symbolCount_ = 0;
  uint32_t signatureCount_ = 0;
  uint32_t instantiationCount_ = 0;
  uint32_t totalInstantiationCount_ = 0;
  std::vector<Type*> instantiationStack_;
  std::vector<TypeMapper*> activeMappers_;
  uint32_t activeMapperCacheClears_ = 0;
  struct FilteredMemberKey {
    ConditionalRoot* root = nullptr;
    Type* member = nullptr;
    uint32_t depth = 0;
    uint32_t activeMappers = 0;
    friend bool operator==(const FilteredMemberKey&, const FilteredMemberKey&) = default;
  };
  struct FilteredMemberKeyHash {
    using is_avalanching = void;
    uint64_t operator()(const FilteredMemberKey& k) const noexcept {
      return ankerl::unordered_dense::hash<uint64_t>{}(
          reinterpret_cast<uintptr_t>(k.root) ^ (reinterpret_cast<uintptr_t>(k.member) * 0x9E3779B97F4A7C15u) ^
          (uint64_t{k.depth} << 32 | k.activeMappers) * 0xC2B2AE3D27D4EB4Fu);
    }
  };
  struct FilteredMember {
    Type* tag = nullptr;
    // What evaluating the member adds to instantiationCount_. 0 after the first time, which also counts what is cached
    // from then on.
    uint32_t instantiations = 0;
    // Whether evaluating it clears the active mappers' caches, so that the next member's instantiations count again.
    bool clearsMapperCaches = false;
  };
  ankerl::unordered_dense::map<FilteredMemberKey, FilteredMember, FilteredMemberKeyHash> membersFilteredByTag_;
  std::vector<ankerl::unordered_dense::map<CacheHashKey, Type*, CacheHashKeyHash>> activeTypeMappersCaches_;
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
  // Go's apparentArgumentCount: set while signature help resolves a call, so the longest candidate is picked for the
  // number of arguments the editor shows rather than the number parsed.
  std::optional<int32_t> apparentArgumentCount_;
  // Go's isInferencePartiallyBlocked and skipDirectInferenceNodes: set while the language service asks for a
  // contextual type that ignores inferences from the node being edited (runWithInferenceBlockedFromSourceNode).
  bool isInferencePartiallyBlocked_ = false;
  ankerl::unordered_dense::set<ast::Node*> skipDirectInferenceNodes_;
  ast::Symbol* globalThisSymbol_ = nullptr;
  ast::Symbol* globalNaNSymbol_ = nullptr;
  bool globalNaNSymbolResolved_ = false;

  binder::NameResolver nameResolver_;
  binder::NameResolver nameResolverForSuggestion_;
  std::array<std::pair<std::string_view, ast::Symbol*>, 6> primitiveTypeAliasSuggestions_{};

  ast::DiagnosticsCollection diagnostics_;
  ast::DiagnosticsCollection suggestionDiagnostics_;

  // Shared-store state (M4 step 3b; null/unused outside --store mode).
  CheckerStore* store_ = nullptr;
  InternTables ownInterns_;
  InternTables* interns_ = &ownInterns_;
  // Content ordering (M4 step 4a): the store layout whenever store mode is on, also in the prelude checker, so types
  // the prelude builds are ordered as a store-mode checker would order them.
  const CheckerStoreLayout* orderLayout_ = nullptr;
  std::unique_ptr<store::Task> ownedTask_;
  store::Task* activeTask_ = nullptr;
  bool hasCommittedToStore_ = false;
  store::QueryFrameStack<store::DiagnosticPayload> diagnosticFrames_;
  // Store mode: the block of program-wide ids this checker hands to its new types and signatures.
  struct IdBlock {
    uint32_t next = 0;
    uint32_t end = 0;
  };
  static constexpr uint32_t kStoreIdBlock = 4096;
  IdBlock storeTypeIds_;
  IdBlock storeSignatureIds_;
  // A task's blocks increase in creation order. Other tasks can take blocks in between.
  std::vector<uint8_t> ownTypeBlocks_;
  TypeId firstTypeIdInFile_ = 0;
  // The next local id when this file first checked an annotation naming a shared type.
  ankerl::unordered_dense::map<Type*, TypeId> checkedReferences_;
  uint64_t nextFunctionRead_ = 0;
  std::vector<std::pair<const std::atomic<uint64_t>*, const std::atomic<uint64_t>*>> functionOrder_;
  size_t typeBlock(TypeId id) const { return (id - preludeTypeCount_ - 1) / kStoreIdBlock; }
  bool madeInCurrentFile(Type* t) const {
    if (activeTask_ == nullptr || t->id <= preludeTypeCount_ || t->id < firstTypeIdInFile_) {
      return false;
    }
    size_t block = typeBlock(t->id);
    return block < ownTypeBlocks_.size() && ownTypeBlocks_[block] != 0;
  }
  bool knownBefore(Type* t, Type* later) const;
  ankerl::unordered_dense::map<ast::Symbol*, uint32_t> extraSymbolIds_;  // cache of CheckerStore::extraSymbolIndex
  struct StructuralCompareContext {
    static constexpr int kMaxDepth = 16;
    int depth = 0;
    std::array<std::pair<Type*, Type*>, kMaxDepth> activePairs{};
    int activeCount = 0;
  };
  uint64_t storeNodeOrderKey(ast::Node* node) const;
  uint64_t storeSymbolOrderKey(const ast::Symbol* symbol) const;
  bool isEagerPropertySymbol(ast::Symbol* prop);
  TypeRank computeTypeRank(Type* t, uint32_t& outMinCycleDepth);
  int compareTypesByContent(Type* t1, Type* t2);
  // Spreading a union into an object literal makes one object type per constituent, all with the literal's symbol.
  // tsgo's type ids order them as they were made. Store tasks cannot compare ids, so checking a literal numbers them
  // from 1, and compareTypesByContent orders them by that. One task runs the whole check, so the numbers repeat.
  struct SpreadOrder {
    uint32_t last = 0;
    uint32_t unions = 0;  // unions being spread now; types made outside one need no number
  };
  // Makes order the one that getSpreadType numbers with until it is destroyed; nullptr stops numbering.
  class ScopedSpreadOrder {
   public:
    ScopedSpreadOrder(Checker& c, SpreadOrder* order) : c_(c), outer_(std::exchange(c.spreadOrder_, order)) {}
    ~ScopedSpreadOrder() { c_.spreadOrder_ = outer_; }
    ScopedSpreadOrder(const ScopedSpreadOrder&) = delete;
    ScopedSpreadOrder& operator=(const ScopedSpreadOrder&) = delete;

   private:
    Checker& c_;
    SpreadOrder* outer_;
  };
  SpreadOrder* spreadOrder_ = nullptr;
  Type* mapSpreadUnion(Type* unionType, core::FunctionRef<Type*(Type*)> f);
  void numberSpreadType(const Type* t);
  // Gives a regular or widened copy of an object literal type the number of the type it was made from.
  void copySpreadOrder(const Type* from, const Type* to);
  uint32_t spreadOrderOf(Type* t) const;
  int compareTypesInContext(Type* t1, Type* t2, StructuralCompareContext& ctx);
  int compareTypeListsInContext(std::span<Type* const> s1, std::span<Type* const> s2, StructuralCompareContext& ctx);
  int compareTypesStructural(Type* t1, Type* t2, StructuralCompareContext& ctx);
  int compareSignaturesStructural(const Signature* s1, const Signature* s2, StructuralCompareContext& ctx);
  int compareTypeMappersStructural(const TypeMapper* m1, const TypeMapper* m2, StructuralCompareContext& ctx);
  // Type ids span the program, but each task ranks only a fraction of them, spread thinly over the ids. The pages
  // hold a position in storeTypeRanks_ plus one (0: no entry), so an unused id costs 4 bytes and not a whole rank.
  // Both are local to the task, as are the in-progress markers, since its stack determines cycle depth.
  store::DenseLocalPages<uint32_t> storeTypeRankSlots_;
  std::vector<TypeRank> storeTypeRanks_;
  std::vector<uint32_t> activeRankStack_;
  std::vector<ast::Symbol*> activeStoreEnums_;
  std::vector<ast::Node*> storeBypassResolvedSignatures_;
  std::vector<ast::Symbol*> storeBypassValueSymbolTypes_;
  size_t committedPayloadCursor_ = 0;

  // Link stores (D3)
  SymbolLinkStore<ast::Symbol*> mergedSymbols_;
  SymbolLinkStore<SymbolReferenceLinks> symbolReferenceLinks_;
  core::LinkStore<ast::Node*, NodeLinks> nodeLinks_;
  NodeLinkStore<SignatureLinks, ast::DenseNodeClass::Signatures, core::LinkPages::Pointers, core::LinkPages::Pointers,
                true>
      signatureLinks_;
  NodeLinkStore<SymbolNodeLinks, ast::DenseNodeClass::SymbolNodes, core::LinkPages::Inline, core::LinkPages::Inline,
                true>
      symbolNodeLinks_;
  NodeLinkStore<TypeNodeLinks, ast::DenseNodeClass::TypeNodes, core::LinkPages::Pointers, core::LinkPages::Pointers,
                true>
      typeNodeLinks_;
  SymbolLinkStore<ValueSymbolLinks, core::LinkPages::Pointers, core::LinkPages::Inline, true> valueSymbolLinks_;
  SymbolLinkStore<AliasSymbolLinks> aliasSymbolLinks_;
  core::LinkStore<ast::Symbol*, LateBoundLinks> lateBoundLinks_;
  core::LinkStore<ast::Symbol*, TypeAliasLinks> typeAliasLinks_;
  core::LinkStore<ast::Symbol*, DeclaredTypeLinks> declaredTypeLinks_;
  core::LinkStore<ast::Symbol*, SpreadLinks> spreadLinks_;
  core::LinkStore<ast::Symbol*, MembersAndExportsLinks> membersAndExportsLinks_;
  SymbolLinkStore<DeferredSymbolLinks> deferredSymbolLinks_;
  SymbolLinkStore<MappedSymbolLinks> mappedSymbolLinks_;
  SymbolLinkStore<ReverseMappedSymbolLinks> reverseMappedSymbolLinks_;
  core::LinkStore<ast::Symbol*, ModuleSymbolLinks> moduleSymbolLinks_;
  core::LinkStore<ast::Symbol*, ExportTypeLinks> exportTypeLinks_;
  core::LinkStore<ast::Node*, EnumMemberLinks> enumMemberLinks_;
  core::LinkStore<ast::Node*, AssertionLinks> assertionLinks_;
  core::LinkStore<ast::Node*, ArrayLiteralLinks> arrayLiteralLinks_;
  core::LinkStore<ast::Node*, ComputedNameNodeLinks> computedNameLinks_;
  core::LinkStore<ast::SourceFile*, SourceFileLinks> sourceFileLinks_;
  core::LinkStore<ast::Symbol*, VarianceLinks> varianceLinks_;
  // The marker goes up before the walk. Keep it and the assignment positions it protects in this checker.
  ankerl::unordered_dense::set<ast::Node*> assignmentsMarked_;
  core::LinkStore<ast::Symbol*, MarkedAssignmentSymbolLinks> markedAssignmentSymbolLinks_;
  core::LinkStore<ast::Node*, SwitchStatementLinks> switchStatementLinks_;
  core::LinkStore<ast::Node*, JsxElementLinks> jsxElementLinks_;
  core::LinkStore<ast::Symbol*, ContainingSymbolLinks> containingSymbolLinks_;
  core::LinkStore<ast::Node*, DeclarationLinks> declarationLinks_;
  ankerl::unordered_dense::map<ast::Symbol*, std::pair<ThisAssignmentDeclarationKind, ast::Node*>> thisExpandos_;
  bool globalESSymbolConstructorTypeSymbolResolved_ = false;
  ast::Symbol* globalESSymbolConstructorTypeSymbol_ = nullptr;
  core::LinkStore<ast::SourceFile*, DeclarationFileLinks> declarationFileLinks_;
  std::optional<ExternalModuleContainerIndex> externalModuleContainers_;
  ankerl::unordered_dense::map<SymbolTableID, std::vector<ast::Symbol*>, SymbolTableIDHash> symbolTableAliasCache_;
  ankerl::unordered_dense::map<ast::Node*, ast::SymbolTable*> classExpressionNameTables_;
  ankerl::unordered_dense::map<ast::Node*, bool> cachedArgumentsReferenced_;
  // Go _jsxNamespace and _jsxFactoryEntity: the program-wide JSX namespace and factory, computed on first use.
  std::string jsxNamespace_;
  ast::Node* jsxFactoryEntity_ = nullptr;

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
  Type* nanType_ = nullptr;
  ankerl::unordered_dense::map<EnumRelationKey, RelationComparisonResult, EnumRelationKeyHash> enumRelation_;
  ast::SymbolTable* patternAmbientModuleAugmentations_ = nullptr;
  ast::SymbolTable* patternAmbientModuleAugmentationTargets_ = nullptr;
  evaluator::Evaluator evaluator_;
  ankerl::unordered_dense::map<CacheHashKey, std::vector<Type*>, CacheHashKeyHash> subtypeReductionCache_;
  ankerl::unordered_dense::map<std::string, Type*> globalTypeCache_;
  ankerl::unordered_dense::map<std::string, ast::Symbol*> globalTypeAliasCache_;
  ankerl::unordered_dense::map<ast::Node*, Type*> contextFreeTypes_;
  // The declaration builder's pseudochecker, made on first use.
  std::unique_ptr<pseudochecker::PseudoChecker> pseudoChecker_;
  // Go getNodeBuilder: the builder that names symbols and types in diagnostics.
  std::unique_ptr<printer::EmitContext> printerEmitContext_;
  std::unique_ptr<printer::EmitContext> declarationEmitContext_;
  std::unique_ptr<NodeBuilder> printerNodeBuilder_;
  TypeMapper* uniqueLiteralMapper_ = nullptr;
  std::vector<ast::Node*> contextualBindingPatterns_;
  std::vector<ast::Node*> renamedBindingElementsInTypes_;
  ankerl::unordered_dense::map<FlowLoopKey, Type*, FlowLoopKeyHash> flowLoopCache_;
  std::vector<FlowLoopInfo> flowLoopStack_;
  std::vector<Type*> antecedentTypes_;
  ankerl::unordered_dense::map<uint64_t, Type*> assignmentReducedTypes_;
  // Go keeps the typeof witnesses in SwitchStatementLinks; a nil slice there is std::nullopt here. The names are in the
  // arena, because checking a switch can add entries for others while the caller still reads its own.
  ankerl::unordered_dense::map<ast::Node*, std::optional<std::span<const std::string_view>>>
      switchClauseTypeOfWitnesses_;
  ankerl::unordered_dense::map<NarrowedTypeKey, Type*, NarrowedTypeKeyHash> narrowedTypes_;
  ankerl::unordered_dense::map<DiscriminatedContextualTypeKey, Type*, DiscriminatedContextualTypeKeyHash>
      discriminatedContextualTypes_;
  TypeMapper* permissiveMapper_ = nullptr;
  TypeMapper* restrictiveMapper_ = nullptr;
  int32_t conditionalConstraintDepth_ = 0;
  std::vector<Type*> awaitedTypeStack_;
  // Indexed access types this store-mode task is simplifying, for getSimplifiedIndexedAccessType.
  std::vector<CachedTypeKey> simplifyingIndexedAccess_;
  // Type parameters whose defaults this store-mode task is resolving, and whether it found one circular.
  std::vector<std::pair<Type*, bool>> resolvingTypeParameterDefaults_;
  // Intersections this store-mode task is reducing, for getReducedTypeWorker.
  std::vector<Type*> reducingIntersections_;
  // Signatures whose type predicate this store-mode task is inferring from the body.
  std::vector<Signature*> inferringTypePredicates_;
  // Union properties whose discriminant status this store-mode task is computing, for isDiscriminantProperty.
  std::vector<ast::Symbol*> computingDiscriminants_;
  std::vector<Type*> reverseMappedSourceStack_;
  std::vector<Type*> reverseMappedTargetStack_;
  ExpandingFlags reverseExpandingFlags_ = ExpandingFlags::None;
  ankerl::unordered_dense::map<IterationTypesKey, IterationTypes, IterationTypesKeyHash> iterationTypesCache_;
  ankerl::unordered_dense::map<ast::Node*, Type*> flowTypeCache_;
  std::vector<VarianceStackEntry> varianceStack_;
  // A comparison can call the relater again before it produces a diagnostic.
  uint64_t orderSensitiveComparisons_ = 0;
  TypeMapper* reportUnreliableMapper_ = nullptr;
  TypeMapper* reportUnmeasurableMapper_ = nullptr;
  ankerl::unordered_dense::map<ast::FlowNode*, bool> flowNodeReachable_;
  ankerl::unordered_dense::map<ast::FlowNode*, bool> flowNodePostSuper_;
  ast::FlowNode* lastFlowNode_ = nullptr;
  bool lastFlowNodeReachable_ = false;
  ankerl::unordered_dense::set<ast::Symbol*> mergedExportsChecked_;
  ankerl::unordered_dense::set<ast::Symbol*> constructorOrFunctionChecked_;
  std::vector<ResolvingObjectType> resolvingObjectTypeStack_;
  std::vector<ast::SymbolTable*> freeLayoutMembers_;
  // The groups this task has claimed and not yet completed, innermost last, kept only while store tasks share types
  // (sharesClaims); a checker that shares nothing holds every claim it sees. Other tasks read it to find who holds a
  // claim, so the slots are atomic and live in chunks that never move: a chunk is installed before the count that
  // reaches it is published. Claims nest as deep as lazy resolution does, which deep inputs make deep.
  static constexpr size_t kClaimChunkBits = 12;
  static constexpr size_t kClaimChunk = size_t{1} << kClaimChunkBits;
  static constexpr size_t kMaxClaimChunks = 4096;
  using ClaimChunk = std::atomic<const void*>[];
  std::unique_ptr<std::atomic<std::atomic<const void*>*>[]> claimChunks_ =
      std::make_unique<std::atomic<std::atomic<const void*>*>[]>(kMaxClaimChunks);
  std::vector<std::unique_ptr<ClaimChunk>> claimChunkStorage_;
  std::atomic<size_t> claimCount_{0};
  void noteOrderDependence() const {
    if (store_ != nullptr) {
#ifdef TSPP_CENSUS
      if (sharesClaims()) {
        TSPP_CENSUS_RECORD(StoreOrderWarning);
      }
#endif
      store_->noteOrderDependence();
    }
  }
  bool sharesClaims() const { return shareInstantiationMaps_ && store_ != nullptr; }
  std::atomic<const void*>& claimSlot(size_t i) const {
    return claimChunks_[i >> kClaimChunkBits].load(std::memory_order_acquire)[i & (kClaimChunk - 1)];
  }
  // The group this task waits for another task to complete, or nullptr.
  std::atomic<const void*> waitingFor_{nullptr};
  std::vector<ContextualInfo> contextualInfos_;
  std::vector<InferenceContextInfo> inferenceContextInfos_;
  std::vector<ast::Node*> callResolutionStack_;
  ankerl::unordered_dense::set<NonExistentPropertyKey, NonExistentPropertyKeyHash> nonExistentProperties_;
  ankerl::unordered_dense::set<ast::Symbol*> resolvingExplicitTypeOfSymbol_;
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
  Type* varianceTypeParameter_ = nullptr;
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
  Type* globalBigIntType_ = nullptr;
  ast::Symbol* globalESSymbolConstructorSymbol_ = nullptr;
  bool globalESSymbolConstructorSymbolResolved_ = false;
  ast::Symbol* globalPromiseConstructorSymbol_ = nullptr;
  bool globalPromiseConstructorSymbolResolved_ = false;
  ast::Symbol* globalPromiseConstructorSymbolChecked_ = nullptr;
  bool globalPromiseConstructorSymbolCheckedResolved_ = false;
  Type* globalESSymbolType_ = nullptr;
  Type* globalRegExpType_ = nullptr;
  Type* globalThisType_ = nullptr;
  Type* globalImportAttributesType_ = nullptr;
  Type* globalAbstractModuleSourceType_ = nullptr;
  Type* anyArrayType_ = nullptr;
  Type* autoArrayType_ = nullptr;
  Type* anyReadonlyArrayType_ = nullptr;

  // Active walk state
  ast::Node* currentNode_ = nullptr;
  bool withinUnreachableCode_ = false;
  bool flowAnalysisDisabled_ = false;
  int32_t inlineLevel_ = 0;
  ast::Node* lastGetCombinedNodeFlagsNode_ = nullptr;
  ast::NodeFlags lastGetCombinedNodeFlagsResult_ = ast::NodeFlags::None;
  ast::Node* lastGetCombinedModifierFlagsNode_ = nullptr;
  ast::ModifierFlags lastGetCombinedModifierFlagsResult_ = ast::ModifierFlags::None;
  ankerl::unordered_dense::set<ast::Node*> reportedUnreachableNodes_;
  std::vector<std::function<void()>> deferredDiagnosticCallbacks_;
};

// Go ObjectLiteralDiscriminator: discriminates a contextual union by an object literal's or JSX attributes'
// properties (props) and the optional members it leaves out (members).
class ObjectLiteralDiscriminator final : public Discriminator {
 public:
  ObjectLiteralDiscriminator(Checker* c, std::span<ast::Node* const> props, std::span<ast::Symbol* const> members)
      : c_(c), props_(props), members_(members) {}
  size_t len() const override { return props_.size() + members_.size(); }
  std::string_view name(size_t index) const override {
    if (index < props_.size()) {
      return ast::nodeSymbol(props_[index])->name();
    }
    return members_[index - props_.size()]->name();
  }
  bool matches(size_t index, Type* t) const override {
    Type* propType = nullptr;
    if (index < props_.size()) {
      ast::Node* prop = props_[index];
      if (ast::isPropertyAssignment(prop) || ast::isJsxAttribute(prop)) {
        ast::Node* initializer = prop->initializer();
        if (initializer != nullptr) {
          propType = c_->getContextFreeTypeOfExpression(initializer);
        } else {
          propType = c_->trueType_;  // JsxAttribute without initializer is always true
        }
      } else {
        propType = c_->getContextFreeTypeOfExpression(prop->name());
      }
    } else {
      propType = c_->undefinedType_;
    }
    Type* singleSlot = nullptr;
    for (Type* s : propType->distributed(singleSlot)) {
      if (c_->isTypeAssignableTo(s, t)) {
        return true;
      }
    }
    return false;
  }

 private:
  Checker* c_;
  std::span<ast::Node* const> props_;
  std::span<ast::Symbol* const> members_;
};

}  // namespace tspp::checker

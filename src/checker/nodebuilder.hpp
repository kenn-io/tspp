#pragma once

// The node builder (Go nodebuilder.go, nodebuilderimpl.go, nodebuilderscopes.go, nodecopy.go,
// pseudotypenodebuilder.go and symboltracker.go): writes types, signatures and symbols as type nodes, reporting what it
// cannot write portably through a symbol tracker. Declaration emit uses it for inferred types; tspp builds the nodes
// only for the tracker's reports and the checker queries they make, as it emits no declaration files.
//
// Hover verbosity (Go's VerbosityContext) is ported: hover runs the builder with expansion on, which probes whether a
// type could expand and bypasses the serialized-type cache. Not ported: nodebuilder_hover.go's declaration expansion
// (ExpandSymbolForHover), which hover reaches only above verbosity level 0, and the language service only asks at 0.

#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "ast/factory.hpp"
#include "ast/node.hpp"
#include "ast/symbol.hpp"
#include "checker/types.hpp"
#include "core/compileroptions.hpp"
#include "nodebuilder/types.hpp"
#include "printer/emitcontext.hpp"
#include "pseudochecker/checker.hpp"

namespace tspp::checker {

class Checker;
class NodeBuilderImpl;

enum class PropertyNameNodeKind { Identifier, NumericLiteral, StringLiteral };
PropertyNameNodeKind classifyPropertyName(std::string_view name, bool stringNamed, bool isMethod);
bool isStructuralPseudoType(pseudochecker::PseudoType* t);
bool isClassInstanceSide(Checker* c, Type* t);
ast::Symbol* getTypeAliasForTypeLiteral(Checker* c, Type* t);

struct CompositeSymbolIdentity {
  bool isConstructorNode = false;
  ast::Symbol* symbol = nullptr;
  ast::Node* node = nullptr;
  bool operator==(const CompositeSymbolIdentity&) const = default;
};

struct CompositeSymbolIdentityHash {
  using is_avalanching = void;
  uint64_t operator()(const CompositeSymbolIdentity& k) const;
};

struct TrackedSymbolArgs {
  ast::Symbol* symbol;
  ast::Node* enclosingDeclaration;
  ast::SymbolFlags meaning;
};

struct SerializedTypeEntry {
  ast::Node* node;
  bool truncating;
  int addedLength;
  std::vector<TrackedSymbolArgs> trackedSymbols;
};

struct CompositeTypeCacheIdentity {
  TypeId typeId;
  nodebuilder::Flags flags;
  nodebuilder::InternalFlags internalFlags;
  CacheHashKey inferTypeParameters;
  bool operator==(const CompositeTypeCacheIdentity&) const = default;
};

struct CompositeTypeCacheIdentityHash {
  using is_avalanching = void;
  uint64_t operator()(const CompositeTypeCacheIdentity& k) const;
};

struct NodeBuilderLinks {
  // Types serialized at this location.
  ankerl::unordered_dense::map<CompositeTypeCacheIdentity, SerializedTypeEntry, CompositeTypeCacheIdentityHash>
      serializedTypes;
  // When set, a fake scope injected into an enclosing declaration chain, of this kind.
  const char* fakeScopeForSignatureDeclaration = nullptr;
};

// Go SymbolTrackerImpl (symboltracker.go): forwards to the caller's tracker, records the symbols the builder names,
// and notes when a diagnostic is reported.
class SymbolTrackerImpl final : public nodebuilder::SymbolTracker {
 public:
  SymbolTrackerImpl(struct NodeBuilderContext* context, nodebuilder::SymbolTracker* tracker);

  bool trackSymbol(ast::Symbol* symbol, ast::Node* enclosingDeclaration, ast::SymbolFlags meaning) override;
  void reportInaccessibleThisError() override;
  void reportPrivateInBaseOfClassExpression(std::string_view propertyName) override;
  void reportInaccessibleUniqueSymbolError() override;
  void reportCyclicStructureError() override;
  void reportLikelyUnsafeImportRequiredError(std::string_view specifier, std::string_view symbolName) override;
  void reportTruncationError() override;
  void reportNonlocalAugmentation(ast::SourceFile* containingFile, ast::Symbol* parentSymbol,
                                  ast::Symbol* augmentingSymbol) override;
  void reportNonSerializableProperty(std::string_view propertyName) override;
  void reportInferenceFallback(ast::Node* node) override;
  void pushErrorFallbackNode(ast::Node* node) override;
  void popErrorFallbackNode() override;

  bool disableTrackSymbol = false;

 private:
  void onDiagnosticReported();

  struct NodeBuilderContext* context_;
  nodebuilder::SymbolTracker* inner_;
};

struct NodeBuilderContext {
  nodebuilder::SymbolTracker* tracker = nullptr;
  std::unique_ptr<SymbolTrackerImpl> ownedTracker;
  int approximateLength = 0;
  int maxTruncationLength = 0;
  bool encounteredError = false;
  bool truncating = false;
  bool reportedDiagnostic = false;
  nodebuilder::Flags flags = nodebuilder::Flags::None;
  nodebuilder::InternalFlags internalFlags = nodebuilder::InternalFlags::None;
  int depth = 0;
  int maxExpansionDepth = -1;  // -1 means no expansion, 0+ = verbosity levels
  std::vector<Type*> typeStack;
  bool canIncreaseExpansionDepth = false;
  bool expansionTruncated = false;
  ast::Node* enclosingDeclaration = nullptr;
  ast::SourceFile* enclosingFile = nullptr;
  std::vector<Type*> inferTypeParameters;
  ankerl::unordered_dense::set<TypeId> visitedTypes;
  ankerl::unordered_dense::map<CompositeSymbolIdentity, int, CompositeSymbolIdentityHash> symbolDepth;
  std::vector<TrackedSymbolArgs> trackedSymbols;
  TypeMapper* mapper = nullptr;
  std::vector<ast::Symbol*> reverseMappedStack;
  ankerl::unordered_dense::map<ast::Symbol*, Type*> enclosingSymbolTypes;
  bool suppressReportInferenceFallback = false;
  ankerl::unordered_dense::map<ast::Symbol*, ast::Symbol*> remappedSymbolReferences;

  // Per signature scope state. Go keeps copy-on-write maps whose scopes are entered and left; these are copied on
  // entry and restored on exit (see cloneNodeBuilderContext).
  ankerl::unordered_dense::map<TypeId, ast::Node*> typeParameterNames;
  ankerl::unordered_dense::set<std::string> typeParameterNamesByText;
  ankerl::unordered_dense::map<std::string, int> typeParameterNamesByTextNextNameCount;
  ankerl::unordered_dense::set<ast::Symbol*> typeParameterSymbolList;
};

struct ModuleSpecifierResult {
  std::string specifier;
  Type* importAttributesType = nullptr;
};

struct SignatureToSignatureDeclarationOptions {
  std::vector<ast::Node*> modifiers;
  ast::Node* name = nullptr;
  ast::Node* questionToken = nullptr;
};

// Go NodeBuilderImpl. Method names and order follow Go's files.
// Go nodebuilder_hover.go's isExpanding: whether the builder runs in hover-expansion mode.
inline bool isExpanding(const NodeBuilderContext* ctx) { return ctx->maxExpansionDepth != -1; }

class NodeBuilderImpl {
 public:
  NodeBuilderImpl(Checker* ch, printer::EmitContext* e);

  // The context of the outermost builder call in progress.
  NodeBuilderContext* ctx = nullptr;

  // nodebuilderimpl.go
  std::function<void()> saveRestoreFlags();
  bool checkTruncationLength();
  bool isExpandableType(Type* t, bool isAlias);
  bool isTypeOnStack(Type* t);
  bool shouldExpandType(Type* t, bool isAlias);
  bool isActivelyExpanding();
  void checkTypeExpandability(Type* t);
  ast::Node* appendReferenceToType(ast::Node* root, ast::Node* ref);
  ast::Node* createElidedInformationPlaceholder();
  ast::NodeList* mapToTypeNodes(std::span<Type* const> list, bool isBareList);
  ast::Node* serializeTypeName(ast::Node* node, bool isTypeOf, ast::NodeList* typeArguments);
  void setCommentRange(ast::Node* node, ast::Node* range);
  bool typeNodeIsEquivalentToType(ast::Node* annotatedDeclaration, Type* t, Type* typeFromTypeNode);
  bool canReuseExistingJSTypeNode(ast::Node* existing, Type* t);
  ast::Symbol* tryGetResolvedSymbolFromTypeNode(ast::Node* node);
  bool existingTypeNodeIsNotReferenceOrIsReferenceWithCompatibleTypeArgumentCount(ast::Node* existing, Type* t);
  ast::Node* tryReuseExistingNonParameterTypeNode(ast::Node* existing, Type* t, ast::Node* host, Type* annotationType);
  Type* getResolvedTypeWithoutAbstractConstructSignatures(Type* t);
  ast::Node* symbolToNode(ast::Symbol* symbol, ast::SymbolFlags meaning);
  ast::Node* symbolToName(ast::Symbol* symbol, ast::SymbolFlags meaning, bool expectsIdentifier);
  ast::Node* createEntityNameFromSymbolChain(std::span<ast::Symbol* const> chain, int index);
  ast::Node* symbolToEntityNameNode(ast::Symbol* symbol);
  ast::Node* symbolToTypeNode(ast::Symbol* symbol, ast::SymbolFlags mask, ast::NodeList* typeArguments);
  ast::Node* createAccessFromSymbolChain(std::span<ast::Symbol* const> chain, int index, int stopper,
                                         ast::NodeList* overrideTypeArguments);
  ast::Node* symbolToExpression(ast::Symbol* symbol, ast::SymbolFlags mask);
  ast::Node* symbolToExpressionWorker(ast::Symbol* symbol, ast::SymbolFlags mask);
  ast::Node* createExpressionFromSymbolChain(std::span<ast::Symbol* const> chain, int index);
  std::string getNameOfSymbolFromNameType(ast::Symbol* symbol);
  std::string getNameOfSymbolAsWritten(ast::Symbol* symbol);
  std::vector<Type*> getTypeParametersOfClassOrInterface(ast::Symbol* symbol);
  ast::NodeList* lookupTypeParameterNodes(std::span<ast::Symbol* const> chain, int index);
  std::vector<ast::Symbol*> lookupSymbolChain(ast::Symbol* symbol, ast::SymbolFlags meaning, bool yieldModuleSymbol);
  std::vector<ast::Symbol*> lookupSymbolChainWorker(ast::Symbol* symbol, ast::SymbolFlags meaning,
                                                    bool yieldModuleSymbol);
  std::vector<ast::Symbol*> getSymbolChain(ast::Symbol* symbol, ast::SymbolFlags meaning, bool endOfChain,
                                           bool yieldModuleSymbol);
  ModuleSpecifierResult getSpecifierForModuleSymbol(ast::Symbol* symbol, core::ResolutionMode overrideImportMode);
  ast::Node* createImportAttributesForModuleSpecifier(const ModuleSpecifierResult& result,
                                                      core::ResolutionMode importModeOverride);
  ast::Node* typeParameterToDeclarationWithConstraint(Type* typeParameter, ast::Node* constraintNode);
  ast::Node* setTextRange(ast::Node* range, ast::Node* location);
  bool typeParameterShadowsOtherTypeParameterInScope(std::string_view name, Type* typeParameter);
  ast::Node* typeParameterToName(Type* typeParameter);
  bool isMappedTypeHomomorphic(Type* mapped);
  bool isHomomorphicMappedTypeWithNonHomomorphicInstantiation(Type* mapped);
  ast::Node* createMappedTypeNodeFromType(Type* t);
  ast::Node* typePredicateToTypePredicateNode(TypePredicate* predicate);
  ast::Node* typeToTypeNodeHelperWithPossibleReusableTypeNode(Type* t, ast::Node* typeNode);
  ast::Node* typeParameterToDeclaration(Type* parameter);
  std::vector<ast::Node*> symbolToTypeParameterDeclarations(ast::Symbol* symbol);
  std::vector<ast::Node*> typeParametersToTypeParameterDeclarations(ast::Symbol* symbol);
  ast::Node* symbolToParameterDeclaration(ast::Symbol* parameterSymbol, bool preserveModifierFlags);
  ast::Node* parameterToParameterDeclarationName(ast::Symbol* parameterSymbol, ast::Node* parameterDeclaration);
  ast::Node* cloneBindingName(ast::Node* node);
  ast::Node* serializeTypeForExpression(ast::Node* expr);
  ast::Node* serializeInferredReturnTypeForSignature(Signature* signature, Type* returnType);
  ast::Node* typePredicateToTypePredicateNodeHelper(TypePredicate* typePredicate);
  ast::Node* signatureToSignatureDeclarationHelper(Signature* signature, ast::Kind kind,
                                                   const SignatureToSignatureDeclarationOptions* options);
  ast::Node* tryGetThisParameterDeclaration(Signature* signature);
  ast::Node* serializeReturnTypeForSignature(Signature* signature, bool tryReuse);
  bool isTriviallySerializableComputedName(ast::Node* e);
  std::vector<ast::Node*> indexInfoToObjectComputedNamesOrSignatureDeclaration(IndexInfo* indexInfo,
                                                                               ast::Node* typeNode);
  ast::Node* indexInfoToIndexSignatureDeclarationHelper(IndexInfo* indexInfo, ast::Node* typeNode);
  ast::Node* serializeTypeForDeclaration(ast::Node* declaration, Type* t, ast::Symbol* symbol, bool tryReuse);
  bool shouldUsePlaceholderForProperty(ast::Symbol* propertySymbol);
  void trackComputedName(ast::Node* accessExpression, ast::Node* enclosingDeclaration);
  ast::Node* createPropertyNameNodeForIdentifierOrLiteral(std::string_view name, bool singleQuote, bool stringNamed,
                                                          bool isMethod, ast::Symbol* symbol);
  bool isStringNamed(ast::Node* d);
  bool isSingleQuotedStringNamed(ast::Node* d);
  ast::Node* getPropertyNameNodeForSymbol(ast::Symbol* symbol, ast::Node* enclosingDeclaration);
  ast::Node* getPropertyNameNodeForSymbolFromNameType(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                                      bool singleQuote, bool stringNamed, bool isMethod);
  void addPropertyToElementList(ast::Symbol* propertySymbol, std::vector<ast::Node*>& typeElements);
  ast::NodeList* createTypeNodesFromResolvedType(Type* resolvedType);
  ast::Node* createTypeNodeFromObjectType(Type* t);
  std::pair<bool, ast::Symbol*> shouldWriteTypeOfFunctionSymbol(ast::Symbol* symbol, TypeId typeId);
  ast::Node* createAnonymousTypeNode(Type* t);
  std::pair<bool, ast::Symbol*> shouldEmitTypeOfSymbol(bool forceExpansion, bool forceClassExpansion,
                                                       ast::SymbolFlags isInstanceType, ast::Symbol* symbol,
                                                       TypeId typeId);
  ast::Node* createAnonymousTypeNodeEx(Type* t, bool forceClassExpansion, bool forceExpansion);
  Type* getTypeFromTypeNode(ast::Node* node, bool noMappedTypes);
  ast::Node* typeToTypeNodeOrCircularityElision(Type* t);
  ast::Node* conditionalTypeToTypeNode(Type* t);
  ast::Symbol* getParentSymbolOfTypeParameter(Type* typeParameter);
  ast::Node* arrayOrTupleTypeToNode(Type* t);
  ast::Node* typeReferenceToTypeNode(Type* t);
  ast::Node* visitAndTransformType(Type* t, ast::Node* (NodeBuilderImpl::*transform)(Type*));
  ast::Node* typeToTypeNode(Type* t);
  ast::Node* newStringLiteral(std::string_view text);
  ast::Node* newStringLiteralEx(std::string_view text, bool isSingleQuote);
  ast::Node* newIdentifier(std::string_view text, ast::Symbol* symbol);
  void setDisplayTypeArgumentsIfAny(ast::Node* node, ast::NodeList* typeArguments);
  ast::NodeList* referenceTypeArguments(ast::Node* name, ast::NodeList* typeArguments);
  ast::NodeList* lookupInstantiatedTypeArgumentNodes(std::span<ast::Symbol* const> chain, int index);
  ast::NodeList* lookupExpressionChainTypeArgumentNodes(std::span<ast::Symbol* const> chain, int index);
  bool shouldWriteTypeParametersInQualifiedName(std::span<ast::Symbol* const> chain, int index);

  // nodebuilderscopes.go
  std::function<void()> addSymbolTypeToContext(ast::Symbol* symbol, Type* t);
  std::function<void()> enterSignatureScope(Signature* signature, std::vector<ast::Symbol*>* expandedParams);
  std::function<void()> enterNewScope(ast::Node* declaration, std::span<ast::Symbol* const> expandedParams,
                                      std::span<Type* const> typeParameters,
                                      std::span<ast::Symbol* const> originalParameters, TypeMapper* mapper);

  // nodecopy.go
  ast::Node* reuseNode(ast::Node* node);
  ast::Node* tryJSTypeNodeToTypeNode(ast::Node* node);
  ast::Node* reuseName(ast::Node* node, bool isMethod);
  ast::Node* reuseTypeNode(ast::Node* node);
  ast::Node* tryReuseExistingNodeHelper(ast::Node* existing);
  std::string getModuleSpecifierOverride(ast::Node* parent, ast::Node* lit);
  ast::Node* rewriteModuleSpecifier(ast::Node* parent, ast::Node* lit);
  ast::Node* getEnclosingDeclarationIgnoringFakeScope();

  // pseudotypenodebuilder.go
  ast::Node* pseudoTypeToNodeWithCheckerFallback(pseudochecker::PseudoType* t, Type* checkerType);
  ast::Node* pseudoTypeToNode(pseudochecker::PseudoType* t);
  ast::NodeList* pseudoParametersToNodeList(std::span<pseudochecker::PseudoParameter* const> params);
  ast::Node* pseudoParameterToNode(pseudochecker::PseudoParameter* p);
  bool pseudoTypeEquivalentToType(pseudochecker::PseudoType* t, Type* type, bool isOptionalAnnotated,
                                  bool reportErrors);
  bool pseudoParametersEquivalentToParameters(std::span<pseudochecker::PseudoParameter* const> params,
                                              Signature* targetSig, bool reportErrors,
                                              ast::Node* nonParamErrorLocation);
  bool pseudoReturnTypeMatchesPredicate(pseudochecker::PseudoType* rt, TypePredicate* predicate);
  Type* pseudoTypeToType(pseudochecker::PseudoType* t);

  Checker* ch;
  ast::NodeFactory* f;
  printer::EmitContext* emitContext;
  pseudochecker::PseudoChecker* pc;

 private:
  ankerl::unordered_dense::map<ast::Node*, NodeBuilderLinks> links_;
  ankerl::unordered_dense::map<ast::Symbol*, ankerl::unordered_dense::map<std::string, ModuleSpecifierResult>>
      specifierCache_;
};

// Go NodeBuilder (nodebuilder.go): the builder's entry points, each run in a context of its own.
// Go's VerbosityContext: controls hover expansion in the node builder. A null VerbosityContext means no expansion
// (non-hover callers). Level 0 is default hover (maxExpansionDepth = 0; detects expandability without expanding);
// level 1+ enables expansion (maxExpansionDepth = level).
struct VerbosityContext {
  int level = 0;                      // 0 = default (no expansion), 1+ = expansion depth
  int maxTruncationLength = 0;        // 0 = use default
  bool canIncreaseVerbosity = false;  // output: whether increasing level would reveal more
  bool truncated = false;             // output: whether output was truncated
};

class NodeBuilder {
 public:
  NodeBuilder(Checker* ch, printer::EmitContext* e);

  VerbosityContext* verbosity = nullptr;  // null for non-hover callers

  ast::Node* indexInfoToIndexSignatureDeclaration(IndexInfo* info, ast::Node* enclosingDeclaration,
                                                  nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                                  nodebuilder::SymbolTracker* tracker);
  ast::Node* serializeReturnTypeForSignature(ast::Node* signatureDeclaration, ast::Node* enclosingDeclaration,
                                             nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                             nodebuilder::SymbolTracker* tracker);
  std::vector<ast::Node*> serializeTypeParametersForSignature(ast::Node* signatureDeclaration,
                                                              ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                                                              nodebuilder::InternalFlags internalFlags,
                                                              nodebuilder::SymbolTracker* tracker);
  ast::Node* serializeTypeForDeclaration(ast::Node* declaration, ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                         nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                         nodebuilder::SymbolTracker* tracker);
  ast::Node* serializeTypeForExpression(ast::Node* expr, ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                                        nodebuilder::InternalFlags internalFlags, nodebuilder::SymbolTracker* tracker);
  ast::Node* symbolToEntityName(ast::Symbol* symbol, ast::SymbolFlags meaning, ast::Node* enclosingDeclaration,
                                nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                nodebuilder::SymbolTracker* tracker);
  ast::Node* symbolToExpression(ast::Symbol* symbol, ast::SymbolFlags meaning, ast::Node* enclosingDeclaration,
                                nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                nodebuilder::SymbolTracker* tracker);
  ast::Node* symbolToNode(ast::Symbol* symbol, ast::SymbolFlags meaning, ast::Node* enclosingDeclaration,
                          nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                          nodebuilder::SymbolTracker* tracker);
  ast::Node* symbolToParameterDeclaration(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                          nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                          nodebuilder::SymbolTracker* tracker);
  std::vector<ast::Node*> symbolToTypeParameterDeclarations(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                                            nodebuilder::Flags flags,
                                                            nodebuilder::InternalFlags internalFlags,
                                                            nodebuilder::SymbolTracker* tracker);
  ast::Node* typeParameterToDeclaration(Type* parameter, ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                                        nodebuilder::InternalFlags internalFlags, nodebuilder::SymbolTracker* tracker);
  ast::Node* typeToTypeNode(Type* type, ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                            nodebuilder::InternalFlags internalFlags, nodebuilder::SymbolTracker* tracker);
  ast::Node* tryJSTypeNodeToTypeNode(ast::Node* node, ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                                     nodebuilder::InternalFlags internalFlags, nodebuilder::SymbolTracker* tracker);
  ast::Node* signatureToSignatureDeclaration(Signature* signature, ast::Kind kind, ast::Node* enclosingDeclaration,
                                             nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                             nodebuilder::SymbolTracker* tracker);
  ast::Node* typePredicateToTypePredicateNode(TypePredicate* predicate, ast::Node* enclosingDeclaration,
                                              nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                              nodebuilder::SymbolTracker* tracker);

  printer::EmitContext& emitContext() { return *impl_.emitContext; }
  // Whether no operation is in progress, so nodes the builder made are no longer referenced from a context.
  bool idle() const { return impl_.ctx == nullptr; }

 private:
  void enterContext(ast::Node* enclosingDeclaration, nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                    nodebuilder::SymbolTracker* tracker);
  // Copies expansion signals from the context to the VerbosityContext output.
  void propagateVerbosityOut();
  void popContext();
  ast::Node* exitContext(ast::Node* result);
  std::vector<ast::Node*> exitContextSlice(std::vector<ast::Node*> result);
  void exitContextCheck();

  std::vector<std::unique_ptr<NodeBuilderContext>> ctxStack_;
  NodeBuilderImpl impl_;
};

}  // namespace tspp::checker

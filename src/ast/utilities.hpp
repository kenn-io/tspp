#pragma once

// Port of tsc/internal/ast/utilities.go. Functions arrive as the parser and later stages use them, in Go's order.

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ast/ast_types.hpp"
#include "ast/functionflags.gen.hpp"
#include "ast/kind.gen.hpp"
#include "ast/modifierflags.gen.hpp"
#include "ast/nodeflags.gen.hpp"
#include "ast/symbolflags.gen.hpp"
#include "core/arena.hpp"
#include "core/flags.hpp"
#include "core/function_ref.hpp"
#include "core/linkstore.hpp"
#include "core/options.gen.hpp"
#include "tspath/path.hpp"

namespace tspp::ast {

struct Node;
struct SourceFile;
struct NodeList;
using Visitor = core::FunctionRef<bool(Node*)>;
struct Symbol;
class SymbolTable;

bool nodeIsMissing(const Node* node);
bool nodeIsSynthesized(const Node* node);
Node* findLastVisibleNode(std::span<Node* const> nodes);
bool nodeIsPresent(const Node* node);
bool isModifier(const Node* node);
bool isAssignmentExpression(Node* node, bool excludeCompoundAssignment);
Node* getRightMostAssignedExpression(Node* node);
bool isStringLiteralLike(const Node* node);
bool isStringOrNumericLiteralLike(const Node* node);
bool isOptionalChain(const Node* node);
bool isLeftHandSideExpression(Node* node);
bool isExpression(Node* node);
bool isInstanceOfExpression(Node* node);
bool isAccessExpression(const Node* node);
bool isFunctionLikeKind(Kind kind);
bool isFunctionLike(const Node* node);
bool isFunctionOrSourceFile(const Node* node);
bool isTypeNodeKind(Kind kind);
bool isTypeNode(const Node* node);
bool isJSDocKind(Kind kind);
bool isJSDocTypeAssertion(Node* node);

enum class OuterExpressionKinds : uint16_t {
  None = 0,
  Parentheses = 1 << 0,
  TypeAssertions = 1 << 1,
  NonNullAssertions = 1 << 2,
  PartiallyEmittedExpressions = 1 << 3,
  ExpressionsWithTypeArguments = 1 << 4,
  Satisfies = 1 << 5,
  ExcludeJSDocTypeAssertion = 1 << 6,
  Assignments = 1 << 7,
  Comma = 1 << 8,
  Assertions = TypeAssertions | NonNullAssertions | Satisfies,
  All = Parentheses | Assertions | PartiallyEmittedExpressions | ExpressionsWithTypeArguments,
  AllExceptAssertionsOrExpressionsWithTypeArguments = All & ~Assertions & ~ExpressionsWithTypeArguments,
  ExpressionTypePassthrough = Parentheses | Assignments | Comma,
};
TSPP_BITMASK(OuterExpressionKinds)

bool isOuterExpression(Node* node, OuterExpressionKinds kinds);
Node* skipOuterExpressions(Node* node, OuterExpressionKinds kinds);
Node* skipParentheses(Node* node);
Node* skipPartiallyEmittedExpressions(Node* node);
Node* walkUpParenthesizedExpressions(Node* node);
void setParentInChildren(Node* node);
ModifierFlags modifierToFlag(Kind token);
ModifierFlags modifiersToFlags(std::span<Node* const> modifiers);
bool hasSyntacticModifier(Node* node, ModifierFlags flags);
bool canHaveIllegalDecorators(const Node* node);
bool canHaveDecorators(const Node* node);
bool isImportMeta(Node* node);
bool isSourceFileJS(const SourceFile* file);
bool isInJSFile(const Node* node);
bool isLiteralImportTypeNode(Node* node);
bool isExportsIdentifier(Node* node);
bool isModuleIdentifier(Node* node);
bool isThisIdentifier(Node* node);
bool isBindableStaticAccessExpression(Node* node, bool excludeThisKeyword);
bool isBindableStaticElementAccessExpression(Node* node, bool excludeThisKeyword);
bool isLiteralLikeElementAccess(Node* node);
bool isBindableStaticNameExpression(Node* node, bool excludeThisKeyword);
Node* getElementOrPropertyAccessName(Node* node);

enum class JSDeclarationKind : int32_t {
  None,
  // module.exports = expr, except for module.exports = exports
  ModuleExports,
  // exports.name = expr
  // module.exports.name = expr
  ExportsProperty,
  // this.name = expr
  ThisProperty,
  // F.name = expr, F[name] = expr, in JS or TS file
  Property,
  // Object.defineProperty(x, 'name', { value: any, writable?: boolean (false by default) });
  // Object.defineProperty(x, 'name', { get: Function, set: Function });
  // Object.defineProperty(x, 'name', { get: Function });
  // Object.defineProperty(x, 'name', { set: Function });
  ObjectDefinePropertyValue,
  // Object.defineProperty(exports || module.exports, 'name', ...);
  ObjectDefinePropertyExports,
};

JSDeclarationKind getAssignmentDeclarationKind(Node* node);
bool isBindableObjectDefinePropertyCall(Node* node);
bool isEntityNameExpression(Node* node);
bool isEntityNameExpressionEx(Node* node, bool allowJS);
bool isPropertyAccessEntityNameExpression(Node* node, bool allowJS);
bool isElementAccessEntityNameExpression(Node* node, bool allowJS);
bool isAmbientModule(Node* node);
bool isExternalModule(const SourceFile* file);
bool isGlobalScopeAugmentation(Node* node);
bool isAnyImportOrReExport(Node* node);
bool isImportNode(Node* node);
bool isAnyImportSyntax(Node* node);
Node* getExternalModuleName(Node* node);
Node* getImportTypeNodeLiteral(Node* node);
bool isImportCall(Node* node);
bool isImportPhaseMetaProperty(Node* node);
bool isImportDeferMetaProperty(Node* node);
bool isImportSourceMetaProperty(Node* node);
bool isImportMetaProperty(Node* node, std::string_view name);
bool isSourcePhaseImport(Node* node);
bool isSourcePhaseImportCall(Node* node);
bool isComputedNonLiteralName(Node* name);
bool isQuestionToken(const Node* node);
std::string getTextOfPropertyName(Node* name);
// Go TryGetTextOfPropertyName: sets text and returns true when name has static text.
bool tryGetTextOfPropertyName(Node* name, std::string& text);
bool isNonWhitespaceToken(Node* node);
bool isWhitespaceOnlyJsxText(Node* node);
Node* getNodeAtPosition(SourceFile* file, int32_t position, bool includeJSDoc);
bool nodeContainsPosition(const Node* node, int32_t position);
bool forEachDynamicImportOrRequireCall(SourceFile* file, bool includeTypeSpaceImports,
                                       bool requireStringLiteralLikeArgument,
                                       core::FunctionRef<bool(Node* node, Node* argument)> cb);
bool isRequireCall(Node* node, bool requireStringLiteralLikeArgument);
std::string getJSXImplicitImportBase(const core::CompilerOptions& compilerOptions, const SourceFile* file);
std::string getJSXRuntimeImport(std::string_view base, const core::CompilerOptions& options);
const Pragma* getPragmaFromSourceFile(const SourceFile* file, std::string_view name);
std::string getPragmaArgument(const Pragma* pragma, std::string_view name);
bool isModuleExportsAccessExpression(Node* node);
bool isCheckJSEnabledForFile(const SourceFile* sourceFile, const core::CompilerOptions& compilerOptions);
bool isPlainJSFile(const SourceFile* file, core::Tristate checkJs);
bool isExclusivelyTypeOnlyImportOrExport(Node* node);
bool isClassMemberModifier(Kind token);
bool isParameterPropertyModifier(Kind kind);
bool forEachChildAndJSDoc(Node* node, SourceFile* sourceFile, Visitor v);
bool shouldTransformImportCall(const tspath::RootedFilePath& fileName, const core::CompilerOptions& options,
                               core::ModuleKind impliedNodeFormatForEmit);
bool isJsxOpeningLikeElement(const Node* node);
int compareNodePositions(const Node* n1, const Node* n2);
bool isKeyword(Kind token);
bool tagNamesAreEquivalent(Node* lhs, Node* rhs);
bool isTagName(Node* node);

// Binder utilities (utilities.go, ast.go, symbol.go)
uint64_t getNodeId(Node* node);
uint64_t getSymbolId(Symbol* symbol);

// Dense per-file / checker-local key packed into Node::id / Symbol::id at creation time:
//   bit 63:      1 (kDenseKeyBit)
//   bits 61..62: 2-bit dense class (0 for symbols; 1..3 for DenseNodeClass on nodes)
//   bits 24..60: monotonic file/owner uid (37 bits, non-zero; never reused within the process)
//   bits 0..23:  0-based local index within that (fileUid, class) partition
// Nodes and symbols without kDenseKeyBit keep 0 until lazily assigned a sequential id by getNodeId/getSymbolId.
enum class DenseNodeClass : uint8_t {
  None = 0,
  SymbolNodes = 1,
  Signatures = 2,
  TypeNodes = 3,
};
inline constexpr size_t kDenseNodeClassCount = 3;

inline constexpr uint64_t kDenseKeyBit = uint64_t{1} << 63;
inline constexpr unsigned kDenseClassShift = 61;
inline constexpr uint64_t kDenseClassMask = uint64_t{3} << kDenseClassShift;
inline constexpr uint64_t kDenseKeyPrefixMask = kDenseKeyBit | kDenseClassMask;
inline constexpr unsigned kDenseLocalIndexBits = 24;
inline constexpr uint32_t kMaxDenseLocalIndex = (uint32_t{1} << kDenseLocalIndexBits) - 1;
inline constexpr uint64_t kDenseLocalIndexMask = kMaxDenseLocalIndex;
inline constexpr uint64_t kDenseFileUidMask = (uint64_t{1} << (kDenseClassShift - kDenseLocalIndexBits)) - 1;

uint32_t nextFileUid();
void releaseDenseIds(uint32_t fileUid);
size_t denseSequentialIdCount(uint32_t fileUid);
DenseNodeClass denseNodeClassForKind(Kind kind);

inline constexpr uint64_t makeDenseKey(uint32_t fileUid, uint32_t localIndex, uint8_t denseClass = 0) {
  return kDenseKeyBit | (uint64_t{denseClass} << kDenseClassShift) | (uint64_t{fileUid} << kDenseLocalIndexBits) |
         localIndex;
}
inline constexpr bool isDenseKey(uint64_t rawId) { return (rawId & kDenseKeyBit) != 0; }
inline constexpr bool isDenseKeyOfClass(uint64_t rawId, uint8_t denseClass) {
  return (rawId & kDenseKeyPrefixMask) == (kDenseKeyBit | (uint64_t{denseClass} << kDenseClassShift));
}
inline constexpr uint8_t denseKeyClass(uint64_t rawId) {
  return static_cast<uint8_t>((rawId & kDenseClassMask) >> kDenseClassShift);
}
inline constexpr uint32_t denseKeyFileUid(uint64_t rawId) {
  return static_cast<uint32_t>((rawId >> kDenseLocalIndexBits) & kDenseFileUidMask);
}
inline constexpr uint32_t denseKeyLocalIndex(uint64_t rawId) {
  return static_cast<uint32_t>(rawId & kDenseLocalIndexMask);
}

inline constexpr uint64_t blockIdOffset = 0x1'0000'0000'0000ULL;
inline constexpr uint64_t blockIdSize = core::linkPageSize;

struct NodeIdGenerator {
  uint64_t nextId = 0;
  uint64_t lastId = 0;

  uint64_t getNodeId(Node* node);
};

struct SymbolIdGenerator {
  uint64_t nextId = 0;
  uint64_t lastId = 0;

  uint64_t getSymbolId(Symbol* symbol);
};

SymbolTable* getSymbolTable(SymbolTable*& data, core::Arena& arena);
SymbolTable* getMembers(Symbol* symbol, core::Arena& arena);
SymbolTable* getExports(Symbol* symbol, core::Arena& arena);
SymbolTable* getLocals(Node* container, core::Arena& arena);
bool isDestructuringAssignment(Node* node);
bool isBindingPattern(const Node* node);
bool isForInOrOfStatement(const Node* node);
bool isAssignmentTarget(Node* node);
Node* getAssignmentTarget(Node* node);
bool isLogicalBinaryOperator(Kind token);
bool isLogicalOrCoalescingBinaryOperator(Kind token);
bool isLogicalOrCoalescingBinaryExpression(Node* expr);
bool isLogicalOrCoalescingAssignmentExpression(Node* expr);
bool isLogicalExpression(Node* node);
bool isAccessor(const Node* node);
bool isPropertyNameLiteral(const Node* node);
bool isEntityName(const Node* node);
bool isPropertyName(const Node* node);
bool isIdentifierName(Node* node);
bool isPushOrUnshiftIdentifier(Node* node);
bool isBooleanLiteral(const Node* node);
bool isSignedNumericLiteral(Node* node);
bool isOptionalChainRoot(Node* node);
bool isOutermostOptionalChain(Node* node);
bool isExpressionOfOptionalChainRoot(Node* node);
bool isNullishCoalesce(Node* node);
bool isFunctionLikeOrClassStaticBlockDeclaration(const Node* node);
bool isClassLike(const Node* node);
bool isClassOrInterfaceLike(const Node* node);
bool isClassElement(const Node* node);
bool isMethodOrAccessor(const Node* node);
bool isPrivateIdentifierClassElementDeclaration(Node* node);
bool isObjectLiteralOrClassExpressionMethodOrAccessor(Node* node);
bool isObjectLiteralMethod(Node* node);
bool isAutoAccessorPropertyDeclaration(Node* node);
bool isParameterPropertyDeclaration(Node* node, Node* parent);
bool isJsxChild(const Node* node);
bool isJsxAttributeLike(const Node* node);
bool isDeclarationStatementKind(Kind kind);
bool isDeclarationStatement(const Node* node);
bool isBlockOrCatchScoped(Node* declaration);
bool isCatchClauseVariableDeclarationOrBindingElement(Node* declaration);
bool isPrologueDirective(Node* node);
SourceFile* getSourceFileOfNode(Node* node);
Node* findAncestor(Node* node, core::FunctionRef<bool(Node*)> callback);
// Go FindManyAncestors: for each callback, the nearest ancestor-or-self it matches; a node fills only the first
// unfilled slot it matches.
std::vector<Node*> findManyAncestors(Node* node, std::span<bool (*const)(const Node*)> callbacks);
bool hasAccessorModifier(Node* node);
bool hasStaticModifier(Node* node);
bool isStatic(Node* node);
bool canHaveSymbol(const Node* node);
bool isFunctionOrModuleBlock(const Node* node);
bool isFunctionExpressionOrArrowFunction(const Node* node);
Node* getRootDeclaration(Node* node);
ModifierFlags getCombinedModifierFlags(Node* node);
NodeFlags getCombinedNodeFlags(Node* node);
bool isVarAwaitUsing(Node* node);
bool isVarUsing(Node* node);
Node* getNameOfDeclaration(Node* declaration);
Node* getNonAssignedNameOfDeclaration(Node* declaration);
Node* getAssignedName(Node* node);
bool hasDynamicName(Node* declaration);
bool isDynamicName(Node* name);
bool isDottedName(Node* node);
bool isAmbientModuleSymbolName(std::string_view s);
std::optional<std::string_view> tryGetAmbientModuleNameFromSymbolName(std::string_view s);
bool isExternalOrCommonJSModule(const SourceFile* file);
bool isModuleAugmentationExternal(Node* node);
Node* getContainingClass(Node* node);
std::span<Node* const> getExtendsHeritageClauseElements(Node* node);
std::span<Node* const> getImplementsHeritageClauseElements(Node* node);
Node* getClassExtendsHeritageElement(Node* node);
bool isJSDocSingleCommentNodeList(NodeList* nodeList);
bool isJSDocSingleCommentNodeComment(Node* node);
bool isJSDocSingleCommentNode(Node* node);
std::span<Node* const> getHeritageElements(Node* node, Kind kind);
Node* getHeritageClauseElementName(Node* node);
Node* getHeritageClause(Node* node, Kind kind);
bool isPartOfTypeQuery(Node* node);
bool isPartOfParameterDeclaration(Node* node);
bool isInTopLevelContext(Node* node);
Node* getThisContainer(Node* node, bool includeArrowFunctions, bool includeClassComputedPropertyName);
Node* getNewTargetContainer(Node* node);
Node* getImmediatelyInvokedFunctionExpression(Node* fn);
bool isEnumConst(Node* node);
bool expressionIsAlias(Node* node);
bool isJsonSourceFile(const SourceFile* file);

enum class ModuleInstanceState : int32_t {
  Unknown,
  NonInstantiated,
  Instantiated,
  ConstEnumOnly,
};

ModuleInstanceState getModuleInstanceState(Node* node);
bool isInstantiatedModule(Node* node, bool preserveConstEnums);
bool nodeHasName(Node* statement, Node* id);
bool isNonLocalAlias(const Symbol* symbol, SymbolFlags excludes);
bool moduleExportNameIsDefault(Node* node);
core::ModuleKind getImpliedNodeFormatForFile(const tspath::RootedFilePath& fileName, std::string_view packageJsonType);
core::ModuleKind getEmitModuleFormatOfFileWorker(const tspath::RootedFilePath& fileName,
                                                 const core::CompilerOptions& options,
                                                 const SourceFileMetaData& sourceFileMetaData);
core::ModuleKind getImpliedNodeFormatForEmitWorker(const tspath::RootedFilePath& fileName,
                                                   core::ModuleKind emitModuleKind,
                                                   const SourceFileMetaData& sourceFileMetaData);
bool isVariableDeclarationInitializedToRequire(Node* node);
bool isVariableDeclarationInitializedWithRequireHelper(Node* node, bool allowAccessedRequire);
bool isExpandoInitializer(Node* declaration, Node* initializer);
bool isImplicitlyExportedJSDocDeclaration(Node* node);
bool hasContextSensitiveParameters(Node* node);
bool isPotentiallyExecutableNode(Node* node);
bool isCallLikeExpression(Node* node);
bool isDeclaration(Node* node);
bool isDeclarationName(Node* name);
bool isDeclarationNameOrImportPropertyName(Node* name);
bool isLiteralComputedPropertyDeclarationName(Node* node);
Node* tryGetClassImplementingOrExtendingHeritageClauseElement(Node* node, bool& isImplements);
bool isExpressionWithTypeArgumentsInClassExtendsClause(Node* node);
bool isNameOfHeritageClauseTypeReference(Node* node);
bool isJSDocNameReferenceContext(Node* node);
bool isTypeDeclaration(Node* node);
bool isTypeDeclarationName(Node* name);
Node* getReparsedNodeForNode(Node* node);
bool isAsyncFunction(Node* node);
bool isLiteralExpression(const Node* node);
bool isFunctionLikeDeclaration(const Node* node);
bool isStatement(const Node* node);
bool isFunctionBlock(const Node* node);
Node* walkUpParenthesizedTypes(Node* node);

enum class FindAncestorResult : uint8_t {
  False = 0,
  True = 1,
  Quit = 2,
};

inline FindAncestorResult toFindAncestorResult(bool b) {
  return b ? FindAncestorResult::True : FindAncestorResult::False;
}

Node* findAncestorOrQuit(Node* node, core::FunctionRef<FindAncestorResult(Node*)> callback);
bool isNodeDescendantOf(const Node* node, const Node* ancestor);
// Go GetJSDocDeprecatedTag: the first @deprecated tag of node's JSDoc, or nullptr.
Node* getJSDocDeprecatedTag(Node* node);
// Go IsDeprecatedDeclarationWithCachedFlags, given declaration's combined node flags.
bool isDeprecatedDeclarationWithCachedFlags(Node* declaration, NodeFlags combinedFlags);
bool isVarConst(Node* node);
bool isVarConstLike(Node* node);
bool isVarLet(Node* node);
bool isModuleOrEnumDeclaration(const Node* node);
bool isJsxTagName(const Node* node);
bool isExpressionNode(Node* node);
bool isInExpressionContext(Node* node);
bool isPartOfTypeNode(Node* node);
bool isJSDocLinkLike(const Node* node);
bool isJSDocTag(const Node* node);
bool isConstAssertion(Node* node);
bool isConstTypeReference(Node* node);
bool isGlobalSourceFile(const Node* node);
Node* getDeclarationOfKind(const Symbol* symbol, Kind kind);
Node* findConstructorDeclaration(Node* node);
Node* getFirstIdentifier(Node* node);
bool isThisInTypeQuery(Node* node);
bool isVariableLike(const Node* node);
bool isVariableParameterOrProperty(const Node* node);
bool isValidTypeOnlyAliasUseSite(Node* useSite);
bool isRightSideOfQualifiedNameOrPropertyAccess(const Node* node);
Node* getContainingFunction(Node* node);
bool isWriteOnlyAccess(Node* node);
bool isWriteAccess(Node* node);
bool isBlockScope(const Node* node, const Node* parentNode);
Node* getEnclosingBlockScopeContainer(Node* node);
bool isAssertionExpression(const Node* node);
bool isEffectiveExternalModule(const SourceFile* node, const core::CompilerOptions& compilerOptions);
bool isPropertyAccessOrQualifiedName(const Node* node);
enum class SemanticMeaning : int32_t {
  None = 0,
  Value = 1 << 0,
  Type = 1 << 1,
  Namespace = 1 << 2,
  All = Value | Type | Namespace,
};
TSPP_BITMASK(SemanticMeaning)

bool isLabelName(Node* node);
bool isLabelOfLabeledStatement(Node* node);
bool isJumpStatementTarget(Node* node);
bool isBreakOrContinueStatement(const Node* node);
bool isTypeOnlyImportDeclaration(Node* node);
FunctionFlags getFunctionFlags(Node* node);
bool isLocalsContainer(Node* node);
std::string_view symbolName(Symbol* symbol);
bool isCommaExpression(Node* node);
bool isCommaSequence(Node* node);
bool isIterationStatement(const Node* node, bool lookInLabeledStatements);
bool isObjectLiteralElement(const Node* node);
bool canHaveIllegalModifiers(const Node* node);
bool canHaveModifiers(const Node* node);
bool forEachReturnStatement(Node* body, core::FunctionRef<bool(Node*)> visitor);
bool isThisParameter(Node* node);
Node* getClassLikeDeclarationOfSymbol(const Symbol* symbol);
bool isTypeReferenceType(const Node* node);
Node* getThisParameter(Node* signature);
bool isJsxCallLike(const Node* node);
bool isCallLikeOrFunctionLikeExpression(Node* node);
Node* getInvokedExpression(Node* node);
int indexOfNode(std::span<Node* const> nodes, Node* node);
bool isCallOrNewExpression(const Node* node);
bool hasModifier(Node* node, ModifierFlags flags);
bool hasAbstractModifier(Node* node);
bool isUnterminatedLiteral(Node* node);
bool isInitializedProperty(Node* member);
bool hasDecorators(Node* node);
bool hasInferredType(Node* node);
Node* getJSDocRoot(Node* node);
Node* getJSDocHost(Node* node);
// Go GetHostSignatureFromJSDoc: the function-like declaration hosting the JSDoc comment that contains node.
Node* getHostSignatureFromJSDoc(Node* node);
// Go GetNextJSDocCommentLocation: the declaration that owns the JSDoc for a function-like node, or nullptr.
Node* getNextJSDocCommentLocation(Node* node);
// Go GetSemanticJsxChildren: the children that are not empty expressions or whitespace-only text.
std::vector<Node*> getSemanticJsxChildren(std::span<Node* const> children);
bool hasComment(Kind kind);
Node* skipTypeParentheses(Node* node);
Node* getFirstConstructorWithBody(Node* node);
bool hasAmbientModifier(Node* node);
bool nodeCanBeDecorated(bool useLegacyDecorators, Node* node, Node* parent, Node* grandparent);
bool classOrConstructorParameterIsDecorated(bool useLegacyDecorators, Node* node);
bool classElementOrClassElementParameterIsDecorated(bool useLegacyDecorators, Node* node, Node* parent);
bool nodeIsDecorated(bool useLegacyDecorators, Node* node, Node* parent, Node* grandparent);
bool nodeOrChildIsDecorated(bool useLegacyDecorators, Node* node, Node* parent, Node* grandparent);
bool childIsDecorated(bool useLegacyDecorators, Node* node, Node* parent);

struct AllAccessorDeclarations {
  Node* firstAccessor = nullptr;
  Node* secondAccessor = nullptr;
  Node* setAccessor = nullptr;
  Node* getAccessor = nullptr;
};

AllAccessorDeclarations getAllAccessorDeclarationsForDeclaration(Node* accessor,
                                                                 std::span<Node* const> declarationsOfSymbol);
// Go GetAllAccessorDeclarations: the accessors among parentDeclarations that pair with accessor by name and staticness.
AllAccessorDeclarations getAllAccessorDeclarations(std::span<Node* const> parentDeclarations, Node* accessor);
Node* getRestParameterElementType(Node* node);
bool isSuperProperty(Node* node);
bool isNamedEvaluationSource(Node* node);
bool isProtoSetter(Node* node);
bool isExpandoPropertyDeclaration(Node* node);
bool isPrototypeAccess(Node* node);
Node* walkUpBindingElementsAndPatterns(Node* binding);
bool isLiteralImportTypeNode(const Node* node);
bool isImportOrExportSpecifier(const Node* node);
bool isModuleWithStringLiteralName(Node* node);
bool hasImportAttributes(const Node* node);
Node* getImportAttributes(Node* node);
bool isInternalModuleImportEqualsDeclaration(Node* node);
bool isExternalModuleImportEqualsDeclaration(Node* node);
Node* getExternalModuleImportEqualsDeclarationExpression(Node* node);
Node* getNamespaceDeclarationNode(Node* node);
bool isAliasSymbolDeclaration(Node* node);
bool isParseTreeNode(const Node* node);
bool isTypeOnlyExportDeclaration(Node* node);
bool isTypeOnlyImportOrExportDeclaration(Node* node);
std::string getPropertyNameForPropertyNameNode(Node* name);
bool isPartOfTypeOnlyImportOrExportDeclaration(Node* node);
bool isEmittableImport(Node* node);
bool isResolutionModeOverrideHost(const Node* node);
bool hasResolutionModeOverride(Node* node);
bool isStringTextContainingNode(const Node* node);
bool isTemplateLiteralKind(Kind kind);
bool isTemplateLiteralToken(const Node* node);
bool isExternalModuleAugmentation(Node* node);
Node* getNonAugmentationDeclaration(const Symbol* symbol);
SourceFile* getSourceFileOfModule(const Symbol* module);
bool isImportOrImportEqualsDeclaration(const Node* node);
bool isPrimitiveLiteralValue(Node* node, bool includeBigInt);
bool isImportDeclarationOrJSImportDeclaration(const Node* node);
bool isInfinityOrNaNString(std::string_view name);
bool isVariableDeclarationInitializedToBareOrAccessedRequire(Node* node);
Node* getModuleSpecifierOfBareOrAccessedRequire(Node* node);
Node* getLeftmostAccessExpression(Node* expr);

}  // namespace tspp::ast

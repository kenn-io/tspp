#pragma once

// Port of tsc/internal/ast/utilities.go. Functions arrive as the parser and later stages use them, in Go's order.

#include <cstdint>
#include <span>
#include <string_view>

#include "ast/kind.gen.hpp"
#include "ast/modifierflags.gen.hpp"
#include "core/flags.hpp"
#include "core/function_ref.hpp"

namespace tspp::ast {

struct Node;
struct SourceFile;

bool nodeIsMissing(const Node* node);
bool nodeIsPresent(const Node* node);
bool isModifier(const Node* node);
bool isAssignmentExpression(Node* node, bool excludeCompoundAssignment);
Node* getRightMostAssignedExpression(Node* node);
bool isStringLiteralLike(const Node* node);
bool isStringOrNumericLiteralLike(const Node* node);
bool isOptionalChain(const Node* node);
bool isLeftHandSideExpression(Node* node);
bool isAccessExpression(const Node* node);
bool isFunctionLikeKind(Kind kind);
bool isFunctionLike(const Node* node);
bool isTypeNodeKind(Kind kind);
bool isTypeNode(const Node* node);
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
void setParentInChildren(Node* node);
ModifierFlags modifierToFlag(Kind token);
ModifierFlags modifiersToFlags(std::span<Node* const> modifiers);
bool hasSyntacticModifier(Node* node, ModifierFlags flags);
bool canHaveIllegalDecorators(const Node* node);
bool canHaveDecorators(const Node* node);
bool isImportMeta(Node* node);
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
bool isQuestionToken(const Node* node);
Node* getNodeAtPosition(SourceFile* file, int32_t position, bool includeJSDoc);
bool nodeContainsPosition(const Node* node, int32_t position);
bool forEachDynamicImportOrRequireCall(SourceFile* file, bool includeTypeSpaceImports,
                                       bool requireStringLiteralLikeArgument,
                                       core::FunctionRef<bool(Node* node, Node* argument)> cb);
bool isRequireCall(Node* node, bool requireStringLiteralLikeArgument);
bool isModuleExportsAccessExpression(Node* node);
bool isClassMemberModifier(Kind token);
bool isParameterPropertyModifier(Kind kind);
bool isJsxOpeningLikeElement(const Node* node);
int compareNodePositions(const Node* n1, const Node* n2);
bool isKeyword(Kind token);
bool tagNamesAreEquivalent(Node* lhs, Node* rhs);

}  // namespace tspp::ast

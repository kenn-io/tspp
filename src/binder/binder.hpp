#pragma once

// Port of tsc/internal/binder/binder.go. The Binder class keeps Go's method names and order; its method
// declarations live in binder_methods.inc, kept in sync with the definitions in binder_*.cpp.

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ast/ast.hpp"
#include "ast/flow.hpp"
#include "ast/symbol.hpp"
#include "core/function_ref.hpp"
#include "diagnostics/diagnostics.hpp"

namespace tspp::binder {

using ast::FlowLabel;
using ast::FlowList;
using ast::FlowNode;
using ast::Kind;
using ast::Node;
using ast::NodeFlags;
using ast::NodeList;
using ast::Symbol;
using ast::SymbolFlags;
using ast::SymbolTable;

enum class ContainerFlags : int32_t {
  // The current node is not a container, and no container manipulation should happen before recursing into it.
  None = 0,
  // The current node is a container. It should be set as the current container (and block-container) before
  // recursing into it. The current node does not have locals. Examples:
  //
  //      Classes, ObjectLiterals, TypeLiterals, Interfaces...
  IsContainer = 1 << 0,
  // The current node is a block-scoped-container. It should be set as the current block-container before recursing
  // into it. Examples:
  //
  //      Blocks (when not parented by functions), Catch clauses, For/For-in/For-of statements...
  IsBlockScopedContainer = 1 << 1,
  // The current node is the container of a control flow path. The current control flow should be saved and
  // restored, and a new control flow initialized within the container.
  IsControlFlowContainer = 1 << 2,
  IsFunctionLike = 1 << 3,
  IsFunctionExpression = 1 << 4,
  HasLocals = 1 << 5,
  IsInterface = 1 << 6,
  IsObjectLiteralOrClassExpressionMethodOrAccessor = 1 << 7,
  IsThisContainer = 1 << 8,
  PropagatesThisKeyword = 1 << 9,
};
TSPP_BITMASK(ContainerFlags)

struct ExpandoAssignmentInfo {
  Node* node;
  Node* container;
  Node* blockScopeContainer;
};

struct ActiveLabel {
  ActiveLabel* next = nullptr;
  FlowLabel* breakTarget = nullptr;
  FlowLabel* continueTarget = nullptr;
  std::string_view name;
  bool referenced = false;
};

// Binds a parsed file: creates its symbols and flow graph and reports binder diagnostics. Binding twice is a no-op.
void bindSourceFile(ast::SourceFile* file);

// Package-level functions of binder.go, in Go's order.
std::string getSymbolNameForPrivateIdentifier(Symbol* containingClassSymbol, std::string_view description);
void setFlowNodeReferenced(FlowNode* flow);
Node* getParentOfPropertyAssignment(Node* node);
Symbol* getInitializerSymbol(Symbol* symbol);
bool isUseStrictPrologueDirective(ast::SourceFile* sourceFile, Node* node);
Node* findUseStrictPrologue(ast::SourceFile* sourceFile, std::span<Node* const> statements);
bool isEvalOrArgumentsIdentifier(Node* node);
bool isLogicalAssignmentExpression(Node* node);
void setFlowNode(Node* node, FlowNode* flowNode);
void setReturnFlowNode(Node* node, FlowNode* returnFlowNode);
bool isGeneratorFunctionExpression(Node* node);
void setValueDeclaration(Symbol* symbol, Node* node);
ContainerFlags getContainerFlags(Node* node);
bool isNarrowingExpression(Node* expr);
bool containsNarrowableReference(Node* expr);
bool isNarrowableReference(Node* node);
bool hasNarrowableArgument(Node* expr);
bool isNarrowingBinaryExpression(ast::BinaryExpression* expr);
bool isNarrowableOperand(Node* expr);
bool isNarrowingTypeOfOperands(Node* expr1, Node* expr2);
bool isSignedNumericLiteral(Node* node);
SymbolFlags getOptionalSymbolFlagForNode(Node* node);
bool isFunctionSymbol(Symbol* symbol);
bool isStatementCondition(Node* node);
bool isTopLevelLogicalExpression(Node* node);
bool isAssignmentDeclaration(Node* decl);
bool isEffectiveModuleDeclaration(Node* node);

class Binder {
 public:
#include "binder/binder_methods.inc"

  template <class... A>
  void errorOnNode(Node* node, const diagnostics::Message& message, A&&... args) {
    addDiagnostic(createDiagnosticForNode(node, message, {ast::stringifyArg(std::forward<A>(args))...}));
  }
  template <class... A>
  void errorOnFirstToken(Node* node, const diagnostics::Message& message, A&&... args) {
    errorOnFirstTokenArgs(node, message, {ast::stringifyArg(std::forward<A>(args))...});
  }

  core::Arena& arena() { return file->factory->arena(); }

  ast::SourceFile* file = nullptr;
  FlowNode* unreachableFlow = nullptr;

  Node* container = nullptr;
  Node* thisContainer = nullptr;
  Node* blockScopeContainer = nullptr;
  Node* lastContainer = nullptr;
  FlowNode* currentFlow = nullptr;
  FlowLabel* currentBreakTarget = nullptr;
  FlowLabel* currentContinueTarget = nullptr;
  FlowLabel* currentReturnTarget = nullptr;
  FlowLabel* currentTrueTarget = nullptr;
  FlowLabel* currentFalseTarget = nullptr;
  FlowLabel* currentExceptionTarget = nullptr;
  FlowNode* preSwitchCaseFlow = nullptr;
  ActiveLabel* activeLabelList = nullptr;
  NodeFlags emitFlags = NodeFlags::None;
  bool seenThisKeyword = false;
  bool hasExplicitReturn = false;
  bool hasFlowEffects = false;
  bool inAssignmentPattern = false;
  bool seenParseError = false;
  int32_t symbolCount = 0;
  std::unordered_set<Symbol*> notConstEnumOnlyModules;
  std::vector<ExpandoAssignmentInfo> expandoAssignments;

  bool seenCommonJSModuleIndicator = false;
};

}  // namespace tspp::binder

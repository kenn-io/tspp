// Port of tsc/internal/binder/binder.go, part 4: try/switch/expression flow, declaration bookkeeping, container
// flags, narrowing predicates and diagnostics.

#include <algorithm>
#include <string>

#include "binder/binder.hpp"
#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"

namespace tspp::binder {

namespace diag = diagnostics;

void Binder::bindTryStatement(Node* node) {
  // We conservatively assume that *any* code in the try block can cause an exception, but we only need to track
  // code that causes mutations (because only mutations widen the possible control flow type of a variable). The
  // exceptionLabel is the target label for control flows that result from exceptions. We add all mutation flow
  // nodes as antecedents of this label such that we can analyze them as possible antecedents of the start of catch
  // or finally blocks. Furthermore, we add the current control flow to represent exceptions that occur before any
  // mutations.
  ast::TryStatement* stmt = node->asTryStatement();
  FlowLabel* saveReturnTarget = currentReturnTarget;
  FlowLabel* saveExceptionTarget = currentExceptionTarget;
  FlowLabel* normalExitLabel = createBranchLabel();
  FlowLabel* returnLabel = createBranchLabel();
  FlowLabel* exceptionLabel = createBranchLabel();
  if (stmt->finallyBlock != nullptr) {
    currentReturnTarget = returnLabel;
  }
  addAntecedent(exceptionLabel, currentFlow);
  currentExceptionTarget = exceptionLabel;
  bind(stmt->tryBlock);
  addAntecedent(normalExitLabel, currentFlow);
  if (stmt->catchClause != nullptr) {
    // Start of catch clause is the target of exceptions from try block.
    currentFlow = finishFlowLabel(exceptionLabel);
    // The currentExceptionTarget now represents control flows from exceptions in the catch clause. Effectively, in a
    // try-catch-finally, if an exception occurs in the try block, the catch block acts like a second try block.
    exceptionLabel = createBranchLabel();
    addAntecedent(exceptionLabel, currentFlow);
    currentExceptionTarget = exceptionLabel;
    bind(stmt->catchClause);
    addAntecedent(normalExitLabel, currentFlow);
  }
  currentReturnTarget = saveReturnTarget;
  currentExceptionTarget = saveExceptionTarget;
  if (stmt->finallyBlock != nullptr) {
    // Possible ways control can reach the finally block:
    // 1) Normal completion of try block of a try-finally or try-catch-finally
    // 2) Normal completion of catch block (following exception in try block) of a try-catch-finally
    // 3) Return in try or catch block of a try-finally or try-catch-finally
    // 4) Exception in try block of a try-finally
    // 5) Exception in catch block of a try-catch-finally
    // When analyzing a control flow graph that starts inside a finally block we want to consider all five
    // possibilities above. However, when analyzing a control flow graph that starts outside (past) the finally block,
    // we only want to consider the first two (if we're past a finally block then it must have completed normally).
    // Likewise, when analyzing a control flow graph from return statements in try or catch blocks in an IIFE, we
    // only want to consider the third. To make this possible, we inject a ReduceLabel node into the control flow
    // graph. This node contains an alternate reduced set of antecedents for the pre-finally label. As control flow
    // analysis passes by a ReduceLabel node, the pre-finally label is temporarily switched to the reduced antecedent
    // set.
    FlowLabel* finallyLabel = createBranchLabel();
    finallyLabel->antecedents = combineFlowLists(
        normalExitLabel->antecedents, combineFlowLists(exceptionLabel->antecedents, returnLabel->antecedents));
    currentFlow = finallyLabel;
    bind(stmt->finallyBlock);
    if (core::hasFlag(currentFlow->flags, ast::FlowFlags::Unreachable)) {
      // If the end of the finally block is unreachable, the end of the entire try statement is unreachable.
      currentFlow = unreachableFlow;
    } else {
      // If we have an IIFE return target and return statements in the try or catch blocks, add a control flow that
      // goes back through the finally block and back through only the return statements.
      if (currentReturnTarget != nullptr && returnLabel->antecedents != nullptr) {
        addAntecedent(currentReturnTarget, createReduceLabel(finallyLabel, returnLabel->antecedents, currentFlow));
      }
      // If we have an outer exception target (i.e. a containing try-finally or try-catch-finally), add a control
      // flow that goes back through the finally block and back through each possible exception source.
      if (currentExceptionTarget != nullptr && exceptionLabel->antecedents != nullptr) {
        addAntecedent(currentExceptionTarget,
                      createReduceLabel(finallyLabel, exceptionLabel->antecedents, currentFlow));
      }
      // If the end of the finally block is reachable, but the end of the try and catch blocks are not, convert the
      // current flow to unreachable. For example, 'try { return 1; } finally { ... }' should result in an
      // unreachable current control flow.
      if (normalExitLabel->antecedents != nullptr) {
        currentFlow = createReduceLabel(finallyLabel, normalExitLabel->antecedents, currentFlow);
      } else {
        currentFlow = unreachableFlow;
      }
    }
  } else {
    currentFlow = finishFlowLabel(normalExitLabel);
  }
}

void Binder::bindSwitchStatement(Node* node) {
  ast::SwitchStatement* stmt = node->asSwitchStatement();
  FlowLabel* postSwitchLabel = createBranchLabel();
  bind(stmt->expression);
  FlowLabel* saveBreakTarget = currentBreakTarget;
  FlowNode* savePreSwitchCaseFlow = preSwitchCaseFlow;
  currentBreakTarget = postSwitchLabel;
  preSwitchCaseFlow = currentFlow;
  bind(stmt->caseBlock);
  addAntecedent(postSwitchLabel, currentFlow);
  std::span<Node* const> clauses = stmt->caseBlock->asCaseBlock()->clauses->nodes;
  bool hasDefault =
      std::any_of(clauses.begin(), clauses.end(), [](Node* c) { return c->kind == Kind::DefaultClause; });
  if (!hasDefault) {
    addAntecedent(postSwitchLabel, createFlowSwitchClause(preSwitchCaseFlow, node, 0, 0));
  }
  currentBreakTarget = saveBreakTarget;
  preSwitchCaseFlow = savePreSwitchCaseFlow;
  currentFlow = finishFlowLabel(postSwitchLabel);
}

void Binder::bindCaseBlock(Node* node) {
  Node* switchStatement = node->parent;
  std::span<Node* const> clauses = node->asCaseBlock()->clauses->nodes;
  bool isNarrowingSwitch =
      switchStatement->expression()->kind == Kind::TrueKeyword || isNarrowingExpression(switchStatement->expression());
  FlowNode* fallthroughFlow = unreachableFlow;
  auto count = static_cast<int32_t>(clauses.size());
  for (int32_t i = 0; i < count; i++) {
    int32_t clauseStart = i;
    while (clauses[i]->statements().empty() && i + 1 < count) {
      if (fallthroughFlow == unreachableFlow) {
        currentFlow = preSwitchCaseFlow;
      }
      bind(clauses[i]);
      i++;
    }
    FlowLabel* preCaseLabel = createBranchLabel();
    FlowNode* preCaseFlow = preSwitchCaseFlow;
    if (isNarrowingSwitch) {
      preCaseFlow = createFlowSwitchClause(preSwitchCaseFlow, switchStatement, clauseStart, i + 1);
    }
    addAntecedent(preCaseLabel, preCaseFlow);
    addAntecedent(preCaseLabel, fallthroughFlow);
    currentFlow = finishFlowLabel(preCaseLabel);
    Node* clause = clauses[i];
    bind(clause);
    fallthroughFlow = currentFlow;
    if (!core::hasFlag(currentFlow->flags, ast::FlowFlags::Unreachable) && i != count - 1) {
      clause->caseOrDefaultClauseData()->fallthroughFlowNode = currentFlow;
    }
  }
}

void Binder::bindCaseOrDefaultClause(Node* node) {
  ast::CaseOrDefaultClauseBase* clause = node->caseOrDefaultClauseData();
  if (node->kind == Kind::CaseClause) {
    FlowNode* saveCurrentFlow = currentFlow;
    currentFlow = preSwitchCaseFlow;
    bind(node->expression());
    currentFlow = saveCurrentFlow;
  }
  bindEach(clause->statements->nodes);
}

void Binder::bindExpressionStatement(Node* node) {
  ast::ExpressionStatement* stmt = node->asExpressionStatement();
  bind(stmt->expression);
  maybeBindExpressionFlowIfCall(stmt->expression);
}

void Binder::maybeBindExpressionFlowIfCall(Node* node) {
  // A top level or comma expression call expression with a dotted function name and at least one argument is
  // potentially an assertion and is therefore included in the control flow.
  if (ast::isCallExpression(node)) {
    if (node->expression()->kind != Kind::SuperKeyword && ast::isDottedName(node->expression())) {
      currentFlow = createFlowCall(currentFlow, node);
    }
  }
}

void Binder::bindLabeledStatement(Node* node) {
  ast::LabeledStatement* stmt = node->asLabeledStatement();
  FlowLabel* postStatementLabel = createBranchLabel();
  ActiveLabel* label = arena().make<ActiveLabel>();
  label->next = activeLabelList;
  label->name = stmt->label->text();
  label->breakTarget = postStatementLabel;
  activeLabelList = label;
  bind(stmt->label);
  bind(stmt->statement);
  if (!activeLabelList->referenced) {
    // Mark the label as unused; the checker will decide whether to report it
    stmt->label->flags |= NodeFlags::Unreachable;
  }
  activeLabelList = activeLabelList->next;
  addAntecedent(postStatementLabel, currentFlow);
  currentFlow = finishFlowLabel(postStatementLabel);
}

void Binder::bindPrefixUnaryExpressionFlow(Node* node) {
  ast::PrefixUnaryExpression* expr = node->asPrefixUnaryExpression();
  if (expr->operator_ == Kind::ExclamationToken) {
    FlowLabel* saveTrueTarget = currentTrueTarget;
    currentTrueTarget = currentFalseTarget;
    currentFalseTarget = saveTrueTarget;
    bindEachChild(node);
    currentFalseTarget = currentTrueTarget;
    currentTrueTarget = saveTrueTarget;
  } else {
    bindEachChild(node);
    if (expr->operator_ == Kind::PlusPlusToken || expr->operator_ == Kind::MinusMinusToken) {
      bindAssignmentTargetFlow(expr->operand);
    }
  }
}

void Binder::bindPostfixUnaryExpressionFlow(Node* node) {
  ast::PostfixUnaryExpression* expr = node->asPostfixUnaryExpression();
  bindEachChild(node);
  if (expr->operator_ == Kind::PlusPlusToken || expr->operator_ == Kind::MinusMinusToken) {
    bindAssignmentTargetFlow(expr->operand);
  }
}

void Binder::bindDestructuringAssignmentFlow(Node* node) {
  ast::BinaryExpression* expr = node->asBinaryExpression();
  if (inAssignmentPattern) {
    inAssignmentPattern = false;
    bind(expr->operatorToken);
    bind(expr->right);
    inAssignmentPattern = true;
    bind(expr->left);
    bind(expr->type);
  } else {
    inAssignmentPattern = true;
    bind(expr->left);
    bind(expr->type);
    inAssignmentPattern = false;
    bind(expr->operatorToken);
    bind(expr->right);
  }
  bindAssignmentTargetFlow(expr->left);
}

void Binder::bindBinaryExpressionFlow(Node* node) {
  ast::BinaryExpression* expr = node->asBinaryExpression();
  Kind operator_ = expr->operatorToken->kind;
  if (ast::isLogicalOrCoalescingBinaryOperator(operator_) || ast::isLogicalOrCoalescingAssignmentOperator(operator_)) {
    if (isTopLevelLogicalExpression(node)) {
      FlowLabel* postExpressionLabel = createBranchLabel();
      FlowNode* saveCurrentFlow = currentFlow;
      bool saveHasFlowEffects = hasFlowEffects;
      hasFlowEffects = false;
      bindLogicalLikeExpression(node, postExpressionLabel, postExpressionLabel);
      if (hasFlowEffects) {
        currentFlow = finishFlowLabel(postExpressionLabel);
      } else {
        currentFlow = saveCurrentFlow;
      }
      hasFlowEffects = hasFlowEffects || saveHasFlowEffects;
    } else {
      bindLogicalLikeExpression(node, currentTrueTarget, currentFalseTarget);
    }
  } else {
    bind(expr->left);
    bind(expr->type);
    if (operator_ == Kind::CommaToken) {
      maybeBindExpressionFlowIfCall(expr->left);
    }
    bind(expr->operatorToken);
    bind(expr->right);
    if (operator_ == Kind::CommaToken) {
      maybeBindExpressionFlowIfCall(expr->right);
    }
    if (ast::isAssignmentOperator(operator_) && !ast::isAssignmentTarget(node)) {
      bindAssignmentTargetFlow(expr->left);
      if (operator_ == Kind::EqualsToken && expr->left->kind == Kind::ElementAccessExpression) {
        ast::ElementAccessExpression* elementAccess = expr->left->asElementAccessExpression();
        if (isNarrowableOperand(elementAccess->expression)) {
          currentFlow = createFlowMutation(ast::FlowFlags::ArrayMutation, currentFlow, node);
        }
      }
    }
  }
}

void Binder::bindLogicalLikeExpression(Node* node, FlowLabel* trueTarget, FlowLabel* falseTarget) {
  ast::BinaryExpression* expr = node->asBinaryExpression();
  FlowLabel* preRightLabel = createBranchLabel();
  if (expr->operatorToken->kind == Kind::AmpersandAmpersandToken ||
      expr->operatorToken->kind == Kind::AmpersandAmpersandEqualsToken) {
    bindCondition(expr->left, preRightLabel, falseTarget);
  } else {
    bindCondition(expr->left, trueTarget, preRightLabel);
  }
  currentFlow = finishFlowLabel(preRightLabel);
  bind(expr->operatorToken);
  if (ast::isLogicalOrCoalescingAssignmentOperator(expr->operatorToken->kind)) {
    doWithConditionalBranches([this](Node* n) { return bind(n); }, expr->right, trueTarget, falseTarget);
    bindAssignmentTargetFlow(expr->left);
    addAntecedent(trueTarget, createFlowCondition(ast::FlowFlags::TrueCondition, currentFlow, node));
    addAntecedent(falseTarget, createFlowCondition(ast::FlowFlags::FalseCondition, currentFlow, node));
  } else {
    bindCondition(expr->right, trueTarget, falseTarget);
  }
}

void Binder::bindDeleteExpressionFlow(Node* node) {
  ast::DeleteExpression* expr = node->asDeleteExpression();
  bindEachChild(node);
  if (expr->expression->kind == Kind::PropertyAccessExpression) {
    bindAssignmentTargetFlow(expr->expression);
  }
}

void Binder::bindConditionalExpressionFlow(Node* node) {
  ast::ConditionalExpression* expr = node->asConditionalExpression();
  FlowLabel* trueLabel = createBranchLabel();
  FlowLabel* falseLabel = createBranchLabel();
  FlowLabel* postExpressionLabel = createBranchLabel();
  FlowNode* saveCurrentFlow = currentFlow;
  bool saveHasFlowEffects = hasFlowEffects;
  hasFlowEffects = false;
  bindCondition(expr->condition, trueLabel, falseLabel);
  currentFlow = finishFlowLabel(trueLabel);
  bind(expr->questionToken);
  bind(expr->whenTrue);
  addAntecedent(postExpressionLabel, currentFlow);
  currentFlow = finishFlowLabel(falseLabel);
  bind(expr->colonToken);
  bind(expr->whenFalse);
  addAntecedent(postExpressionLabel, currentFlow);
  if (hasFlowEffects) {
    currentFlow = finishFlowLabel(postExpressionLabel);
  } else {
    currentFlow = saveCurrentFlow;
  }
  hasFlowEffects = hasFlowEffects || saveHasFlowEffects;
}

void Binder::bindVariableDeclarationFlow(Node* node) {
  bindEachChild(node);
  if (node->initializer() != nullptr || ast::isForInOrOfStatement(node->parent->parent)) {
    bindInitializedVariableFlow(node);
  }
}

void Binder::bindInitializedVariableFlow(Node* node) {
  Node* name = nullptr;
  switch (node->kind) {
    case Kind::VariableDeclaration:
      name = node->asVariableDeclaration()->name();
      break;
    case Kind::BindingElement:
      name = node->asBindingElement()->name();
      break;
    default:
      break;
  }
  if (name != nullptr && ast::isBindingPattern(name)) {
    for (Node* child : name->elements()) {
      bindInitializedVariableFlow(child);
    }
  } else {
    currentFlow = createFlowMutation(ast::FlowFlags::Assignment, currentFlow, node);
  }
}

void Binder::bindAccessExpressionFlow(Node* node) {
  if (ast::isOptionalChain(node)) {
    bindOptionalChainFlow(node);
  } else {
    bindEachChild(node);
  }
}

void Binder::bindOptionalChainFlow(Node* node) {
  if (isTopLevelLogicalExpression(node)) {
    FlowLabel* postExpressionLabel = createBranchLabel();
    FlowNode* saveCurrentFlow = currentFlow;
    bool saveHasFlowEffects = hasFlowEffects;
    bindOptionalChain(node, postExpressionLabel, postExpressionLabel);
    if (hasFlowEffects) {
      currentFlow = finishFlowLabel(postExpressionLabel);
    } else {
      currentFlow = saveCurrentFlow;
    }
    hasFlowEffects = hasFlowEffects || saveHasFlowEffects;
  } else {
    bindOptionalChain(node, currentTrueTarget, currentFalseTarget);
  }
}

void Binder::bindOptionalChain(Node* node, FlowLabel* trueTarget, FlowLabel* falseTarget) {
  // For an optional chain, we emulate the behavior of a logical expression:
  //
  // a?.b         -> a && a.b
  // a?.b.c       -> a && a.b.c
  // a?.b?.c      -> a && a.b && a.b.c
  // a?.[x = 1]   -> a && a[x = 1]
  //
  // To do this we descend through the chain until we reach the root of a chain (the expression with a `?.`) and
  // build it's CFA graph as if it were the first condition (`a && ...`). Then we bind the rest of the node as part
  // of the "true" branch, and continue to do so as we ascend back up to the outermost chain node. We then treat the
  // entire node as the right side of the expression.
  FlowLabel* preChainLabel = nullptr;
  if (ast::isOptionalChainRoot(node)) {
    preChainLabel = createBranchLabel();
  }
  bindOptionalExpression(node->expression(), preChainLabel != nullptr ? preChainLabel : trueTarget, falseTarget);
  if (preChainLabel != nullptr) {
    currentFlow = finishFlowLabel(preChainLabel);
  }
  doWithConditionalBranches([this](Node* n) { return bindOptionalChainRest(n); }, node, trueTarget, falseTarget);
  if (ast::isOutermostOptionalChain(node)) {
    addAntecedent(trueTarget, createFlowCondition(ast::FlowFlags::TrueCondition, currentFlow, node));
    addAntecedent(falseTarget, createFlowCondition(ast::FlowFlags::FalseCondition, currentFlow, node));
  }
}

void Binder::bindOptionalExpression(Node* node, FlowLabel* trueTarget, FlowLabel* falseTarget) {
  doWithConditionalBranches([this](Node* n) { return bind(n); }, node, trueTarget, falseTarget);
  if (!ast::isOptionalChain(node) || ast::isOutermostOptionalChain(node)) {
    addAntecedent(trueTarget, createFlowCondition(ast::FlowFlags::TrueCondition, currentFlow, node));
    addAntecedent(falseTarget, createFlowCondition(ast::FlowFlags::FalseCondition, currentFlow, node));
  }
}

bool Binder::bindOptionalChainRest(Node* node) {
  switch (node->kind) {
    case Kind::PropertyAccessExpression:
      bind(node->questionDotToken());
      bind(node->name());
      break;
    case Kind::ElementAccessExpression:
      bind(node->questionDotToken());
      bind(node->asElementAccessExpression()->argumentExpression);
      break;
    case Kind::CallExpression:
      bind(node->questionDotToken());
      bindNodeList(node->typeArgumentList());
      bindEach(node->arguments());
      break;
    default:
      break;
  }
  return false;
}

void Binder::bindCallExpressionFlow(Node* node) {
  ast::CallExpression* call = node->asCallExpression();
  if (ast::isOptionalChain(node)) {
    bindOptionalChainFlow(node);
  } else {
    // If the target of the call expression is a function expression or arrow function we have an immediately invoked
    // function expression (IIFE). Initialize the flowNode property to the current control flow (which includes
    // evaluation of the IIFE arguments).
    Node* expr = ast::skipParentheses(call->expression);
    if (expr->kind == Kind::FunctionExpression || expr->kind == Kind::ArrowFunction) {
      bindNodeList(call->typeArguments);
      bindEach(call->arguments->nodes);
      bind(call->expression);
    } else {
      bindEachChild(node);
      if (call->expression->kind == Kind::SuperKeyword) {
        currentFlow = createFlowCall(currentFlow, node);
      }
    }
  }
  if (ast::isPropertyAccessExpression(call->expression)) {
    ast::PropertyAccessExpression* access = call->expression->asPropertyAccessExpression();
    if (ast::isIdentifier(access->name()) && isNarrowableOperand(access->expression) &&
        ast::isPushOrUnshiftIdentifier(access->name())) {
      currentFlow = createFlowMutation(ast::FlowFlags::ArrayMutation, currentFlow, node);
    }
  }
}

void Binder::bindNonNullExpressionFlow(Node* node) {
  if (ast::isOptionalChain(node)) {
    bindOptionalChainFlow(node);
  } else {
    bindEachChild(node);
  }
}

void Binder::bindBindingElementFlow(Node* node) {
  // When evaluating a binding pattern, the initializer is evaluated before the binding pattern, per:
  // - https://tc39.es/ecma262/#sec-destructuring-binding-patterns-runtime-semantics-iteratorbindinginitialization
  //   - `BindingElement: BindingPattern Initializer?`
  // - https://tc39.es/ecma262/#sec-runtime-semantics-keyedbindinginitialization
  //   - `BindingElement: BindingPattern Initializer?`
  ast::BindingElement* elem = node->asBindingElement();
  bind(elem->dotDotDotToken);
  bind(elem->propertyName);
  bindInitializer(elem->initializer);
  bind(elem->name());
}

void Binder::bindParameterFlow(Node* node) {
  ast::ParameterDeclaration* param = node->asParameterDeclaration();
  bindModifiers(param->modifiers());
  bind(param->dotDotDotToken);
  bind(param->questionToken);
  bind(param->type);
  bindInitializer(param->initializer);
  bind(param->name());
}

// a BindingElement/Parameter does not have side effects if initializers are not evaluated and used. (see GH#49759)
void Binder::bindInitializer(Node* node) {
  if (node == nullptr) {
    return;
  }
  FlowNode* entryFlow = currentFlow;
  bind(node);
  if (entryFlow == unreachableFlow || entryFlow == currentFlow) {
    return;
  }
  FlowLabel* exitFlow = createBranchLabel();
  addAntecedent(exitFlow, entryFlow);
  addAntecedent(exitFlow, currentFlow);
  currentFlow = finishFlowLabel(exitFlow);
}

void setFlowNode(Node* node, FlowNode* flowNode) {
  if (ast::FlowNodeBase* data = node->flowNodeData(); data != nullptr) {
    data->flowNode = flowNode;
  }
}

void setReturnFlowNode(Node* node, FlowNode* returnFlowNode) {
  switch (node->kind) {
    case Kind::Constructor:
      node->asConstructorDeclaration()->returnFlowNode = returnFlowNode;
      break;
    case Kind::FunctionDeclaration:
      node->asFunctionDeclaration()->returnFlowNode = returnFlowNode;
      break;
    case Kind::FunctionExpression:
      node->asFunctionExpression()->returnFlowNode = returnFlowNode;
      break;
    case Kind::ClassStaticBlockDeclaration:
      node->asClassStaticBlockDeclaration()->returnFlowNode = returnFlowNode;
      break;
    default:
      break;
  }
}

bool isGeneratorFunctionExpression(Node* node) {
  return ast::isFunctionExpression(node) && node->asFunctionExpression()->asteriskToken != nullptr;
}

void Binder::addToContainerChain(Node* next) {
  if (lastContainer != nullptr) {
    lastContainer->localsContainerData()->nextContainer = next;
  }
  lastContainer = next;
}

void Binder::addDeclarationToSymbol(Symbol* symbol, Node* node, SymbolFlags symbolFlags) {
  symbol->setFlags(symbol->flags() | symbolFlags);
  node->declarationData()->symbol = symbol;
  std::span<Node* const> declarations = symbol->declarations();
  if (declarations.empty()) {
    Node* single[] = {node};
    symbol->setDeclarations(arena(), single);
  } else if (std::find(declarations.begin(), declarations.end(), node) == declarations.end()) {
    // Go's core.AppendIfUnique
    symbol->appendDeclaration(arena(), node);
  }
  // On merge of const enum module with class or function, reset const enum only flag (namespaces will already
  // recalculate)
  if (core::hasFlag(symbol->flags(), SymbolFlags::ConstEnumOnlyModule) &&
      core::hasFlag(symbol->flags(), SymbolFlags::Function | SymbolFlags::Class | SymbolFlags::RegularEnum)) {
    symbol->setFlags(symbol->flags() & ~SymbolFlags::ConstEnumOnlyModule);
    notConstEnumOnlyModules.insert(symbol);
  }
  if (core::hasFlag(symbolFlags, SymbolFlags::Value)) {
    setValueDeclaration(symbol, node);
  }
}

void setValueDeclaration(Symbol* symbol, Node* node) {
  Node* valueDeclaration = symbol->valueDeclaration();
  if (valueDeclaration == nullptr ||
      (isAssignmentDeclaration(valueDeclaration) && !isAssignmentDeclaration(node)) ||
      (valueDeclaration->kind != node->kind && isEffectiveModuleDeclaration(valueDeclaration))) {
    // Non-assignment declarations take precedence over assignment declarations and non-namespace declarations take
    // precedence over namespace declarations.
    symbol->setValueDeclaration(node);
  }
}

ContainerFlags getContainerFlags(Node* node) {
  using enum ContainerFlags;
  switch (node->kind) {
    case Kind::ClassExpression:
    case Kind::ClassDeclaration:
    case Kind::EnumDeclaration:
    case Kind::ObjectLiteralExpression:
    case Kind::TypeLiteral:
    case Kind::JsxAttributes:
      return IsContainer;
    case Kind::InterfaceDeclaration:
      return IsContainer | IsInterface;
    case Kind::ModuleDeclaration:
    case Kind::TypeAliasDeclaration:
    case Kind::JSTypeAliasDeclaration:
    case Kind::MappedType:
    case Kind::IndexSignature:
      return IsContainer | HasLocals;
    case Kind::SourceFile:
      return IsContainer | IsControlFlowContainer | HasLocals;
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::MethodDeclaration:
      if (ast::isObjectLiteralOrClassExpressionMethodOrAccessor(node)) {
        return IsContainer | IsControlFlowContainer | HasLocals | IsFunctionLike |
               IsObjectLiteralOrClassExpressionMethodOrAccessor | IsThisContainer;
      }
      [[fallthrough]];
    case Kind::Constructor:
    case Kind::FunctionDeclaration:
    case Kind::ClassStaticBlockDeclaration:
      return IsContainer | IsControlFlowContainer | HasLocals | IsFunctionLike | IsThisContainer;
    case Kind::MethodSignature:
    case Kind::CallSignature:
    case Kind::FunctionType:
    case Kind::ConstructSignature:
    case Kind::ConstructorType:
      return IsContainer | IsControlFlowContainer | HasLocals | IsFunctionLike | PropagatesThisKeyword;
    case Kind::FunctionExpression:
      return IsContainer | IsControlFlowContainer | HasLocals | IsFunctionLike | IsFunctionExpression |
             IsThisContainer;
    case Kind::ArrowFunction:
      return IsContainer | IsControlFlowContainer | HasLocals | IsFunctionLike | IsFunctionExpression |
             PropagatesThisKeyword;
    case Kind::ModuleBlock:
      return IsControlFlowContainer;
    case Kind::PropertyDeclaration:
      if (node->initializer() != nullptr) {
        return IsControlFlowContainer | IsThisContainer;
      }
      return None;
    case Kind::CatchClause:
    case Kind::ForStatement:
    case Kind::ForInStatement:
    case Kind::ForOfStatement:
    case Kind::CaseBlock:
      return IsBlockScopedContainer | HasLocals;
    case Kind::Block:
      if (ast::isFunctionLike(node->parent) || ast::isClassStaticBlockDeclaration(node->parent)) {
        return None;
      }
      return IsBlockScopedContainer | HasLocals;
    default:
      return None;
  }
}

bool isNarrowingExpression(Node* expr) {
  switch (expr->kind) {
    case Kind::Identifier:
    case Kind::ThisKeyword:
      return true;
    case Kind::PropertyAccessExpression:
    case Kind::ElementAccessExpression:
      return containsNarrowableReference(expr);
    case Kind::CallExpression:
      return hasNarrowableArgument(expr);
    case Kind::ParenthesizedExpression:
    case Kind::NonNullExpression:
    case Kind::TypeOfExpression:
      return isNarrowingExpression(expr->expression());
    case Kind::BinaryExpression:
      return isNarrowingBinaryExpression(expr->asBinaryExpression());
    case Kind::PrefixUnaryExpression:
      return expr->asPrefixUnaryExpression()->operator_ == Kind::ExclamationToken &&
             isNarrowingExpression(expr->asPrefixUnaryExpression()->operand);
    default:
      return false;
  }
}

bool containsNarrowableReference(Node* expr) {
  if (isNarrowableReference(expr)) {
    return true;
  }
  if (core::hasFlag(expr->flags, NodeFlags::OptionalChain)) {
    switch (expr->kind) {
      case Kind::PropertyAccessExpression:
      case Kind::ElementAccessExpression:
      case Kind::CallExpression:
      case Kind::NonNullExpression:
        return containsNarrowableReference(expr->expression());
      default:
        break;
    }
  }
  return false;
}

bool isNarrowableReference(Node* node) {
  switch (node->kind) {
    case Kind::Identifier:
    case Kind::ThisKeyword:
    case Kind::SuperKeyword:
    case Kind::MetaProperty:
      return true;
    case Kind::PropertyAccessExpression:
    case Kind::ParenthesizedExpression:
    case Kind::NonNullExpression:
      return isNarrowableReference(node->expression());
    case Kind::ElementAccessExpression: {
      ast::ElementAccessExpression* expr = node->asElementAccessExpression();
      return ast::isStringOrNumericLiteralLike(expr->argumentExpression) ||
             (ast::isEntityNameExpression(expr->argumentExpression) && isNarrowableReference(expr->expression));
    }
    case Kind::BinaryExpression: {
      ast::BinaryExpression* expr = node->asBinaryExpression();
      return (expr->operatorToken->kind == Kind::CommaToken && isNarrowableReference(expr->right)) ||
             (ast::isAssignmentOperator(expr->operatorToken->kind) && ast::isLeftHandSideExpression(expr->left));
    }
    default:
      return false;
  }
}

bool hasNarrowableArgument(Node* expr) {
  ast::CallExpression* call = expr->asCallExpression();
  for (Node* argument : call->arguments->nodes) {
    if (containsNarrowableReference(argument)) {
      return true;
    }
  }
  if (ast::isPropertyAccessExpression(call->expression)) {
    if (containsNarrowableReference(call->expression->expression())) {
      return true;
    }
  }
  return false;
}

bool isNarrowingBinaryExpression(ast::BinaryExpression* expr) {
  switch (expr->operatorToken->kind) {
    case Kind::EqualsToken:
    case Kind::BarBarEqualsToken:
    case Kind::AmpersandAmpersandEqualsToken:
    case Kind::QuestionQuestionEqualsToken:
      return containsNarrowableReference(expr->left);
    case Kind::EqualsEqualsToken:
    case Kind::ExclamationEqualsToken:
    case Kind::EqualsEqualsEqualsToken:
    case Kind::ExclamationEqualsEqualsToken: {
      Node* left = ast::skipParentheses(expr->left);
      Node* right = ast::skipParentheses(expr->right);
      return isNarrowableOperand(left) || isNarrowableOperand(right) || isNarrowingTypeOfOperands(right, left) ||
             isNarrowingTypeOfOperands(left, right) ||
             (ast::isBooleanLiteral(right) && isNarrowingExpression(left)) ||
             (ast::isBooleanLiteral(left) && isNarrowingExpression(right));
    }
    case Kind::InstanceOfKeyword:
      return isNarrowableOperand(expr->left);
    case Kind::InKeyword:
      return isNarrowingExpression(expr->right);
    case Kind::CommaToken:
      return isNarrowingExpression(expr->right);
    default:
      return false;
  }
}

bool isNarrowableOperand(Node* expr) {
  switch (expr->kind) {
    case Kind::ParenthesizedExpression:
      return isNarrowableOperand(expr->expression());
    case Kind::BinaryExpression: {
      ast::BinaryExpression* binary = expr->asBinaryExpression();
      switch (binary->operatorToken->kind) {
        case Kind::EqualsToken:
          return isNarrowableOperand(binary->left);
        case Kind::CommaToken:
          return isNarrowableOperand(binary->right);
        default:
          break;
      }
      break;
    }
    default:
      break;
  }
  return containsNarrowableReference(expr);
}

bool isNarrowingTypeOfOperands(Node* expr1, Node* expr2) {
  return ast::isTypeOfExpression(expr1) && isNarrowableOperand(expr1->expression()) &&
         ast::isStringLiteralLike(expr2);
}

void Binder::errorOnFirstTokenArgs(Node* node, const diag::Message& message, std::vector<std::string> args) {
  core::TextRange span = scanner::getRangeOfTokenAtPosition(file, node->pos());
  addDiagnostic(ast::newDiagnostic(file, span, message, std::move(args)));
}

// Inside the binder, we may create a diagnostic for an as-yet unbound node (with potentially no parent pointers,
// implying no accessible source file). If so, the node _must_ be in the current file (as that's the only way
// anything could have traversed to it to yield it as the error node). This version of `createDiagnosticForNode`
// uses the binder's context to account for this, and always yields correct diagnostics even in these situations.
ast::DiagnosticPtr Binder::createDiagnosticForNode(Node* node, const diag::Message& message,
                                                   std::vector<std::string> args) {
  return ast::newDiagnostic(file, scanner::getErrorRangeForNode(file, node), message, std::move(args));
}

void Binder::addDiagnostic(ast::DiagnosticPtr diagnostic) { file->bindDiagnostics.push_back(std::move(diagnostic)); }

bool isSignedNumericLiteral(Node* node) {
  if (node->kind == Kind::PrefixUnaryExpression) {
    ast::PrefixUnaryExpression* expr = node->asPrefixUnaryExpression();
    return (expr->operator_ == Kind::PlusToken || expr->operator_ == Kind::MinusToken) &&
           ast::isNumericLiteral(expr->operand);
  }
  return false;
}

SymbolFlags getOptionalSymbolFlagForNode(Node* node) {
  Node* postfixToken = node->postfixToken();
  return postfixToken != nullptr && postfixToken->kind == Kind::QuestionToken ? SymbolFlags::Optional
                                                                               : SymbolFlags::None;
}

bool isFunctionSymbol(Symbol* symbol) {
  Node* d = symbol->valueDeclaration();
  if (d != nullptr) {
    if (ast::isFunctionDeclaration(d)) {
      return true;
    }
    if (ast::isVariableDeclaration(d)) {
      ast::VariableDeclaration* varDecl = d->asVariableDeclaration();
      if (varDecl->initializer != nullptr) {
        return ast::isFunctionLike(varDecl->initializer);
      }
    }
  }
  return false;
}

bool isStatementCondition(Node* node) {
  switch (node->parent->kind) {
    case Kind::IfStatement:
    case Kind::WhileStatement:
    case Kind::DoStatement:
      return node->parent->expression() == node;
    case Kind::ForStatement:
      return node->parent->asForStatement()->condition == node;
    case Kind::ConditionalExpression:
      return node->parent->asConditionalExpression()->condition == node;
    default:
      return false;
  }
}

bool isTopLevelLogicalExpression(Node* node) {
  while (ast::isParenthesizedExpression(node->parent) ||
         (ast::isPrefixUnaryExpression(node->parent) &&
          node->parent->asPrefixUnaryExpression()->operator_ == Kind::ExclamationToken)) {
    node = node->parent;
  }
  return !isStatementCondition(node) && !ast::isLogicalExpression(node->parent) &&
         !(ast::isOptionalChain(node->parent) && node->parent->expression() == node);
}

bool isAssignmentDeclaration(Node* decl) {
  return ast::isBinaryExpression(decl) || ast::isAccessExpression(decl) || ast::isIdentifier(decl) ||
         ast::isCallExpression(decl);
}

bool isEffectiveModuleDeclaration(Node* node) { return ast::isModuleDeclaration(node) || ast::isIdentifier(node); }

}  // namespace tspp::binder

// Port of tsc/internal/binder/binder.go, part 3: strict mode checks, containers and statement flow.

#include <algorithm>
#include <string>

#include "binder/binder.hpp"
#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"

namespace tspp::binder {

namespace diag = diagnostics;

// Should be called only on prologue directives (ast::isPrologueDirective(node) should be true)
bool isUseStrictPrologueDirective(ast::SourceFile* sourceFile, Node* node) {
  std::string nodeText = scanner::getSourceTextOfNodeFromSourceFile(sourceFile, node->expression(),
                                                                    false /*includeTrivia*/);
  // Note: the node text must be exactly "use strict" or 'use strict'. It is not ok for the string to contain
  // unicode escapes (as per ES5).
  return nodeText == "\"use strict\"" || nodeText == "'use strict'";
}

Node* findUseStrictPrologue(ast::SourceFile* sourceFile, std::span<Node* const> statements) {
  for (Node* statement : statements) {
    if (ast::isPrologueDirective(statement)) {
      if (isUseStrictPrologueDirective(sourceFile, statement)) {
        return statement;
      }
    } else {
      return nullptr;
    }
  }
  return nullptr;
}

void Binder::checkStrictModeFunctionName(Node* node) {
  if (!core::hasFlag(node->flags, NodeFlags::Ambient)) {
    // It is a SyntaxError if the identifier eval or arguments appears within a FormalParameterList of a strict mode
    // FunctionDeclaration or FunctionExpression (13.1))
    checkStrictModeEvalOrArguments(node, node->name());
  }
}

const diag::Message& Binder::getStrictModeBlockScopeFunctionDeclarationMessage(Node* node) {
  // Provide specialized messages to help the user understand why we think they're in strict mode.
  if (ast::getContainingClass(node) != nullptr) {
    return diag::
        Function_declarations_are_not_allowed_inside_blocks_in_strict_mode_when_targeting_ES5_Class_definitions_are_automatically_in_strict_mode;
  }
  if (file->externalModuleIndicator != nullptr) {
    return diag::
        Function_declarations_are_not_allowed_inside_blocks_in_strict_mode_when_targeting_ES5_Modules_are_automatically_in_strict_mode;
  }
  return diag::Function_declarations_are_not_allowed_inside_blocks_in_strict_mode_when_targeting_ES5;
}

void Binder::checkStrictModeBinaryExpression(Node* node) {
  ast::BinaryExpression* expr = node->asBinaryExpression();
  if (ast::isLeftHandSideExpression(expr->left) && ast::isAssignmentOperator(expr->operatorToken->kind)) {
    // ECMA 262 (Annex C) The identifier eval or arguments may not appear as the LeftHandSideExpression of an
    // Assignment operator(11.13) or of a PostfixExpression(11.3)
    checkStrictModeEvalOrArguments(node, expr->left);
  }
}

void Binder::checkStrictModeCatchClause(Node* node) {
  // It is a SyntaxError if a TryStatement with a Catch occurs within strict code and the Identifier of the Catch
  // production is eval or arguments
  ast::CatchClause* clause = node->asCatchClause();
  if (clause->variableDeclaration != nullptr) {
    checkStrictModeEvalOrArguments(node, clause->variableDeclaration->asVariableDeclaration()->name());
  }
}

void Binder::checkStrictModeDeleteExpression(Node* node) {
  // Grammar checking
  ast::DeleteExpression* expr = node->asDeleteExpression();
  if (expr->expression->kind == Kind::Identifier) {
    // When a delete operator occurs within strict mode code, a SyntaxError is thrown if its UnaryExpression is a
    // direct reference to a variable, function argument, or function name
    errorOnNode(expr->expression, diag::X_delete_cannot_be_called_on_an_identifier_in_strict_mode);
  }
}

void Binder::checkStrictModePostfixUnaryExpression(Node* node) {
  // Grammar checking
  // The identifier eval or arguments may not appear as the LeftHandSideExpression of an Assignment operator(11.13)
  // or of a PostfixExpression(11.3) or as the UnaryExpression operated upon by a Prefix Increment(11.4.4) or a
  // Prefix Decrement(11.4.5) operator.
  checkStrictModeEvalOrArguments(node, node->asPostfixUnaryExpression()->operand);
}

void Binder::checkStrictModePrefixUnaryExpression(Node* node) {
  // Grammar checking
  ast::PrefixUnaryExpression* expr = node->asPrefixUnaryExpression();
  if (expr->operator_ == Kind::PlusPlusToken || expr->operator_ == Kind::MinusMinusToken) {
    checkStrictModeEvalOrArguments(node, expr->operand);
  }
}

void Binder::checkStrictModeWithStatement(Node* node) {
  // Grammar checking for withStatement
  errorOnFirstToken(node, diag::X_with_statements_are_not_allowed_in_strict_mode);
}

void Binder::checkStrictModeLabeledStatement(Node* node) {
  // Grammar checking for labeledStatement
  ast::LabeledStatement* data = node->asLabeledStatement();
  if (ast::isDeclarationStatement(data->statement) || ast::isVariableStatement(data->statement)) {
    errorOnFirstToken(data->label, diag::A_label_is_not_allowed_here);
  }
}

bool isEvalOrArgumentsIdentifier(Node* node) {
  if (ast::isIdentifier(node)) {
    std::string_view text = node->text();
    return text == "eval" || text == "arguments";
  }
  return false;
}

void Binder::checkStrictModeEvalOrArguments(Node* contextNode, Node* name) {
  if (name != nullptr && isEvalOrArgumentsIdentifier(name)) {
    // We check first if the name is inside class declaration or class expression; if so give explicit message
    // otherwise report generic error message.
    errorOnNode(name, getStrictModeEvalOrArgumentsMessage(contextNode), name->text());
  }
}

const diag::Message& Binder::getStrictModeEvalOrArgumentsMessage(Node* node) {
  // Provide specialized messages to help the user understand why we think they're in strict mode
  if (ast::isClassLike(node) || ast::getContainingClass(node) != nullptr) {
    return diag::
        Code_contained_in_a_class_is_evaluated_in_JavaScript_s_strict_mode_which_does_not_allow_this_use_of_0_For_more_information_see_https_Colon_Slash_Slashdeveloper_mozilla_org_Slashen_US_Slashdocs_SlashWeb_SlashJavaScript_SlashReference_SlashStrict_mode;
  }
  if (file->externalModuleIndicator != nullptr) {
    return diag::Invalid_use_of_0_Modules_are_automatically_in_strict_mode;
  }
  return diag::Invalid_use_of_0_in_strict_mode;
}

// All container nodes are kept on a linked list in declaration order. This list is used by the
// getLocalNameOfContainer function in the type checker to validate that the local name used for a container is
// unique.
void Binder::bindContainer(Node* node, ContainerFlags containerFlags) {
  // Before we recurse into a node's children, we first save the existing parent, container and block-container.
  // Then after we pop out of processing the children, we restore these saved values.
  Node* saveContainer = container;
  Node* saveThisContainer = thisContainer;
  Node* savedBlockScopeContainer = blockScopeContainer;
  // Depending on what kind of node this is, we may have to adjust the current container and block-container. If the
  // current node is a container, then it is automatically considered the current block-container as well. Also, for
  // containers that we know may contain locals, we eagerly initialize the .locals field. We do this because it's
  // highly likely that the .locals will be needed to place some child in (for example, a parameter, or variable
  // declaration).
  //
  // However, we do not proactively create the .locals for block-containers because it's totally normal and common
  // for block-containers to never actually have a block-scoped variable in them. We don't want to end up
  // allocating an object for every 'block' we run into when most of them won't be necessary.
  //
  // Finally, if this is a block-container, then we clear out any existing .locals object it may contain within it.
  // This happens in incremental scenarios. Because we can be reusing a node from a previous compilation, that node
  // may have had 'locals' created for it. We must clear this so we don't accidentally move any stale data forward
  // from a previous compilation.
  if (core::hasFlag(containerFlags, ContainerFlags::IsContainer)) {
    container = node;
    blockScopeContainer = node;
    if (core::hasFlag(containerFlags, ContainerFlags::HasLocals)) {
      addToContainerChain(node);
    }
  } else if (core::hasFlag(containerFlags, ContainerFlags::IsBlockScopedContainer)) {
    blockScopeContainer = node;
    addToContainerChain(node);
  }
  if (core::hasFlag(containerFlags, ContainerFlags::IsThisContainer)) {
    thisContainer = node;
  }
  if (core::hasFlag(containerFlags, ContainerFlags::IsControlFlowContainer)) {
    FlowNode* saveCurrentFlow = currentFlow;
    FlowLabel* saveBreakTarget = currentBreakTarget;
    FlowLabel* saveContinueTarget = currentContinueTarget;
    FlowLabel* saveReturnTarget = currentReturnTarget;
    FlowLabel* saveExceptionTarget = currentExceptionTarget;
    ActiveLabel* saveActiveLabelList = activeLabelList;
    bool saveHasExplicitReturn = hasExplicitReturn;
    bool saveSeenThisKeyword = seenThisKeyword;
    bool isImmediatelyInvoked = (core::hasFlag(containerFlags, ContainerFlags::IsFunctionExpression) &&
                                 !ast::hasSyntacticModifier(node, ast::ModifierFlags::Async) &&
                                 !isGeneratorFunctionExpression(node) &&
                                 ast::getImmediatelyInvokedFunctionExpression(node) != nullptr) ||
                                node->kind == Kind::ClassStaticBlockDeclaration;
    // A non-async, non-generator IIFE is considered part of the containing control flow. Return statements behave
    // similarly to break statements that exit to a label just past the statement body.
    if (!isImmediatelyInvoked) {
      FlowNode* flowStart = newFlowNode(ast::FlowFlags::Start);
      currentFlow = flowStart;
      if (core::hasFlag(containerFlags, ContainerFlags::IsFunctionExpression |
                                            ContainerFlags::IsObjectLiteralOrClassExpressionMethodOrAccessor)) {
        flowStart->node = node;
      }
    }
    // We create a return control flow graph for IIFEs and constructors. For constructors we use the return control
    // flow graph in strict property initialization checks.
    if (isImmediatelyInvoked || node->kind == Kind::Constructor) {
      currentReturnTarget = newFlowNode(ast::FlowFlags::BranchLabel);
    } else {
      currentReturnTarget = nullptr;
    }
    currentExceptionTarget = nullptr;
    currentBreakTarget = nullptr;
    currentContinueTarget = nullptr;
    activeLabelList = nullptr;
    hasExplicitReturn = false;
    seenThisKeyword = false;
    bindChildren(node);
    // Reset flags (for incremental scenarios)
    node->flags &= ~(NodeFlags::ReachabilityAndEmitFlags | NodeFlags::ContainsThis);
    if (!core::hasFlag(currentFlow->flags, ast::FlowFlags::Unreachable) &&
        core::hasFlag(containerFlags, ContainerFlags::IsFunctionLike)) {
      ast::BodyBase* bodyData = node->bodyData();
      if (bodyData != nullptr && ast::nodeIsPresent(bodyData->body)) {
        node->flags |= NodeFlags::HasImplicitReturn;
        if (hasExplicitReturn) {
          node->flags |= NodeFlags::HasExplicitReturn;
        }
        bodyData->endFlowNode = currentFlow;
      }
    }
    if (seenThisKeyword) {
      node->flags |= NodeFlags::ContainsThis;
    }
    if (node->kind == Kind::SourceFile) {
      node->flags |= emitFlags;
    }
    if (currentReturnTarget != nullptr) {
      addAntecedent(currentReturnTarget, currentFlow);
      currentFlow = finishFlowLabel(currentReturnTarget);
      if (node->kind == Kind::Constructor || node->kind == Kind::ClassStaticBlockDeclaration) {
        setReturnFlowNode(node, currentFlow);
      }
    }
    if (!isImmediatelyInvoked) {
      currentFlow = saveCurrentFlow;
    }
    currentBreakTarget = saveBreakTarget;
    currentContinueTarget = saveContinueTarget;
    currentReturnTarget = saveReturnTarget;
    currentExceptionTarget = saveExceptionTarget;
    activeLabelList = saveActiveLabelList;
    hasExplicitReturn = saveHasExplicitReturn;
    if (core::hasFlag(containerFlags, ContainerFlags::PropagatesThisKeyword)) {
      seenThisKeyword = saveSeenThisKeyword || seenThisKeyword;
    } else {
      seenThisKeyword = saveSeenThisKeyword;
    }
  } else if (core::hasFlag(containerFlags, ContainerFlags::IsInterface)) {
    bool saveSeenThisKeyword = seenThisKeyword;
    seenThisKeyword = false;
    bindChildren(node);
    // ContainsThis cannot overlap with HasExtendedUnicodeEscape on Identifier
    if (seenThisKeyword) {
      node->flags |= NodeFlags::ContainsThis;
    } else {
      node->flags &= ~NodeFlags::ContainsThis;
    }
    seenThisKeyword = saveSeenThisKeyword;
  } else {
    bindChildren(node);
  }
  if (ast::isSourceFile(node) && ast::isInJSFile(node)) {
    // Binding of top-level JSTypeAliasDeclaration nodes is deferred to ensure CommonJS module indicators, if any, are
    // processed first.
    for (Node* statement : node->statements()) {
      if (ast::isJSTypeAliasDeclaration(statement)) {
        bindBlockScopedDeclaration(statement, SymbolFlags::TypeAlias, SymbolFlags::TypeAliasExcludes);
      }
    }
    TSPP_ASSERT(seenCommonJSModuleIndicator == (file->commonJSModuleIndicator != nullptr),
                "binder missed a CommonJS module indicator");
    if (seenCommonJSModuleIndicator) {
      declareCommonJSVariable("module");
      declareCommonJSVariable("exports");
    }
  }
  if ((ast::isSourceFile(node) && isExternalOrCommonJSModule()) || ast::isAmbientModule(node)) {
    bindCommonJSTypeExports(node->declarationData()->symbol);
  }
  container = saveContainer;
  thisContainer = saveThisContainer;
  blockScopeContainer = savedBlockScopeContainer;
}

void Binder::declareCommonJSVariable(std::string_view name) {
  SymbolTable* locals = ast::getLocals(file, arena());
  if (locals->get(name) == nullptr) {
    Symbol* symbol = newSymbol(SymbolFlags::FunctionScopedVariable | SymbolFlags::ModuleExports, name);
    Node* declarations[] = {file};
    symbol->setDeclarations(arena(), declarations);
    symbol->setValueDeclaration(symbol->declarations()[0]);
    if (name == "module") {
      Symbol* exportsProperty = newSymbol(SymbolFlags::ModuleExports | SymbolFlags::Property, "exports");
      exportsProperty->setDeclarations(arena(), symbol->declarations());
      exportsProperty->setValueDeclaration(symbol->valueDeclaration());
      exportsProperty->setParent(symbol);
      symbol->setMembers(ast::newSymbolTable(arena()), arena());
      symbol->members()->set(arena(), "exports", exportsProperty);
    }
    locals->set(arena(), name, symbol);
  }
}

void Binder::bindChildren(Node* node) {
  bool saveInAssignmentPattern = inAssignmentPattern;
  // Most nodes aren't valid in an assignment pattern, so we clear the value here and set it before we descend into
  // nodes that could actually be part of an assignment pattern.
  inAssignmentPattern = false;

  if (currentFlow == unreachableFlow) {
    if (ast::FlowNodeBase* flowNodeData = node->flowNodeData(); flowNodeData != nullptr) {
      flowNodeData->flowNode = nullptr;
    }
    if (ast::isPotentiallyExecutableNode(node)) {
      node->flags |= NodeFlags::Unreachable;
    }
    bindEachChild(node);
    inAssignmentPattern = saveInAssignmentPattern;
    return;
  }

  if (ast::FirstStatement <= node->kind && node->kind <= ast::LastStatement) {
    if (ast::FlowNodeBase* flowNodeData = node->flowNodeData(); flowNodeData != nullptr) {
      flowNodeData->flowNode = currentFlow;
    }
  }

  switch (node->kind) {
    case Kind::WhileStatement:
      bindWhileStatement(node);
      break;
    case Kind::DoStatement:
      bindDoStatement(node);
      break;
    case Kind::ForStatement:
      bindForStatement(node);
      break;
    case Kind::ForInStatement:
    case Kind::ForOfStatement:
      bindForInOrForOfStatement(node);
      break;
    case Kind::IfStatement:
      bindIfStatement(node);
      break;
    case Kind::ReturnStatement:
      bindReturnStatement(node);
      break;
    case Kind::ThrowStatement:
      bindThrowStatement(node);
      break;
    case Kind::BreakStatement:
      bindBreakStatement(node);
      break;
    case Kind::ContinueStatement:
      bindContinueStatement(node);
      break;
    case Kind::TryStatement:
      bindTryStatement(node);
      break;
    case Kind::SwitchStatement:
      bindSwitchStatement(node);
      break;
    case Kind::CaseBlock:
      bindCaseBlock(node);
      break;
    case Kind::CaseClause:
    case Kind::DefaultClause:
      bindCaseOrDefaultClause(node);
      break;
    case Kind::ExpressionStatement:
      bindExpressionStatement(node);
      break;
    case Kind::LabeledStatement:
      bindLabeledStatement(node);
      break;
    case Kind::PrefixUnaryExpression:
      bindPrefixUnaryExpressionFlow(node);
      break;
    case Kind::PostfixUnaryExpression:
      bindPostfixUnaryExpressionFlow(node);
      break;
    case Kind::BinaryExpression:
      if (ast::isDestructuringAssignment(node)) {
        // Carry over whether we are in an assignment pattern to binary expressions that could actually be an
        // initializer
        inAssignmentPattern = saveInAssignmentPattern;
        bindDestructuringAssignmentFlow(node);
        return;
      }
      bindBinaryExpressionFlow(node);
      break;
    case Kind::DeleteExpression:
      bindDeleteExpressionFlow(node);
      break;
    case Kind::ConditionalExpression:
      bindConditionalExpressionFlow(node);
      break;
    case Kind::VariableDeclaration:
      bindVariableDeclarationFlow(node);
      break;
    case Kind::PropertyAccessExpression:
    case Kind::ElementAccessExpression:
      bindAccessExpressionFlow(node);
      break;
    case Kind::CallExpression:
      bindCallExpressionFlow(node);
      break;
    case Kind::NonNullExpression:
      bindNonNullExpressionFlow(node);
      break;
    case Kind::SourceFile: {
      ast::SourceFile* sourceFile = node->asSourceFile();
      bindEachStatementFunctionsFirst(sourceFile->statements);
      bind(sourceFile->endOfFileToken);
      break;
    }
    case Kind::Block:
    case Kind::ModuleBlock:
      bindEachStatementFunctionsFirst(node->statementList());
      break;
    case Kind::BindingElement:
      bindBindingElementFlow(node);
      break;
    case Kind::Parameter:
      bindParameterFlow(node);
      break;
    case Kind::ObjectLiteralExpression:
    case Kind::ArrayLiteralExpression:
    case Kind::PropertyAssignment:
    case Kind::SpreadElement:
      inAssignmentPattern = saveInAssignmentPattern;
      bindEachChild(node);
      break;
    default:
      bindEachChild(node);
      break;
  }
  inAssignmentPattern = saveInAssignmentPattern;
}

void Binder::bindEachChild(Node* node) {
  node->forEachChild([this](Node* child) { return bind(child); });
}

void Binder::bindEach(std::span<Node* const> nodes) {
  for (Node* node : nodes) {
    bind(node);
  }
}

void Binder::bindNodeList(NodeList* nodeList) {
  if (nodeList != nullptr) {
    bindEach(nodeList->nodes);
  }
}

void Binder::bindModifiers(ast::ModifierList* modifiers) {
  if (modifiers != nullptr) {
    bindEach(modifiers->nodes);
  }
}

void Binder::bindEachStatementFunctionsFirst(NodeList* statements) {
  for (Node* node : statements->nodes) {
    if (node->kind == Kind::FunctionDeclaration) {
      bind(node);
    }
  }
  for (Node* node : statements->nodes) {
    if (node->kind != Kind::FunctionDeclaration) {
      bind(node);
    }
  }
}

FlowLabel* Binder::setContinueTarget(Node* node, FlowLabel* target) {
  ActiveLabel* label = activeLabelList;
  while (label != nullptr && node->parent->kind == Kind::LabeledStatement) {
    label->continueTarget = target;
    label = label->next;
    node = node->parent;
  }
  return target;
}

void Binder::doWithConditionalBranches(core::FunctionRef<bool(Node*)> action, Node* value, FlowLabel* trueTarget,
                                       FlowLabel* falseTarget) {
  FlowLabel* savedTrueTarget = currentTrueTarget;
  FlowLabel* savedFalseTarget = currentFalseTarget;
  currentTrueTarget = trueTarget;
  currentFalseTarget = falseTarget;
  action(value);
  currentTrueTarget = savedTrueTarget;
  currentFalseTarget = savedFalseTarget;
}

void Binder::bindCondition(Node* node, FlowLabel* trueTarget, FlowLabel* falseTarget) {
  doWithConditionalBranches([this](Node* n) { return bind(n); }, node, trueTarget, falseTarget);
  if (node == nullptr || (!isLogicalAssignmentExpression(node) && !ast::isLogicalExpression(node) &&
                          !(ast::isOptionalChain(node) && ast::isOutermostOptionalChain(node)))) {
    addAntecedent(trueTarget, createFlowCondition(ast::FlowFlags::TrueCondition, currentFlow, node));
    addAntecedent(falseTarget, createFlowCondition(ast::FlowFlags::FalseCondition, currentFlow, node));
  }
}

void Binder::bindIterativeStatement(Node* node, FlowLabel* breakTarget, FlowLabel* continueTarget) {
  FlowLabel* saveBreakTarget = currentBreakTarget;
  FlowLabel* saveContinueTarget = currentContinueTarget;
  currentBreakTarget = breakTarget;
  currentContinueTarget = continueTarget;
  bind(node);
  currentBreakTarget = saveBreakTarget;
  currentContinueTarget = saveContinueTarget;
}

bool isLogicalAssignmentExpression(Node* node) {
  return ast::isLogicalOrCoalescingAssignmentExpression(ast::skipParentheses(node));
}

void Binder::bindAssignmentTargetFlow(Node* node) {
  switch (node->kind) {
    case Kind::ArrayLiteralExpression:
      for (Node* e : node->elements()) {
        if (e->kind == Kind::SpreadElement) {
          bindAssignmentTargetFlow(e->expression());
        } else {
          bindDestructuringTargetFlow(e);
        }
      }
      break;
    case Kind::ObjectLiteralExpression:
      for (Node* p : node->properties()) {
        switch (p->kind) {
          case Kind::PropertyAssignment:
            bindDestructuringTargetFlow(p->initializer());
            break;
          case Kind::ShorthandPropertyAssignment:
            bindAssignmentTargetFlow(p->asShorthandPropertyAssignment()->name());
            break;
          case Kind::SpreadAssignment:
            bindAssignmentTargetFlow(p->expression());
            break;
          default:
            break;
        }
      }
      break;
    default:
      if (isNarrowableReference(node)) {
        currentFlow = createFlowMutation(ast::FlowFlags::Assignment, currentFlow, node);
      }
      break;
  }
}

void Binder::bindDestructuringTargetFlow(Node* node) {
  if (ast::isBinaryExpression(node) && node->asBinaryExpression()->operatorToken->kind == Kind::EqualsToken) {
    bindAssignmentTargetFlow(node->asBinaryExpression()->left);
  } else {
    bindAssignmentTargetFlow(node);
  }
}

void Binder::bindWhileStatement(Node* node) {
  ast::WhileStatement* stmt = node->asWhileStatement();
  FlowLabel* preWhileLabel = setContinueTarget(node, createLoopLabel());
  FlowLabel* preBodyLabel = createBranchLabel();
  FlowLabel* postWhileLabel = createBranchLabel();
  addAntecedent(preWhileLabel, currentFlow);
  currentFlow = preWhileLabel;
  bindCondition(stmt->expression, preBodyLabel, postWhileLabel);
  currentFlow = finishFlowLabel(preBodyLabel);
  bindIterativeStatement(stmt->statement, postWhileLabel, preWhileLabel);
  addAntecedent(preWhileLabel, currentFlow);
  currentFlow = finishFlowLabel(postWhileLabel);
}

void Binder::bindDoStatement(Node* node) {
  ast::DoStatement* stmt = node->asDoStatement();
  FlowLabel* preDoLabel = createLoopLabel();
  FlowLabel* preConditionLabel = setContinueTarget(node, createBranchLabel());
  FlowLabel* postDoLabel = createBranchLabel();
  addAntecedent(preDoLabel, currentFlow);
  currentFlow = preDoLabel;
  bindIterativeStatement(stmt->statement, postDoLabel, preConditionLabel);
  addAntecedent(preConditionLabel, currentFlow);
  currentFlow = finishFlowLabel(preConditionLabel);
  bindCondition(stmt->expression, preDoLabel, postDoLabel);
  currentFlow = finishFlowLabel(postDoLabel);
}

void Binder::bindForStatement(Node* node) {
  ast::ForStatement* stmt = node->asForStatement();
  bind(stmt->initializer);
  if (currentFlow == unreachableFlow) {
    // Unlike while/do, the for-loop initializer is bound inside this function before the loop's flow graph is
    // constructed. If it makes flow unreachable (e.g. a throwing IIFE), addAntecedent will filter out the
    // unreachable entry to preLoopLabel, leaving only the back-edge from the incrementor. This creates a cycle with
    // no exit that crashes isReachableFlowNodeWorker. Bail out early and just bind the remaining children with
    // unreachable flow.
    bind(stmt->condition);
    bind(stmt->statement);
    bind(stmt->incrementor);
    return;
  }
  FlowLabel* preLoopLabel = setContinueTarget(node, createLoopLabel());
  FlowLabel* preBodyLabel = createBranchLabel();
  FlowLabel* preIncrementorLabel = createBranchLabel();
  FlowLabel* postLoopLabel = createBranchLabel();
  addAntecedent(preLoopLabel, currentFlow);
  currentFlow = preLoopLabel;
  bindCondition(stmt->condition, preBodyLabel, postLoopLabel);
  currentFlow = finishFlowLabel(preBodyLabel);
  bindIterativeStatement(stmt->statement, postLoopLabel, preIncrementorLabel);
  addAntecedent(preIncrementorLabel, currentFlow);
  currentFlow = finishFlowLabel(preIncrementorLabel);
  bind(stmt->incrementor);
  addAntecedent(preLoopLabel, currentFlow);
  currentFlow = finishFlowLabel(postLoopLabel);
}

void Binder::bindForInOrForOfStatement(Node* node) {
  ast::ForInOrOfStatement* stmt = node->asForInOrOfStatement();
  bind(stmt->expression);
  if (currentFlow == unreachableFlow) {
    // Like the for-loop initializer, the for-in/for-of expression is bound before the loop's flow graph is
    // constructed. If it makes flow unreachable (e.g. a throwing IIFE), addAntecedent will filter out the
    // unreachable entry to preLoopLabel, leaving only the back-edge from the loop body. This creates a cycle with
    // no exit that crashes isReachableFlowNodeWorker. Bail out early and just bind the remaining children with
    // unreachable flow.
    bind(stmt->initializer);
    bind(stmt->statement);
    return;
  }
  FlowLabel* preLoopLabel = setContinueTarget(node, createLoopLabel());
  FlowLabel* postLoopLabel = createBranchLabel();
  addAntecedent(preLoopLabel, currentFlow);
  currentFlow = preLoopLabel;
  if (node->kind == Kind::ForOfStatement) {
    bind(stmt->awaitModifier);
  }
  addAntecedent(postLoopLabel, currentFlow);
  bind(stmt->initializer);
  if (stmt->initializer->kind != Kind::VariableDeclarationList) {
    bindAssignmentTargetFlow(stmt->initializer);
  }
  bindIterativeStatement(stmt->statement, postLoopLabel, preLoopLabel);
  addAntecedent(preLoopLabel, currentFlow);
  currentFlow = finishFlowLabel(postLoopLabel);
}

void Binder::bindIfStatement(Node* node) {
  ast::IfStatement* stmt = node->asIfStatement();
  FlowLabel* thenLabel = createBranchLabel();
  FlowLabel* elseLabel = createBranchLabel();
  FlowLabel* postIfLabel = createBranchLabel();
  bindCondition(stmt->expression, thenLabel, elseLabel);
  currentFlow = finishFlowLabel(thenLabel);
  bind(stmt->thenStatement);
  addAntecedent(postIfLabel, currentFlow);
  currentFlow = finishFlowLabel(elseLabel);
  bind(stmt->elseStatement);
  addAntecedent(postIfLabel, currentFlow);
  currentFlow = finishFlowLabel(postIfLabel);
}

void Binder::bindReturnStatement(Node* node) {
  bind(node->expression());
  if (currentReturnTarget != nullptr) {
    addAntecedent(currentReturnTarget, currentFlow);
  }
  currentFlow = unreachableFlow;
  hasExplicitReturn = true;
  hasFlowEffects = true;
}

void Binder::bindThrowStatement(Node* node) {
  bind(node->expression());
  currentFlow = unreachableFlow;
  hasFlowEffects = true;
}

void Binder::bindBreakStatement(Node* node) {
  bindBreakOrContinueStatement(node->label(), currentBreakTarget,
                               [](ActiveLabel* label) { return label->breakTarget; });
}

void Binder::bindContinueStatement(Node* node) {
  bindBreakOrContinueStatement(node->label(), currentContinueTarget,
                               [](ActiveLabel* label) { return label->continueTarget; });
}

void Binder::bindBreakOrContinueStatement(Node* label, FlowNode* currentTarget,
                                          core::FunctionRef<FlowNode*(ActiveLabel*)> getTarget) {
  bind(label);
  if (label != nullptr) {
    ActiveLabel* activeLabel = findActiveLabel(label->text());
    if (activeLabel != nullptr) {
      activeLabel->referenced = true;
      bindBreakOrContinueFlow(getTarget(activeLabel));
    }
  } else {
    bindBreakOrContinueFlow(currentTarget);
  }
}

ActiveLabel* Binder::findActiveLabel(std::string_view name) {
  for (ActiveLabel* label = activeLabelList; label != nullptr; label = label->next) {
    if (label->name == name) {
      return label;
    }
  }
  return nullptr;
}

void Binder::bindBreakOrContinueFlow(FlowLabel* flowLabel) {
  if (flowLabel != nullptr) {
    addAntecedent(flowLabel, currentFlow);
    currentFlow = unreachableFlow;
    hasFlowEffects = true;
  }
}

}  // namespace tspp::binder

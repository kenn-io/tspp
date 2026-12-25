// Port of tsc/internal/checker/flow.go (basic flow reachability, assignment, and simple condition narrowing).

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "binder/binder.hpp"
#include "checker/checker.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/utilities.hpp"

namespace tspp::checker {

namespace {

ast::FlowList* getBranchLabelAntecedents(ast::FlowNode* flow, std::span<ast::FlowReduceLabelData* const> reduceLabels) {
  for (size_t i = reduceLabels.size(); i > 0; --i) {
    ast::FlowReduceLabelData* data = reduceLabels[i - 1];
    if (data->target == flow) {
      return data->antecedents;
    }
  }
  return flow->antecedents;
}

std::optional<TypeFacts> typeofNEFacts(std::string_view text) {
  if (text == "string") {
    return TypeFacts::TypeofNEString;
  }
  if (text == "number") {
    return TypeFacts::TypeofNENumber;
  }
  if (text == "bigint") {
    return TypeFacts::TypeofNEBigInt;
  }
  if (text == "boolean") {
    return TypeFacts::TypeofNEBoolean;
  }
  if (text == "symbol") {
    return TypeFacts::TypeofNESymbol;
  }
  if (text == "undefined") {
    return TypeFacts::NEUndefined;
  }
  if (text == "object") {
    return TypeFacts::TypeofNEObject;
  }
  if (text == "function") {
    return TypeFacts::TypeofNEFunction;
  }
  return std::nullopt;
}

ast::Node* getCandidateVariableDeclarationInitializer(ast::Node* node) {
  if (ast::isVariableDeclaration(node) && node->type() == nullptr) {
    if (ast::Node* initializer = node->initializer(); initializer != nullptr) {
      return ast::skipParentheses(initializer);
    }
  }
  return nullptr;
}

}  // namespace

// A walk that has passed this many assignments and calls without effect starts skipping; see skipUnrelatedFlowNodes.
constexpr int32_t kStepsBeforeFlowSkip = 8;

FlowState* Checker::getFlowState() {
  FlowState* f = freeFlowState_;
  if (f == nullptr) {
    f = &flowStatePool_.emplace_back();
  } else {
    freeFlowState_ = f->next;
    f->next = nullptr;
  }
  return f;
}

void Checker::putFlowState(FlowState* f) {
  f->reference = nullptr;
  f->declaredType = nullptr;
  f->initialType = nullptr;
  f->flowContainer = nullptr;
  f->refKey = {};
  f->depth = 0;
  f->sharedFlowStart = 0;
  f->reduceLabels.clear();
  f->matchableNames.clear();
  f->matchableNamesComputed = false;
  f->next = freeFlowState_;
  freeFlowState_ = f;
}

FlowType Checker::newFlowType(Type* t, bool incomplete) {
  if (incomplete && core::hasFlag(t->flags, TypeFlags::Never)) {
    t = silentNeverType_;
  }
  return FlowType{t, incomplete};
}

Type* Checker::getFlowTypeOfReference(ast::Node* reference, Type* declaredType) {
  return getFlowTypeOfReferenceEx(reference, declaredType, declaredType, nullptr, nullptr);
}

Type* Checker::getFlowTypeOfReferenceEx(ast::Node* reference, Type* declaredType, Type* initialType,
                                        ast::Node* flowContainer, ast::FlowNode* flowNode) {
  if (flowAnalysisDisabled_) {
    return errorType_;
  }
  if (flowNode == nullptr) {
    flowNode = getFlowNodeOfNode(reference);
    if (flowNode == nullptr) {
      return declaredType;
    }
  }
  FlowState* f = getFlowState();
  f->reference = reference;
  f->declaredType = declaredType;
  f->initialType = initialType != nullptr ? initialType : declaredType;
  f->flowContainer = flowContainer;
  f->sharedFlowStart = sharedFlows_.size();
  ++flowInvocationCount_;
  Type* evolvedType = getTypeAtFlowNode(f, flowNode).t;
  sharedFlows_.resize(f->sharedFlowStart);
  putFlowState(f);

  // When the reference is 'x' in an 'x.length', 'x.push(value)', 'x.unshift(value)' or x[n] = value' operation,
  // we give type 'any[]' to 'x' instead of using the type determined by control flow analysis such that operations
  // on empty arrays are possible without implicit any errors and new element types can be inferred without
  // type mismatch errors.
  Type* resultType = nullptr;
  if (core::hasFlag(evolvedType->objectFlags, ObjectFlags::EvolvingArray) &&
      isEvolvingArrayOperationTarget(reference)) {
    resultType = autoArrayType_;
  } else {
    resultType = finalizeEvolvingArrayType(evolvedType);
  }
  if (resultType == unreachableNeverType_ ||
      (reference->parent != nullptr && ast::isNonNullExpression(reference->parent) &&
       !core::hasFlag(resultType->flags, TypeFlags::Never) &&
       core::hasFlag(getTypeWithFacts(resultType, TypeFacts::NEUndefinedOrNull)->flags, TypeFlags::Never))) {
    return declaredType;
  }
  return resultType;
}

FlowType Checker::getTypeAtFlowNode(FlowState* f, ast::FlowNode* flow) {
  if (f->depth == 2000) {
    TSPP_CENSUS_RECORD(FlowDepth);
    noteOrderDependence();
    flowAnalysisDisabled_ = true;
    ast::Node* block = ast::findAncestor(f->reference, [](ast::Node* n) { return ast::isFunctionOrModuleBlock(n); });
    if (block != nullptr && block->statementList() != nullptr) {
      ast::SourceFile* sourceFile = ast::getSourceFileOfNode(f->reference);
      core::TextRange span = scanner::getRangeOfTokenAtPosition(sourceFile, block->statementList()->pos());
      addDiagnostic(ast::newDiagnostic(
          sourceFile, span,
          diagnostics::The_containing_function_or_module_body_is_too_large_for_control_flow_analysis));
    } else {
      recordNotPorted("reportFlowControlError");
    }
    return FlowType{errorType_, false};
  }
  ++f->depth;
  ast::FlowNode* sharedFlow = nullptr;
  int32_t unrelatedSteps = 0;
  for (;;) {
    // Once the walk is long, every plain declaration it reaches goes through the index, including where a skip lands.
    if (unrelatedSteps >= kStepsBeforeFlowSkip && isFlowRunNode(flow)) {
      if (ast::FlowNode* next = skipUnrelatedFlowNodes(f, flow); next != flow) {
        flow = next;
        continue;
      }
    }
    ast::FlowFlags flags = flow->flags;
    if (core::hasFlag(flags, ast::FlowFlags::Shared)) {
      for (size_t i = f->sharedFlowStart; i < sharedFlows_.size(); ++i) {
        if (sharedFlows_[i].flow == flow) {
          --f->depth;
          return sharedFlows_[i].flowType;
        }
      }
      sharedFlow = flow;
    }
    FlowType t;
    if (core::hasFlag(flags, ast::FlowFlags::Assignment)) {
      t = getTypeAtFlowAssignment(f, flow);
      if (t.isNil()) {
        flow = flow->antecedent;
        ++unrelatedSteps;
        continue;
      }
    } else if (core::hasFlag(flags, ast::FlowFlags::Call)) {
      t = getTypeAtFlowCall(f, flow);
      if (t.isNil()) {
        flow = flow->antecedent;
        ++unrelatedSteps;
        continue;
      }
    } else if (core::hasFlag(flags, ast::FlowFlags::Condition)) {
      t = getTypeAtFlowCondition(f, flow);
    } else if (core::hasFlag(flags, ast::FlowFlags::SwitchClause)) {
      t = getTypeAtSwitchClause(f, flow);
    } else if (core::hasFlag(flags, ast::FlowFlags::BranchLabel)) {
      ast::FlowList* antecedents = getBranchLabelAntecedents(flow, f->reduceLabels);
      if (antecedents->next == nullptr) {
        flow = antecedents->flow;
        continue;
      }
      t = getTypeAtFlowBranchLabel(f, flow, antecedents);
    } else if (core::hasFlag(flags, ast::FlowFlags::LoopLabel)) {
      if (flow->antecedents->next == nullptr) {
        flow = flow->antecedents->flow;
        continue;
      }
      t = getTypeAtFlowLoopLabel(f, flow);
    } else if (core::hasFlag(flags, ast::FlowFlags::ArrayMutation)) {
      t = getTypeAtFlowArrayMutation(f, flow);
      if (t.isNil()) {
        flow = flow->antecedent;
        continue;
      }
    } else if (core::hasFlag(flags, ast::FlowFlags::ReduceLabel)) {
      f->reduceLabels.push_back(ast::asFlowReduceLabelData(flow->node));
      t = getTypeAtFlowNode(f, flow->antecedent);
      f->reduceLabels.pop_back();
    } else if (core::hasFlag(flags, ast::FlowFlags::Start)) {
      ast::Node* container = flow->node;
      if (container != nullptr && container != f->flowContainer && !ast::isPropertyAccessExpression(f->reference) &&
          !ast::isElementAccessExpression(f->reference) &&
          !(f->reference->kind == ast::Kind::ThisKeyword && !ast::isArrowFunction(container))) {
        flow = container->flowNodeData()->flowNode;
        continue;
      }
      t = FlowType{f->initialType, false};
    } else {
      t = FlowType{convertAutoToAny(f->declaredType), false};
    }
    if (sharedFlow != nullptr) {
      sharedFlows_.push_back(SharedFlow{sharedFlow, t});
    }
    --f->depth;
    return t;
  }
}

// Not in tsgo. FOR SPEED: whether a node can be part of a FlowRun. Either an assignment that isn't shared, of a
// variable declaration or binding element named by an identifier, outside the head of a for-in statement, where
// getTypeAtFlowNode only calls getTypeAtFlowAssignment. Or a call that isn't shared, where it only calls
// getTypeAtFlowCall.
bool Checker::isFlowRunNode(ast::FlowNode* flow) {
  if (core::hasFlag(flow->flags, ast::FlowFlags::Shared)) {
    return false;
  }
  if (core::hasFlag(flow->flags, ast::FlowFlags::Assignment)) {
    ast::Node* node = flow->node;
    if (!ast::isVariableDeclaration(node) && !ast::isBindingElement(node)) {
      return false;
    }
    ast::Node* name = node->name();
    if (name == nullptr || !ast::isIdentifier(name)) {
      return false;
    }
    return !(ast::isVariableDeclaration(node) && ast::isForInStatement(node->parent->parent));
  }
  return core::hasFlag(flow->flags, ast::FlowFlags::Call);
}

// Not in tsgo. Whether getTypeAtFlowCall returns nil at this call for every reference without computing anything:
// its effects signature is computed and has neither a type predicate nor a never return type. Once true, it stays
// true.
bool Checker::isCallWithoutEffects(ast::FlowNode* flow) {
  SignatureLinks* links = signatureLinks_.tryGet(flow->node);
  return links != nullptr && loadField(links->effectsSignature) == unknownSignature_;
}

// Not in tsgo. FOR SPEED: tsgo's walk visits every node on its way, so n references after n declarations take n * n
// steps; a generated file of a few thousand `export const x = Schema.Struct(...)` declarations spends most of its
// check time here. In a FlowRun the walk can go straight to the nearest earlier node it has to look at:
// - A plain declaration named N: getTypeAtFlowAssignment returns nil unless isMatchingReference holds for the
//   reference or one of the roots containsMatchingReference tries, and isMatchingReference returns false without
//   resolving anything when that source, unwrapped as it unwraps it, is not an identifier named N. So only the
//   declarations named like one of those sources need a look.
// - A call: getTypeAtFlowCall returns nil once the call is known to have no effects (isCallWithoutEffects). Until
//   then the walk has to visit it, which computes its effects signature as tsgo would.
// Returns where the walk goes from flow, which is flow itself when it has to look at flow.
ast::FlowNode* Checker::skipUnrelatedFlowNodes(FlowState* f, ast::FlowNode* flow) {
  if (!f->matchableNamesComputed) {
    f->matchableNamesComputed = true;
    auto addName = [&](ast::Node* source) {
      // isMatchingReference's recursion on the source.
      for (;;) {
        if (source->kind == ast::Kind::NonNullExpression || source->kind == ast::Kind::ParenthesizedExpression ||
            source->kind == ast::Kind::SatisfiesExpression) {
          source = source->expression();
        } else if (ast::isBinaryExpression(source) &&
                   source->asBinaryExpression()->operatorToken->kind == ast::Kind::CommaToken) {
          source = source->asBinaryExpression()->right;
        } else {
          break;
        }
      }
      if ((source->kind == ast::Kind::Identifier || source->kind == ast::Kind::PrivateIdentifier) &&
          !ast::isThisInTypeQuery(source)) {
        f->matchableNames.push_back(source->text());
      }
    };
    // isMatchingReference(reference, node), then containsMatchingReference(reference, node).
    ast::Node* source = f->reference;
    addName(source);
    while (ast::isAccessExpression(source)) {
      source = source->expression();
      addName(source);
    }
  }
  auto found = flowRunOf_.find(flow);
  if (found == flowRunOf_.end()) {
    // Index the nodes from flow back to the first of its run. When the walk reaches nodes indexed by an earlier walk,
    // which can only be the newest ones of their run (an older one would be shared, with two successors), the new
    // nodes continue that run.
    std::vector<ast::FlowNode*> nodes;
    ast::FlowNode* n = flow;
    for (; isFlowRunNode(n) && !flowRunOf_.contains(n); n = n->antecedent) {
      nodes.push_back(n);
    }
    std::ranges::reverse(nodes);
    uint32_t runIndex = 0;
    if (auto continued = flowRunOf_.find(n);
        continued != flowRunOf_.end() &&
        continued->second.second + 1 == flowRuns_[continued->second.first].nodes.size()) {
      runIndex = continued->second.first;
    } else {
      runIndex = static_cast<uint32_t>(flowRuns_.size());
      flowRuns_.emplace_back();
    }
    FlowRun& run = flowRuns_[runIndex];
    for (ast::FlowNode* node : nodes) {
      auto i = static_cast<uint32_t>(run.nodes.size());
      if (core::hasFlag(node->flags, ast::FlowFlags::Assignment)) {
        run.positionsByName[node->node->name()->text()].push_back(i);
      } else {
        run.earlierCall.push_back(static_cast<int32_t>(run.callPositions.size()));
        run.callPositions.push_back(i);
      }
      run.nodes.push_back(node);
      flowRunOf_.emplace(node, std::pair{runIndex, i});
    }
    found = flowRunOf_.find(flow);
  }
  auto [runIndex, position] = found->second;
  FlowRun& run = flowRuns_[runIndex];
  int64_t nearest = -1;
  for (std::string_view name : f->matchableNames) {
    auto positions = run.positionsByName.find(name);
    if (positions == run.positionsByName.end()) {
      continue;
    }
    auto after = std::ranges::upper_bound(positions->second, position);
    if (after != positions->second.begin()) {
      nearest = std::max<int64_t>(nearest, *(after - 1));
    }
  }
  // The last call at or before flow that may still have an effect, passing over and linking past the ones that have
  // none.
  auto callsUpTo = std::ranges::upper_bound(run.callPositions, position) - run.callPositions.begin();
  int32_t call = static_cast<int32_t>(callsUpTo) - 1;
  int32_t busy = call;
  while (busy >= 0 && static_cast<int64_t>(run.callPositions[busy]) > nearest) {
    if (run.earlierCall[busy] != busy) {
      busy = run.earlierCall[busy];
    } else if (isCallWithoutEffects(run.nodes[run.callPositions[busy]])) {
      run.earlierCall[busy] = busy - 1;
      busy = busy - 1;
    } else {
      break;
    }
  }
  for (int32_t i = call; i > busy && i >= 0;) {
    int32_t next = run.earlierCall[i];
    run.earlierCall[i] = busy;
    i = next;
  }
  if (busy >= 0) {
    nearest = std::max<int64_t>(nearest, run.callPositions[busy]);
  }
  if (nearest >= 0) {
    return run.nodes[nearest];
  }
  return run.nodes.front()->antecedent;
}

FlowType Checker::getTypeAtFlowAssignment(FlowState* f, ast::FlowNode* flow) {
  ast::Node* node = flow->node;
  // Assignments only narrow the computed type if the declared type is a union type. Thus, we
  // only need to evaluate the assigned type if the declared type is a union type.
  if (isMatchingReference(f->reference, node)) {
    if (!isReachableFlowNode(flow)) {
      return FlowType{unreachableNeverType_, false};
    }
    if (getAssignmentTargetKind(node) == AssignmentKind::Compound) {
      FlowType flowType = getTypeAtFlowNode(f, flow->antecedent);
      return newFlowType(getBaseTypeOfLiteralType(flowType.t), flowType.incomplete);
    }
    if (f->declaredType == autoType_ || f->declaredType == autoArrayType_) {
      if (isEmptyArrayAssignment(node)) {
        return FlowType{getEvolvingArrayType(neverType_), false};
      }
      Type* assignedType = getWidenedLiteralType(getInitialOrAssignedType(f, flow));
      if (isTypeAssignableTo(assignedType, f->declaredType)) {
        return FlowType{assignedType, false};
      }
      return FlowType{anyArrayType_, false};
    }
    Type* t = f->declaredType;
    if (isInCompoundLikeAssignment(node)) {
      t = getBaseTypeOfLiteralType(t);
    }
    if (core::hasFlag(t->flags, TypeFlags::Union)) {
      return FlowType{getAssignmentReducedType(t, getInitialOrAssignedType(f, flow)), false};
    }
    return FlowType{t, false};
  }
  // We didn't have a direct match. However, if the reference is a dotted name, this
  // may be an assignment to a left hand part of the reference. For example, for a
  // reference 'x.y.z', we may be at an assignment to 'x.y' or 'x'. In that case,
  // return the declared type.
  if (containsMatchingReference(f->reference, node)) {
    if (!isReachableFlowNode(flow)) {
      return FlowType{unreachableNeverType_, false};
    }
    // A matching dotted name might also be an expando property on a function *expression*,
    // in which case we continue control flow analysis back to the function's declaration
    if (ast::isVariableDeclaration(node) && (ast::isInJSFile(node) || ast::isVarConstLike(node))) {
      if (ast::Node* init = node->initializer(); init != nullptr && ast::isFunctionExpressionOrArrowFunction(init)) {
        return getTypeAtFlowNode(f, flow->antecedent);
      }
    }
    return FlowType{f->declaredType, false};
  }
  // for (const _ in ref) acts as a nonnull on ref
  if (ast::isVariableDeclaration(node) && ast::isForInStatement(node->parent->parent) &&
      (isMatchingReference(f->reference, node->parent->parent->expression()) ||
       optionalChainContainsReference(node->parent->parent->expression(), f->reference))) {
    return FlowType{getNonNullableTypeIfNeeded(finalizeEvolvingArrayType(getTypeAtFlowNode(f, flow->antecedent).t)),
                    false};
  }
  // Assignment doesn't affect reference
  return FlowType{};
}

Type* Checker::getInitialOrAssignedType(FlowState* f, ast::FlowNode* flow) {
  if (ast::isVariableDeclaration(flow->node) || ast::isBindingElement(flow->node)) {
    return getNarrowableTypeForReference(getInitialType(flow->node), f->reference, CheckMode::Normal);
  }
  return getNarrowableTypeForReference(getAssignedType(flow->node), f->reference, CheckMode::Normal);
}

bool Checker::isEmptyArrayAssignment(ast::Node* node) {
  return (ast::isVariableDeclaration(node) && node->initializer() != nullptr &&
          isEmptyArrayLiteral(node->initializer())) ||
         (!ast::isBindingElement(node) && ast::isBinaryExpression(node->parent) &&
          isEmptyArrayLiteral(node->parent->asBinaryExpression()->right));
}

ast::Node* Checker::getDiscriminantPropertyAccess(FlowState* f, ast::Node* expr, Type* computedType) {
  // As long as the computed type is a subset of the declared type, we use the full declared type to detect
  // a discriminant property. In cases where the computed type isn't a subset, e.g because of a preceding type
  // predicate narrowing, we use the actual computed type.
  if (core::hasFlag(f->declaredType->flags, TypeFlags::Union) || core::hasFlag(computedType->flags, TypeFlags::Union)) {
    if (ast::Node* access = getCandidateDiscriminantPropertyAccess(f, expr); access != nullptr) {
      if (std::optional<std::string> name = getAccessedPropertyName(access); name.has_value()) {
        Type* t = computedType;
        if (core::hasFlag(f->declaredType->flags, TypeFlags::Union) && isTypeSubsetOf(computedType, f->declaredType)) {
          t = f->declaredType;
        }
        if (isDiscriminantProperty(t, *name)) {
          return access;
        }
      }
    }
  }
  return nullptr;
}

ast::Node* Checker::getCandidateDiscriminantPropertyAccess(FlowState* f, ast::Node* expr) {
  if (ast::isBindingPattern(f->reference) || ast::isFunctionExpressionOrArrowFunction(f->reference) ||
      ast::isObjectLiteralMethod(f->reference)) {
    // When the reference is a binding pattern or function or arrow expression, we are narrowing a pseudo-reference in
    // getNarrowedTypeOfSymbol. An identifier for a destructuring variable declared in the same binding pattern or
    // parameter declared in the same parameter list is a candidate.
    if (ast::isIdentifier(expr)) {
      ast::Symbol* symbol = getResolvedSymbol(expr);
      ast::Node* declaration = getExportSymbolOfValueSymbolIfExported(symbol)->valueDeclaration();
      if (declaration != nullptr && (ast::isBindingElement(declaration) || ast::isParameterDeclaration(declaration)) &&
          f->reference == declaration->parent && declaration->initializer() == nullptr &&
          !hasDotDotDotToken(declaration)) {
        return declaration;
      }
    }
  } else if (ast::isAccessExpression(expr)) {
    // An access expression is a candidate if the reference matches the left hand expression.
    if (isMatchingReference(f->reference, expr->expression())) {
      return expr;
    }
  } else if (ast::isIdentifier(expr)) {
    ast::Symbol* symbol = getResolvedSymbol(expr);
    if (isConstantVariable(symbol)) {
      ast::Node* declaration = symbol->valueDeclaration();
      ast::Node* initializer = getCandidateVariableDeclarationInitializer(declaration);
      // Given 'const x = obj.kind', allow 'x' as an alias for 'obj.kind'
      if (initializer != nullptr && ast::isAccessExpression(initializer) &&
          isMatchingReference(f->reference, initializer->expression())) {
        return initializer;
      }
      // Given 'const { kind: x } = obj', allow 'x' as an alias for 'obj.kind'
      if (ast::isBindingElement(declaration) && declaration->initializer() == nullptr) {
        initializer = getCandidateVariableDeclarationInitializer(declaration->parent->parent);
        if (initializer != nullptr && (ast::isIdentifier(initializer) || ast::isAccessExpression(initializer)) &&
            isMatchingReference(f->reference, initializer)) {
          return declaration;
        }
      }
    }
  }
  return nullptr;
}

// An evolving array type tracks the element types that have so far been seen in an
// 'x.push(value)' or 'x[n] = value' operation along the control flow graph. Evolving
// array types are ultimately converted into manifest array types (using getFinalArrayType)
// and never escape the getFlowTypeOfReference function.
Type* Checker::getEvolvingArrayType(Type* elementType) {
  CachedTypeKey key{CachedTypeKind::EvolvingArrayType, elementType->id};
  if (Type* found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* t = newObjectType(ObjectFlags::EvolvingArray, nullptr);
  t->asEvolvingArrayType()->elementType = elementType;
  return interns_->cachedTypes_.insert(key, t);
}

Type* Checker::getElementTypeOfEvolvingArrayType(Type* t) {
  if (core::hasFlag(t->objectFlags, ObjectFlags::EvolvingArray)) {
    return t->asEvolvingArrayType()->elementType;
  }
  return neverType_;
}

bool isEvolvingArrayTypeList(std::span<Type* const> types) {
  bool hasEvolvingArrayType = false;
  for (Type* t : types) {
    if (!core::hasFlag(t->flags, TypeFlags::Never)) {
      if (!core::hasFlag(t->objectFlags, ObjectFlags::EvolvingArray)) {
        return false;
      }
      hasEvolvingArrayType = true;
    }
  }
  return hasEvolvingArrayType;
}

// Return true if the given node is 'x' in an 'x.length', x.push(value)', 'x.unshift(value)' or
// 'x[n] = value' operation, where 'n' is an expression of type any, undefined, or a number-like type.
bool Checker::isEvolvingArrayOperationTarget(ast::Node* node) {
  ast::Node* root = getReferenceRoot(node);
  ast::Node* parent = root->parent;
  bool isLengthPushOrUnshift = ast::isPropertyAccessExpression(parent) &&
                               (parent->name()->text() == "length" ||
                                (ast::isCallExpression(parent->parent) && ast::isIdentifier(parent->name()) &&
                                 ast::isPushOrUnshiftIdentifier(parent->name())));
  bool isElementAssignment =
      ast::isElementAccessExpression(parent) && parent->expression() == root &&
      ast::isBinaryExpression(parent->parent) &&
      parent->parent->asBinaryExpression()->operatorToken->kind == ast::Kind::EqualsToken &&
      parent->parent->asBinaryExpression()->left == parent && !ast::isAssignmentTarget(parent->parent) &&
      isTypeAssignableToKind(getTypeOfExpression(parent->asElementAccessExpression()->argumentExpression),
                             TypeFlags::NumberLike);
  return isLengthPushOrUnshift || isElementAssignment;
}

// When adding evolving array element types we do not perform subtype reduction. Instead,
// we defer subtype reduction until the evolving array type is finalized into a manifest
// array type.
Type* Checker::addEvolvingArrayElementType(Type* evolvingArrayType, ast::Node* node) {
  Type* newElementType = getRegularTypeOfObjectLiteral(getBaseTypeOfLiteralType(getContextFreeTypeOfExpression(node)));
  Type* elementType = evolvingArrayType->asEvolvingArrayType()->elementType;
  if (isTypeSubsetOf(newElementType, elementType)) {
    return evolvingArrayType;
  }
  std::array<Type*, 2> parts = {elementType, newElementType};
  return getEvolvingArrayType(getUnionType(parts));
}

Type* Checker::finalizeEvolvingArrayType(Type* t) {
  if (core::hasFlag(t->objectFlags, ObjectFlags::EvolvingArray)) {
    return getFinalArrayType(t->asEvolvingArrayType());
  }
  return t;
}

Type* Checker::getFinalArrayType(EvolvingArrayType* t) {
  Type* finalType = evolvingFinalArrayType(t);
  if (finalType == nullptr) {
    finalType = createFinalArrayType(t->elementType);
    setEvolvingFinalArrayType(t, finalType);
  }
  return finalType;
}

Type* Checker::createFinalArrayType(Type* elementType) {
  if (core::hasFlag(elementType->flags, TypeFlags::Never)) {
    return autoArrayType_;
  }
  if (core::hasFlag(elementType->flags, TypeFlags::Union)) {
    return createArrayType(getUnionTypeEx(elementType->types(), UnionReduction::Subtype, nullptr, nullptr));
  }
  return createArrayType(elementType);
}

bool Checker::isMatchingReference(ast::Node* source, ast::Node* target) {
  switch (target->kind) {
    case ast::Kind::ParenthesizedExpression:
    case ast::Kind::NonNullExpression:
      return isMatchingReference(source, target->expression());
    case ast::Kind::BinaryExpression: {
      auto* bin = target->asBinaryExpression();
      return (ast::isAssignmentExpression(target, false) && isMatchingReference(source, bin->left)) ||
             (bin->operatorToken->kind == ast::Kind::CommaToken && isMatchingReference(source, bin->right));
    }
    default:
      break;
  }
  switch (source->kind) {
    case ast::Kind::MetaProperty:
      return ast::isMetaProperty(target) &&
             source->asMetaProperty()->keywordToken == target->asMetaProperty()->keywordToken &&
             source->name()->text() == target->name()->text();
    case ast::Kind::Identifier:
    case ast::Kind::PrivateIdentifier:
      if (ast::isThisInTypeQuery(source)) {
        return target->kind == ast::Kind::ThisKeyword;
      }
      if (ast::isIdentifier(target)) {
        return getResolvedSymbol(source) == getResolvedSymbol(target);
      }
      if (ast::isVariableDeclaration(target) || ast::isBindingElement(target)) {
        ast::Node* name = target->name();
        if (name != nullptr && ast::isIdentifier(name) && name->text() != source->text()) {
          return false;
        }
        return getExportSymbolOfValueSymbolIfExported(getResolvedSymbol(source)) == getSymbolOfDeclaration(target);
      }
      return false;
    case ast::Kind::ThisKeyword:
      return target->kind == ast::Kind::ThisKeyword;
    case ast::Kind::SuperKeyword:
      return target->kind == ast::Kind::SuperKeyword;
    case ast::Kind::NonNullExpression:
    case ast::Kind::ParenthesizedExpression:
    case ast::Kind::SatisfiesExpression:
      return isMatchingReference(source->expression(), target);
    case ast::Kind::PropertyAccessExpression:
    case ast::Kind::ElementAccessExpression: {
      if (!ast::isAccessExpression(target)) {
        return false;
      }
      if (std::optional<std::string> sourcePropertyName = getAccessedPropertyName(source);
          sourcePropertyName.has_value()) {
        if (std::optional<std::string> targetPropertyName = getAccessedPropertyName(target);
            targetPropertyName.has_value()) {
          return *targetPropertyName == *sourcePropertyName &&
                 isMatchingReference(source->expression(), target->expression());
        }
      }
      if (ast::isElementAccessExpression(source) && ast::isElementAccessExpression(target)) {
        ast::Node* sourceArg = source->asElementAccessExpression()->argumentExpression;
        ast::Node* targetArg = target->asElementAccessExpression()->argumentExpression;
        if (ast::isIdentifier(sourceArg) && ast::isIdentifier(targetArg)) {
          ast::Symbol* symbol = getResolvedSymbol(sourceArg);
          if (symbol == getResolvedSymbol(targetArg) &&
              (isConstantVariable(symbol) ||
               (isParameterOrMutableLocalVariable(symbol) && !isSymbolAssigned(symbol)))) {
            return isMatchingReference(source->expression(), target->expression());
          }
        }
      }
      return false;
    }
    case ast::Kind::QualifiedName:
      if (ast::isAccessExpression(target)) {
        if (std::optional<std::string> targetPropertyName = getAccessedPropertyName(target);
            targetPropertyName.has_value()) {
          return source->asQualifiedName()->right->text() == *targetPropertyName &&
                 isMatchingReference(source->asQualifiedName()->left, target->expression());
        }
      }
      return false;
    case ast::Kind::BinaryExpression: {
      auto* bin = source->asBinaryExpression();
      return bin->operatorToken->kind == ast::Kind::CommaToken && isMatchingReference(bin->right, target);
    }
    default:
      return false;
  }
}

CacheHashKey Checker::nonDottedNameCacheKey() {
  static const CacheHashKey key = [] {
    KeyBuilder b;
    b.writeString("?");
    return b.hash();
  }();
  return key;
}

CacheHashKey Checker::getFlowReferenceKey(FlowState* f) {
  KeyBuilder b;
  if (writeFlowCacheKey(b, f->reference, f->declaredType, f->initialType, f->flowContainer)) {
    return b.hash();
  }
  return nonDottedNameCacheKey();  // Reference isn't a dotted name
}

bool Checker::writeFlowCacheKey(KeyBuilder& b, ast::Node* node, Type* declaredType, Type* initialType,
                                ast::Node* flowContainer) {
  switch (node->kind) {
    case ast::Kind::Identifier:
      if (!ast::isThisInTypeQuery(node)) {
        ast::Symbol* symbol = getResolvedSymbol(node);
        if (symbol == unknownSymbol_) {
          return false;
        }
        b.writeSymbol(symbol);
      }
      [[fallthrough]];
    case ast::Kind::ThisKeyword:
      b.writeByte(':');
      b.writeType(declaredType);
      if (initialType != declaredType) {
        b.writeByte('=');
        b.writeType(initialType);
      }
      if (flowContainer != nullptr) {
        b.writeByte('@');
        b.writeNode(flowContainer);
      }
      return true;
    case ast::Kind::NonNullExpression:
    case ast::Kind::ParenthesizedExpression:
      return writeFlowCacheKey(b, node->expression(), declaredType, initialType, flowContainer);
    case ast::Kind::QualifiedName:
      if (!writeFlowCacheKey(b, node->asQualifiedName()->left, declaredType, initialType, flowContainer)) {
        return false;
      }
      b.writeByte('.');
      b.writeString(node->asQualifiedName()->right->text());
      return true;
    case ast::Kind::PropertyAccessExpression:
    case ast::Kind::ElementAccessExpression:
      if (std::optional<std::string> propName = getAccessedPropertyName(node); propName.has_value()) {
        if (!writeFlowCacheKey(b, node->expression(), declaredType, initialType, flowContainer)) {
          return false;
        }
        b.writeByte('.');
        b.writeString(*propName);
        return true;
      }
      if (ast::isElementAccessExpression(node) &&
          ast::isIdentifier(node->asElementAccessExpression()->argumentExpression)) {
        ast::Symbol* symbol = getResolvedSymbol(node->asElementAccessExpression()->argumentExpression);
        if (isConstantVariable(symbol) || (isParameterOrMutableLocalVariable(symbol) && !isSymbolAssigned(symbol))) {
          if (!writeFlowCacheKey(b, node->expression(), declaredType, initialType, flowContainer)) {
            return false;
          }
          b.writeString(".@");
          b.writeSymbol(symbol);
          return true;
        }
      }
      return false;
    case ast::Kind::ObjectBindingPattern:
    case ast::Kind::ArrayBindingPattern:
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::FunctionExpression:
    case ast::Kind::ArrowFunction:
    case ast::Kind::MethodDeclaration:
      b.writeNode(node);
      b.writeByte('#');
      b.writeType(declaredType);
      return true;
    default:
      return false;
  }
}

std::optional<std::string> Checker::getAccessedPropertyName(ast::Node* access) {
  if (ast::isPropertyAccessExpression(access)) {
    return std::string(access->name()->text());
  }
  if (ast::isElementAccessExpression(access)) {
    return tryGetElementAccessExpressionName(access);
  }
  if (ast::isBindingElement(access)) {
    return getDestructuringPropertyName(access);
  }
  if (ast::isParameterDeclaration(access)) {
    auto params = access->parent->parameters();
    auto it = std::ranges::find(params, access);
    return std::to_string(it - params.begin());
  }
  return std::nullopt;
}

std::optional<std::string> Checker::tryGetElementAccessExpressionName(ast::Node* node) {
  ast::Node* argument = node->asElementAccessExpression()->argumentExpression;
  if (ast::isStringOrNumericLiteralLike(argument)) {
    return std::string(argument->text());
  }
  if (ast::isEntityNameExpression(argument)) {
    return tryGetNameFromEntityNameExpression(argument);
  }
  return std::nullopt;
}

std::optional<std::string> Checker::tryGetNameFromEntityNameExpression(ast::Node* node) {
  ast::Symbol* symbol = resolveEntityName(node, ast::SymbolFlags::Value, true /*ignoreErrors*/, false, nullptr);
  if (symbol == nullptr ||
      !(isConstantVariable(symbol) || core::hasFlag(symbol->flags(), ast::SymbolFlags::EnumMember))) {
    return std::nullopt;
  }
  ast::Node* declaration = symbol->valueDeclaration();
  if (declaration == nullptr) {
    return std::nullopt;
  }
  if (Type* t = tryGetTypeFromTypeNode(declaration); t != nullptr) {
    if (std::optional<std::string> name = tryGetNameFromType(t); name.has_value()) {
      return name;
    }
  }
  // We exclude binding elements because their initializers don't solely determine their types and resolving
  // full types can cause circularities (see https://github.com/microsoft/TypeScript/issues/63192).
  if (hasOnlyExpressionInitializer(declaration) && !ast::isBindingElement(declaration) &&
      isBlockScopedNameDeclaredBeforeUse(declaration, node)) {
    if (ast::Node* initializer = declaration->initializer(); initializer != nullptr) {
      if (Type* initializerType = getTypeOfExpression(initializer); initializerType != nullptr) {
        return tryGetNameFromType(initializerType);
      }
    } else if (ast::isEnumMember(declaration)) {
      std::string text;
      if (ast::tryGetTextOfPropertyName(declaration->name(), text)) {
        return text;
      }
      return std::nullopt;
    }
  }
  return std::nullopt;
}

std::optional<std::string> Checker::getDestructuringPropertyName(ast::Node* node) {
  ast::Node* parent = node->parent;
  if (ast::isBindingElement(node) && ast::isObjectBindingPattern(parent)) {
    return getLiteralPropertyNameText(getBindingElementPropertyName(node));
  }
  if (ast::isPropertyAssignment(node) || ast::isShorthandPropertyAssignment(node)) {
    return getLiteralPropertyNameText(node->name());
  }
  if (ast::isArrayLiteralExpression(parent) || ast::isArrayBindingPattern(parent)) {
    auto elements = parent->elements();
    auto it = std::ranges::find(elements, node);
    return std::to_string(it - elements.begin());
  }
  return std::nullopt;
}

std::optional<std::string> Checker::getLiteralPropertyNameText(ast::Node* name) {
  Type* t = getLiteralTypeFromPropertyName(name);
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral)) {
    return std::string(getStringLiteralValue(t));
  }
  if (core::hasFlag(t->flags, TypeFlags::NumberLiteral)) {
    return getNumberLiteralValue(t).toString();
  }
  return std::nullopt;
}

bool Checker::isConstantReference(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::ThisKeyword:
      return true;
    case ast::Kind::Identifier:
      if (!ast::isThisInTypeQuery(node)) {
        ast::Symbol* symbol = getResolvedSymbol(node);
        return isConstantVariable(symbol) || (isParameterOrMutableLocalVariable(symbol) && !isSymbolAssigned(symbol)) ||
               (symbol->valueDeclaration() != nullptr && ast::isFunctionExpression(symbol->valueDeclaration()));
      }
      return false;
    case ast::Kind::PropertyAccessExpression:
    case ast::Kind::ElementAccessExpression:
      // The resolvedSymbol property is initialized by checkPropertyAccess or checkElementAccess before we get here.
      if (isConstantReference(node->expression())) {
        if (ast::Symbol* symbol = getResolvedSymbolOrNil(node); symbol != nullptr) {
          return isReadonlySymbol(symbol);
        }
      }
      return false;
    case ast::Kind::ObjectBindingPattern:
    case ast::Kind::ArrayBindingPattern: {
      ast::Node* rootDeclaration = ast::getRootDeclaration(node->parent);
      if (ast::isParameterDeclaration(rootDeclaration) ||
          (ast::isVariableDeclaration(rootDeclaration) && ast::isCatchClause(rootDeclaration->parent))) {
        return !isSomeSymbolAssigned(rootDeclaration);
      }
      return ast::isVariableDeclaration(rootDeclaration) && isVarConstLike(rootDeclaration);
    }
    default:
      return false;
  }
}

bool Checker::containsMatchingReference(ast::Node* source, ast::Node* target) {
  while (ast::isAccessExpression(source)) {
    source = source->expression();
    if (isMatchingReference(source, target)) {
      return true;
    }
  }
  return false;
}

bool Checker::optionalChainContainsReference(ast::Node* source, ast::Node* target) {
  while (ast::isOptionalChain(source)) {
    source = source->expression();
    if (isMatchingReference(source, target)) {
      return true;
    }
  }
  return false;
}

ast::Node* Checker::getReferenceCandidate(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::ParenthesizedExpression:
      return getReferenceCandidate(node->expression());
    case ast::Kind::BinaryExpression:
      switch (node->asBinaryExpression()->operatorToken->kind) {
        case ast::Kind::EqualsToken:
        case ast::Kind::BarBarEqualsToken:
        case ast::Kind::AmpersandAmpersandEqualsToken:
        case ast::Kind::QuestionQuestionEqualsToken:
          return getReferenceCandidate(node->asBinaryExpression()->left);
        case ast::Kind::CommaToken:
          return getReferenceCandidate(node->asBinaryExpression()->right);
        default:
          break;
      }
      break;
    default:
      break;
  }
  return node;
}

ast::Node* Checker::getReferenceRoot(ast::Node* node) {
  ast::Node* parent = node->parent;
  if (ast::isParenthesizedExpression(parent) ||
      (ast::isBinaryExpression(parent) && parent->asBinaryExpression()->operatorToken->kind == ast::Kind::EqualsToken &&
       parent->asBinaryExpression()->left == node) ||
      (ast::isBinaryExpression(parent) && parent->asBinaryExpression()->operatorToken->kind == ast::Kind::CommaToken &&
       parent->asBinaryExpression()->right == node)) {
    return getReferenceRoot(parent);
  }
  return node;
}

bool Checker::hasMatchingArgument(ast::Node* expression, ast::Node* reference) {
  for (ast::Node* argument : expression->arguments()) {
    if (isOrContainsMatchingReference(reference, argument) || optionalChainContainsReference(argument, reference)) {
      return true;
    }
  }
  return ast::isPropertyAccessExpression(expression->expression()) &&
         isOrContainsMatchingReference(reference, expression->expression()->expression());
}

bool Checker::isOrContainsMatchingReference(ast::Node* source, ast::Node* target) {
  return isMatchingReference(source, target) || containsMatchingReference(source, target);
}

// Return a new type in which occurrences of the string, number and bigint primitives and placeholder template
// literal types in typeWithPrimitives have been replaced with occurrences of compatible and more specific types
// from typeWithLiterals.
Type* Checker::replacePrimitivesWithLiterals(Type* typeWithPrimitives, Type* typeWithLiterals) {
  if (maybeTypeOfKind(typeWithPrimitives,
                      TypeFlags::String | TypeFlags::TemplateLiteral | TypeFlags::Number | TypeFlags::BigInt) &&
      maybeTypeOfKind(typeWithLiterals, TypeFlags::StringLiteral | TypeFlags::TemplateLiteral |
                                            TypeFlags::StringMapping | TypeFlags::NumberLiteral |
                                            TypeFlags::BigIntLiteral)) {
    return mapType(typeWithPrimitives, [&](Type* t) -> Type* {
      if (core::hasFlag(t->flags, TypeFlags::String)) {
        return extractTypesOfKind(typeWithLiterals, TypeFlags::String | TypeFlags::StringLiteral |
                                                        TypeFlags::TemplateLiteral | TypeFlags::StringMapping);
      }
      if (isPatternLiteralType(t) && !maybeTypeOfKind(typeWithLiterals, TypeFlags::String | TypeFlags::TemplateLiteral |
                                                                            TypeFlags::StringMapping)) {
        return extractTypesOfKind(typeWithLiterals, TypeFlags::StringLiteral);
      }
      if (core::hasFlag(t->flags, TypeFlags::Number)) {
        return extractTypesOfKind(typeWithLiterals, TypeFlags::Number | TypeFlags::NumberLiteral);
      }
      if (core::hasFlag(t->flags, TypeFlags::BigInt)) {
        return extractTypesOfKind(typeWithLiterals, TypeFlags::BigInt | TypeFlags::BigIntLiteral);
      }
      return t;
    });
  }
  return typeWithPrimitives;
}

bool isCoercibleUnderDoubleEquals(Type* source, Type* target) {
  return core::hasFlag(source->flags, TypeFlags::Number | TypeFlags::String | TypeFlags::BooleanLiteral) &&
         core::hasFlag(target->flags, TypeFlags::Number | TypeFlags::String | TypeFlags::Boolean);
}

bool Checker::isExhaustiveSwitchStatement(ast::Node* node) {
  SwitchStatementLinks* links = switchStatementLinks_.get(node);
  if (links->exhaustiveState == ExhaustiveState::Unknown) {
    // Indicate resolution is in process
    links->exhaustiveState = ExhaustiveState::Computing;
    bool isExhaustive = computeExhaustiveSwitchStatement(node);
    links = switchStatementLinks_.get(node);
    if (links->exhaustiveState == ExhaustiveState::Computing) {
      links->exhaustiveState = isExhaustive ? ExhaustiveState::True : ExhaustiveState::False;
    }
  } else if (links->exhaustiveState == ExhaustiveState::Computing) {
    // Resolve circularity to false
    links->exhaustiveState = ExhaustiveState::False;
  }
  return links->exhaustiveState == ExhaustiveState::True;
}

bool Checker::computeExhaustiveSwitchStatement(ast::Node* node) {
  if (ast::isTypeOfExpression(node->expression())) {
    std::optional<std::span<const std::string_view>> witnesses = getSwitchClauseTypeOfWitnesses(node);
    if (!witnesses.has_value()) {
      return false;
    }
    Type* operandConstraint = getBaseConstraintOrType(checkExpressionCached(node->expression()->expression()));
    // Get the not-equal flags for all handled cases.
    TypeFacts notEqualFacts = getNotEqualFactsFromTypeofSwitch(0, 0, *witnesses);
    if (core::hasFlag(operandConstraint->flags, TypeFlags::AnyOrUnknown)) {
      // We special case the top types to be exhaustive when all cases are handled.
      return (TypeFacts::AllTypeofNE & notEqualFacts) == TypeFacts::AllTypeofNE;
    }
    // A missing not-equal flag indicates that the type wasn't handled by some case.
    return !someType(operandConstraint, [&](Type* t) { return getTypeFacts(t, notEqualFacts) == notEqualFacts; });
  }
  Type* t = getBaseConstraintOrType(checkExpressionCached(node->expression()));
  if (!isLiteralType(t)) {
    return false;
  }
  std::span<Type* const> switchTypes = getSwitchClauseTypes(node);
  if (switchTypes.empty() || std::ranges::any_of(switchTypes, isNeitherUnitTypeNorNever)) {
    return false;
  }
  return eachTypeContainedIn(mapType(t, [this](Type* m) { return getRegularTypeOfLiteralType(m); }), switchTypes);
}

bool Checker::eachTypeContainedIn(Type* source, std::span<Type* const> types) {
  if (core::hasFlag(source->flags, TypeFlags::Union)) {
    return std::ranges::all_of(source->types(), [&](Type* t) { return std::ranges::find(types, t) != types.end(); });
  }
  return std::ranges::find(types, source) != types.end();
}

// Get the type names from all cases in a switch on `typeof`. The default clause and/or duplicate type names are
// represented as empty strings. Return nil if one or more case clause expressions are not string literals.
std::optional<std::span<const std::string_view>> Checker::getSwitchClauseTypeOfWitnesses(ast::Node* node) {
  auto it = switchClauseTypeOfWitnesses_.find(node);
  if (it == switchClauseTypeOfWitnesses_.end()) {
    auto clauses = node->asSwitchStatement()->caseBlock->asCaseBlock()->clauses->nodes;
    std::optional<std::vector<std::string_view>> witnesses(std::in_place, clauses.size());
    for (size_t i = 0; i < clauses.size(); ++i) {
      ast::Node* clause = clauses[i];
      if (clause->kind == ast::Kind::CaseClause) {
        if (!ast::isStringLiteralLike(clause->expression())) {
          witnesses.reset();
          break;
        }
        if (std::string_view text = clause->expression()->text();
            std::ranges::find(*witnesses, text) == witnesses->end()) {
          (*witnesses)[i] = text;
        }
      }
    }
    std::optional<std::span<const std::string_view>> stored;
    if (witnesses.has_value()) {
      stored = arena_.copyArray<std::string_view>(*witnesses);
    }
    it = switchClauseTypeOfWitnesses_.emplace(node, stored).first;
  }
  return it->second;
}

// Return the combined not-equal type facts for all cases except those between the start and end indices.
TypeFacts Checker::getNotEqualFactsFromTypeofSwitch(int32_t start, int32_t end,
                                                    std::span<const std::string_view> witnesses) {
  TypeFacts facts = TypeFacts::None;
  for (size_t i = 0; i < witnesses.size(); ++i) {
    int32_t index = static_cast<int32_t>(i);
    if ((index < start || index >= end) && !witnesses[i].empty()) {
      facts |= typeofNEFacts(witnesses[i]).value_or(TypeFacts::TypeofNEHostObject);
    }
  }
  return facts;
}

std::span<Type* const> Checker::getSwitchClauseTypes(ast::Node* node) {
  SwitchStatementLinks* links = switchStatementLinks_.get(node);
  if (!links->switchTypesComputed) {
    auto clauses = node->asSwitchStatement()->caseBlock->asCaseBlock()->clauses->nodes;
    std::vector<Type*> types;
    types.reserve(clauses.size());
    for (ast::Node* clause : clauses) {
      types.push_back(getTypeOfSwitchClause(clause));
    }
    links = switchStatementLinks_.get(node);
    links->switchTypes = arena_.copyArray<Type*>(types);
    links->switchTypesComputed = true;
  }
  return links->switchTypes;
}

Type* Checker::getTypeOfSwitchClause(ast::Node* clause) {
  if (clause->kind == ast::Kind::CaseClause) {
    return getRegularTypeOfLiteralType(getTypeOfExpression(clause->expression()));
  }
  return neverType_;
}

ast::Node* Checker::newThisPropertyReference(ast::Symbol* symbol) {
  std::string_view name = symbol->name();
  ast::Node* accessName = nullptr;
  if (name.starts_with(std::string(ast::internalSymbolNamePrefix) + "#")) {
    accessName = factory_->newPrivateIdentifier(name.substr(name.find('@') + 1));
  } else {
    accessName = factory_->newIdentifier(name);
  }
  ast::Node* reference = factory_->newPropertyAccessExpression(factory_->newKeywordExpression(ast::Kind::ThisKeyword),
                                                               nullptr, accessName, ast::NodeFlags::None);
  reference->expression()->parent = reference;
  return reference;
}

Type* Checker::getFlowTypeInConstructor(ast::Symbol* symbol, ast::Node* constructor) {
  ast::Node* reference = newThisPropertyReference(symbol);
  reference->parent = constructor;
  reference->flowNodeData()->flowNode = constructor->asConstructorDeclaration()->returnFlowNode;
  Type* flowType = getFlowTypeOfProperty(reference, symbol);
  if (noImplicitAny_ && (flowType == autoType_ || flowType == autoArrayType_)) {
    error(symbol->valueDeclaration(), diagnostics::Member_0_implicitly_has_an_1_type,
          {symbolToString(symbol), typeToString(flowType)});
  }
  // We don't infer a type if assignments are only null or undefined.
  if (everyType(flowType, [this](Type* t) { return isNullableType(t); })) {
    return nullptr;
  }
  return convertAutoToAny(flowType);
}

Type* Checker::getFlowTypeInStaticBlocks(ast::Symbol* symbol, std::span<ast::Node* const> staticBlocks) {
  for (ast::Node* staticBlock : staticBlocks) {
    ast::Node* reference = newThisPropertyReference(symbol);
    reference->parent = staticBlock;
    reference->flowNodeData()->flowNode = staticBlock->asClassStaticBlockDeclaration()->returnFlowNode;
    Type* flowType = getFlowTypeOfProperty(reference, symbol);
    if (noImplicitAny_ && (flowType == autoType_ || flowType == autoArrayType_)) {
      error(symbol->valueDeclaration(), diagnostics::Member_0_implicitly_has_an_1_type,
            {symbolToString(symbol), typeToString(flowType)});
    }
    // We don't infer a type if assignments are only null or undefined.
    if (everyType(flowType, [this](Type* t) { return isNullableType(t); })) {
      continue;
    }
    return convertAutoToAny(flowType);
  }
  return nullptr;
}

bool Checker::isReachableFlowNode(ast::FlowNode* flow) {
  FlowState* f = getFlowState();
  bool result = isReachableFlowNodeWorker(f, flow, false /*noCacheCheck*/);
  putFlowState(f);
  lastFlowNode_ = flow;
  lastFlowNodeReachable_ = result;
  return result;
}

bool Checker::isReachableFlowNodeWorker(FlowState* f, ast::FlowNode* flow, bool noCacheCheck) {
  for (;;) {
    if (flow == lastFlowNode_) {
      return lastFlowNodeReachable_;
    }
    ast::FlowFlags flags = flow->flags;
    if (core::hasFlag(flags, ast::FlowFlags::Shared)) {
      if (!noCacheCheck && f->reduceLabels.empty()) {
        auto it = flowNodeReachable_.find(flow);
        if (it != flowNodeReachable_.end()) {
          return it->second;
        }
        bool reachable = isReachableFlowNodeWorker(f, flow, true /*noCacheCheck*/);
        flowNodeReachable_[flow] = reachable;
        return reachable;
      }
      noCacheCheck = false;
    }
    if (core::hasFlag(flags, ast::FlowFlags::Assignment | ast::FlowFlags::Condition | ast::FlowFlags::ArrayMutation)) {
      flow = flow->antecedent;
    } else if (core::hasFlag(flags, ast::FlowFlags::Call)) {
      if (Signature* signature = getEffectsSignature(flow->node); signature != nullptr) {
        if (TypePredicate* predicate = getTypePredicateOfSignature(signature);
            predicate != nullptr && predicate->kind == TypePredicateKind::AssertsIdentifier &&
            predicate->t == nullptr) {
          if (auto arguments = flow->node->arguments();
              predicate->parameterIndex >= 0 && static_cast<size_t>(predicate->parameterIndex) < arguments.size() &&
              isFalseExpression(arguments[predicate->parameterIndex])) {
            return false;
          }
        }
        if (core::hasFlag(getReturnTypeOfSignature(signature)->flags, TypeFlags::Never)) {
          return false;
        }
      }
      flow = flow->antecedent;
    } else if (core::hasFlag(flags, ast::FlowFlags::BranchLabel)) {
      for (ast::FlowList* list = getBranchLabelAntecedents(flow, f->reduceLabels); list != nullptr; list = list->next) {
        if (isReachableFlowNodeWorker(f, list->flow, false /*noCacheCheck*/)) {
          return true;
        }
      }
      return false;
    } else if (core::hasFlag(flags, ast::FlowFlags::LoopLabel)) {
      if (flow->antecedents == nullptr) {
        return false;
      }
      flow = flow->antecedents->flow;
    } else if (core::hasFlag(flags, ast::FlowFlags::SwitchClause)) {
      ast::FlowSwitchClauseData* data = ast::asFlowSwitchClauseData(flow->node);
      if (data->clauseStart == data->clauseEnd && isExhaustiveSwitchStatement(data->switchStatement)) {
        return false;
      }
      flow = flow->antecedent;
    } else if (core::hasFlag(flags, ast::FlowFlags::ReduceLabel)) {
      lastFlowNode_ = nullptr;
      f->reduceLabels.push_back(ast::asFlowReduceLabelData(flow->node));
      bool result = isReachableFlowNodeWorker(f, flow->antecedent, false /*noCacheCheck*/);
      f->reduceLabels.pop_back();
      return result;
    } else {
      return !core::hasFlag(flags, ast::FlowFlags::Unreachable);
    }
  }
}

FlowType Checker::getTypeAtFlowCall(FlowState* f, ast::FlowNode* flow) {
  if (Signature* signature = getEffectsSignature(flow->node); signature != nullptr) {
    TypePredicate* predicate = getTypePredicateOfSignature(signature);
    if (predicate != nullptr && (predicate->kind == TypePredicateKind::AssertsThis ||
                                 predicate->kind == TypePredicateKind::AssertsIdentifier)) {
      FlowType flowType = getTypeAtFlowNode(f, flow->antecedent);
      Type* t = finalizeEvolvingArrayType(flowType.t);
      Type* narrowedType = nullptr;
      if (predicate->t != nullptr) {
        narrowedType = narrowTypeByTypePredicate(f, t, predicate, flow->node, true /*assumeTrue*/);
      } else if (predicate->kind == TypePredicateKind::AssertsIdentifier && predicate->parameterIndex >= 0 &&
                 static_cast<size_t>(predicate->parameterIndex) < flow->node->arguments().size()) {
        narrowedType = narrowTypeByAssertion(f, t, flow->node->arguments()[predicate->parameterIndex]);
      } else {
        narrowedType = t;
      }
      if (narrowedType == t) {
        return flowType;
      }
      return newFlowType(narrowedType, flowType.incomplete);
    }
    if (core::hasFlag(getReturnTypeOfSignature(signature)->flags, TypeFlags::Never)) {
      return FlowType{unreachableNeverType_, false};
    }
  }
  return FlowType{};
}

Type* Checker::narrowTypeByTypePredicate(FlowState* f, Type* t, TypePredicate* predicate, ast::Node* callExpression,
                                         bool assumeTrue) {
  // Don't narrow from 'any' if the predicate type is exactly 'Object' or 'Function'
  if (predicate->t != nullptr &&
      !(isTypeAny(t) && (predicate->t == globalObjectType_ || predicate->t == globalFunctionType_))) {
    if (ast::Node* predicateArgument = getTypePredicateArgument(predicate, callExpression);
        predicateArgument != nullptr) {
      if (isMatchingReference(f->reference, predicateArgument)) {
        return getNarrowedType(t, predicate->t, assumeTrue, false /*checkDerived*/);
      }
      if (strictNullChecks_ && optionalChainContainsReference(predicateArgument, f->reference) &&
          ((assumeTrue && !hasTypeFacts(predicate->t, TypeFacts::EQUndefined)) ||
           (!assumeTrue && everyType(predicate->t, [this](Type* m) { return isNullableType(m); })))) {
        t = getAdjustedTypeWithFacts(t, TypeFacts::NEUndefinedOrNull);
      }
      if (ast::Node* access = getDiscriminantPropertyAccess(f, predicateArgument, t); access != nullptr) {
        return narrowTypeByDiscriminant(
            t, access, [&](Type* m) { return getNarrowedType(m, predicate->t, assumeTrue, false /*checkDerived*/); });
      }
    }
  }
  return t;
}

Type* Checker::narrowTypeByAssertion(FlowState* f, Type* t, ast::Node* expr) {
  ast::Node* node = ast::skipParentheses(expr);
  if (node->kind == ast::Kind::FalseKeyword) {
    return unreachableNeverType_;
  }
  if (node->kind == ast::Kind::BinaryExpression) {
    ast::BinaryExpression* bin = node->asBinaryExpression();
    if (bin->operatorToken->kind == ast::Kind::AmpersandAmpersandToken) {
      return narrowTypeByAssertion(f, narrowTypeByAssertion(f, t, bin->left), bin->right);
    }
    if (bin->operatorToken->kind == ast::Kind::BarBarToken) {
      std::array<Type*, 2> parts = {narrowTypeByAssertion(f, t, bin->left), narrowTypeByAssertion(f, t, bin->right)};
      return getUnionType(parts);
    }
  }
  return narrowType(f, t, node, true /*assumeTrue*/);
}

FlowType Checker::getTypeAtFlowCondition(FlowState* f, ast::FlowNode* flow) {
  FlowType flowType = getTypeAtFlowNode(f, flow->antecedent);
  if (core::hasFlag(flowType.t->flags, TypeFlags::Never)) {
    return flowType;
  }
  // If we have an antecedent type (meaning we're reachable in some way), we first
  // attempt to narrow the antecedent type. If that produces the never type, and if
  // the antecedent type is incomplete (i.e. a transient type in a loop), then we
  // take the type guard as an indication that control *could* reach here once we
  // have the complete type. We proceed by switching to the silent never type which
  // doesn't report errors when operators are applied to it. Note that this is the
  // *only* place a silent never type is ever generated.
  bool assumeTrue = core::hasFlag(flow->flags, ast::FlowFlags::TrueCondition);
  Type* nonEvolvingType = finalizeEvolvingArrayType(flowType.t);
  Type* narrowedType = narrowType(f, nonEvolvingType, flow->node, assumeTrue);
  if (narrowedType == nonEvolvingType) {
    return flowType;
  }
  return newFlowType(narrowedType, flowType.incomplete);
}

// Narrow the given type based on the given expression having the assumed boolean value. The returned type
// will be a subtype or the same type as the argument.
Type* Checker::narrowType(FlowState* f, Type* t, ast::Node* expr, bool assumeTrue) {
  // for `a?.b`, we emulate a synthetic `a !== null && a !== undefined` condition for `a`
  if (ast::isExpressionOfOptionalChainRoot(expr) ||
      (ast::isBinaryExpression(expr->parent) &&
       (expr->parent->asBinaryExpression()->operatorToken->kind == ast::Kind::QuestionQuestionToken ||
        expr->parent->asBinaryExpression()->operatorToken->kind == ast::Kind::QuestionQuestionEqualsToken) &&
       expr->parent->asBinaryExpression()->left == expr)) {
    return narrowTypeByOptionality(f, t, expr, assumeTrue);
  }
  switch (expr->kind) {
    case ast::Kind::Identifier:
      // When narrowing a reference to a const variable, non-assigned parameter, or readonly property, we inline
      // up to five levels of aliased conditional expressions that are themselves declared as const variables.
      if (!isMatchingReference(f->reference, expr) && inlineLevel_ < 5) {
        ast::Symbol* symbol = getResolvedSymbol(expr);
        if (isConstantVariable(symbol)) {
          ast::Node* declaration = symbol->valueDeclaration();
          if (declaration != nullptr && ast::isVariableDeclaration(declaration) && declaration->type() == nullptr &&
              declaration->initializer() != nullptr && isConstantReference(f->reference)) {
            inlineLevel_++;
            Type* result = narrowType(f, t, declaration->initializer(), assumeTrue);
            inlineLevel_--;
            return result;
          }
        }
      }
      [[fallthrough]];
    case ast::Kind::ThisKeyword:
    case ast::Kind::SuperKeyword:
    case ast::Kind::PropertyAccessExpression:
    case ast::Kind::ElementAccessExpression:
      return narrowTypeByTruthiness(f, t, expr, assumeTrue);
    case ast::Kind::CallExpression:
      return narrowTypeByCallExpression(f, t, expr, assumeTrue);
    case ast::Kind::ParenthesizedExpression:
    case ast::Kind::NonNullExpression:
    case ast::Kind::SatisfiesExpression:
      return narrowType(f, t, expr->expression(), assumeTrue);
    case ast::Kind::BinaryExpression:
      return narrowTypeByBinaryExpression(f, t, expr, assumeTrue);
    case ast::Kind::PrefixUnaryExpression:
      if (expr->asPrefixUnaryExpression()->operator_ == ast::Kind::ExclamationToken) {
        return narrowType(f, t, expr->asPrefixUnaryExpression()->operand, !assumeTrue);
      }
      break;
    default:
      break;
  }
  return t;
}

Type* Checker::narrowTypeByOptionality(FlowState* f, Type* t, ast::Node* expr, bool assumePresent) {
  if (isMatchingReference(f->reference, expr)) {
    return getAdjustedTypeWithFacts(t, assumePresent ? TypeFacts::NEUndefinedOrNull : TypeFacts::EQUndefinedOrNull);
  }
  if (ast::Node* access = getDiscriminantPropertyAccess(f, expr, t); access != nullptr) {
    return narrowTypeByDiscriminant(t, access, [&](Type* m) {
      return getTypeWithFacts(m, assumePresent ? TypeFacts::NEUndefinedOrNull : TypeFacts::EQUndefinedOrNull);
    });
  }
  return t;
}

Type* Checker::narrowTypeByTruthiness(FlowState* f, Type* t, ast::Node* expr, bool assumeTrue) {
  if (isMatchingReference(f->reference, expr)) {
    return getAdjustedTypeWithFacts(t, assumeTrue ? TypeFacts::Truthy : TypeFacts::Falsy);
  }
  if (strictNullChecks_ && assumeTrue && optionalChainContainsReference(expr, f->reference)) {
    t = getAdjustedTypeWithFacts(t, TypeFacts::NEUndefinedOrNull);
  }
  if (ast::Node* access = getDiscriminantPropertyAccess(f, expr, t); access != nullptr) {
    return narrowTypeByDiscriminant(
        t, access, [&](Type* m) { return getTypeWithFacts(m, assumeTrue ? TypeFacts::Truthy : TypeFacts::Falsy); });
  }
  return t;
}

Type* Checker::narrowTypeByCallExpression(FlowState* f, Type* t, ast::Node* callExpression, bool assumeTrue) {
  if (hasMatchingArgument(callExpression, f->reference)) {
    TypePredicate* predicate = nullptr;
    if (assumeTrue || !isCallChain(callExpression)) {
      if (Signature* signature = getEffectsSignature(callExpression); signature != nullptr) {
        predicate = getTypePredicateOfSignature(signature);
      }
    }
    if (predicate != nullptr &&
        (predicate->kind == TypePredicateKind::This || predicate->kind == TypePredicateKind::Identifier)) {
      return narrowTypeByTypePredicate(f, t, predicate, callExpression, assumeTrue);
    }
  }
  if (containsMissingType(t) && ast::isAccessExpression(f->reference) &&
      ast::isPropertyAccessExpression(callExpression->expression())) {
    ast::Node* callAccess = callExpression->expression();
    if (isMatchingReference(f->reference->expression(), getReferenceCandidate(callAccess->expression())) &&
        ast::isIdentifier(callAccess->name()) && callAccess->name()->text() == "hasOwnProperty" &&
        callExpression->arguments().size() == 1) {
      ast::Node* argument = callExpression->arguments()[0];
      if (std::optional<std::string> accessedName = getAccessedPropertyName(f->reference);
          accessedName.has_value() && ast::isStringLiteralLike(argument) && *accessedName == argument->text()) {
        return getTypeWithFacts(t, assumeTrue ? TypeFacts::NEUndefined : TypeFacts::EQUndefined);
      }
    }
  }
  return t;
}

Type* Checker::narrowTypeByBinaryExpression(FlowState* f, Type* t, ast::Node* node, bool assumeTrue) {
  ast::BinaryExpression* expr = node->asBinaryExpression();
  switch (expr->operatorToken->kind) {
    case ast::Kind::EqualsToken:
    case ast::Kind::BarBarEqualsToken:
    case ast::Kind::AmpersandAmpersandEqualsToken:
    case ast::Kind::QuestionQuestionEqualsToken:
      return narrowTypeByTruthiness(f, narrowType(f, t, expr->right, assumeTrue), expr->left, assumeTrue);
    case ast::Kind::EqualsEqualsToken:
    case ast::Kind::ExclamationEqualsToken:
    case ast::Kind::EqualsEqualsEqualsToken:
    case ast::Kind::ExclamationEqualsEqualsToken: {
      ast::Kind op = expr->operatorToken->kind;
      ast::Node* left = getReferenceCandidate(expr->left);
      ast::Node* right = getReferenceCandidate(expr->right);
      if (left->kind == ast::Kind::TypeOfExpression && ast::isStringLiteralLike(right)) {
        return narrowTypeByTypeof(f, t, left, op, right, assumeTrue);
      }
      if (right->kind == ast::Kind::TypeOfExpression && ast::isStringLiteralLike(left)) {
        return narrowTypeByTypeof(f, t, right, op, left, assumeTrue);
      }
      if (isMatchingReference(f->reference, left)) {
        return narrowTypeByEquality(t, op, right, assumeTrue);
      }
      if (isMatchingReference(f->reference, right)) {
        return narrowTypeByEquality(t, op, left, assumeTrue);
      }
      if (strictNullChecks_) {
        if (optionalChainContainsReference(left, f->reference)) {
          t = narrowTypeByOptionalChainContainment(f, t, op, right, assumeTrue);
        } else if (optionalChainContainsReference(right, f->reference)) {
          t = narrowTypeByOptionalChainContainment(f, t, op, left, assumeTrue);
        }
      }
      if (ast::Node* leftAccess = getDiscriminantPropertyAccess(f, left, t); leftAccess != nullptr) {
        return narrowTypeByDiscriminantProperty(t, leftAccess, op, right, assumeTrue);
      }
      if (ast::Node* rightAccess = getDiscriminantPropertyAccess(f, right, t); rightAccess != nullptr) {
        return narrowTypeByDiscriminantProperty(t, rightAccess, op, left, assumeTrue);
      }
      if (isMatchingConstructorReference(f, left)) {
        return narrowTypeByConstructor(t, op, right, assumeTrue);
      }
      if (isMatchingConstructorReference(f, right)) {
        return narrowTypeByConstructor(t, op, left, assumeTrue);
      }
      if (ast::isBooleanLiteral(right) && !ast::isAccessExpression(left)) {
        return narrowTypeByBooleanComparison(f, t, left, right, op, assumeTrue);
      }
      if (ast::isBooleanLiteral(left) && !ast::isAccessExpression(right)) {
        return narrowTypeByBooleanComparison(f, t, right, left, op, assumeTrue);
      }
      break;
    }
    case ast::Kind::InstanceOfKeyword:
      return narrowTypeByInstanceof(f, t, node, assumeTrue);
    case ast::Kind::InKeyword: {
      if (ast::isPrivateIdentifier(expr->left)) {
        return narrowTypeByPrivateIdentifierInInExpression(f, t, expr, assumeTrue);
      }
      ast::Node* target = getReferenceCandidate(expr->right);
      if (containsMissingType(t) && ast::isAccessExpression(f->reference) &&
          isMatchingReference(f->reference->expression(), target)) {
        Type* leftType = getTypeOfExpression(expr->left);
        if (isTypeUsableAsPropertyName(leftType)) {
          if (std::optional<std::string> accessedName = getAccessedPropertyName(f->reference);
              accessedName.has_value() && *accessedName == getPropertyNameFromType(leftType)) {
            return getTypeWithFacts(t, assumeTrue ? TypeFacts::NEUndefined : TypeFacts::EQUndefined);
          }
        }
      }
      if (isMatchingReference(f->reference, target)) {
        Type* leftType = getTypeOfExpression(expr->left);
        if (isTypeUsableAsPropertyName(leftType)) {
          return narrowTypeByInKeyword(f, t, leftType, assumeTrue);
        }
      }
      break;
    }
    case ast::Kind::CommaToken:
      return narrowType(f, t, expr->right, assumeTrue);
    case ast::Kind::AmpersandAmpersandToken:
      // Ordinarily we won't see && and || expressions in control flow analysis because the Binder breaks those
      // expressions down to individual conditional control flows. However, we may encounter them when analyzing
      // aliased conditional expressions.
      if (assumeTrue) {
        return narrowType(f, narrowType(f, t, expr->left, true), expr->right, true);
      } else {
        std::array<Type*, 2> parts = {narrowType(f, t, expr->left, false), narrowType(f, t, expr->right, false)};
        return getUnionType(parts);
      }
    case ast::Kind::BarBarToken:
      if (assumeTrue) {
        std::array<Type*, 2> parts = {narrowType(f, t, expr->left, true), narrowType(f, t, expr->right, true)};
        return getUnionType(parts);
      }
      return narrowType(f, narrowType(f, t, expr->left, false), expr->right, false);
    default:
      break;
  }
  return t;
}

Type* Checker::narrowTypeByEquality(Type* t, ast::Kind op, ast::Node* value, bool assumeTrue) {
  if (core::hasFlag(t->flags, TypeFlags::Any)) {
    return t;
  }
  if (op == ast::Kind::ExclamationEqualsToken || op == ast::Kind::ExclamationEqualsEqualsToken) {
    assumeTrue = !assumeTrue;
  }
  Type* valueType = getTypeOfExpression(value);
  bool doubleEquals = op == ast::Kind::EqualsEqualsToken || op == ast::Kind::ExclamationEqualsToken;
  if (core::hasFlag(valueType->flags, TypeFlags::Nullable)) {
    if (!strictNullChecks_) {
      return t;
    }
    TypeFacts facts = TypeFacts::None;
    if (doubleEquals) {
      facts = assumeTrue ? TypeFacts::EQUndefinedOrNull : TypeFacts::NEUndefinedOrNull;
    } else if (core::hasFlag(valueType->flags, TypeFlags::Null)) {
      facts = assumeTrue ? TypeFacts::EQNull : TypeFacts::NENull;
    } else {
      facts = assumeTrue ? TypeFacts::EQUndefined : TypeFacts::NEUndefined;
    }
    return getAdjustedTypeWithFacts(t, facts);
  }
  if (assumeTrue) {
    if (!doubleEquals && (core::hasFlag(t->flags, TypeFlags::Unknown) ||
                          someType(t, [this](Type* m) { return isEmptyAnonymousObjectType(m); }))) {
      if (core::hasFlag(valueType->flags, TypeFlags::Primitive | TypeFlags::NonPrimitive) ||
          isEmptyAnonymousObjectType(valueType)) {
        return valueType;
      }
      if (core::hasFlag(valueType->flags, TypeFlags::Object)) {
        return nonPrimitiveType_;
      }
    }
    if (!doubleEquals && core::hasFlag(valueType->flags, TypeFlags::Primitive) && isUniformUnionType(t)) {
      Type* regularType = getRegularTypeOfLiteralType(valueType);
      if (unionContainsType(t, regularType, false /*matchSymbol*/)) {
        return regularType;
      }
    }
    Type* filteredType = filterType(t, [&](Type* m) {
      return areTypesComparable(m, valueType) || (doubleEquals && isCoercibleUnderDoubleEquals(m, valueType));
    });
    return replacePrimitivesWithLiterals(filteredType, valueType);
  }
  if (isUnitType(valueType)) {
    if (isUniformUnionType(t)) {
      Type* filteredType = removeType(t, getRegularTypeOfLiteralType(valueType));
      if (filteredType != t) {
        return filteredType;
      }
    }
    return filterType(t, [&](Type* m) { return !(isUnitLikeType(m) && areTypesComparable(m, valueType)); });
  }
  return t;
}

Type* Checker::narrowTypeByTypeof(FlowState* f, Type* t, ast::Node* typeOfExpr, ast::Kind op, ast::Node* literal,
                                  bool assumeTrue) {
  // We have '==', '!=', '===', or !==' operator with 'typeof xxx' and string literal operands
  if (op == ast::Kind::ExclamationEqualsToken || op == ast::Kind::ExclamationEqualsEqualsToken) {
    assumeTrue = !assumeTrue;
  }
  ast::Node* target = getReferenceCandidate(typeOfExpr->expression());
  if (!isMatchingReference(f->reference, target)) {
    if (strictNullChecks_ && optionalChainContainsReference(target, f->reference) &&
        assumeTrue == (literal->text() != "undefined")) {
      t = getAdjustedTypeWithFacts(t, TypeFacts::NEUndefinedOrNull);
    }
    if (ast::Node* propertyAccess = getDiscriminantPropertyAccess(f, target, t); propertyAccess != nullptr) {
      return narrowTypeByDiscriminant(t, propertyAccess,
                                      [&](Type* m) { return narrowTypeByLiteralExpression(m, literal, assumeTrue); });
    }
    return t;
  }
  return narrowTypeByLiteralExpression(t, literal, assumeTrue);
}

Type* Checker::narrowTypeByLiteralExpression(Type* t, ast::Node* literal, bool assumeTrue) {
  if (assumeTrue) {
    return narrowTypeByTypeName(t, literal->text());
  }
  return getAdjustedTypeWithFacts(t, typeofNEFacts(literal->text()).value_or(TypeFacts::TypeofNEHostObject));
}

Type* Checker::narrowTypeByTypeName(Type* t, std::string_view typeName) {
  if (typeName == "string") {
    return narrowTypeByTypeFacts(t, stringType_, TypeFacts::TypeofEQString);
  }
  if (typeName == "number") {
    return narrowTypeByTypeFacts(t, numberType_, TypeFacts::TypeofEQNumber);
  }
  if (typeName == "bigint") {
    return narrowTypeByTypeFacts(t, bigintType_, TypeFacts::TypeofEQBigInt);
  }
  if (typeName == "boolean") {
    return narrowTypeByTypeFacts(t, booleanType_, TypeFacts::TypeofEQBoolean);
  }
  if (typeName == "symbol") {
    return narrowTypeByTypeFacts(t, esSymbolType_, TypeFacts::TypeofEQSymbol);
  }
  if (typeName == "object") {
    if (core::hasFlag(t->flags, TypeFlags::Any)) {
      return t;
    }
    std::array<Type*, 2> parts = {narrowTypeByTypeFacts(t, nonPrimitiveType_, TypeFacts::TypeofEQObject),
                                  narrowTypeByTypeFacts(t, nullType_, TypeFacts::EQNull)};
    return getUnionType(parts);
  }
  if (typeName == "function") {
    if (core::hasFlag(t->flags, TypeFlags::Any)) {
      return t;
    }
    return narrowTypeByTypeFacts(t, globalFunctionType_, TypeFacts::TypeofEQFunction);
  }
  if (typeName == "undefined") {
    return narrowTypeByTypeFacts(t, undefinedType_, TypeFacts::EQUndefined);
  }
  return narrowTypeByTypeFacts(t, nonPrimitiveType_, TypeFacts::TypeofEQHostObject);
}

Type* Checker::narrowTypeByTypeFacts(Type* t, Type* impliedType, TypeFacts facts) {
  return mapType(t, [&](Type* m) -> Type* {
    if (isTypeRelatedTo(m, impliedType, &strictSubtypeRelation_)) {
      return hasTypeFacts(m, facts) ? m : neverType_;
    }
    if (isTypeSubtypeOf(impliedType, m)) {
      return impliedType;
    }
    if (hasTypeFacts(m, facts)) {
      std::array<Type*, 2> parts = {m, impliedType};
      return getIntersectionType(parts);
    }
    return neverType_;
  });
}

Type* Checker::narrowTypeByDiscriminantProperty(Type* t, ast::Node* access, ast::Kind op, ast::Node* value,
                                                bool assumeTrue) {
  if ((op == ast::Kind::EqualsEqualsEqualsToken || op == ast::Kind::ExclamationEqualsEqualsToken) &&
      core::hasFlag(t->flags, TypeFlags::Union)) {
    std::string_view keyPropertyName = getKeyPropertyName(t);
    if (!keyPropertyName.empty()) {
      if (std::optional<std::string> accessedName = getAccessedPropertyName(access);
          accessedName.has_value() && keyPropertyName == *accessedName) {
        if (Type* candidate = getConstituentTypeForKeyType(t, getTypeOfExpression(value)); candidate != nullptr) {
          if ((assumeTrue && op == ast::Kind::EqualsEqualsEqualsToken) ||
              (!assumeTrue && op == ast::Kind::ExclamationEqualsEqualsToken)) {
            return candidate;
          }
          if (Type* propType = getTypeOfPropertyOfType(candidate, keyPropertyName);
              propType != nullptr && isUnitType(propType)) {
            return removeType(t, candidate);
          }
          return t;
        }
      }
    }
  }
  return narrowTypeByDiscriminant(t, access, [&](Type* m) { return narrowTypeByEquality(m, op, value, assumeTrue); });
}

Type* Checker::narrowTypeByDiscriminant(Type* t, ast::Node* access, core::FunctionRef<Type*(Type*)> narrow) {
  std::optional<std::string> propName = getAccessedPropertyName(access);
  if (!propName.has_value()) {
    return t;
  }
  bool optionalChain = ast::isOptionalChain(access);
  bool removeNullable =
      strictNullChecks_ && (optionalChain || isNonNullAccess(access)) && maybeTypeOfKind(t, TypeFlags::Nullable);
  Type* nonNullType = removeNullable ? getTypeWithFacts(t, TypeFacts::NEUndefinedOrNull) : t;
  Type* propType = getTypeOfPropertyOfType(nonNullType, *propName);
  if (propType == nullptr) {
    return t;
  }
  if (removeNullable && optionalChain) {
    propType = getOptionalType(propType, false);
  }
  Type* narrowedPropType = narrow(propType);
  return filterType(t, [&](Type* m) {
    Type* discriminantType = getTypeOfPropertyOrIndexSignatureOfType(m, *propName);
    if (discriminantType == nullptr) {
      discriminantType = unknownType_;
    }
    return !core::hasFlag(discriminantType->flags, TypeFlags::Never) &&
           !core::hasFlag(narrowedPropType->flags, TypeFlags::Never) &&
           areTypesComparable(narrowedPropType, discriminantType);
  });
}

bool Checker::isMatchingConstructorReference(FlowState* f, ast::Node* expr) {
  ast::Node* name = nullptr;
  if (ast::isPropertyAccessExpression(expr)) {
    name = expr->name();
  } else if (ast::isElementAccessExpression(expr) &&
             ast::isStringLiteralLike(expr->asElementAccessExpression()->argumentExpression)) {
    name = expr->asElementAccessExpression()->argumentExpression;
  }
  return name != nullptr && name->text() == "constructor" && isMatchingReference(f->reference, expr->expression());
}

Type* Checker::narrowTypeByConstructor(Type* t, ast::Kind op, ast::Node* identifier, bool assumeTrue) {
  // Do not narrow when checking inequality.
  if ((assumeTrue && op != ast::Kind::EqualsEqualsToken && op != ast::Kind::EqualsEqualsEqualsToken) ||
      (!assumeTrue && op != ast::Kind::ExclamationEqualsToken && op != ast::Kind::ExclamationEqualsEqualsToken)) {
    return t;
  }
  // Get the type of the constructor identifier expression, if it is not a function then do not narrow.
  Type* identifierType = getTypeOfExpression(identifier);
  if (!isFunctionType(identifierType) && !isConstructorType(identifierType)) {
    return t;
  }
  // Get the prototype property of the type identifier so we can find out its type.
  ast::Symbol* prototypeProperty = getPropertyOfType(identifierType, "prototype");
  if (prototypeProperty == nullptr) {
    return t;
  }
  // Get the type of the prototype, if it is undefined, or the global `Object` or `Function` types then do not narrow.
  Type* prototypeType = getTypeOfSymbol(prototypeProperty);
  Type* candidate = !isTypeAny(prototypeType) ? prototypeType : nullptr;
  if (candidate == nullptr || candidate == globalObjectType_ || candidate == globalFunctionType_) {
    return t;
  }
  // If the type that is being narrowed is `any` then just return the `candidate` type since every type is a subtype of
  // `any`.
  if (isTypeAny(t)) {
    return candidate;
  }
  // Filter out types that are not considered to be "constructed by" the `candidate` type.
  return filterType(t, [&](Type* m) { return isConstructedBy(m, candidate); });
}

bool Checker::isConstructedBy(Type* source, Type* target) {
  // If either the source or target type are a class type then we need to check that they are the same exact type.
  // This is because you may have a class `A` that defines some set of properties, and another class `B`
  // that defines the same set of properties as class `A`, in that case they are structurally the same
  // type, but when you do something like `instanceOfA.constructor === B` it will return false.
  if ((core::hasFlag(source->flags, TypeFlags::Object) && core::hasFlag(source->objectFlags, ObjectFlags::Class)) ||
      (core::hasFlag(target->flags, TypeFlags::Object) && core::hasFlag(target->objectFlags, ObjectFlags::Class))) {
    return source->symbol == target->symbol;
  }
  // For all other types just check that the `source` type is a subtype of the `target` type.
  return isTypeSubtypeOf(source, target);
}

Type* Checker::narrowTypeByBooleanComparison(FlowState* f, Type* t, ast::Node* expr, ast::Node* boolValue, ast::Kind op,
                                             bool assumeTrue) {
  assumeTrue = (assumeTrue != (boolValue->kind == ast::Kind::TrueKeyword)) !=
               (op != ast::Kind::ExclamationEqualsEqualsToken && op != ast::Kind::ExclamationEqualsToken);
  return narrowType(f, t, expr, assumeTrue);
}

Type* Checker::narrowTypeByInstanceof(FlowState* f, Type* t, ast::Node* node, bool assumeTrue) {
  ast::BinaryExpression* expr = node->asBinaryExpression();
  ast::Node* left = getReferenceCandidate(expr->left);
  if (!isMatchingReference(f->reference, left)) {
    if (assumeTrue && strictNullChecks_ && optionalChainContainsReference(left, f->reference)) {
      return getAdjustedTypeWithFacts(t, TypeFacts::NEUndefinedOrNull);
    }
    return t;
  }
  ast::Node* right = expr->right;
  Type* rightType = getTypeOfExpression(right);
  if (!isTypeDerivedFrom(rightType, globalObjectType_)) {
    return t;
  }
  // if the right-hand side has an object type with a custom `[Symbol.hasInstance]` method, and that method
  // has a type predicate, use the type predicate to perform narrowing. This allows normal `object` types to
  // participate in `instanceof`, as per Step 2 of https://tc39.es/ecma262/#sec-instanceofoperator.
  TypePredicate* predicate = nullptr;
  if (Signature* signature = getEffectsSignature(node); signature != nullptr) {
    predicate = getTypePredicateOfSignature(signature);
  }
  if (predicate != nullptr && predicate->kind == TypePredicateKind::Identifier && predicate->parameterIndex == 0) {
    return getNarrowedType(t, predicate->t, assumeTrue, true /*checkDerived*/);
  }
  if (!isTypeDerivedFrom(rightType, globalFunctionType_)) {
    return t;
  }
  Type* instanceType = mapType(rightType, [this](Type* m) { return getInstanceType(m); });
  // Don't narrow from `any` if the target type is exactly `Object` or `Function`, and narrow
  // in the false branch only if the target is a non-empty object type.
  if ((isTypeAny(t) && (instanceType == globalObjectType_ || instanceType == globalFunctionType_)) ||
      (!assumeTrue &&
       !(core::hasFlag(instanceType->flags, TypeFlags::Object) && !isEmptyAnonymousObjectType(instanceType)))) {
    return t;
  }
  return getNarrowedType(t, instanceType, assumeTrue, true /*checkDerived*/);
}

Type* Checker::getNarrowedType(Type* t, Type* candidate, bool assumeTrue, bool checkDerived) {
  if (!core::hasFlag(t->flags, TypeFlags::Union)) {
    return getNarrowedTypeWorker(t, candidate, assumeTrue, checkDerived);
  }
  NarrowedTypeKey key{t->id, candidate->id, assumeTrue, checkDerived};
  if (auto it = narrowedTypes_.find(key); it != narrowedTypes_.end()) {
    return it->second;
  }
  Type* narrowedType = getNarrowedTypeWorker(t, candidate, assumeTrue, checkDerived);
  narrowedTypes_[key] = narrowedType;
  return narrowedType;
}

Type* Checker::getNarrowedTypeWorker(Type* t, Type* candidate, bool assumeTrue, bool checkDerived) {
  if (!assumeTrue) {
    if (t == candidate) {
      return neverType_;
    }
    if (checkDerived) {
      return filterType(t, [&](Type* m) { return !isTypeDerivedFrom(m, candidate); });
    }
    if (core::hasFlag(t->flags, TypeFlags::Unknown)) {
      t = unknownUnionType_;
    }
    Type* trueType = getNarrowedType(t, candidate, true /*assumeTrue*/, false /*checkDerived*/);
    return recombineUnknownType(filterType(t, [&](Type* m) { return !isTypeSubsetOf(m, trueType); }));
  }
  if (core::hasFlag(t->flags, TypeFlags::AnyOrUnknown)) {
    return candidate;
  }
  if (t == candidate) {
    return candidate;
  }
  // We first attempt to filter the current type, narrowing constituents as appropriate and removing
  // constituents that are unrelated to the candidate.
  std::string_view keyPropertyName;
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    keyPropertyName = getKeyPropertyName(t);
  }
  Type* narrowedType = mapType(candidate, [&](Type* n) -> Type* {
    // If a discriminant property is available, use that to reduce the type.
    Type* matching = t;
    if (!keyPropertyName.empty()) {
      if (Type* discriminant = getTypeOfPropertyOfType(n, keyPropertyName); discriminant != nullptr) {
        if (Type* constituent = getConstituentTypeForKeyType(t, discriminant); constituent != nullptr) {
          matching = constituent;
        }
      }
    }
    // For each constituent t in the current type, if t and c are directly related, pick the most
    // specific of the two. When t and c are related in both directions, we prefer c for type predicates
    // because that is the asserted type, but t for `instanceof` because generics aren't reflected in
    // prototype object types.
    Type* directlyRelated = nullptr;
    if (checkDerived) {
      directlyRelated = mapType(matching, [&](Type* m) -> Type* {
        if (isTypeDerivedFrom(m, n)) {
          return m;
        }
        if (isTypeDerivedFrom(n, m)) {
          return n;
        }
        return neverType_;
      });
    } else {
      directlyRelated = mapType(matching, [&](Type* m) -> Type* {
        if (isTypeStrictSubtypeOf(m, n)) {
          return m;
        }
        if (isTypeStrictSubtypeOf(n, m)) {
          return n;
        }
        if (isTypeSubtypeOf(m, n)) {
          return m;
        }
        if (isTypeSubtypeOf(n, m)) {
          return n;
        }
        return neverType_;
      });
    }
    if (!core::hasFlag(directlyRelated->flags, TypeFlags::Never)) {
      return directlyRelated;
    }
    // If no constituents are directly related, create intersections for any generic constituents that
    // are related by constraint.
    return mapType(t, [&](Type* m) -> Type* {
      if (maybeTypeOfKind(m, TypeFlags::Instantiable)) {
        Type* constraint = getBaseConstraintOfType(m);
        if (constraint == nullptr) {
          constraint = unknownType_;
        }
        if (checkDerived ? isTypeDerivedFrom(n, constraint) : isTypeSubtypeOf(n, constraint)) {
          std::array<Type*, 2> parts = {m, n};
          return getIntersectionType(parts);
        }
      }
      return neverType_;
    });
  });
  // If filtering produced a non-empty type, return that. Otherwise, pick the most specific of the two
  // based on assignability, or as a last resort produce an intersection.
  if (!core::hasFlag(narrowedType->flags, TypeFlags::Never)) {
    return narrowedType;
  }
  if (isTypeSubtypeOf(candidate, t)) {
    return candidate;
  }
  if (isTypeAssignableTo(t, candidate)) {
    return t;
  }
  if (isTypeAssignableTo(candidate, t)) {
    return candidate;
  }
  std::array<Type*, 2> parts = {t, candidate};
  return getIntersectionType(parts);
}

Type* Checker::getInstanceType(Type* constructorType) {
  Type* prototypePropertyType = getTypeOfPropertyOfType(constructorType, "prototype");
  if (prototypePropertyType != nullptr && !isTypeAny(prototypePropertyType)) {
    return prototypePropertyType;
  }
  auto constructSignatures = getSignaturesOfType(constructorType, SignatureKind::Construct);
  if (!constructSignatures.empty()) {
    std::vector<Type*> types;
    types.reserve(constructSignatures.size());
    for (Signature* signature : constructSignatures) {
      types.push_back(getReturnTypeOfSignature(getErasedSignature(signature)));
    }
    return getUnionType(types);
  }
  // We use the empty object type to indicate we don't know the type of objects created by
  // this constructor function.
  return emptyObjectType_;
}

Type* Checker::narrowTypeByPrivateIdentifierInInExpression(FlowState* f, Type* t, ast::BinaryExpression* expr,
                                                           bool assumeTrue) {
  ast::Node* target = getReferenceCandidate(expr->right);
  if (!isMatchingReference(f->reference, target)) {
    return t;
  }
  ast::Symbol* symbol = getSymbolForPrivateIdentifierExpression(expr->left);
  if (symbol == nullptr) {
    return t;
  }
  ast::Symbol* classSymbol = symbol->parent();
  Type* targetType = ast::hasStaticModifier(symbol->valueDeclaration()) ? getTypeOfSymbol(classSymbol)
                                                                        : getDeclaredTypeOfSymbol(classSymbol);
  return getNarrowedType(t, targetType, assumeTrue, true /*checkDerived*/);
}

Type* Checker::narrowTypeByInKeyword(FlowState* /*f*/, Type* t, Type* nameType, bool assumeTrue) {
  std::string name = getPropertyNameFromType(nameType);
  bool isKnownProperty = someType(t, [&](Type* m) { return isTypePresencePossible(m, name, true /*assumeTrue*/); });
  if (isKnownProperty) {
    // If the check is for a known property (i.e. a property declared in some constituent of
    // the target type), we filter the target type by presence of absence of the property.
    return filterType(t, [&](Type* m) { return isTypePresencePossible(m, name, assumeTrue); });
  }
  if (assumeTrue) {
    // If the check is for an unknown property, we intersect the target type with `Record<X, unknown>`,
    // where X is the name of the property.
    if (ast::Symbol* recordSymbol = getGlobalRecordSymbol(); recordSymbol != nullptr) {
      std::array<Type*, 2> typeArguments = {nameType, unknownType_};
      std::array<Type*, 2> parts = {t, getTypeAliasInstantiation(recordSymbol, typeArguments, nullptr)};
      return getIntersectionType(parts);
    }
  }
  return t;
}

bool Checker::isTypePresencePossible(Type* t, std::string_view propName, bool assumeTrue) {
  if (ast::Symbol* prop = getPropertyOfType(t, propName); prop != nullptr) {
    return core::hasFlag(prop->flags(), ast::SymbolFlags::Optional) ||
           core::hasFlag(prop->checkFlags(), ast::CheckFlags::Partial) || assumeTrue;
  }
  return getApplicableIndexInfoForName(t, propName) != nullptr || !assumeTrue;
}

Type* Checker::narrowTypeByOptionalChainContainment(FlowState* /*f*/, Type* t, ast::Kind op, ast::Node* value,
                                                    bool assumeTrue) {
  // We are in a branch of obj?.foo === value (or any one of the other equality operators). We narrow obj as follows:
  // When operator is === and type of value excludes undefined, null and undefined is removed from type of obj in true
  // branch. When operator is !== and type of value excludes undefined, null and undefined is removed from type of obj
  // in false branch. When operator is == and type of value excludes null and undefined, null and undefined is removed
  // from type of obj in true branch. When operator is != and type of value excludes null and undefined, null and
  // undefined is removed from type of obj in false branch. When operator is === and type of value is undefined, null
  // and undefined is removed from type of obj in false branch. When operator is !== and type of value is undefined,
  // null and undefined is removed from type of obj in true branch. When operator is == and type of value is null or
  // undefined, null and undefined is removed from type of obj in false branch. When operator is != and type of value
  // is null or undefined, null and undefined is removed from type of obj in true branch.
  bool equalsOperator = op == ast::Kind::EqualsEqualsToken || op == ast::Kind::EqualsEqualsEqualsToken;
  TypeFlags nullableFlags = (op == ast::Kind::EqualsEqualsToken || op == ast::Kind::ExclamationEqualsToken)
                                ? TypeFlags::Nullable
                                : TypeFlags::Undefined;
  Type* valueType = getTypeOfExpression(value);
  // Note that we include any and unknown in the exclusion test because their domain includes null and undefined.
  bool removeNullable = (equalsOperator != assumeTrue &&
                         everyType(valueType, [&](Type* m) { return core::hasFlag(m->flags, nullableFlags); })) ||
                        (equalsOperator == assumeTrue && everyType(valueType, [&](Type* m) {
                           return !core::hasFlag(m->flags, TypeFlags::AnyOrUnknown | nullableFlags);
                         }));
  if (removeNullable) {
    return getAdjustedTypeWithFacts(t, TypeFacts::NEUndefinedOrNull);
  }
  return t;
}

FlowType Checker::getTypeAtSwitchClause(FlowState* f, ast::FlowNode* flow) {
  ast::FlowSwitchClauseData* data = ast::asFlowSwitchClauseData(flow->node);
  ast::Node* expr = ast::skipParentheses(data->switchStatement->expression());
  FlowType flowType = getTypeAtFlowNode(f, flow->antecedent);
  Type* t = flowType.t;
  if (isMatchingReference(f->reference, expr)) {
    t = narrowTypeBySwitchOnDiscriminant(t, data);
  } else if (expr->kind == ast::Kind::TypeOfExpression && isMatchingReference(f->reference, expr->expression())) {
    t = narrowTypeBySwitchOnTypeOf(t, data);
  } else if (expr->kind == ast::Kind::TrueKeyword) {
    t = narrowTypeBySwitchOnTrue(f, t, data);
  } else {
    if (strictNullChecks_) {
      if (optionalChainContainsReference(expr, f->reference)) {
        t = narrowTypeBySwitchOptionalChainContainment(
            t, data, [](Type* m) { return !core::hasFlag(m->flags, TypeFlags::Undefined | TypeFlags::Never); });
      } else if (ast::isTypeOfExpression(expr) && optionalChainContainsReference(expr->expression(), f->reference)) {
        t = narrowTypeBySwitchOptionalChainContainment(t, data, [](Type* m) {
          return !(core::hasFlag(m->flags, TypeFlags::Never) ||
                   (core::hasFlag(m->flags, TypeFlags::StringLiteral) && getStringLiteralValue(m) == "undefined"));
        });
      }
    }
    if (ast::Node* access = getDiscriminantPropertyAccess(f, expr, t); access != nullptr) {
      t = narrowTypeBySwitchOnDiscriminantProperty(t, access, data);
    }
  }
  return newFlowType(t, flowType.incomplete);
}

Type* Checker::narrowTypeBySwitchOnDiscriminant(Type* t, ast::FlowSwitchClauseData* data) {
  // We only narrow if all case expressions specify
  // values with unit types, except for the case where
  // `type` is unknown. In this instance we map object
  // types to the nonPrimitive type and narrow with that.
  std::span<Type* const> switchTypes = getSwitchClauseTypes(data->switchStatement);
  if (switchTypes.empty()) {
    return t;
  }
  std::span<Type* const> clauseTypes = switchTypes.subspan(data->clauseStart, data->clauseEnd - data->clauseStart);
  bool hasDefaultClause =
      data->clauseStart == data->clauseEnd || std::ranges::find(clauseTypes, neverType_) != clauseTypes.end();
  if (core::hasFlag(t->flags, TypeFlags::Unknown) && !hasDefaultClause) {
    std::optional<std::vector<Type*>> groundClauseTypes;
    for (size_t i = 0; i < clauseTypes.size(); ++i) {
      Type* s = clauseTypes[i];
      if (core::hasFlag(s->flags, TypeFlags::Primitive | TypeFlags::NonPrimitive)) {
        if (groundClauseTypes.has_value()) {
          groundClauseTypes->push_back(s);
        }
      } else if (core::hasFlag(s->flags, TypeFlags::Object)) {
        if (!groundClauseTypes.has_value()) {
          groundClauseTypes.emplace(clauseTypes.begin(), clauseTypes.begin() + static_cast<ptrdiff_t>(i));
        }
        groundClauseTypes->push_back(nonPrimitiveType_);
      } else {
        return t;
      }
    }
    return getUnionType(groundClauseTypes.has_value() ? std::span<Type* const>(*groundClauseTypes) : clauseTypes);
  }
  Type* discriminantType = getUnionType(clauseTypes);
  Type* caseType = nullptr;
  if (core::hasFlag(discriminantType->flags, TypeFlags::Never)) {
    caseType = neverType_;
  } else {
    if (core::hasFlag(discriminantType->flags, TypeFlags::Primitive) && isUniformUnionType(t)) {
      Type* regularType = getRegularTypeOfLiteralType(discriminantType);
      if (unionContainsType(t, regularType, false /*matchSymbol*/)) {
        caseType = regularType;
      }
    }
    if (caseType == nullptr) {
      Type* filtered = filterType(t, [&](Type* m) { return areTypesComparable(discriminantType, m); });
      caseType = replacePrimitivesWithLiterals(filtered, discriminantType);
    }
  }
  if (!hasDefaultClause) {
    return caseType;
  }
  Type* defaultType = filterType(t, [&](Type* m) {
    if (!isUnitLikeType(m)) {
      return true;
    }
    Type* u = undefinedType_;
    if (!core::hasFlag(m->flags, TypeFlags::Undefined)) {
      u = getRegularTypeOfLiteralType(extractUnitType(m));
    }
    return std::ranges::none_of(switchTypes, [&](Type* st) { return isUnitType(st) && areTypesComparable(st, u); });
  });
  if (core::hasFlag(caseType->flags, TypeFlags::Never)) {
    return defaultType;
  }
  std::array<Type*, 2> parts = {caseType, defaultType};
  return getUnionType(parts);
}

Type* Checker::narrowTypeBySwitchOnTypeOf(Type* t, ast::FlowSwitchClauseData* data) {
  std::optional<std::span<const std::string_view>> witnesses = getSwitchClauseTypeOfWitnesses(data->switchStatement);
  if (!witnesses.has_value()) {
    return t;
  }
  auto clauses = data->switchStatement->asSwitchStatement()->caseBlock->asCaseBlock()->clauses->nodes;
  // Equal start and end denotes implicit fallthrough; undefined marks explicit default clause.
  auto defaultIt =
      std::ranges::find_if(clauses, [](ast::Node* clause) { return clause->kind == ast::Kind::DefaultClause; });
  int32_t defaultIndex = defaultIt == clauses.end() ? -1 : static_cast<int32_t>(defaultIt - clauses.begin());
  int32_t clauseStart = data->clauseStart;
  int32_t clauseEnd = data->clauseEnd;
  bool hasDefaultClause = clauseStart == clauseEnd || (defaultIndex >= clauseStart && defaultIndex < clauseEnd);
  if (hasDefaultClause) {
    // In the default clause we filter constituents down to those that are not-equal to all handled cases.
    TypeFacts notEqualFacts = getNotEqualFactsFromTypeofSwitch(clauseStart, clauseEnd, *witnesses);
    return filterType(t, [&](Type* m) { return getTypeFacts(m, notEqualFacts) == notEqualFacts; });
  }
  // In the non-default cause we create a union of the type narrowed by each of the listed cases.
  std::vector<Type*> types;
  for (int32_t i = clauseStart; i < clauseEnd; ++i) {
    std::string_view text = (*witnesses)[i];
    types.push_back(!text.empty() ? narrowTypeByTypeName(t, text) : neverType_);
  }
  return getUnionType(types);
}

Type* Checker::narrowTypeBySwitchOnTrue(FlowState* f, Type* t, ast::FlowSwitchClauseData* data) {
  auto clauses = data->switchStatement->asSwitchStatement()->caseBlock->asCaseBlock()->clauses->nodes;
  auto defaultIt =
      std::ranges::find_if(clauses, [](ast::Node* clause) { return clause->kind == ast::Kind::DefaultClause; });
  int32_t defaultIndex = defaultIt == clauses.end() ? -1 : static_cast<int32_t>(defaultIt - clauses.begin());
  int32_t clauseStart = data->clauseStart;
  int32_t clauseEnd = data->clauseEnd;
  bool hasDefaultClause = clauseStart == clauseEnd || (defaultIndex >= clauseStart && defaultIndex < clauseEnd);
  // First, narrow away all of the cases that preceded this set of cases.
  for (int32_t i = 0; i < clauseStart; ++i) {
    ast::Node* clause = clauses[i];
    if (clause->kind == ast::Kind::CaseClause) {
      t = narrowType(f, t, clause->expression(), false /*assumeTrue*/);
    }
  }
  // If our current set has a default, then none the other cases were hit either.
  // There's no point in narrowing by the other cases in the set, since we can
  // get here through other paths.
  if (hasDefaultClause) {
    for (size_t i = static_cast<size_t>(clauseEnd); i < clauses.size(); ++i) {
      ast::Node* clause = clauses[i];
      if (clause->kind == ast::Kind::CaseClause) {
        t = narrowType(f, t, clause->expression(), false /*assumeTrue*/);
      }
    }
    return t;
  }
  // Now, narrow based on the cases in this set.
  std::vector<Type*> types;
  for (int32_t i = clauseStart; i < clauseEnd; ++i) {
    ast::Node* clause = clauses[i];
    types.push_back(clause->kind == ast::Kind::CaseClause ? narrowType(f, t, clause->expression(), true /*assumeTrue*/)
                                                          : neverType_);
  }
  return getUnionType(types);
}

Type* Checker::narrowTypeBySwitchOptionalChainContainment(Type* t, ast::FlowSwitchClauseData* data,
                                                          core::FunctionRef<bool(Type*)> clauseCheck) {
  bool everyClauseChecks = false;
  if (data->clauseStart != data->clauseEnd) {
    std::span<Type* const> clauseTypes =
        getSwitchClauseTypes(data->switchStatement).subspan(data->clauseStart, data->clauseEnd - data->clauseStart);
    everyClauseChecks = std::ranges::all_of(clauseTypes, [&](Type* m) { return clauseCheck(m); });
  }
  if (everyClauseChecks) {
    return getTypeWithFacts(t, TypeFacts::NEUndefinedOrNull);
  }
  return t;
}

Type* Checker::narrowTypeBySwitchOnDiscriminantProperty(Type* t, ast::Node* access, ast::FlowSwitchClauseData* data) {
  if (data->clauseStart < data->clauseEnd && core::hasFlag(t->flags, TypeFlags::Union)) {
    std::string accessedName = getAccessedPropertyName(access).value_or(std::string());
    if (!accessedName.empty() && getKeyPropertyName(t) == accessedName) {
      std::span<Type* const> clauseTypes =
          getSwitchClauseTypes(data->switchStatement).subspan(data->clauseStart, data->clauseEnd - data->clauseStart);
      std::vector<Type*> candidates;
      candidates.reserve(clauseTypes.size());
      for (Type* s : clauseTypes) {
        Type* result = getConstituentTypeForKeyType(t, s);
        candidates.push_back(result != nullptr ? result : unknownType_);
      }
      if (Type* candidate = getUnionType(candidates); candidate != unknownType_) {
        return candidate;
      }
    }
  }
  return narrowTypeByDiscriminant(t, access, [&](Type* m) { return narrowTypeBySwitchOnDiscriminant(m, data); });
}

FlowType Checker::getTypeAtFlowBranchLabel(FlowState* f, ast::FlowNode* flow, ast::FlowList* antecedents) {
  (void)flow;
  size_t antecedentStart = antecedentTypes_.size();
  bool subtypeReduction = false;
  bool seenIncomplete = false;
  ast::FlowNode* bypassFlow = nullptr;
  auto seen = [&](Type* t) {
    return std::find(antecedentTypes_.begin() + static_cast<ptrdiff_t>(antecedentStart), antecedentTypes_.end(), t) !=
           antecedentTypes_.end();
  };
  for (ast::FlowList* list = antecedents; list != nullptr; list = list->next) {
    ast::FlowNode* antecedent = list->flow;
    if (bypassFlow == nullptr && core::hasFlag(antecedent->flags, ast::FlowFlags::SwitchClause) &&
        ast::asFlowSwitchClauseData(antecedent->node)->isEmpty()) {
      // The antecedent is the bypass branch of a potentially exhaustive switch statement.
      bypassFlow = antecedent;
      continue;
    }
    FlowType flowType = getTypeAtFlowNode(f, antecedent);
    // If the type at a particular antecedent path is the declared type and the
    // reference is known to always be assigned (i.e. when declared and initial types
    // are the same), there is no reason to process more antecedents since the only
    // possible outcome is subtypes that will be removed in the final union type anyway.
    if (flowType.t == f->declaredType && f->declaredType == f->initialType) {
      antecedentTypes_.resize(antecedentStart);
      return FlowType{flowType.t, false};
    }
    if (!seen(flowType.t)) {
      antecedentTypes_.push_back(flowType.t);
    }
    // If an antecedent type is not a subset of the declared type, we need to perform
    // subtype reduction. This happens when a "foreign" type is injected into the control
    // flow using the instanceof operator or a user defined type predicate.
    if (!isTypeSubsetOf(flowType.t, f->initialType)) {
      subtypeReduction = true;
    }
    if (flowType.incomplete) {
      seenIncomplete = true;
    }
  }
  if (bypassFlow != nullptr) {
    FlowType flowType = getTypeAtFlowNode(f, bypassFlow);
    // If the bypass flow contributes a type we haven't seen yet and the switch statement
    // isn't exhaustive, process the bypass flow type. Since exhaustiveness checks increase
    // the risk of circularities, we only want to perform them when they make a difference.
    if (!core::hasFlag(flowType.t->flags, TypeFlags::Never) && !seen(flowType.t) &&
        !isExhaustiveSwitchStatement(ast::asFlowSwitchClauseData(bypassFlow->node)->switchStatement)) {
      if (flowType.t == f->declaredType && f->declaredType == f->initialType) {
        antecedentTypes_.resize(antecedentStart);
        return FlowType{flowType.t, false};
      }
      antecedentTypes_.push_back(flowType.t);
      if (!isTypeSubsetOf(flowType.t, f->initialType)) {
        subtypeReduction = true;
      }
      if (flowType.incomplete) {
        seenIncomplete = true;
      }
    }
  }
  std::vector<Type*> types(antecedentTypes_.begin() + static_cast<ptrdiff_t>(antecedentStart), antecedentTypes_.end());
  antecedentTypes_.resize(antecedentStart);
  return newFlowType(
      getUnionOrEvolvingArrayType(f, types, subtypeReduction ? UnionReduction::Subtype : UnionReduction::Literal),
      seenIncomplete);
}

// At flow control branch or loop junctions, if the type along every antecedent code path
// is an evolving array type, we construct a combined evolving array type. Otherwise we
// finalize all evolving array types.
Type* Checker::getUnionOrEvolvingArrayType(FlowState* f, std::span<Type* const> types,
                                           UnionReduction subtypeReduction) {
  if (isEvolvingArrayTypeList(types)) {
    std::vector<Type*> elementTypes;
    elementTypes.reserve(types.size());
    for (Type* t : types) {
      elementTypes.push_back(getElementTypeOfEvolvingArrayType(t));
    }
    return getEvolvingArrayType(getUnionType(elementTypes));
  }
  std::vector<Type*> finalized;
  finalized.reserve(types.size());
  for (Type* t : types) {
    finalized.push_back(finalizeEvolvingArrayType(t));
  }
  Type* result = recombineUnknownType(getUnionTypeEx(finalized, subtypeReduction, nullptr, nullptr));
  if (result != f->declaredType && core::hasFlag(result->flags & f->declaredType->flags, TypeFlags::Union) &&
      std::ranges::equal(result->types(), f->declaredType->types())) {
    return f->declaredType;
  }
  return result;
}

FlowType Checker::getTypeAtFlowLoopLabel(FlowState* f, ast::FlowNode* flow) {
  if (f->refKey.isZero()) {
    f->refKey = getFlowReferenceKey(f);
  }
  if (f->refKey == nonDottedNameCacheKey()) {
    // No cache key is generated when binding patterns are in unnarrowable situations
    return FlowType{f->declaredType, false};
  }
  FlowLoopKey key{flow, f->refKey};
  // If we have previously computed the control flow type for the reference at
  // this flow loop junction, return the cached type.
  if (auto it = flowLoopCache_.find(key); it != flowLoopCache_.end() && it->second != nullptr) {
    return FlowType{it->second, false};
  }
  // If this flow loop junction and reference are already being processed, return
  // the union of the types computed for each branch so far, marked as incomplete.
  // It is possible to see an empty array in cases where loops are nested and the
  // back edge of the outer loop reaches an inner loop that is already being analyzed.
  // In such cases we restart the analysis of the inner loop, which will then see
  // a non-empty in-process array for the outer loop and eventually terminate because
  // the first antecedent of a loop junction is always the non-looping control flow
  // path that leads to the top.
  for (const FlowLoopInfo& loopInfo : flowLoopStack_) {
    if (loopInfo.key == key && !loopInfo.types.empty()) {
      return newFlowType(getUnionOrEvolvingArrayType(f, loopInfo.types, UnionReduction::Literal), true /*incomplete*/);
    }
  }
  // Add the flow loop junction and reference to the in-process stack and analyze
  // each antecedent code path.
  std::vector<Type*> antecedentTypes;
  antecedentTypes.reserve(4);
  bool subtypeReduction = false;
  FlowType firstAntecedentType;
  for (ast::FlowList* list = flow->antecedents; list != nullptr; list = list->next) {
    FlowType flowType;
    if (firstAntecedentType.isNil()) {
      // The first antecedent of a loop junction is always the non-looping control
      // flow path that leads to the top.
      firstAntecedentType = getTypeAtFlowNode(f, list->flow);
      flowType = firstAntecedentType;
    } else {
      // All but the first antecedent are the looping control flow paths that lead
      // back to the loop junction. We track these on the flow loop stack.
      flowLoopStack_.push_back(FlowLoopInfo{key, std::vector<Type*>(antecedentTypes)});
      auto saveFlowTypeCache = std::move(flowTypeCache_);
      flowTypeCache_.clear();
      flowType = getTypeAtFlowNode(f, list->flow);
      flowTypeCache_ = std::move(saveFlowTypeCache);
      flowLoopStack_.pop_back();
      // If we see a value appear in the cache it is a sign that control flow analysis
      // was restarted and completed by checkExpressionCached. We can simply pick up
      // the resulting type and bail out.
      if (auto it = flowLoopCache_.find(key); it != flowLoopCache_.end() && it->second != nullptr) {
        return FlowType{it->second, false};
      }
    }
    if (std::ranges::find(antecedentTypes, flowType.t) == antecedentTypes.end()) {
      antecedentTypes.push_back(flowType.t);
    }
    // If an antecedent type is not a subset of the declared type, we need to perform
    // subtype reduction. This happens when a "foreign" type is injected into the control
    // flow using the instanceof operator or a user defined type predicate.
    if (!isTypeSubsetOf(flowType.t, f->initialType)) {
      subtypeReduction = true;
    }
    // If the type at a particular antecedent path is the declared type there is no
    // reason to process more antecedents since the only possible outcome is subtypes
    // that will be removed in the final union type anyway.
    if (flowType.t == f->declaredType) {
      break;
    }
  }
  // The result is incomplete if the first antecedent (the non-looping control flow path)
  // is incomplete.
  Type* result = getUnionOrEvolvingArrayType(f, antecedentTypes,
                                             subtypeReduction ? UnionReduction::Subtype : UnionReduction::Literal);
  if (firstAntecedentType.incomplete) {
    return newFlowType(result, true /*incomplete*/);
  }
  flowLoopCache_[key] = result;
  return FlowType{result, false};
}

FlowType Checker::getTypeAtFlowArrayMutation(FlowState* f, ast::FlowNode* flow) {
  if (f->declaredType == autoType_ || f->declaredType == autoArrayType_) {
    ast::Node* node = flow->node;
    ast::Node* expr =
        ast::isCallExpression(node) ? node->expression()->expression() : node->asBinaryExpression()->left->expression();
    if (isMatchingReference(f->reference, getReferenceCandidate(expr))) {
      FlowType flowType = getTypeAtFlowNode(f, flow->antecedent);
      if (core::hasFlag(flowType.t->objectFlags, ObjectFlags::EvolvingArray)) {
        Type* evolvedType = flowType.t;
        if (ast::isCallExpression(node)) {
          for (ast::Node* arg : node->arguments()) {
            evolvedType = addEvolvingArrayElementType(evolvedType, arg);
          }
        } else {
          // We must get the context free expression type so as to not recur in an uncached fashion on the LHS (which
          // causes exponential blowup in compile time)
          Type* indexType = getContextFreeTypeOfExpression(
              node->asBinaryExpression()->left->asElementAccessExpression()->argumentExpression);
          if (isTypeAssignableToKind(indexType, TypeFlags::NumberLike)) {
            evolvedType = addEvolvingArrayElementType(evolvedType, node->asBinaryExpression()->right);
          }
        }
        return newFlowType(evolvedType, flowType.incomplete);
      }
      return flowType;
    }
  }
  return FlowType{};
}

Signature* Checker::getEffectsSignature(ast::Node* node) {
  SignatureLinks* links = signatureLinks_.get(node);
  Signature* signature = loadField(links->effectsSignature);
  if (signature == nullptr) {
    Type* funcType = nullptr;
    if (ast::isBinaryExpression(node)) {
      Type* rightType = checkNonNullExpression(node->asBinaryExpression()->right);
      funcType = getSymbolHasInstanceMethodOfObjectType(rightType);
    } else if (ast::isExpressionStatement(node->parent)) {
      funcType = getTypeOfDottedName(node->expression(), nullptr);
    } else if (node->expression()->kind != ast::Kind::SuperKeyword) {
      if (ast::isOptionalChain(node)) {
        funcType = checkNonNullType(getOptionalExpressionType(checkExpression(node->expression()), node->expression()),
                                    node->expression());
      } else {
        funcType = checkNonNullExpression(node->expression());
      }
    }
    Type* apparentType = funcType != nullptr ? getApparentType(funcType) : unknownType_;
    auto signatures = getSignaturesOfType(apparentType, SignatureKind::Call);
    if (signatures.size() == 1 && signatureTypeParameters(signatures[0]).empty()) {
      signature = signatures[0];
    } else {
      bool anyEffect = false;
      for (Signature* s : signatures) {
        if (hasTypePredicateOrNeverReturnType(s)) {
          anyEffect = true;
          break;
        }
      }
      if (anyEffect) {
        signature = getResolvedSignature(node, nullptr, CheckMode::Normal);
      }
    }
    if (!(signature != nullptr && hasTypePredicateOrNeverReturnType(signature))) {
      signature = unknownSignature_;
    }
    storeField(links->effectsSignature, signature);
  }
  if (signature == unknownSignature_) {
    return nullptr;
  }
  return signature;
}

// Get the type of the `[Symbol.hasInstance]` method of an object type.
Type* Checker::getSymbolHasInstanceMethodOfObjectType(Type* t) {
  std::string hasInstancePropertyName = getPropertyNameForKnownSymbolName("hasInstance");
  if (allTypesAssignableToKind(t, TypeFlags::NonPrimitive)) {
    if (ast::Symbol* hasInstanceProperty = getPropertyOfType(t, hasInstancePropertyName);
        hasInstanceProperty != nullptr) {
      Type* hasInstancePropertyType = getTypeOfSymbol(hasInstanceProperty);
      if (hasInstancePropertyType != nullptr &&
          !getSignaturesOfType(hasInstancePropertyType, SignatureKind::Call).empty()) {
        return hasInstancePropertyType;
      }
    }
  }
  return nullptr;
}

Type* Checker::getTypeOfDottedName(ast::Node* node, ast::DiagnosticPtr diagnostic) {
  if (!core::hasFlag(node->flags, ast::NodeFlags::InWithStatement)) {
    switch (node->kind) {
      case ast::Kind::Identifier: {
        ast::Symbol* symbol = getExportSymbolOfValueSymbolIfExported(getResolvedSymbol(node));
        return getExplicitTypeOfSymbol(symbol, diagnostic);
      }
      case ast::Kind::ThisKeyword:
        return getExplicitThisType(node);
      case ast::Kind::SuperKeyword:
        return checkSuperExpression(node);
      case ast::Kind::PropertyAccessExpression: {
        Type* t = getTypeOfDottedName(node->expression(), diagnostic);
        if (t != nullptr) {
          ast::Node* name = node->name();
          ast::Symbol* prop = nullptr;
          if (ast::isPrivateIdentifier(name)) {
            if (t->symbol != nullptr) {
              prop = getPropertyOfType(t, binder::getSymbolNameForPrivateIdentifier(t->symbol, name->text()));
            }
          } else {
            prop = getPropertyOfType(t, name->text());
          }
          if (prop != nullptr) {
            return getExplicitTypeOfSymbol(prop, diagnostic);
          }
        }
        break;
      }
      case ast::Kind::ParenthesizedExpression:
        return getTypeOfDottedName(node->expression(), diagnostic);
      default:
        break;
    }
  }
  return nullptr;
}

Type* Checker::getExplicitTypeOfSymbol(ast::Symbol* symbol, ast::DiagnosticPtr diagnostic) {
  if (symbol == nullptr) {
    return nullptr;
  }
  symbol = resolveSymbol(symbol);
  if (!resolvingExplicitTypeOfSymbol_.insert(symbol).second) {
    return nullptr;
  }
  struct Cleanup {
    ankerl::unordered_dense::set<ast::Symbol*>& set;
    ast::Symbol* sym;
    ~Cleanup() { set.erase(sym); }
  } cleanup{resolvingExplicitTypeOfSymbol_, symbol};

  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Function | ast::SymbolFlags::Method | ast::SymbolFlags::Class |
                                         ast::SymbolFlags::ValueModule)) {
    return getTypeOfSymbol(symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Variable | ast::SymbolFlags::Property)) {
    if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Mapped)) {
      const MappedSymbolLinks* mappedLinks = mappedSymbolLinks_.tryGet(symbol);
      ast::Symbol* origin = mappedLinks != nullptr ? mappedLinks->syntheticOrigin : nullptr;
      if (origin != nullptr && getExplicitTypeOfSymbol(origin, diagnostic) != nullptr) {
        return getTypeOfSymbol(symbol);
      }
    }
    ast::Node* declaration = symbol->valueDeclaration();
    if (declaration != nullptr) {
      bool hasExplicitAnn =
          ((ast::isVariableDeclaration(declaration) || ast::isPropertyDeclaration(declaration) ||
            ast::isPropertySignatureDeclaration(declaration) || ast::isParameterDeclaration(declaration)) &&
           declaration->type() != nullptr) ||
          (ast::isBinaryExpression(declaration) && ast::isFunctionLike(declaration->asBinaryExpression()->right) &&
           declaration->asBinaryExpression()->right->type() != nullptr);
      if (hasExplicitAnn) {
        return getTypeOfSymbol(symbol);
      }
      if (ast::isVariableDeclaration(declaration) && declaration->parent != nullptr &&
          declaration->parent->parent != nullptr && ast::isForOfStatement(declaration->parent->parent)) {
        ast::Node* statement = declaration->parent->parent;
        if (Type* expressionType = getTypeOfDottedName(statement->expression(), nullptr /*diagnostic*/);
            expressionType != nullptr) {
          IterationUse use = statement->asForInOrOfStatement()->awaitModifier != nullptr ? IterationUse::ForAwaitOf
                                                                                         : IterationUse::ForOf;
          return checkIteratedTypeOrElementType(use, expressionType, undefinedType_, nullptr /*errorNode*/);
        }
      }
      if (diagnostic != nullptr) {
        diagnostic->addRelatedInfo(newDiagnosticForNode(declaration, diagnostics::X_0_needs_an_explicit_type_annotation,
                                                        {symbolToString(symbol)}));
      }
    }
  }
  return nullptr;
}

bool Checker::hasTypePredicateOrNeverReturnType(Signature* sig) {
  if (getTypePredicateOfSignature(sig) != nullptr) {
    return true;
  }
  if (sig->declaration == nullptr) {
    return false;
  }
  Type* returnType = getReturnTypeFromAnnotation(sig->declaration);
  return core::hasFlag((returnType != nullptr ? returnType : unknownType_)->flags, TypeFlags::Never);
}

Type* Checker::getExplicitThisType(ast::Node* node) {
  ast::Node* container =
      ast::getThisContainer(node, false /*includeArrowFunctions*/, false /*includeClassComputedPropertyName*/);
  if (container != nullptr && ast::isFunctionLike(container)) {
    Signature* signature = getSignatureFromDeclaration(container);
    if (ast::Symbol* thisParam = signatureThisParameter(signature); thisParam != nullptr) {
      return getExplicitTypeOfSymbol(thisParam, nullptr);
    }
  }
  if (container != nullptr && container->parent != nullptr && ast::isClassLike(container->parent)) {
    ast::Symbol* symbol = getSymbolOfDeclaration(container->parent);
    if (ast::isStatic(container)) {
      return getTypeOfSymbol(symbol);
    }
    return interfaceThisType(getDeclaredTypeOfSymbol(symbol)->asInterfaceType());
  }
  return nullptr;
}

bool Checker::isFalseExpression(ast::Node* expr) {
  ast::Node* node = ast::skipParentheses(expr);
  if (node->kind == ast::Kind::FalseKeyword) {
    return true;
  }
  if (ast::isBinaryExpression(node)) {
    auto* binary = node->asBinaryExpression();
    return (binary->operatorToken->kind == ast::Kind::AmpersandAmpersandToken &&
            (isFalseExpression(binary->left) || isFalseExpression(binary->right))) ||
           (binary->operatorToken->kind == ast::Kind::BarBarToken && isFalseExpression(binary->left) &&
            isFalseExpression(binary->right));
  }
  return false;
}

// Return true if the given flow node is preceded by a 'super(...)' call in every possible code path
// leading to the node.
bool Checker::isPostSuperFlowNode(ast::FlowNode* flow, bool noCacheCheck) {
  FlowState* f = getFlowState();
  bool result = isPostSuperFlowNodeWorker(f, flow, noCacheCheck);
  putFlowState(f);
  return result;
}

bool Checker::isPostSuperFlowNodeWorker(FlowState* f, ast::FlowNode* flow, bool noCacheCheck) {
  for (;;) {
    ast::FlowFlags flags = flow->flags;
    if (core::hasFlag(flags, ast::FlowFlags::Shared)) {
      if (!noCacheCheck) {
        auto it = flowNodePostSuper_.find(flow);
        if (it != flowNodePostSuper_.end()) {
          return it->second;
        }
        bool postSuper = isPostSuperFlowNodeWorker(f, flow, true /*noCacheCheck*/);
        flowNodePostSuper_[flow] = postSuper;
        return postSuper;
      }
      noCacheCheck = false;
    }
    if (core::hasFlag(flags, ast::FlowFlags::Assignment | ast::FlowFlags::Condition | ast::FlowFlags::ArrayMutation |
                                 ast::FlowFlags::SwitchClause)) {
      flow = flow->antecedent;
    } else if (core::hasFlag(flags, ast::FlowFlags::Call)) {
      if (flow->node->expression()->kind == ast::Kind::SuperKeyword) {
        return true;
      }
      flow = flow->antecedent;
    } else if (core::hasFlag(flags, ast::FlowFlags::BranchLabel)) {
      for (ast::FlowList* list = getBranchLabelAntecedents(flow, f->reduceLabels); list != nullptr; list = list->next) {
        if (!isPostSuperFlowNodeWorker(f, list->flow, false /*noCacheCheck*/)) {
          return false;
        }
      }
      return true;
    } else if (core::hasFlag(flags, ast::FlowFlags::LoopLabel)) {
      // A loop is post-super if the control flow path that leads to the top is post-super.
      flow = flow->antecedents->flow;
    } else if (core::hasFlag(flags, ast::FlowFlags::ReduceLabel)) {
      f->reduceLabels.push_back(ast::asFlowReduceLabelData(flow->node));
      bool result = isPostSuperFlowNodeWorker(f, flow->antecedent, false /*noCacheCheck*/);
      f->reduceLabels.pop_back();
      return result;
    } else {
      // Unreachable nodes are considered post-super to silence errors
      return core::hasFlag(flags, ast::FlowFlags::Unreachable);
    }
  }
}

// Check if a parameter, catch variable, or mutable local variable is definitely assigned anywhere
bool Checker::isSymbolAssignedDefinitely(ast::Symbol* symbol) {
  ensureAssignmentsMarked(symbol);
  const MarkedAssignmentSymbolLinks* links = markedAssignmentSymbolLinks_.tryGet(symbol);
  return links != nullptr && links->hasDefiniteAssignment;
}

// Check if a parameter, catch variable, or mutable local variable is assigned anywhere
bool Checker::isSymbolAssigned(ast::Symbol* symbol) {
  ensureAssignmentsMarked(symbol);
  const MarkedAssignmentSymbolLinks* links = markedAssignmentSymbolLinks_.tryGet(symbol);
  return links != nullptr && links->lastAssignmentPos != 0;
}

// Return true if there are no assignments to the given symbol or if the given location
// is past the last assignment to the symbol.
bool Checker::isPastLastAssignment(ast::Symbol* symbol, ast::Node* location) {
  ensureAssignmentsMarked(symbol);
  const MarkedAssignmentSymbolLinks* links = markedAssignmentSymbolLinks_.tryGet(symbol);
  int32_t lastAssignmentPos = links != nullptr ? links->lastAssignmentPos : 0;
  return lastAssignmentPos == 0 || (location != nullptr && lastAssignmentPos < location->pos());
}

void Checker::ensureAssignmentsMarked(ast::Symbol* symbol) {
  ast::Node* parent =
      ast::findAncestor(symbol->valueDeclaration(), [](ast::Node* n) { return ast::isFunctionOrSourceFile(n); });
  if (parent == nullptr) {
    return;
  }
  NodeLinks* links = nodeLinks_.get(parent);
  if (!core::hasFlag(links->flags, NodeCheckFlags::AssignmentsMarked)) {
    links->flags |= NodeCheckFlags::AssignmentsMarked;
    if (!hasParentWithAssignmentsMarked(parent)) {
      markNodeAssignmentsWorker(parent);
    }
  }
}

bool Checker::hasParentWithAssignmentsMarked(ast::Node* node) {
  return ast::findAncestor(node->parent, [this](ast::Node* n) {
           if (!ast::isFunctionOrSourceFile(n)) {
             return false;
           }
           const NodeLinks* links = nodeLinks_.tryGet(n);
           return links != nullptr && core::hasFlag(links->flags, NodeCheckFlags::AssignmentsMarked);
         }) != nullptr;
}

// For all assignments within the given root node, record the last assignment source position for all
// referenced parameters and mutable local variables. When assignments occur in nested functions  or
// references occur in export specifiers, record math.MaxInt32 as the assignment position. When
// assignments occur in compound statements, record the ending source position of the compound statement
// as the assignment position (this is more conservative than full control flow analysis, but requires
// only a single walk over the AST).
bool Checker::markNodeAssignmentsWorker(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::Identifier: {
      AssignmentKind assignmentKind = getAssignmentTargetKind(node);
      if (assignmentKind != AssignmentKind::None) {
        ast::Symbol* symbol = getResolvedSymbol(node);
        if (isParameterOrMutableLocalVariable(symbol)) {
          MarkedAssignmentSymbolLinks* links = markedAssignmentSymbolLinks_.get(symbol);
          if (int32_t pos = links->lastAssignmentPos; pos == 0 || pos != std::numeric_limits<int32_t>::max()) {
            ast::Node* referencingFunction =
                ast::findAncestor(node, [](ast::Node* n) { return ast::isFunctionOrSourceFile(n); });
            ast::Node* declaringFunction = ast::findAncestor(
                symbol->valueDeclaration(), [](ast::Node* n) { return ast::isFunctionOrSourceFile(n); });
            if (referencingFunction == declaringFunction) {
              links->lastAssignmentPos = extendAssignmentPosition(node, symbol->valueDeclaration());
            } else {
              links->lastAssignmentPos = std::numeric_limits<int32_t>::max();
            }
          }
          if (assignmentKind == AssignmentKind::Definite) {
            links->hasDefiniteAssignment = true;
          }
        }
      }
      return false;
    }
    case ast::Kind::ExportSpecifier: {
      ast::ExportDeclaration* exportDeclaration = node->parent->parent->asExportDeclaration();
      ast::Node* name = node->propertyNameOrName();
      if (!node->isTypeOnly() && !exportDeclaration->isTypeOnly && exportDeclaration->moduleSpecifier == nullptr &&
          !ast::isStringLiteral(name)) {
        ast::Symbol* symbol =
            resolveEntityName(name, ast::SymbolFlags::Value, true /*ignoreErrors*/, true /*dontResolveAlias*/, nullptr);
        if (symbol != nullptr && isParameterOrMutableLocalVariable(symbol)) {
          markedAssignmentSymbolLinks_.get(symbol)->lastAssignmentPos = std::numeric_limits<int32_t>::max();
        }
      }
      return false;
    }
    case ast::Kind::InterfaceDeclaration:
    case ast::Kind::TypeAliasDeclaration:
    case ast::Kind::JSTypeAliasDeclaration:
    case ast::Kind::EnumDeclaration:
      return false;
    default:
      break;
  }
  if (ast::isTypeNode(node)) {
    return false;
  }
  return node->forEachChild([this](ast::Node* child) { return markNodeAssignmentsWorker(child); });
}

// Extend the position of the given assignment target node to the end of any intervening variable statement,
// expression statement, compound statement, or class declaration occurring between the node and the given
// declaration node.
int32_t Checker::extendAssignmentPosition(ast::Node* node, ast::Node* declaration) {
  int32_t pos = node->pos();
  while (node != nullptr && node->pos() > declaration->pos()) {
    switch (node->kind) {
      case ast::Kind::VariableStatement:
      case ast::Kind::ExpressionStatement:
      case ast::Kind::IfStatement:
      case ast::Kind::DoStatement:
      case ast::Kind::WhileStatement:
      case ast::Kind::ForStatement:
      case ast::Kind::ForInStatement:
      case ast::Kind::ForOfStatement:
      case ast::Kind::WithStatement:
      case ast::Kind::SwitchStatement:
      case ast::Kind::TryStatement:
      case ast::Kind::ClassDeclaration:
        pos = node->end();
        break;
      default:
        break;
    }
    node = node->parent;
  }
  return pos;
}

std::string Checker::getPropertyNameForKnownSymbolName(std::string_view symbolName) {
  ast::Symbol* ctorType = getGlobalESSymbolConstructorSymbolOrNil();
  if (ctorType != nullptr) {
    Type* uniqueType = getTypeOfPropertyOfType(getTypeOfSymbol(ctorType), symbolName);
    if (uniqueType != nullptr && isTypeUsableAsPropertyName(uniqueType)) {
      return getPropertyNameFromType(uniqueType);
    }
  }
  return std::string(ast::internalSymbolNamePrefix) + "@" + std::string(symbolName);
}

Type* Checker::getInitialType(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::VariableDeclaration:
      return getInitialTypeOfVariableDeclaration(node);
    case ast::Kind::BindingElement:
      return getInitialTypeOfBindingElement(node);
    default:
      core::fatal("Unhandled case in getInitialType");
  }
}

Type* Checker::getInitialTypeOfVariableDeclaration(ast::Node* node) {
  if (node->initializer() != nullptr) {
    return getTypeOfInitializer(node->initializer());
  }
  if (ast::isForInStatement(node->parent->parent)) {
    return stringType_;
  }
  if (ast::isForOfStatement(node->parent->parent)) {
    if (Type* t = checkRightHandSideOfForOf(node->parent->parent); t != nullptr) {
      return t;
    }
  }
  return errorType_;
}

Type* Checker::getTypeOfInitializer(ast::Node* node) {
  // Return the cached type if one is available. If the type of the variable was inferred
  // from its initializer, we'll already have cached the type. Otherwise we compute it now
  // without caching such that transient types are reflected.
  if (Type* cached = tryGetCachedExprType(node); cached != nullptr) {
    return cached;
  }
  return getTypeOfExpression(node);
}

Type* Checker::getInitialTypeOfBindingElement(ast::Node* node) {
  ast::Node* pattern = node->parent;
  Type* parentType = getInitialType(pattern->parent);
  Type* t = nullptr;
  if (ast::isObjectBindingPattern(pattern)) {
    t = getTypeOfDestructuredProperty(parentType, getBindingElementPropertyName(node));
  } else if (!hasDotDotDotToken(node)) {
    auto elements = pattern->elements();
    t = getTypeOfDestructuredArrayElement(parentType,
                                          static_cast<int32_t>(std::ranges::find(elements, node) - elements.begin()));
  } else {
    t = getTypeOfDestructuredSpreadExpression(parentType);
  }
  return getTypeWithDefault(t, node->initializer());
}

Type* Checker::getAssignedType(ast::Node* node) {
  ast::Node* parent = node->parent;
  switch (parent->kind) {
    case ast::Kind::ForInStatement:
      return stringType_;
    case ast::Kind::ForOfStatement:
      if (Type* t = checkRightHandSideOfForOf(parent); t != nullptr) {
        return t;
      }
      break;
    case ast::Kind::BinaryExpression:
      return getAssignedTypeOfBinaryExpression(parent);
    case ast::Kind::DeleteExpression:
      return undefinedType_;
    case ast::Kind::ArrayLiteralExpression:
      return getAssignedTypeOfArrayLiteralElement(parent, node);
    case ast::Kind::SpreadElement:
      return getAssignedTypeOfSpreadExpression(parent);
    case ast::Kind::PropertyAssignment:
      return getAssignedTypeOfPropertyAssignment(parent);
    case ast::Kind::ShorthandPropertyAssignment:
      return getAssignedTypeOfShorthandPropertyAssignment(parent);
    default:
      break;
  }
  return errorType_;
}

Type* Checker::getAssignedTypeOfBinaryExpression(ast::Node* node) {
  bool isDestructuringDefaultAssignment =
      (ast::isArrayLiteralExpression(node->parent) && isDestructuringAssignmentTarget(node->parent)) ||
      (ast::isPropertyAssignment(node->parent) && isDestructuringAssignmentTarget(node->parent->parent));
  if (isDestructuringDefaultAssignment) {
    return getTypeWithDefault(getAssignedType(node), node->asBinaryExpression()->right);
  }
  return getTypeOfExpression(node->asBinaryExpression()->right);
}

Type* Checker::getAssignedTypeOfArrayLiteralElement(ast::Node* node, ast::Node* element) {
  auto elements = node->elements();
  return getTypeOfDestructuredArrayElement(
      getAssignedType(node), static_cast<int32_t>(std::ranges::find(elements, element) - elements.begin()));
}

Type* Checker::getTypeOfDestructuredArrayElement(Type* t, int32_t index) {
  if (everyType(t, [this](Type* m) { return isTupleLikeType(m); })) {
    if (Type* elementType = getTupleElementType(t, index); elementType != nullptr) {
      return elementType;
    }
  }
  if (Type* elementType =
          checkIteratedTypeOrElementType(IterationUse::Destructuring, t, undefinedType_, nullptr /*errorNode*/);
      elementType != nullptr) {
    return includeUndefinedInIndexSignature(elementType);
  }
  return errorType_;
}

Type* Checker::includeUndefinedInIndexSignature(Type* t) {
  if (t == nullptr) {
    return nullptr;
  }
  if (core::isTrue(compilerOptions_.noUncheckedIndexedAccess)) {
    std::array<Type*, 2> parts = {t, missingType_};
    return getUnionType(parts);
  }
  return t;
}

Type* Checker::getAssignedTypeOfSpreadExpression(ast::Node* node) {
  return getTypeOfDestructuredSpreadExpression(getAssignedType(node->parent));
}

Type* Checker::getTypeOfDestructuredSpreadExpression(Type* t) {
  Type* elementType = checkIteratedTypeOrElementType(IterationUse::Destructuring, t, undefinedType_, nullptr);
  if (elementType == nullptr) {
    elementType = errorType_;
  }
  return createArrayType(elementType);
}

Type* Checker::getAssignedTypeOfPropertyAssignment(ast::Node* node) {
  return getTypeOfDestructuredProperty(getAssignedType(node->parent), node->name());
}

Type* Checker::getTypeOfDestructuredProperty(Type* t, ast::Node* name) {
  Type* nameType = getLiteralTypeFromPropertyName(name);
  if (!isTypeUsableAsPropertyName(nameType)) {
    return errorType_;
  }
  std::string text = getPropertyNameFromType(nameType);
  if (Type* propType = getTypeOfPropertyOfType(t, text); propType != nullptr) {
    return propType;
  }
  if (IndexInfo* indexInfo = getApplicableIndexInfoForName(t, text); indexInfo != nullptr) {
    return includeUndefinedInIndexSignature(indexInfo->valueType);
  }
  return errorType_;
}

Type* Checker::getAssignedTypeOfShorthandPropertyAssignment(ast::Node* node) {
  return getTypeWithDefault(getAssignedTypeOfPropertyAssignment(node),
                            node->asShorthandPropertyAssignment()->objectAssignmentInitializer);
}

bool Checker::isDestructuringAssignmentTarget(ast::Node* parent) {
  return (ast::isBinaryExpression(parent->parent) && parent->parent->asBinaryExpression()->left == parent) ||
         (ast::isForOfStatement(parent->parent) && parent->parent->initializer() == parent);
}

Type* Checker::getTypeWithDefault(Type* t, ast::Node* defaultExpression) {
  if (defaultExpression != nullptr) {
    std::array<Type*, 2> parts = {getNonUndefinedType(t), getTypeOfExpression(defaultExpression)};
    return getUnionType(parts);
  }
  return t;
}

// Remove those constituent types of declaredType to which no constituent type of assignedType is assignable.
// For example, when a variable of type number | string | boolean is assigned a value of type number | boolean,
// we remove type string.
Type* Checker::getAssignmentReducedType(Type* declaredType, Type* assignedType) {
  if (declaredType == assignedType) {
    return declaredType;
  }
  if (core::hasFlag(assignedType->flags, TypeFlags::Never)) {
    return assignedType;
  }
  uint64_t key = (uint64_t{declaredType->id} << 32) | assignedType->id;
  if (auto it = assignmentReducedTypes_.find(key); it != assignmentReducedTypes_.end()) {
    return it->second;
  }
  Type* result = getAssignmentReducedTypeWorker(declaredType, assignedType);
  assignmentReducedTypes_[key] = result;
  return result;
}

Type* Checker::getAssignmentReducedTypeWorker(Type* declaredType, Type* assignedType) {
  Type* filteredType = filterType(declaredType, [&](Type* t) { return typeMaybeAssignableTo(assignedType, t); });
  // Ensure that we narrow to fresh types if the assignment is a fresh boolean literal type.
  Type* reducedType = filteredType;
  if (core::hasFlag(assignedType->flags, TypeFlags::BooleanLiteral) && isFreshLiteralType(assignedType)) {
    reducedType = mapType(filteredType, [this](Type* m) { return getFreshTypeOfLiteralType(m); });
  }
  // Our crude heuristic produces an invalid result in some cases: see GH#26130.
  // For now, when that happens, we give up and don't narrow at all.  (This also
  // means we'll never narrow for erroneous assignments where the assigned type
  // is not assignable to the declared type.)
  if (isTypeAssignableTo(assignedType, reducedType)) {
    return reducedType;
  }
  return declaredType;
}

bool Checker::typeMaybeAssignableTo(Type* source, Type* target) {
  if (!core::hasFlag(source->flags, TypeFlags::Union)) {
    return isTypeAssignableTo(source, target);
  }
  // Quick exit when source union contains the target type
  if (containsType(source->types(), target)) {
    return true;
  }
  // Otherwise, check if any constituent type of the source union is assignable to the target type
  return std::ranges::any_of(source->types(), [&](Type* t) { return isTypeAssignableTo(t, target); });
}

ast::Node* Checker::getTypePredicateArgument(TypePredicate* predicate, ast::Node* callExpression) {
  if (predicate->kind == TypePredicateKind::Identifier || predicate->kind == TypePredicateKind::AssertsIdentifier) {
    auto arguments = callExpression->arguments();
    if (predicate->parameterIndex >= 0 && static_cast<size_t>(predicate->parameterIndex) < arguments.size()) {
      return arguments[predicate->parameterIndex];
    }
  } else {
    ast::Node* invokedExpression = ast::skipParentheses(callExpression->expression());
    if (ast::isAccessExpression(invokedExpression)) {
      return ast::skipParentheses(invokedExpression->expression());
    }
  }
  return nullptr;
}

}  // namespace tspp::checker

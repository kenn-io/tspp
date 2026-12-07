// Port of tsc/internal/checker/flow.go (basic flow reachability, assignment, and simple condition narrowing).

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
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

bool isEmptyArrayAssignmentNode(ast::Node* node) {
  if (ast::isVariableDeclaration(node) && node->initializer() != nullptr && isEmptyArrayLiteral(node->initializer())) {
    return true;
  }
  return !ast::isBindingElement(node) && node->parent != nullptr && ast::isBinaryExpression(node->parent) &&
         isEmptyArrayLiteral(node->parent->asBinaryExpression()->right);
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

  Type* resultType = evolvedType;
  if (core::hasFlag(evolvedType->objectFlags, ObjectFlags::EvolvingArray)) {
    recordNotPorted("finalizeEvolvingArrayType");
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
  for (;;) {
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
        continue;
      }
    } else if (core::hasFlag(flags, ast::FlowFlags::Call)) {
      t = getTypeAtFlowCall(f, flow);
      if (t.isNil()) {
        flow = flow->antecedent;
        continue;
      }
    } else if (core::hasFlag(flags, ast::FlowFlags::Condition)) {
      t = getTypeAtFlowCondition(f, flow);
    } else if (core::hasFlag(flags, ast::FlowFlags::SwitchClause)) {
      recordNotPorted("getTypeAtSwitchClause");
      t = FlowType{f->declaredType, false};
    } else if (core::hasFlag(flags, ast::FlowFlags::BranchLabel)) {
      ast::FlowList* antecedents = getBranchLabelAntecedents(flow, f->reduceLabels);
      if (antecedents != nullptr && antecedents->next == nullptr) {
        flow = antecedents->flow;
        continue;
      }
      std::vector<Type*> antecedentTypes;
      bool subtypeReduction = false;
      bool seenIncomplete = false;
      bool shortCircuited = false;
      for (ast::FlowList* list = antecedents; list != nullptr; list = list->next) {
        ast::FlowNode* ant = list->flow;
        if (core::hasFlag(ant->flags, ast::FlowFlags::SwitchClause)) {
          recordNotPorted("getTypeAtFlowBranchLabel.switch");
          shortCircuited = true;
          t = FlowType{f->declaredType, false};
          break;
        }
        FlowType flowType = getTypeAtFlowNode(f, ant);
        if (flowType.t == f->declaredType && f->declaredType == f->initialType) {
          shortCircuited = true;
          t = FlowType{flowType.t, false};
          break;
        }
        if (std::find(antecedentTypes.begin(), antecedentTypes.end(), flowType.t) == antecedentTypes.end()) {
          antecedentTypes.push_back(flowType.t);
        }
        bool isSubset = flowType.t == f->initialType || (core::hasFlag(f->initialType->flags, TypeFlags::Union) &&
                                                         containsType(f->initialType->types(), flowType.t));
        if (!isSubset) {
          subtypeReduction = true;
        }
        if (flowType.incomplete) {
          seenIncomplete = true;
        }
      }
      if (!shortCircuited) {
        Type* combined = getUnionTypeEx(
            antecedentTypes, subtypeReduction ? UnionReduction::Subtype : UnionReduction::Literal, nullptr, nullptr);
        t = newFlowType(combined, seenIncomplete);
      }
    } else if (core::hasFlag(flags, ast::FlowFlags::LoopLabel)) {
      if (flow->antecedents != nullptr && flow->antecedents->next == nullptr) {
        flow = flow->antecedents->flow;
        continue;
      }
      recordNotPorted("getTypeAtFlowLoopLabel");
      t = FlowType{f->declaredType, false};
    } else if (core::hasFlag(flags, ast::FlowFlags::ArrayMutation)) {
      recordNotPorted("getTypeAtFlowArrayMutation");
      flow = flow->antecedent;
      continue;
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

FlowType Checker::getTypeAtFlowAssignment(FlowState* f, ast::FlowNode* flow) {
  ast::Node* node = flow->node;
  auto getInitialOrAssignedType = [this](ast::Node* target) -> Type* {
    if (ast::isVariableDeclaration(target)) {
      if (target->initializer() != nullptr) {
        if (typeNodeLinks_.has(target->initializer())) {
          if (Type* cached = typeNodeLinks_.get(target->initializer())->resolvedType; cached != nullptr) {
            return cached;
          }
        }
        return getTypeOfExpression(target->initializer());
      }
      if (target->parent != nullptr && target->parent->parent != nullptr &&
          ast::isForInStatement(target->parent->parent)) {
        return stringType_;
      }
      recordNotPorted("getInitialTypeOfVariableDeclaration");
      return errorType_;
    }
    if (ast::isBindingElement(target)) {
      recordNotPorted("getInitialTypeOfBindingElement");
      return errorType_;
    }
    ast::Node* parent = target->parent;
    if (parent != nullptr && ast::isBinaryExpression(parent)) {
      bool isDestructuringDefault = parent->parent != nullptr && (ast::isArrayLiteralExpression(parent->parent) ||
                                                                  ast::isPropertyAssignment(parent->parent));
      if (isDestructuringDefault) {
        recordNotPorted("getAssignedTypeOfBinaryExpression.destructuring");
        return errorType_;
      }
      return getTypeOfExpression(parent->asBinaryExpression()->right);
    }
    if (parent != nullptr && ast::isForInStatement(parent)) {
      return stringType_;
    }
    if (parent != nullptr && parent->kind == ast::Kind::DeleteExpression) {
      return undefinedType_;
    }
    recordNotPorted("getAssignedType");
    return errorType_;
  };

  if (isMatchingReference(f->reference, node)) {
    if (!isReachableFlowNode(flow)) {
      return FlowType{unreachableNeverType_, false};
    }
    if (getAssignmentTargetKind(node) == AssignmentKind::Compound) {
      FlowType flowType = getTypeAtFlowNode(f, flow->antecedent);
      return newFlowType(getBaseTypeOfLiteralType(flowType.t), flowType.incomplete);
    }
    if (f->declaredType == autoType_ || f->declaredType == autoArrayType_) {
      if (isEmptyArrayAssignmentNode(node)) {
        recordNotPorted("getEvolvingArrayType");
        return FlowType{anyArrayType_, false};
      }
      Type* assignedType = getWidenedLiteralType(getInitialOrAssignedType(node));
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
      Type* assignedType = getInitialOrAssignedType(node);
      if (t == assignedType) {
        return FlowType{t, false};
      }
      if (core::hasFlag(assignedType->flags, TypeFlags::Never)) {
        return FlowType{assignedType, false};
      }
      auto typeMaybeAssignableTo = [this](Type* source, Type* target) -> bool {
        if (!core::hasFlag(source->flags, TypeFlags::Union)) {
          return isTypeAssignableTo(source, target);
        }
        if (containsType(source->types(), target)) {
          return true;
        }
        for (Type* constituent : source->types()) {
          if (isTypeAssignableTo(constituent, target)) {
            return true;
          }
        }
        return false;
      };
      Type* filteredType = filterType(t, [&](Type* member) { return typeMaybeAssignableTo(assignedType, member); });
      Type* reducedType = filteredType;
      if (core::hasFlag(assignedType->flags, TypeFlags::BooleanLiteral) && isFreshLiteralType(assignedType)) {
        reducedType = mapType(filteredType, [this](Type* m) { return getFreshTypeOfLiteralType(m); });
      }
      if (isTypeAssignableTo(assignedType, reducedType)) {
        return FlowType{reducedType, false};
      }
      return FlowType{t, false};
    }
    return FlowType{t, false};
  }
  if (containsMatchingReference(f->reference, node)) {
    if (!isReachableFlowNode(flow)) {
      return FlowType{unreachableNeverType_, false};
    }
    if (ast::isVariableDeclaration(node) && (ast::isInJSFile(node) || ast::isVarConstLike(node))) {
      ast::Node* init = node->initializer();
      if (init != nullptr && ast::isFunctionExpressionOrArrowFunction(init)) {
        return getTypeAtFlowNode(f, flow->antecedent);
      }
    }
    return FlowType{f->declaredType, false};
  }
  if (ast::isVariableDeclaration(node) && node->parent != nullptr && node->parent->parent != nullptr &&
      ast::isForInStatement(node->parent->parent)) {
    recordNotPorted("forInFlowAssignment");
    return FlowType{f->declaredType, false};
  }
  return FlowType{};
}

Type* Checker::finalizeEvolvingArrayType(Type* t) {
  if (core::hasFlag(t->objectFlags, ObjectFlags::EvolvingArray)) {
    recordNotPorted("getFinalArrayType");
  }
  return t;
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
      if (data->clauseStart == data->clauseEnd) {
        recordNotPorted("isExhaustiveSwitchStatement");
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
        recordNotPorted("narrowTypeByPrivateIdentifierInInExpression");
        return t;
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
  std::string_view text = literal->text();
  if (assumeTrue) {
    return narrowTypeByTypeName(t, text);
  }
  TypeFacts facts = TypeFacts::TypeofNEHostObject;
  if (text == "string") {
    facts = TypeFacts::TypeofNEString;
  } else if (text == "number") {
    facts = TypeFacts::TypeofNENumber;
  } else if (text == "bigint") {
    facts = TypeFacts::TypeofNEBigInt;
  } else if (text == "boolean") {
    facts = TypeFacts::TypeofNEBoolean;
  } else if (text == "symbol") {
    facts = TypeFacts::TypeofNESymbol;
  } else if (text == "undefined") {
    facts = TypeFacts::NEUndefined;
  } else if (text == "object") {
    facts = TypeFacts::TypeofNEObject;
  } else if (text == "function") {
    facts = TypeFacts::TypeofNEFunction;
  }
  return getAdjustedTypeWithFacts(t, facts);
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

Type* Checker::narrowTypeByDiscriminant(Type* t, ast::Node* access, const std::function<Type*(Type*)>& narrow) {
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

Signature* Checker::getEffectsSignature(ast::Node* node) {
  SignatureLinks* links = signatureLinks_.get(node);
  Signature* signature = links->effectsSignature;
  if (signature == nullptr) {
    Type* funcType = nullptr;
    if (ast::isBinaryExpression(node)) {
      Type* rightType = checkNonNullExpression(node->asBinaryExpression()->right);
      funcType = getSymbolHasInstanceMethodOfObjectType(rightType);
    } else if (ast::isExpressionStatement(node->parent)) {
      funcType = getTypeOfDottedName(node->expression(), nullptr);
    } else if (node->expression()->kind != ast::Kind::SuperKeyword) {
      if (ast::isOptionalChain(node)) {
        recordNotPorted("getEffectsSignature.optionalChain");
      } else {
        funcType = checkNonNullExpression(node->expression());
      }
    }
    Type* apparentType = funcType != nullptr ? getApparentType(funcType) : unknownType_;
    auto signatures = getSignaturesOfType(apparentType, SignatureKind::Call);
    if (signatures.size() == 1 && signatures[0]->typeParameters().empty()) {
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
    links->effectsSignature = signature;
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
            recordNotPorted("getTypeOfDottedName.privateIdentifier");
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
      recordNotPorted("getExplicitTypeOfSymbol.mapped");
      return nullptr;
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
        recordNotPorted("getExplicitTypeOfSymbol.forOf");
        return nullptr;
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
    if (signature->thisParameter() != nullptr) {
      return getExplicitTypeOfSymbol(signature->thisParameter(), nullptr);
    }
  }
  if (container != nullptr && container->parent != nullptr && ast::isClassLike(container->parent)) {
    ast::Symbol* symbol = getSymbolOfDeclaration(container->parent);
    if (ast::isStatic(container)) {
      return getTypeOfSymbol(symbol);
    }
    return getDeclaredTypeOfSymbol(symbol)->asInterfaceType()->thisType;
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
  return markedAssignmentSymbolLinks_.get(symbol)->hasDefiniteAssignment;
}

// Check if a parameter, catch variable, or mutable local variable is assigned anywhere
bool Checker::isSymbolAssigned(ast::Symbol* symbol) {
  ensureAssignmentsMarked(symbol);
  return markedAssignmentSymbolLinks_.get(symbol)->lastAssignmentPos != 0;
}

// Return true if there are no assignments to the given symbol or if the given location
// is past the last assignment to the symbol.
bool Checker::isPastLastAssignment(ast::Symbol* symbol, ast::Node* location) {
  ensureAssignmentsMarked(symbol);
  int32_t lastAssignmentPos = markedAssignmentSymbolLinks_.get(symbol)->lastAssignmentPos;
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
           return ast::isFunctionOrSourceFile(n) &&
                  core::hasFlag(nodeLinks_.get(n)->flags, NodeCheckFlags::AssignmentsMarked);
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

bool Checker::isDestructuringAssignmentTarget(ast::Node* parent) {
  return (ast::isBinaryExpression(parent->parent) && parent->parent->asBinaryExpression()->left == parent) ||
         (ast::isForOfStatement(parent->parent) && parent->parent->initializer() == parent);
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

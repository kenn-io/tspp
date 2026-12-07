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

bool isOptionalityConditionExpr(ast::Node* expr) {
  if (ast::isExpressionOfOptionalChainRoot(expr)) {
    return true;
  }
  if (expr->parent != nullptr && ast::isBinaryExpression(expr->parent)) {
    ast::Kind op = expr->parent->asBinaryExpression()->operatorToken->kind;
    if ((op == ast::Kind::QuestionQuestionToken || op == ast::Kind::QuestionQuestionEqualsToken) &&
        expr->parent->asBinaryExpression()->left == expr) {
      return true;
    }
  }
  return false;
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
      FlowType antType = getTypeAtFlowNode(f, flow->antecedent);
      if (core::hasFlag(antType.t->flags, TypeFlags::Never)) {
        t = antType;
      } else {
        bool assumeTrue = core::hasFlag(flags, ast::FlowFlags::TrueCondition);
        ast::Node* expr = flow->node;
        // Handle simple non-matching / direct truthiness / optionality / literal conditions cleanly;
        // recordNotPorted on complex narrowing (typeof, equality matching, calls, discriminants, etc.).
        auto narrowSimple = [this, f](auto& self, Type* ty, ast::Node* condExpr, bool isTrue) -> Type* {
          if (isOptionalityConditionExpr(condExpr)) {
            if (isMatchingReference(f->reference, condExpr)) {
              if (strictNullChecks_ && (core::hasFlag(ty->flags, TypeFlags::Unknown | TypeFlags::Instantiable) ||
                                        hasTypeFacts(ty, TypeFacts::EQUndefinedOrNull))) {
                if (core::hasFlag(ty->flags, TypeFlags::Unknown | TypeFlags::Instantiable)) {
                  recordNotPorted("getAdjustedTypeWithFacts");
                  return ty;
                }
              }
              return getTypeWithFacts(ty, isTrue ? TypeFacts::NEUndefinedOrNull : TypeFacts::EQUndefinedOrNull);
            }
            if (!ast::isAccessExpression(condExpr)) {
              return ty;
            }
            recordNotPorted("narrowTypeByOptionality");
            return ty;
          }
          switch (condExpr->kind) {
            case ast::Kind::ParenthesizedExpression:
            case ast::Kind::NonNullExpression:
            case ast::Kind::SatisfiesExpression:
              return self(self, ty, condExpr->expression(), isTrue);
            case ast::Kind::PrefixUnaryExpression:
              if (condExpr->asPrefixUnaryExpression()->operator_ == ast::Kind::ExclamationToken) {
                return self(self, ty, condExpr->asPrefixUnaryExpression()->operand, !isTrue);
              }
              return ty;
            case ast::Kind::Identifier: {
              if (isMatchingReference(f->reference, condExpr)) {
                if (strictNullChecks_ && core::hasFlag(ty->flags, TypeFlags::Unknown | TypeFlags::Instantiable)) {
                  recordNotPorted("getAdjustedTypeWithFacts");
                  return ty;
                }
                return getTypeWithFacts(ty, isTrue ? TypeFacts::Truthy : TypeFacts::Falsy);
              }
              ast::Symbol* sym = getResolvedSymbol(condExpr);
              if (sym != nullptr && isConstantVariable(sym)) {
                ast::Node* decl = sym->valueDeclaration();
                if (decl != nullptr && ast::isVariableDeclaration(decl) && decl->type() == nullptr &&
                    decl->initializer() != nullptr) {
                  recordNotPorted("narrowType.aliasedCondition");
                  return ty;
                }
              }
              return ty;
            }
            case ast::Kind::NumericLiteral:
            case ast::Kind::BigIntLiteral:
            case ast::Kind::StringLiteral:
            case ast::Kind::NoSubstitutionTemplateLiteral:
            case ast::Kind::TemplateExpression:
            case ast::Kind::RegularExpressionLiteral:
            case ast::Kind::TrueKeyword:
            case ast::Kind::FalseKeyword:
            case ast::Kind::NullKeyword:
            case ast::Kind::TypeOfExpression:
            case ast::Kind::VoidExpression:
            case ast::Kind::PostfixUnaryExpression:
              return ty;
            case ast::Kind::BinaryExpression: {
              auto* bin = condExpr->asBinaryExpression();
              ast::Kind op = bin->operatorToken->kind;
              if (op == ast::Kind::CommaToken) {
                return self(self, ty, bin->right, isTrue);
              }
              if (op == ast::Kind::EqualsToken || op == ast::Kind::BarBarEqualsToken ||
                  op == ast::Kind::AmpersandAmpersandEqualsToken || op == ast::Kind::QuestionQuestionEqualsToken ||
                  op == ast::Kind::EqualsEqualsToken || op == ast::Kind::ExclamationEqualsToken ||
                  op == ast::Kind::EqualsEqualsEqualsToken || op == ast::Kind::ExclamationEqualsEqualsToken ||
                  op == ast::Kind::InstanceOfKeyword || op == ast::Kind::InKeyword ||
                  op == ast::Kind::AmpersandAmpersandToken || op == ast::Kind::BarBarToken) {
                recordNotPorted("narrowTypeByBinaryExpression");
                return ty;
              }
              return ty;
            }
            default:
              recordNotPorted("getTypeAtFlowCondition");
              return ty;
          }
        };
        Type* narrowed = narrowSimple(narrowSimple, antType.t, expr, assumeTrue);
        t = narrowed == antType.t ? antType : newFlowType(narrowed, antType.incomplete);
      }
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
      if (ast::isPropertyAccessExpression(target)) {
        return source->name()->text() == target->name()->text() &&
               isMatchingReference(source->expression(), target->expression());
      }
      if (ast::isElementAccessExpression(target)) {
        recordNotPorted("isMatchingReference.access");
      }
      return false;
    case ast::Kind::ElementAccessExpression:
      if (!ast::isAccessExpression(target)) {
        return false;
      }
      recordNotPorted("isMatchingReference.access");
      return false;
    case ast::Kind::QualifiedName:
      if (ast::isPropertyAccessExpression(target)) {
        return source->asQualifiedName()->right->text() == target->name()->text() &&
               isMatchingReference(source->asQualifiedName()->left, target->expression());
      }
      if (ast::isElementAccessExpression(target)) {
        recordNotPorted("isMatchingReference.qualifiedName");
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

bool Checker::containsMatchingReference(ast::Node* source, ast::Node* target) {
  while (ast::isAccessExpression(source)) {
    source = source->expression();
    if (isMatchingReference(source, target)) {
      return true;
    }
  }
  return false;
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
        if (signature->declaration != nullptr && signature->declaration->type() != nullptr &&
            ast::isTypePredicateNode(signature->declaration->type())) {
          recordNotPorted("isReachableFlowNode.callPredicate");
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

FlowType Checker::getTypeAtFlowCall(FlowState* /*f*/, ast::FlowNode* flow) {
  Signature* signature = getEffectsSignature(flow->node);
  if (signature != nullptr) {
    if (signature->declaration != nullptr && signature->declaration->type() != nullptr &&
        ast::isTypePredicateNode(signature->declaration->type())) {
      recordNotPorted("getTypeAtFlowCall.predicate");
    }
    if (core::hasFlag(getReturnTypeOfSignature(signature)->flags, TypeFlags::Never)) {
      return FlowType{unreachableNeverType_, false};
    }
  }
  return FlowType{};
}

Signature* Checker::getEffectsSignature(ast::Node* node) {
  SignatureLinks* links = signatureLinks_.get(node);
  Signature* signature = links->effectsSignature;
  if (signature == nullptr) {
    Type* funcType = nullptr;
    if (ast::isBinaryExpression(node)) {
      recordNotPorted("getSymbolHasInstanceMethodOfObjectType");
    } else if (node->parent != nullptr && ast::isExpressionStatement(node->parent)) {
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
  if (sig->declaration != nullptr && sig->declaration->type() != nullptr &&
      ast::isTypePredicateNode(sig->declaration->type())) {
    recordNotPorted("getTypePredicateOfSignature");
    return true;
  }
  if (sig->declaration != nullptr) {
    Type* ret = getReturnTypeFromAnnotation(sig->declaration);
    if (ret != nullptr && core::hasFlag(ret->flags, TypeFlags::Never)) {
      return true;
    }
  }
  return false;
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

}  // namespace tspp::checker

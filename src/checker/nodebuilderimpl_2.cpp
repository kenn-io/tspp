// Go checker/nodebuilderimpl.go, part 2: mapped types, type parameter and parameter declarations, and signatures.

#include <algorithm>
#include <string>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "checker/nodebuilder.hpp"

namespace tspp::checker {

bool NodeBuilderImpl::isMappedTypeHomomorphic(Type* mapped) {
  return ch->getHomomorphicTypeVariable(mapped) != nullptr;
}

bool NodeBuilderImpl::isHomomorphicMappedTypeWithNonHomomorphicInstantiation(Type* mapped) {
  Type* target = mapped->asMappedType()->target;
  return target != nullptr && !isMappedTypeHomomorphic(mapped) && isMappedTypeHomomorphic(target);
}

ast::Node* NodeBuilderImpl::createMappedTypeNodeFromType(Type* t) {
  TSPP_ASSERT(core::hasFlag(t->flags, TypeFlags::Object), "createMappedTypeNodeFromType: not an object type");
  MappedType* mapped = t->asMappedType();
  auto* declaration = mapped->declaration->asMappedTypeNode();
  ast::Node* readonlyToken =
      declaration->readonlyToken != nullptr ? f->newToken(declaration->readonlyToken->kind) : nullptr;
  ast::Node* questionToken =
      declaration->questionToken != nullptr ? f->newToken(declaration->questionToken->kind) : nullptr;
  ast::Node* appropriateConstraintTypeNode = nullptr;
  ast::Node* newTypeVariable = nullptr;
  Type* templateType = ch->getTemplateTypeFromMappedType(t);
  Type* typeParameter = ch->getTypeParameterFromMappedType(t);

  // A mapped type without a `keyof` constraint declaration whose modifiers survive, but whose naive instantiation
  // would lose them, needs a wrapper that preserves them.
  bool needsModifierPreservingWrapper =
      !ch->isMappedTypeWithKeyofConstraintDeclaration(t) &&
      !core::hasFlag(ch->getModifiersTypeFromMappedType(t)->flags, TypeFlags::Unknown) &&
      core::hasFlag(ctx->flags, nodebuilder::Flags::GenerateNamesForShadowedTypeParams) &&
      !(core::hasFlag(ch->getConstraintTypeFromMappedType(t)->flags, TypeFlags::TypeParameter) &&
        core::hasFlag(ch->getConstraintOfTypeParameter(ch->getConstraintTypeFromMappedType(t))->flags,
                      TypeFlags::Index));

  if (ch->isMappedTypeWithKeyofConstraintDeclaration(t)) {
    // `{ [P in keyof T]: X }` keeps its top-level keyof, which keyof distribution in getConstraintTypeFromMappedType
    // may lose.
    if (core::hasFlag(ctx->flags, nodebuilder::Flags::GenerateNamesForShadowedTypeParams) &&
        isHomomorphicMappedTypeWithNonHomomorphicInstantiation(t)) {
      Type* newConstraintParam = ch->newTypeParameter(ch->newSymbol(ast::SymbolFlags::TypeParameter, "T"));
      ast::Node* name = typeParameterToName(newConstraintParam);
      Type* target = mapped->target;
      newTypeVariable = f->newTypeReferenceNode(name, nullptr);
      Type* sources[] = {ch->getTypeParameterFromMappedType(target), ch->getModifiersTypeFromMappedType(target)};
      Type* targets[] = {typeParameter, newConstraintParam};
      templateType =
          ch->instantiateType(ch->getTemplateTypeFromMappedType(target), newTypeMapper(ch->arena_, sources, targets));
    }
    ast::Node* indexTarget =
        newTypeVariable != nullptr ? newTypeVariable : typeToTypeNode(ch->getModifiersTypeFromMappedType(t));
    appropriateConstraintTypeNode = f->newTypeOperatorNode(ast::Kind::KeyOfKeyword, indexTarget);
  } else if (needsModifierPreservingWrapper) {
    // Step 1: a new type variable, which step 2 makes the constraint: `{[K in T_1]: Template}`.
    Type* newParam = ch->newTypeParameter(ch->newSymbol(ast::SymbolFlags::TypeParameter, "T"));
    ast::Node* name = typeParameterToName(newParam);
    newTypeVariable = f->newTypeReferenceNode(name, nullptr);
    appropriateConstraintTypeNode = newTypeVariable;
  } else {
    appropriateConstraintTypeNode = typeToTypeNode(ch->getConstraintTypeFromMappedType(t));
  }

  // The name type and template type nodes are in the new scope.
  Type* scopeTypeParameters[] = {ch->getTypeParameterFromMappedType(t)};
  std::function<void()> cleanup = enterNewScope(mapped->declaration, {}, scopeTypeParameters, {}, nullptr);
  ast::Node* typeParameterDeclarationNode =
      typeParameterToDeclarationWithConstraint(typeParameter, appropriateConstraintTypeNode);
  ast::Node* nameTypeNode =
      declaration->nameType != nullptr ? typeToTypeNode(ch->getNameTypeFromMappedType(t)) : nullptr;
  ast::Node* templateTypeNode = typeToTypeNode(ch->removeMissingType(
      templateType, core::hasFlag(getMappedTypeModifiers(t), MappedTypeModifiers::IncludeOptional)));
  cleanup();
  ast::Node* result = f->newMappedTypeNode(readonlyToken, typeParameterDeclarationNode, nameTypeNode, questionToken,
                                           templateTypeNode, nullptr);
  ctx->approximateLength += 10;
  emitContext->addEmitFlags(result, printer::EmitFlags::SingleLine);

  if (core::hasFlag(ctx->flags, nodebuilder::Flags::GenerateNamesForShadowedTypeParams) &&
      isHomomorphicMappedTypeWithNonHomomorphicInstantiation(t)) {
    // A homomorphic mapped type whose naive inlining is not: wrapped as
    // `SomeModifiersType extends infer U ? {..the mapped type...} : never`, so the result stays homomorphic.
    Type* rawConstraintTypeFromDeclaration =
        getTypeFromTypeNode(declaration->typeParameter->asTypeParameterDeclaration()->constraint->type(), false);
    if (rawConstraintTypeFromDeclaration != nullptr) {
      rawConstraintTypeFromDeclaration = ch->getConstraintOfTypeParameter(rawConstraintTypeFromDeclaration);
    }
    if (rawConstraintTypeFromDeclaration == nullptr) {
      rawConstraintTypeFromDeclaration = ch->unknownType_;
    }
    Type* originalConstraint = ch->instantiateType(rawConstraintTypeFromDeclaration, mapped->mapper);
    ast::Node* originalConstraintNode =
        core::hasFlag(originalConstraint->flags, TypeFlags::Unknown) ? nullptr : typeToTypeNode(originalConstraint);
    return f->newConditionalTypeNode(typeToTypeNode(ch->getModifiersTypeFromMappedType(t)),
                                     f->newInferTypeNode(f->newTypeParameterDeclaration(
                                         nullptr, f->deepCloneNode(newTypeVariable->asTypeReferenceNode()->typeName),
                                         originalConstraintNode, nullptr, nullptr)),
                                     result, f->newKeywordTypeNode(ast::Kind::NeverKeyword));
  }
  if (needsModifierPreservingWrapper) {
    // Step 3: `ConstraintType extends infer T_1 extends keyof ModifiersType ? {[K in T_1]: Template} : never`. The
    // `keyof` constraint on the infer type parameter preserves modifiers without the constraint type itself being
    // keyof-constrained.
    return f->newConditionalTypeNode(
        typeToTypeNode(ch->getConstraintTypeFromMappedType(t)),
        f->newInferTypeNode(f->newTypeParameterDeclaration(
            nullptr, f->deepCloneNode(newTypeVariable->asTypeReferenceNode()->typeName),
            f->newTypeOperatorNode(ast::Kind::KeyOfKeyword, typeToTypeNode(ch->getModifiersTypeFromMappedType(t))),
            nullptr, nullptr)),
        result, f->newKeywordTypeNode(ast::Kind::NeverKeyword));
  }
  return result;
}

ast::Node* NodeBuilderImpl::typePredicateToTypePredicateNode(TypePredicate* predicate) {
  ast::Node* assertsModifier = nullptr;
  if (predicate->kind == TypePredicateKind::AssertsIdentifier || predicate->kind == TypePredicateKind::AssertsThis) {
    assertsModifier = f->newToken(ast::Kind::AssertsKeyword);
  }
  ast::Node* parameterName = nullptr;
  if (predicate->kind == TypePredicateKind::Identifier || predicate->kind == TypePredicateKind::AssertsIdentifier) {
    parameterName = f->newIdentifier(predicate->parameterName);
    emitContext->addEmitFlags(parameterName, printer::EmitFlags::NoAsciiEscaping);
  } else {
    parameterName = f->newThisTypeNode();
  }
  ast::Node* typeNode = predicate->t != nullptr ? typeToTypeNode(predicate->t) : nullptr;
  return f->newTypePredicateNode(assertsModifier, parameterName, typeNode);
}

ast::Node* NodeBuilderImpl::typeToTypeNodeHelperWithPossibleReusableTypeNode(Type* t, ast::Node* typeNode) {
  if (t == nullptr) {
    return f->newKeywordTypeNode(ast::Kind::AnyKeyword);
  }
  if (!isActivelyExpanding() && typeNode != nullptr && getTypeFromTypeNode(typeNode, false) == t) {
    if (ast::Node* reused = tryReuseExistingNodeHelper(typeNode); reused != nullptr) {
      checkTypeExpandability(t);
      return reused;
    }
  }
  return typeToTypeNode(t);
}

ast::Node* NodeBuilderImpl::typeParameterToDeclaration(Type* parameter) {
  Type* constraint = ch->getConstraintOfTypeParameter(parameter);
  ast::Node* constraintNode = nullptr;
  if (constraint != nullptr) {
    constraintNode =
        typeToTypeNodeHelperWithPossibleReusableTypeNode(constraint, ch->getConstraintDeclaration(parameter));
  }
  return typeParameterToDeclarationWithConstraint(parameter, constraintNode);
}

std::vector<ast::Node*> NodeBuilderImpl::symbolToTypeParameterDeclarations(ast::Symbol* symbol) {
  return typeParametersToTypeParameterDeclarations(symbol);
}

std::vector<ast::Node*> NodeBuilderImpl::typeParametersToTypeParameterDeclarations(ast::Symbol* symbol) {
  ast::Symbol* targetSymbol = ch->getTargetSymbol(symbol);
  std::vector<ast::Node*> results;
  if (core::hasFlag(targetSymbol->flags(),
                    ast::SymbolFlags::Class | ast::SymbolFlags::Interface | ast::SymbolFlags::TypeAlias)) {
    for (Type* param : ch->getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(symbol)) {
      results.push_back(typeParameterToDeclaration(param));
    }
  } else if (core::hasFlag(targetSymbol->flags(), ast::SymbolFlags::Function)) {
    for (Type* param : ch->getTypeParametersFromDeclaration(symbol->valueDeclaration())) {
      results.push_back(typeParameterToDeclaration(param));
    }
  }
  return results;
}

namespace {

ast::Node* getEffectiveParameterDeclaration(ast::Symbol* symbol) {
  if (ast::Node* parameterDeclaration = ast::getDeclarationOfKind(symbol, ast::Kind::Parameter);
      parameterDeclaration != nullptr) {
    return parameterDeclaration;
  }
  if (!core::hasFlag(symbol->flags(), ast::SymbolFlags::Transient)) {
    return ast::getDeclarationOfKind(symbol, ast::Kind::JSDocParameterTag);
  }
  return nullptr;
}

}  // namespace

ast::Node* NodeBuilderImpl::symbolToParameterDeclaration(ast::Symbol* parameterSymbol, bool preserveModifierFlags) {
  ast::Node* parameterDeclaration = getEffectiveParameterDeclaration(parameterSymbol);
  Type* parameterType = ch->getTypeOfSymbol(parameterSymbol);
  ast::Node* parameterTypeNode =
      serializeTypeForDeclaration(parameterDeclaration, parameterType, parameterSymbol, true);
  ast::ModifierList* modifiers = nullptr;
  if (!core::hasFlag(ctx->flags, nodebuilder::Flags::OmitParameterModifiers) && preserveModifierFlags &&
      parameterDeclaration != nullptr && ast::canHaveModifiers(parameterDeclaration)) {
    std::vector<ast::Node*> clones;
    for (ast::Node* modifier : parameterDeclaration->modifierNodes()) {
      if (ast::isModifier(modifier)) {
        clones.push_back(f->deepCloneNode(modifier));
      }
    }
    if (!clones.empty()) {
      modifiers = f->newModifierList(clones);
    }
  }
  bool isRest = (parameterDeclaration != nullptr && isRestParameter(parameterDeclaration)) ||
                core::hasFlag(parameterSymbol->checkFlags(), ast::CheckFlags::RestParameter);
  ast::Node* dotDotDotToken = isRest ? f->newToken(ast::Kind::DotDotDotToken) : nullptr;
  ast::Node* name = parameterToParameterDeclarationName(parameterSymbol, parameterDeclaration);
  bool isOptional = (parameterDeclaration != nullptr && ch->isOptionalParameter(parameterDeclaration)) ||
                    core::hasFlag(parameterSymbol->checkFlags(), ast::CheckFlags::OptionalParameter);
  ast::Node* questionToken = isOptional ? f->newToken(ast::Kind::QuestionToken) : nullptr;
  ast::Node* parameterNode =
      f->newParameterDeclaration(modifiers, dotDotDotToken, name, questionToken, parameterTypeNode, nullptr);
  ctx->approximateLength += static_cast<int>(parameterSymbol->name().size()) + 3;
  return parameterNode;
}

ast::Node* NodeBuilderImpl::parameterToParameterDeclarationName(ast::Symbol* parameterSymbol,
                                                                ast::Node* parameterDeclaration) {
  if (parameterDeclaration == nullptr || parameterDeclaration->name() == nullptr) {
    return newIdentifier(parameterSymbol->name(), parameterSymbol);
  }
  ast::Node* name = parameterDeclaration->name();
  switch (name->kind) {
    case ast::Kind::Identifier: {
      ast::Node* cloned = f->deepCloneNode(name);
      emitContext->setEmitFlags(cloned, printer::EmitFlags::NoAsciiEscaping);
      return cloned;
    }
    case ast::Kind::QualifiedName: {
      ast::Node* cloned = f->deepCloneNode(name->asQualifiedName()->right);
      emitContext->setEmitFlags(cloned, printer::EmitFlags::NoAsciiEscaping);
      return cloned;
    }
    default:
      return cloneBindingName(name);
  }
}

// Go cloneBindingName: copies a binding pattern without its initializers, tracking late-bound computed names.
ast::Node* NodeBuilderImpl::cloneBindingName(ast::Node* node) {
  if (ast::isComputedPropertyName(node) && ch->isLateBindableName(node)) {
    trackComputedName(node->expression(), ctx->enclosingDeclaration);
  }
  ast::NodeVisitor visitor([this](ast::Node* n) { return cloneBindingName(n); }, f, {});
  ast::Node* visited = visitor.visitEachChild(node);
  if (ast::isBindingElement(visited)) {
    auto* bindingElement = visited->asBindingElement();
    visited = f->newBindingElement(bindingElement->dotDotDotToken, bindingElement->propertyName, bindingElement->name(),
                                   nullptr /*initializer*/);
  }
  if (!ast::nodeIsSynthesized(visited)) {
    visited = f->deepCloneNode(visited);
  }
  emitContext->setEmitFlags(visited, printer::EmitFlags::SingleLine | printer::EmitFlags::NoAsciiEscaping);
  return visited;
}

ast::Node* NodeBuilderImpl::serializeTypeForExpression(ast::Node* expr) {
  // Go: a shim, without node reuse.
  Type* t = ch->instantiateType(ch->getWidenedType(ch->getRegularTypeOfExpression(expr)), ctx->mapper);
  return typeToTypeNode(t);
}

ast::Node* NodeBuilderImpl::serializeInferredReturnTypeForSignature(Signature* signature, Type* returnType) {
  bool oldSuppressReportInferenceFallback = ctx->suppressReportInferenceFallback;
  ctx->suppressReportInferenceFallback = true;
  TypePredicate* typePredicate = ch->getTypePredicateOfSignature(signature);
  ast::Node* returnTypeNode = nullptr;
  if (typePredicate != nullptr) {
    TypePredicate* predicate =
        ctx->mapper != nullptr ? ch->instantiateTypePredicate(typePredicate, ctx->mapper) : typePredicate;
    returnTypeNode = typePredicateToTypePredicateNodeHelper(predicate);
  } else {
    returnTypeNode = typeToTypeNode(returnType);
  }
  ctx->suppressReportInferenceFallback = oldSuppressReportInferenceFallback;
  return returnTypeNode;
}

ast::Node* NodeBuilderImpl::typePredicateToTypePredicateNodeHelper(TypePredicate* typePredicate) {
  ast::Node* assertsModifier = nullptr;
  if (typePredicate->kind == TypePredicateKind::AssertsThis ||
      typePredicate->kind == TypePredicateKind::AssertsIdentifier) {
    assertsModifier = f->newToken(ast::Kind::AssertsKeyword);
  }
  ast::Node* parameterName = nullptr;
  if (typePredicate->kind == TypePredicateKind::Identifier ||
      typePredicate->kind == TypePredicateKind::AssertsIdentifier) {
    parameterName = newIdentifier(typePredicate->parameterName, nullptr);
    emitContext->setEmitFlags(parameterName, printer::EmitFlags::NoAsciiEscaping);
  } else {
    parameterName = f->newThisTypeNode();
  }
  ast::Node* typeNode = typePredicate->t != nullptr ? typeToTypeNode(typePredicate->t) : nullptr;
  return f->newTypePredicateNode(assertsModifier, parameterName, typeNode);
}

ast::Node* NodeBuilderImpl::signatureToSignatureDeclarationHelper(
    Signature* signature, ast::Kind kind, const SignatureToSignatureDeclarationOptions* options) {
  std::vector<ast::Node*> typeParameters;
  std::vector<ast::Node*> typeArguments;
  std::vector<ast::Symbol*> expandedParams;
  std::function<void()> cleanup = enterSignatureScope(signature, &expandedParams);
  ctx->approximateLength += 3;  // the least a signature contributes

  if (core::hasFlag(ctx->flags, nodebuilder::Flags::WriteTypeArgumentsOfSignature) && signature->target != nullptr &&
      signature->mapper != nullptr && !ch->signatureTypeParameters(signature->target).empty()) {
    for (Type* parameter : ch->signatureTypeParameters(signature->target)) {
      typeArguments.push_back(typeToTypeNode(ch->instantiateType(parameter, signature->mapper)));
    }
  } else {
    for (Type* parameter : ch->signatureTypeParameters(signature)) {
      typeParameters.push_back(typeParameterToDeclaration(parameter));
    }
  }

  std::function<void()> restoreFlags = saveRestoreFlags();
  ctx->flags &= ~nodebuilder::Flags::SuppressAnyReturnType;
  // An expanded parameter list with a variadic element before its end is not expanded.
  bool variadicInside = std::ranges::any_of(expandedParams, [&](ast::Symbol* p) {
    return p != expandedParams.back() && core::hasFlag(p->checkFlags(), ast::CheckFlags::RestParameter);
  });
  std::vector<ast::Node*> parameters;
  for (ast::Symbol* parameter : variadicInside ? std::span<ast::Symbol* const>(signature->parameters)
                                               : std::span<ast::Symbol* const>(expandedParams)) {
    parameters.push_back(symbolToParameterDeclaration(parameter, kind == ast::Kind::Constructor));
  }
  ast::Node* thisParameter = core::hasFlag(ctx->flags, nodebuilder::Flags::OmitThisParameter)
                                 ? nullptr
                                 : tryGetThisParameterDeclaration(signature);
  if (thisParameter != nullptr) {
    parameters.insert(parameters.begin(), thisParameter);
  }
  restoreFlags();

  ast::Node* returnTypeNode = serializeReturnTypeForSignature(signature, true);

  std::vector<ast::Node*> modifiers;
  if (options != nullptr) {
    modifiers = options->modifiers;
  }
  if (kind == ast::Kind::ConstructorType && core::hasFlag(signature->flags, SignatureFlags::Abstract)) {
    modifiers.push_back(f->newModifier(ast::Kind::AbstractKeyword));
  }

  ast::NodeList* paramList = f->newNodeList(parameters);
  ast::NodeList* typeParamList = typeParameters.empty() ? nullptr : f->newNodeList(typeParameters);
  ast::ModifierList* modifierList = modifiers.empty() ? nullptr : f->newModifierList(modifiers);
  ast::Node* name = options != nullptr ? options->name : nullptr;
  if (name == nullptr) {
    name = f->newIdentifier("");
  }

  ast::Node* node = nullptr;
  switch (kind) {
    case ast::Kind::CallSignature:
      node = f->newCallSignatureDeclaration(typeParamList, paramList, returnTypeNode);
      break;
    case ast::Kind::ConstructSignature:
      node = f->newConstructSignatureDeclaration(typeParamList, paramList, returnTypeNode);
      break;
    case ast::Kind::MethodSignature:
      node = f->newMethodSignatureDeclaration(modifierList, name, options != nullptr ? options->questionToken : nullptr,
                                              typeParamList, paramList, returnTypeNode);
      break;
    case ast::Kind::MethodDeclaration:
      node = f->newMethodDeclaration(modifierList, nullptr, name, nullptr, typeParamList, paramList, returnTypeNode,
                                     nullptr, nullptr);
      break;
    case ast::Kind::Constructor:
      node = f->newConstructorDeclaration(modifierList, nullptr, paramList, nullptr, nullptr, nullptr);
      break;
    case ast::Kind::GetAccessor:
      node = f->newGetAccessorDeclaration(modifierList, name, nullptr, paramList, returnTypeNode, nullptr, nullptr);
      break;
    case ast::Kind::SetAccessor:
      node = f->newSetAccessorDeclaration(modifierList, name, nullptr, paramList, nullptr, nullptr, nullptr);
      break;
    case ast::Kind::IndexSignature:
      node = f->newIndexSignatureDeclaration(modifierList, paramList, returnTypeNode);
      break;
    case ast::Kind::FunctionType:
      if (returnTypeNode == nullptr) {
        returnTypeNode = f->newTypeReferenceNode(f->newIdentifier(""), nullptr);
      }
      node = f->newFunctionTypeNode(typeParamList, paramList, returnTypeNode);
      break;
    case ast::Kind::ConstructorType:
      if (returnTypeNode == nullptr) {
        returnTypeNode = f->newTypeReferenceNode(f->newIdentifier(""), nullptr);
      }
      node = f->newConstructorTypeNode(modifierList, typeParamList, paramList, returnTypeNode);
      break;
    case ast::Kind::FunctionDeclaration:
      node = f->newFunctionDeclaration(modifierList, nullptr, name, typeParamList, paramList, returnTypeNode, nullptr,
                                       nullptr);
      break;
    case ast::Kind::FunctionExpression:
      node = f->newFunctionExpression(modifierList, nullptr, name, typeParamList, paramList, returnTypeNode, nullptr,
                                      f->newBlock(f->newNodeList({}), false));
      break;
    case ast::Kind::ArrowFunction:
      node = f->newArrowFunction(modifierList, typeParamList, paramList, returnTypeNode, nullptr, nullptr,
                                 f->newBlock(f->newNodeList({}), false));
      break;
    default:
      core::fatal("Unhandled kind in signatureToSignatureDeclarationHelper");
  }
  if (!typeArguments.empty()) {
    // The printer shows these in place of the type parameters.
    emitContext->setDisplayTypeArguments(node, f->newNodeList(typeArguments));
  }
  cleanup();
  return node;
}

ast::Node* NodeBuilderImpl::tryGetThisParameterDeclaration(Signature* signature) {
  if (ast::Symbol* thisParam = ch->signatureThisParameter(signature); thisParam != nullptr) {
    return symbolToParameterDeclaration(thisParam, false);
  }
  // Go: JSDoc @this support is still to do.
  return nullptr;
}

// Serializes a signature's return type from the syntax the pseudochecker finds when the builder may reuse it, and
// from the checker's type otherwise.
ast::Node* NodeBuilderImpl::serializeReturnTypeForSignature(Signature* signature, bool tryReuse) {
  bool suppressAny = core::hasFlag(ctx->flags, nodebuilder::Flags::SuppressAnyReturnType);
  std::function<void()> restoreFlags = saveRestoreFlags();
  if (suppressAny) {
    ctx->flags &= ~nodebuilder::Flags::SuppressAnyReturnType;  // only a top-level `any` is suppressed
  }
  ast::Node* returnTypeNode = nullptr;
  Type* returnType = nullptr;
  if (signature->declaration != nullptr && !ast::nodeIsSynthesized(signature->declaration)) {
    ast::Symbol* symbol = ch->getSymbolOfDeclaration(signature->declaration);
    if (auto it = ctx->enclosingSymbolTypes.find(symbol); it != ctx->enclosingSymbolTypes.end() && it->second) {
      returnType = it->second;
    } else {
      returnType = ch->instantiateType(ch->getReturnTypeOfSignature(signature), ctx->mapper);
    }
  } else {
    returnType = ch->getReturnTypeOfSignature(signature);
  }
  if (!(suppressAny && isTypeAny(returnType))) {
    if (!isActivelyExpanding() && tryReuse && ctx->enclosingDeclaration != nullptr &&
        signature->declaration != nullptr && !ast::nodeIsSynthesized(signature->declaration)) {
      ast::Symbol* declarationSymbol = ch->getSymbolOfDeclaration(signature->declaration);
      std::function<void()> restore = addSymbolTypeToContext(declarationSymbol, returnType);
      pseudochecker::PseudoType* pt = pc->getReturnTypeOfSignature(signature->declaration);
      if (pseudoTypeEquivalentToType(pt, returnType, false, !ctx->suppressReportInferenceFallback)) {
        // The pseudochecker knows no inferred type predicates, so a pseudo-type of `boolean` must also capture one
        // the checker infers.
        if (TypePredicate* typePredicate = ch->getTypePredicateOfSignature(signature);
            typePredicate != nullptr && !pseudoReturnTypeMatchesPredicate(pt, typePredicate)) {
          if (!ctx->suppressReportInferenceFallback) {
            ctx->tracker->reportInferenceFallback(signature->declaration);
          }
          pt = nullptr;
        }
        if (pt != nullptr) {
          returnTypeNode = pseudoTypeToNodeWithCheckerFallback(pt, returnType);
        }
      }
      restore();
    }
    if (returnTypeNode == nullptr) {
      returnTypeNode = serializeInferredReturnTypeForSignature(signature, returnType);
    }
  }
  if (returnTypeNode == nullptr && !suppressAny) {
    returnTypeNode = f->newKeywordTypeNode(ast::Kind::AnyKeyword);
  }
  restoreFlags();
  return returnTypeNode;
}

bool NodeBuilderImpl::isTriviallySerializableComputedName(ast::Node* e) {
  bool shapeGood = e != nullptr && e->name() != nullptr && ast::isComputedPropertyName(e->name()) &&
                   ast::isEntityNameExpression(e->name()->expression());
  if (!shapeGood) {
    return false;
  }
  return ch->isEntityNameVisible(e->name()->expression(), ctx->enclosingDeclaration, false).accessibility ==
         printer::SymbolAccessibility::Accessible;
}

std::vector<ast::Node*> NodeBuilderImpl::indexInfoToObjectComputedNamesOrSignatureDeclaration(IndexInfo* indexInfo,
                                                                                              ast::Node* typeNode) {
  if (!indexInfo->components.empty()) {
    // An index info from object or class computed property names is written as those names, when every component
    // is visible and has the `a.b.c` form.
    bool allComponentComputedNamesSerializable =
        ctx->enclosingDeclaration != nullptr && std::ranges::all_of(indexInfo->components, [&](ast::Node* c) {
          return isTriviallySerializableComputedName(c);
        });
    if (allComponentComputedNamesSerializable) {
      std::vector<ast::Node*> results;
      bool bailed = false;
      for (ast::Node* e : indexInfo->components) {
        if (ch->hasLateBindableName(e)) {
          continue;  // a late-bound property is written as a property
        }
        ast::Node* name = reuseNode(e->name());
        if (name == nullptr) {
          bailed = true;
          break;
        }
        // The names were checked already, but tracking paints their references as used.
        trackComputedName(e->name()->expression(), ctx->enclosingDeclaration);
        ast::ModifierList* mods = nullptr;
        if (indexInfo->isReadonly) {
          ast::Node* readonlyModifier[] = {f->newModifier(ast::Kind::ReadonlyKeyword)};
          mods = f->newModifierList(readonlyModifier);
        }
        ast::Node* postfixToken = e->postfixToken() != nullptr ? f->newToken(e->postfixToken()->kind) : nullptr;
        ast::Node* currentTypeNode =
            typeNode != nullptr ? f->deepCloneNode(typeNode) : typeToTypeNode(ch->getTypeOfSymbol(ast::nodeSymbol(e)));
        results.push_back(f->newPropertySignatureDeclaration(mods, name, postfixToken, currentTypeNode, nullptr));
      }
      if (!bailed) {
        return results;
      }
    }
  }
  return {indexInfoToIndexSignatureDeclarationHelper(indexInfo, typeNode)};
}

ast::Node* NodeBuilderImpl::indexInfoToIndexSignatureDeclarationHelper(IndexInfo* indexInfo, ast::Node* typeNode) {
  std::string name = getNameFromIndexInfo(indexInfo);
  ast::Node* indexerTypeNode = typeToTypeNode(indexInfo->keyType);
  ast::Node* indexingParameter =
      f->newParameterDeclaration(nullptr, nullptr, newIdentifier(name, nullptr), nullptr, indexerTypeNode, nullptr);
  if (typeNode == nullptr) {
    typeNode = indexInfo->valueType == nullptr ? f->newKeywordTypeNode(ast::Kind::AnyKeyword)
                                               : typeToTypeNode(indexInfo->valueType);
  }
  if (indexInfo->valueType == nullptr && !core::hasFlag(ctx->flags, nodebuilder::Flags::AllowEmptyIndexInfoType)) {
    ctx->encounteredError = true;
  }
  ctx->approximateLength += static_cast<int>(name.size()) + 4;
  ast::ModifierList* modifiers = nullptr;
  if (indexInfo->isReadonly) {
    ctx->approximateLength += 9;
    ast::Node* readonlyModifier[] = {f->newModifier(ast::Kind::ReadonlyKeyword)};
    modifiers = f->newModifierList(readonlyModifier);
  }
  ast::Node* parameters[] = {indexingParameter};
  return f->newIndexSignatureDeclaration(modifiers, f->newNodeList(parameters), typeNode);
}

namespace {

bool hasTypeAnnotation(ast::Node* declaration) {
  if (declaration == nullptr || declaration->type() == nullptr) {
    return false;
  }
  // A type alias's type is its definition, not an annotation of a value.
  return !ast::isTypeAliasDeclaration(declaration) && !ast::isJSTypeAliasDeclaration(declaration);
}

}  // namespace

// Unlike typeToTypeNode, this allows `unique symbol` for the input symbol rather than writing `typeof sym`.
// declaration is the preferred declaration to take an existing type node from (the symbol finds an annotated one
// otherwise); t is the type to write, which a reused annotation must match.
ast::Node* NodeBuilderImpl::serializeTypeForDeclaration(ast::Node* declaration, Type* t, ast::Symbol* symbol,
                                                        bool tryReuse) {
  if (declaration == nullptr && symbol != nullptr) {
    declaration = symbol->valueDeclaration();
    if (declaration == nullptr && !symbol->declarations().empty()) {
      declaration = symbol->declarations()[0];
    }
  }
  if (symbol == nullptr) {
    symbol = ch->getSymbolOfDeclaration(declaration);
  }
  if (t == nullptr) {
    if (symbol == nullptr) {
      t = ast::isVariableLike(declaration)
              ? ch->getTypeForVariableLikeDeclaration(declaration, false, CheckMode::Normal)
              : ch->errorType_;
    } else if (auto it = ctx->enclosingSymbolTypes.find(symbol);
               it != ctx->enclosingSymbolTypes.end() && it->second != nullptr) {
      t = it->second;
    } else if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Accessor) &&
               declaration->kind == ast::Kind::SetAccessor) {
      t = ch->instantiateType(ch->getWriteTypeOfSymbol(symbol), ctx->mapper);
    } else if (!core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeLiteral | ast::SymbolFlags::Signature)) {
      t = ch->instantiateType(ch->getWidenedLiteralType(ch->getTypeOfSymbol(symbol)), ctx->mapper);
    } else {
      t = ch->errorType_;
    }
  }

  bool requiresAddingUndefined =
      declaration != nullptr &&
      (ast::isParameterDeclaration(declaration) || ast::isPropertySignatureDeclaration(declaration) ||
       ast::isPropertyDeclaration(declaration)) &&
      ch->requiresAddingImplicitUndefined(declaration, symbol, ctx->enclosingDeclaration);
  if (requiresAddingUndefined && ast::isParameterDeclaration(declaration)) {
    t = ch->getOptionalType(t, false);
  }

  std::function<void()> restoreFlags = saveRestoreFlags();
  if (core::hasFlag(t->flags, TypeFlags::UniqueESSymbol) && t->symbol == symbol &&
      (ctx->enclosingDeclaration == nullptr || std::ranges::any_of(symbol->declarations(), [&](ast::Node* d) {
         return ast::getSourceFileOfNode(d) == ctx->enclosingFile;
       }))) {
    ctx->flags |= nodebuilder::Flags::AllowUniqueESSymbolType;
  }
  ast::Node* result = nullptr;
  bool reportedInferenceFallback = false;
  if (!isActivelyExpanding() && tryReuse && ctx->enclosingDeclaration != nullptr && declaration != nullptr &&
      (ast::isAccessor(declaration) || (ast::hasInferredType(declaration) && !ast::nodeIsSynthesized(declaration) &&
                                        !core::hasFlag(t->objectFlags, ObjectFlags::RequiresWidening)))) {
    std::function<void()> remove;
    if (symbol != nullptr) {
      remove = addSymbolTypeToContext(symbol, t);
    }
    pseudochecker::PseudoType* pt =
        ast::isAccessor(declaration) ? pc->getTypeOfAccessor(declaration) : pc->getTypeOfDeclaration(declaration);
    if ((pt == nullptr || pt->kind == pseudochecker::PseudoTypeKind::NoResult) &&
        ast::isBinaryExpression(declaration) && symbol != nullptr) {
      // Binary expressions take the type annotation of the first one that has one.
      for (ast::Node* decl : symbol->declarations()) {
        if (hasTypeAnnotation(decl)) {
          pt = pc->getTypeOfDeclaration(decl);
          break;
        }
      }
    }
    bool reportErrors = !ctx->suppressReportInferenceFallback;
    bool isOptionalAnnotated =
        !requiresAddingUndefined &&
        (ast::isParameterDeclaration(declaration) || ast::isPropertySignatureDeclaration(declaration) ||
         ast::isPropertyDeclaration(declaration)) &&
        isOptionalDeclaration(declaration);
    if (pseudoTypeEquivalentToType(pt, t, isOptionalAnnotated, reportErrors)) {
      // Go: an annotation that is a reference with too few type arguments should still fall back to serialization.
      Type* ptt = pseudoTypeToType(pt);
      if (ptt != nullptr && requiresAddingUndefined && containsNonMissingUndefinedType(ch, t) &&
          !containsNonMissingUndefinedType(ch, ptt)) {
        pseudochecker::PseudoType* types[] = {pt, pseudochecker::pseudoTypeUndefined};
        pt = pseudochecker::newPseudoTypeUnion(pc->arena(), types);
      }
      result = pseudoTypeToNodeWithCheckerFallback(pt, t);
    } else {
      // When the failed equivalence reported an inferred type's errors, nested errors are suppressed during the
      // fallback serialization, as pseudoTypeToNodeWithCheckerFallback does.
      reportedInferenceFallback = reportErrors && pt->kind == pseudochecker::PseudoTypeKind::Inferred &&
                                  !pt->asPseudoTypeInferred()->errorNodes.empty();
      bool shouldAddUndefined = false;
      if (requiresAddingUndefined) {
        if (Type* ptt = pseudoTypeToType(pt); ptt != nullptr) {
          shouldAddUndefined = !containsNonMissingUndefinedType(ch, ptt);
        } else {
          shouldAddUndefined = !pseudochecker::couldAlreadyReferToUndefinedType(pt);
        }
      }
      if (shouldAddUndefined) {
        pseudochecker::PseudoType* types[] = {pt, pseudochecker::pseudoTypeUndefined};
        pt = pseudochecker::newPseudoTypeUnion(pc->arena(), types);
        if (pseudoTypeEquivalentToType(pt, t, false, reportErrors)) {
          result = pseudoTypeToNodeWithCheckerFallback(pt, t);
          reportedInferenceFallback = false;
        }
      }
    }
    if (remove) {
      remove();
    }
  }
  if (result == nullptr) {
    if (reportedInferenceFallback) {
      bool oldSuppress = ctx->suppressReportInferenceFallback;
      ctx->suppressReportInferenceFallback = true;
      result = typeToTypeNode(t);
      ctx->suppressReportInferenceFallback = oldSuppress;
    } else {
      result = typeToTypeNode(t);
    }
  }
  restoreFlags();
  if (result == nullptr) {
    return f->newKeywordTypeNode(ast::Kind::AnyKeyword);
  }
  return result;
}

namespace {

constexpr size_t maxReverseMappedNestingInspectionDepth = 3;

}  // namespace

bool NodeBuilderImpl::shouldUsePlaceholderForProperty(ast::Symbol* propertySymbol) {
  // Reverse mapped type placeholders are for display, not declaration emit.
  if (!core::hasFlag(ctx->flags, nodebuilder::Flags::AllowAnonymousIdentifier)) {
    return false;
  }
  // Placeholders are used for reverse mapped types (1) already descended into, (2) nested within a mapping over a
  // non-anonymous type, which keeps deep mappings over library types short, or (3) deeply nested properties from
  // the same mapped type, which may be infinitely deep.
  if (!core::hasFlag(propertySymbol->checkFlags(), ast::CheckFlags::ReverseMapped)) {
    return false;
  }
  // (1)
  if (std::ranges::find(ctx->reverseMappedStack, propertySymbol) != ctx->reverseMappedStack.end()) {
    return true;
  }
  // (2)
  if (!ctx->reverseMappedStack.empty()) {
    if (ReverseMappedSymbolLinks* links = ch->reverseMappedSymbolLinks_.tryGet(ctx->reverseMappedStack.back());
        links != nullptr && links->propertyType != nullptr &&
        !core::hasFlag(links->propertyType->objectFlags, ObjectFlags::Anonymous)) {
      return true;
    }
  }
  // (3) Only the last few entries of the stack are inspected, for approximate matches that catch tight loops.
  if (ctx->reverseMappedStack.size() < maxReverseMappedNestingInspectionDepth) {
    return false;
  }
  ReverseMappedSymbolLinks* propertyLinks = ch->reverseMappedSymbolLinks_.tryGet(propertySymbol);
  if (propertyLinks == nullptr) {
    return false;
  }
  Type* propMappedType = propertyLinks->mappedType;
  if (propMappedType == nullptr || propMappedType->symbol == nullptr) {
    return false;
  }
  for (size_t i = 0; i < ctx->reverseMappedStack.size(); ++i) {
    if (i > maxReverseMappedNestingInspectionDepth) {
      break;
    }
    ast::Symbol* prop = ctx->reverseMappedStack[ctx->reverseMappedStack.size() - 1 - i];
    if (ReverseMappedSymbolLinks* links = ch->reverseMappedSymbolLinks_.tryGet(prop);
        links != nullptr && links->mappedType != nullptr && links->mappedType->symbol == propMappedType->symbol) {
      return true;
    }
  }
  return false;
}

void NodeBuilderImpl::trackComputedName(ast::Node* accessExpression, ast::Node* enclosingDeclaration) {
  // The symbol of the entity name's first identifier.
  ast::Node* firstIdentifier = ast::getFirstIdentifier(accessExpression);
  ast::Symbol* name = ch->resolveName(enclosingDeclaration, firstIdentifier->text(),
                                      ast::SymbolFlags::Value | ast::SymbolFlags::ExportValue, nullptr, true, false);
  if (name != nullptr) {
    ctx->tracker->trackSymbol(name, enclosingDeclaration, ast::SymbolFlags::Value);
    return;
  }
  // A name that does not resolve where it is written is tracked where it was declared, which should be
  // inaccessible.
  ast::Symbol* fallback =
      ch->resolveName(firstIdentifier, firstIdentifier->text(), ast::SymbolFlags::Value | ast::SymbolFlags::ExportValue,
                      nullptr, true, false);
  if (fallback != nullptr) {
    ctx->tracker->trackSymbol(fallback, enclosingDeclaration, ast::SymbolFlags::Value);
  }
}

}  // namespace tspp::checker

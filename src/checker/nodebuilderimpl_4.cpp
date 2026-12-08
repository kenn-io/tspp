// Go checker/nodebuilderimpl.go, part 4: conditional, array, tuple and reference types, and the cycle and cache
// guard every structured type goes through.

#include <algorithm>
#include <string>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "checker/nodebuilder.hpp"

namespace tspp::checker {

ast::Node* NodeBuilderImpl::conditionalTypeToTypeNode(Type* type) {
  if (checkTruncationLength()) {
    return createElidedInformationPlaceholder();
  }
  ConditionalType* t = type->asConditionalType();
  ast::Node* checkTypeNode = typeToTypeNode(t->checkType);
  ctx->approximateLength += 15;
  auto* rootNode = t->root->node->asConditionalTypeNode();
  if (core::hasFlag(ctx->flags, nodebuilder::Flags::GenerateNamesForShadowedTypeParams) && t->root->isDistributive &&
      !core::hasFlag(t->checkType->flags, TypeFlags::TypeParameter)) {
    Type* newParam = ch->newTypeParameter(ch->newSymbol(ast::SymbolFlags::TypeParameter, "T"));
    ast::Node* name = typeParameterToName(newParam);
    ast::Node* newTypeVariable = f->newTypeReferenceNode(name, nullptr);
    ctx->approximateLength += 37;  // 15 each for two added conditionals, 7 for an added infer type
    TypeMapper* newMapper = prependTypeMapping(ch->arena_, t->root->checkType, newParam, t->mapper);
    std::vector<Type*> saveInferTypeParameters = ctx->inferTypeParameters;
    ctx->inferTypeParameters.assign(t->root->inferTypeParameters.begin(), t->root->inferTypeParameters.end());
    ast::Node* extendsTypeNode = typeToTypeNode(ch->instantiateType(t->root->extendsType, newMapper));
    ctx->inferTypeParameters = std::move(saveInferTypeParameters);
    ast::Node* trueTypeNode = typeToTypeNodeOrCircularityElision(
        ch->instantiateType(getTypeFromTypeNode(rootNode->trueType, false), newMapper));
    ast::Node* falseTypeNode = typeToTypeNodeOrCircularityElision(
        ch->instantiateType(getTypeFromTypeNode(rootNode->falseType, false), newMapper));
    // `checkType extends infer T ? T extends checkType ? T extends extendsType<T> ? trueType<T> : falseType<T> :
    // never : never`: the outer conditional makes T a type parameter, so the inner ones distribute; the second gives
    // T the substitution `T & checkType`; the innermost runs the user's check.
    ast::Node* newId = f->deepCloneNode(newTypeVariable->asTypeReferenceNode()->typeName);
    ast::Node* syntheticExtendsNode =
        f->newInferTypeNode(f->newTypeParameterDeclaration(nullptr, newId, nullptr, nullptr, nullptr));
    ast::Node* innerCheckConditionalNode =
        f->newConditionalTypeNode(newTypeVariable, extendsTypeNode, trueTypeNode, falseTypeNode);
    ast::Node* syntheticTrueNode = f->newConditionalTypeNode(f->newTypeReferenceNode(f->deepCloneNode(name), nullptr),
                                                             f->deepCloneNode(checkTypeNode), innerCheckConditionalNode,
                                                             f->newKeywordTypeNode(ast::Kind::NeverKeyword));
    return f->newConditionalTypeNode(checkTypeNode, syntheticExtendsNode, syntheticTrueNode,
                                     f->newKeywordTypeNode(ast::Kind::NeverKeyword));
  }
  std::vector<Type*> saveInferTypeParameters = ctx->inferTypeParameters;
  ctx->inferTypeParameters.assign(t->root->inferTypeParameters.begin(), t->root->inferTypeParameters.end());
  ast::Node* extendsTypeNode = typeToTypeNode(t->extendsType);
  ctx->inferTypeParameters = std::move(saveInferTypeParameters);
  ast::Node* trueTypeNode = typeToTypeNodeOrCircularityElision(ch->getTrueTypeFromConditionalType(type));
  ast::Node* falseTypeNode = typeToTypeNodeOrCircularityElision(ch->getFalseTypeFromConditionalType(type));
  return f->newConditionalTypeNode(checkTypeNode, extendsTypeNode, trueTypeNode, falseTypeNode);
}

ast::Symbol* NodeBuilderImpl::getParentSymbolOfTypeParameter(Type* typeParameter) {
  ast::Node* tp = ast::getDeclarationOfKind(typeParameter->symbol, ast::Kind::TypeParameter);
  // Go: the JSDoc template tag host is still to do.
  ast::Node* host = tp->parent;
  if (host == nullptr) {
    return nullptr;
  }
  return ch->getSymbolOfNode(host);
}

ast::Node* NodeBuilderImpl::arrayOrTupleTypeToNode(Type* t) {
  std::vector<Type*> typeArguments(ch->getTypeArguments(t).begin(), ch->getTypeArguments(t).end());
  if (t->target() == ch->globalArrayType_ || t->target() == ch->globalReadonlyArrayType_) {
    if (core::hasFlag(ctx->flags, nodebuilder::Flags::WriteArrayAsGenericType)) {
      ast::Node* typeArgumentNode = typeToTypeNode(typeArguments[0]);
      ast::Node* nodes[] = {typeArgumentNode};
      return f->newTypeReferenceNode(
          newIdentifier(t->target() == ch->globalArrayType_ ? "Array" : "ReadonlyArray", t->target()->symbol),
          f->newNodeList(nodes));
    }
    ast::Node* arrayType = f->newArrayTypeNode(typeToTypeNode(typeArguments[0]));
    if (t->target() == ch->globalArrayType_) {
      return arrayType;
    }
    return f->newTypeOperatorNode(ast::Kind::ReadonlyKeyword, arrayType);
  }
  TSPP_ASSERT(core::hasFlag(t->target()->objectFlags, ObjectFlags::Tuple), "arrayOrTupleTypeToNode: not a tuple");
  TupleType* tuple = t->target()->asTupleType();
  for (size_t i = 0; i < typeArguments.size(); ++i) {
    bool isOptional =
        i < tuple->elementInfos.size() && core::hasFlag(tuple->elementInfos[i].flags, ElementFlags::Optional);
    typeArguments[i] = ch->removeMissingType(typeArguments[i], isOptional);
  }
  if (!typeArguments.empty()) {
    auto arity = static_cast<size_t>(ch->getTypeReferenceArity(t));
    ast::NodeList* tupleConstituentNodes =
        mapToTypeNodes(std::span<Type* const>(typeArguments).subspan(0, arity), false /*isBareList*/);
    if (tupleConstituentNodes != nullptr) {
      std::vector<ast::Node*> nodes(tupleConstituentNodes->nodes.begin(), tupleConstituentNodes->nodes.end());
      for (size_t i = 0; i < nodes.size(); ++i) {
        ElementFlags flags = tuple->elementInfos[i].flags;
        if (tuple->elementInfos[i].labeledDeclaration != nullptr) {
          nodes[i] = f->newNamedTupleMember(
              core::hasFlag(flags, ElementFlags::Variable) ? f->newToken(ast::Kind::DotDotDotToken) : nullptr,
              newIdentifier(ch->getTupleElementLabel(tuple->elementInfos[i], nullptr, static_cast<int32_t>(i)),
                            nullptr),
              core::hasFlag(flags, ElementFlags::Optional) ? f->newToken(ast::Kind::QuestionToken) : nullptr,
              core::hasFlag(flags, ElementFlags::Rest) ? f->newArrayTypeNode(nodes[i]) : nodes[i]);
        } else if (core::hasFlag(flags, ElementFlags::Variable)) {
          nodes[i] =
              f->newRestTypeNode(core::hasFlag(flags, ElementFlags::Rest) ? f->newArrayTypeNode(nodes[i]) : nodes[i]);
        } else if (core::hasFlag(flags, ElementFlags::Optional)) {
          nodes[i] = f->newOptionalTypeNode(nodes[i]);
        }
      }
      ast::Node* tupleTypeNode = f->newTupleTypeNode(f->newNodeList(nodes));
      emitContext->setEmitFlags(tupleTypeNode, printer::EmitFlags::SingleLine);
      if (tuple->readonly) {
        return f->newTypeOperatorNode(ast::Kind::ReadonlyKeyword, tupleTypeNode);
      }
      return tupleTypeNode;
    }
  }
  if (ctx->encounteredError || core::hasFlag(ctx->flags, nodebuilder::Flags::AllowEmptyTuple)) {
    ast::Node* tupleTypeNode = f->newTupleTypeNode(f->newNodeList({}));
    emitContext->setEmitFlags(tupleTypeNode, printer::EmitFlags::SingleLine);
    if (tuple->readonly) {
      return f->newTypeOperatorNode(ast::Kind::ReadonlyKeyword, tupleTypeNode);
    }
    return tupleTypeNode;
  }
  ctx->encounteredError = true;
  return nullptr;
}

ast::Node* NodeBuilderImpl::typeReferenceToTypeNode(Type* t) {
  std::vector<Type*> typeArguments(ch->getTypeArguments(t).begin(), ch->getTypeArguments(t).end());
  if (core::hasFlag(ctx->flags, nodebuilder::Flags::WriteClassExpressionAsTypeLiteral) &&
      t->symbol->valueDeclaration() != nullptr && ast::isClassLike(t->symbol->valueDeclaration()) &&
      !ch->isValueSymbolAccessible(t->symbol, ctx->enclosingDeclaration)) {
    return createAnonymousTypeNode(t);
  }
  std::span<Type* const> outerTypeParameters = t->target()->asInterfaceType()->outerTypeParameters();
  size_t i = 0;
  ast::Node* resultType = nullptr;
  size_t length = outerTypeParameters.size();
  while (i < length) {
    // A group of type arguments for type parameters with the same declaring container.
    size_t start = i;
    ast::Symbol* parent = getParentSymbolOfTypeParameter(outerTypeParameters[i]);
    do {
      ++i;
    } while (i < length && getParentSymbolOfTypeParameter(outerTypeParameters[i]) == parent);
    // A group whose type arguments are its own type parameters is not written.
    if (!std::ranges::equal(outerTypeParameters.subspan(start, i - start),
                            std::span<Type* const>(typeArguments).subspan(start, i - start))) {
      ast::NodeList* typeArgumentSlice =
          mapToTypeNodes(std::span<Type* const>(typeArguments).subspan(start, i - start), false);
      std::function<void()> restoreFlags = saveRestoreFlags();
      ctx->flags |= nodebuilder::Flags::ForbidIndexedAccessSymbolReferences;
      ast::Node* ref = symbolToTypeNode(parent, ast::SymbolFlags::Type, typeArgumentSlice);
      restoreFlags();
      resultType = resultType == nullptr ? ref : appendReferenceToType(resultType, ref);
    }
  }
  ast::NodeList* typeArgumentNodes = nullptr;
  if (!typeArguments.empty()) {
    size_t typeParameterCount = 0;
    std::span<Type* const> typeParams = t->target()->asInterfaceType()->typeParameters();
    if (!typeParams.empty()) {
      typeParameterCount = std::min(typeParams.size(), typeArguments.size());
      // Type arguments equal to their defaults are elided for the iterable types, which now have three type
      // parameters instead of one, for backward-compatible declaration emit.
      if (ch->isReferenceToType(t, ch->getGlobalTypeCached("Iterable", 3, false)) ||
          ch->isReferenceToType(t, ch->getGlobalTypeCached("IterableIterator", 3, false)) ||
          ch->isReferenceToType(t, ch->getGlobalTypeCached("AsyncIterable", 3, false)) ||
          ch->isReferenceToType(t, ch->getGlobalTypeCached("AsyncIterableIterator", 3, false))) {
        ast::Node* refNode = t->asTypeReference()->node;
        if (refNode == nullptr || !ast::isTypeReferenceNode(refNode) ||
            refNode->typeArguments().size() < typeParameterCount) {
          while (typeParameterCount > 0) {
            Type* typeArgument = typeArguments[typeParameterCount - 1];
            Type* defaultType = ch->getDefaultFromTypeParameter(typeParams[typeParameterCount - 1]);
            if (defaultType == nullptr || !ch->isTypeIdenticalTo(typeArgument, defaultType)) {
              break;
            }
            --typeParameterCount;
          }
        }
      }
    }
    if (i < typeParameterCount) {
      typeArgumentNodes =
          mapToTypeNodes(std::span<Type* const>(typeArguments).subspan(i, typeParameterCount - i), false);
    }
  }
  std::function<void()> restoreFlags = saveRestoreFlags();
  ctx->flags |= nodebuilder::Flags::ForbidIndexedAccessSymbolReferences;
  ast::Node* finalRef = symbolToTypeNode(t->symbol, ast::SymbolFlags::Type, typeArgumentNodes);
  restoreFlags();
  if (resultType == nullptr) {
    return finalRef;
  }
  return appendReferenceToType(resultType, finalRef);
}

namespace {

constexpr nodebuilder::Flags displayFlags = nodebuilder::Flags::UseInstantiationExpressions |
                                            nodebuilder::Flags::WriteTypeArgumentsOfSignature |
                                            nodebuilder::Flags::WriteTypeParametersInQualifiedName;

}  // namespace

ast::Node* NodeBuilderImpl::visitAndTransformType(Type* t, ast::Node* (NodeBuilderImpl::*transform)(Type*)) {
  if (checkTruncationLength()) {
    return createElidedInformationPlaceholder();
  }
  TypeId typeId = t->id;
  bool isArrayOrTuple = ch->isArrayOrTupleType(t);
  if (isArrayOrTuple) {
    // Deferred and regular references share a cycle identity.
    typeId = ch->createTypeReference(t->target(), ch->getTypeArguments(t))->id;
  }
  if (ctx->visitedTypes.contains(typeId)) {
    return createElidedInformationPlaceholder();
  }
  bool isConstructorObject = core::hasFlag(t->objectFlags, ObjectFlags::Anonymous) && t->symbol != nullptr &&
                             core::hasFlag(t->symbol->flags(), ast::SymbolFlags::Class);
  std::optional<CompositeSymbolIdentity> id;
  if (core::hasFlag(t->objectFlags, ObjectFlags::Reference) && t->asTypeReference()->node != nullptr) {
    id = CompositeSymbolIdentity{false, nullptr, t->asTypeReference()->node};
  } else if (core::hasFlag(t->flags, TypeFlags::Conditional)) {
    id = CompositeSymbolIdentity{false, nullptr, t->asConditionalType()->root->node};
  } else if (isArrayOrTuple) {
    id.reset();
  } else if (t->symbol != nullptr) {
    id = CompositeSymbolIdentity{isConstructorObject, t->symbol, nullptr};
  }

  CompositeTypeCacheIdentity key{typeId, ctx->flags, ctx->internalFlags, {}};
  if (!ctx->inferTypeParameters.empty()) {
    key.inferTypeParameters = getTypeListKey(ctx->inferTypeParameters);
  }
  // Don't rely on the type cache when expanding a type, because canIncreaseExpansionDepth must be computed.
  bool canUseCache = ctx->maxExpansionDepth < 0 && !core::hasFlag(ctx->flags, displayFlags);
  if (canUseCache && ctx->enclosingDeclaration != nullptr) {
    if (auto linksIt = links_.find(ctx->enclosingDeclaration); linksIt != links_.end()) {
      if (auto it = linksIt->second.serializedTypes.find(key); it != linksIt->second.serializedTypes.end()) {
        const SerializedTypeEntry& cachedResult = it->second;
        for (const TrackedSymbolArgs& arg : cachedResult.trackedSymbols) {
          ctx->tracker->trackSymbol(arg.symbol, arg.enclosingDeclaration, arg.meaning);
        }
        if (cachedResult.truncating) {
          ctx->truncating = true;
        }
        ctx->approximateLength += cachedResult.addedLength;
        return f->deepCloneNode(cachedResult.node);
      }
    }
  }

  std::optional<CompositeSymbolIdentity> reverseMappedOrigin;
  int reverseMappedDepth = 0;
  if (core::hasFlag(t->objectFlags, ObjectFlags::ReverseMapped)) {
    reverseMappedOrigin =
        CompositeSymbolIdentity{false, nullptr, t->asReverseMappedType()->mappedType->asMappedType()->declaration};
    reverseMappedDepth = ctx->symbolDepth[*reverseMappedOrigin];
    if (reverseMappedDepth >= 100) {
      ctx->truncating = true;
      return createElidedInformationPlaceholder();
    }
    ctx->symbolDepth[*reverseMappedOrigin] = reverseMappedDepth + 1;
  }

  int depth = 0;
  if (id.has_value()) {
    depth = ctx->symbolDepth[*id];
    if (depth > 10) {
      if (reverseMappedOrigin.has_value()) {
        ctx->symbolDepth[*reverseMappedOrigin] = reverseMappedDepth;
      }
      return createElidedInformationPlaceholder();
    }
    ctx->symbolDepth[*id] = depth + 1;
  }
  ctx->visitedTypes.insert(typeId);
  std::vector<TrackedSymbolArgs> prevTrackedSymbols = std::move(ctx->trackedSymbols);
  ctx->trackedSymbols.clear();
  int startLength = ctx->approximateLength;
  ast::Node* result = (this->*transform)(t);
  int addedLength = ctx->approximateLength - startLength;
  if (canUseCache && !ctx->reportedDiagnostic && !ctx->encounteredError) {
    links_[ctx->enclosingDeclaration].serializedTypes[key] =
        SerializedTypeEntry{result, ctx->truncating, addedLength, ctx->trackedSymbols};
  }
  ctx->visitedTypes.erase(typeId);
  if (id.has_value()) {
    ctx->symbolDepth[*id] = depth;
  }
  ctx->trackedSymbols = std::move(prevTrackedSymbols);
  if (reverseMappedOrigin.has_value()) {
    ctx->symbolDepth[*reverseMappedOrigin] = reverseMappedDepth;
  }
  return result;
}

}  // namespace tspp::checker

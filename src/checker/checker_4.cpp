// Port of tsc/internal/checker/checker.go (part 4: getTypeFromTypeNode, type construction, literals, unions,
// template literals, TypeFacts, mapType/filterType).
//
// Functions appear in Go's order so subsequent slices slot in cleanly.

#include <algorithm>
#include <array>
#include <utility>

#include "ast/ast.hpp"
#include "ast/precedence.hpp"
#include "binder/binder.hpp"
#include "checker/checker.hpp"
#include "diagnostics/messages.gen.hpp"
#include "evaluator/evaluator.hpp"
#include "jsnum/jsnum.hpp"
#include "jsnum/string.hpp"
#include "scanner/utilities.hpp"
#include "stringutil/js_case.hpp"
#include "stringutil/util.hpp"

namespace tspp::checker {

namespace {

constexpr size_t maxTemplateLiteralTypeLength = 1'000'000;
constexpr size_t maxTemplateLiteralTypeSpans = 100'000;

std::string getSymbolPath(ast::Symbol* symbol) {
  if (symbol->parent() != nullptr) {
    return getSymbolPath(symbol->parent()) + "." + std::string(symbol->name());
  }
  return std::string(symbol->name());
}

bool isZeroBigInt(Type* t) { return getBigIntLiteralValue(t) == BigIntValue{}; }

// A distribution visits the same infer parameters for each member. Retain the
// candidate vectors' capacity but start each member with no inferences.
void resetConditionalInferences(core::Arena& arena, InferenceContext* context) {
  for (InferenceInfo* info : context->inferences) {
    resetInferenceInfo(info);
  }
  context->mapper = newInferenceTypeMapper(arena, context, true);
  context->nonFixingMapper = newInferenceTypeMapper(arena, context, false);
}

// Both inference mappers can escape through a lazy type. Once every inference
// is fixed they always give the same answers. Save those answers on the two
// original mappers before reusing the context. Never force a lazy inference.
bool saveFixedInferences(core::Arena& arena, const ConditionalRoot* root, InferenceContext* context,
                         TypeMapper* nonFixing) {
  for (const InferenceInfo* info : context->inferences) {
    if (!info->isFixed || info->inferredType == nullptr) {
      return false;
    }
  }
  auto answers = arena.makeArray<Type*>(context->inferences.size());
  for (size_t i = 0; i < answers.size(); ++i) {
    answers[i] = context->inferences[i]->inferredType;
  }
  auto* fixed = arena.make<ArrayTypeMapper>();
  fixed->kind = TypeMapperKind::Array;
  fixed->sources = root->inferTypeParameters;
  fixed->targets = answers;
  for (TypeMapper* m : {context->mapper, nonFixing}) {
    auto* inference = castTypeMapper<InferenceTypeMapper>(m, TypeMapperKind::Inference);
    inference->fixed = fixed;
    inference->n = nullptr;
  }
  return true;
}

}  // namespace

Type* Checker::getTypeFromTypeNode(ast::Node* node) {
  return getConditionalFlowTypeOfType(getTypeFromTypeNodeWorker(node), node);
}

Type* Checker::getTypeFromTypeNodeWorker(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::AnyKeyword:
    case ast::Kind::JSDocAllType:
      return anyType_;
    case ast::Kind::JSDocNonNullableType:
      return getTypeFromTypeNode(node->type());
    case ast::Kind::JSDocNullableType: {
      Type* t = getTypeFromTypeNode(node->type());
      return strictNullChecks_ ? getNullableType(t, TypeFlags::Null) : t;
    }
    case ast::Kind::JSDocVariadicType:
      return createArrayType(getTypeFromTypeNode(node->asJSDocVariadicType()->type));
    case ast::Kind::JSDocOptionalType:
      return addOptionality(getTypeFromTypeNode(node->type()));
    case ast::Kind::UnknownKeyword:
      return unknownType_;
    case ast::Kind::StringKeyword:
      return stringType_;
    case ast::Kind::NumberKeyword:
      return numberType_;
    case ast::Kind::BigIntKeyword:
      return bigintType_;
    case ast::Kind::BooleanKeyword:
      return booleanType_;
    case ast::Kind::SymbolKeyword:
      return esSymbolType_;
    case ast::Kind::VoidKeyword:
      return voidType_;
    case ast::Kind::UndefinedKeyword:
      return undefinedType_;
    case ast::Kind::NullKeyword:
      return nullType_;
    case ast::Kind::NeverKeyword:
      return neverType_;
    case ast::Kind::ObjectKeyword:
      return nonPrimitiveType_;
    case ast::Kind::IntrinsicKeyword:
      return intrinsicMarkerType_;
    case ast::Kind::ThisType:
    case ast::Kind::ThisKeyword:
      return getTypeFromThisTypeNode(node);
    case ast::Kind::LiteralType:
      return getTypeFromLiteralTypeNode(node);
    case ast::Kind::TypeReference:
    case ast::Kind::ExpressionWithTypeArguments:
      return getTypeFromTypeReference(node);
    case ast::Kind::TypePredicate:
      return node->asTypePredicateNode()->assertsModifier != nullptr ? voidType_ : booleanType_;
    case ast::Kind::TypeQuery:
      return getTypeFromTypeQueryNode(node);
    case ast::Kind::ArrayType:
    case ast::Kind::TupleType:
      return getTypeFromArrayOrTupleTypeNode(node);
    case ast::Kind::OptionalType:
      return getTypeFromOptionalTypeNode(node);
    case ast::Kind::UnionType:
      return getTypeFromUnionTypeNode(node);
    case ast::Kind::IntersectionType:
      return getTypeFromIntersectionTypeNode(node);
    case ast::Kind::NamedTupleMember:
      return getTypeFromNamedTupleTypeNode(node);
    case ast::Kind::ParenthesizedType:
      return getTypeFromTypeNode(node->type());
    case ast::Kind::RestType:
      return getTypeFromRestTypeNode(node);
    case ast::Kind::FunctionType:
    case ast::Kind::ConstructorType:
    case ast::Kind::TypeLiteral:
      return getTypeFromTypeLiteralOrFunctionOrConstructorTypeNode(node);
    case ast::Kind::TypeOperator:
      return getTypeFromTypeOperatorNode(node);
    case ast::Kind::IndexedAccessType:
      return getTypeFromIndexedAccessTypeNode(node);
    case ast::Kind::TemplateLiteralType:
      return getTypeFromTemplateTypeNode(node);
    case ast::Kind::MappedType:
      return getTypeFromMappedTypeNode(node);
    case ast::Kind::ConditionalType:
      return getTypeFromConditionalTypeNode(node);
    case ast::Kind::InferType:
      return getTypeFromInferTypeNode(node);
    case ast::Kind::ImportType:
      return getTypeFromImportTypeNode(node);
    case ast::Kind::Identifier:
    case ast::Kind::QualifiedName:
    case ast::Kind::PropertyAccessExpression:
      // These aren't valid TypeNodes, but we treat them as such because `IsPartOfTypeNode` returns `true` for them
      // when they name a type. Callers should first ensure the node is a type expression by calling
      // `IsPartOfTypeNode`.
      if (ast::Symbol* symbol = getSymbolAtLocation(node, false /*ignoreErrors*/); symbol != nullptr) {
        return getDeclaredTypeOfSymbol(symbol);
      }
      return errorType_;
    default:
      return errorType_;
  }
}

Type* Checker::getTypeFromLiteralTypeNode(ast::Node* node) {
  if (node->asLiteralTypeNode()->literal->kind == ast::Kind::NullKeyword) {
    return nullType_;
  }
  return cachedTypeNode(
      node, [&] { return getRegularTypeOfLiteralType(checkExpression(node->asLiteralTypeNode()->literal)); });
}

Type* Checker::getTypeFromTypeLiteralOrFunctionOrConstructorTypeNode(ast::Node* node) {
  return cachedTypeNode(node, [&]() -> Type* {
    TypeAlias* alias = getAliasForTypeNode(node);
    ast::Symbol* sym = node->declarationData() == nullptr ? nullptr : node->declarationData()->symbol;
    if (sym == nullptr || (ast::symbolTableSize(getMembersOfSymbol(sym)) == 0 && alias == nullptr)) {
      return emptyTypeLiteralType_;
    }
    Type* t = newObjectType(ObjectFlags::Anonymous, sym);
    t->alias = alias;
    return t;
  });
}

Type* Checker::getTypeFromThisTypeNode(ast::Node* node) {
  return cachedTypeNode(node, [&] { return getThisType(node); });
}

Type* Checker::getThisType(ast::Node* node) {
  ast::Node* container =
      ast::getThisContainer(node, false /*includeArrowFunctions*/, false /*includeClassComputedPropertyName*/);
  if (container != nullptr) {
    ast::Node* parent = container->parent;
    if (parent != nullptr && (ast::isClassLike(parent) || ast::isInterfaceDeclaration(parent))) {
      if (!ast::isStatic(container) &&
          (!ast::isConstructorDeclaration(container) || ast::isNodeDescendantOf(node, container->body()))) {
        Type* thisType = interfaceThisType(getDeclaredTypeOfSymbol(getSymbolOfDeclaration(parent))->asInterfaceType());
        return thisType != nullptr ? thisType : errorType_;
      }
    }
  }
  error(node, diagnostics::A_this_type_is_available_only_in_a_non_static_member_of_a_class_or_interface);
  return errorType_;
}

Type* Checker::getTypeFromTypeOperatorNode(ast::Node* node) {
  return cachedTypeNode(node, [&]() -> Type* {
    ast::Node* argType = node->type();
    switch (node->asTypeOperatorNode()->operator_) {
      case ast::Kind::KeyOfKeyword:
        return getIndexType(getTypeFromTypeNode(argType));
      case ast::Kind::UniqueKeyword:
        if (argType != nullptr && argType->kind == ast::Kind::SymbolKeyword) {
          return getESSymbolLikeTypeForNode(ast::walkUpParenthesizedTypes(node->parent));
        }
        return errorType_;
      case ast::Kind::ReadonlyKeyword:
        return getTypeFromTypeNode(argType);
      default:
        return errorType_;
    }
  });
}

Type* Checker::getTypeFromIndexedAccessTypeNode(ast::Node* node) {
  return cachedTypeNode(node, [&] {
    Type* objectType = getTypeFromTypeNode(node->asIndexedAccessTypeNode()->objectType);
    Type* indexType = getTypeFromTypeNode(node->asIndexedAccessTypeNode()->indexType);
    TypeAlias* potentialAlias = getAliasForTypeNode(node);
    return getIndexedAccessTypeEx(objectType, indexType, AccessFlags::None, node, potentialAlias);
  });
}

Type* Checker::getTypeFromMappedTypeNode(ast::Node* node) {
  if (shareInstantiationMaps_ && activeTask_ != nullptr && store_->nodeKey(node).valid()) {
    // As cachedTypeNode, except that the mapped type is published as soon as it is made, before its constraint is
    // resolved: a task that would wait forever on this node's claim takes it as is, as one checker's recursion does.
    TypeNodeLinks* links = typeNodeLinks_.get(node);
    return withClaimOr(
        links->claim, [&] { return getTypeFromMappedTypeNodeInStore(node); },
        [&] {
          Type* early = std::atomic_ref(links->resolvedType).load(std::memory_order_acquire);
          return early != nullptr ? early : getTypeFromMappedTypeNodeInStore(node);
        });
  }
  return getTypeFromMappedTypeNodeInStore(node);
}

Type* Checker::getTypeFromMappedTypeNodeInStore(ast::Node* node) {
  if (activeTask_ != nullptr) {
    if (StoreKey sk = store_->nodeKey(node); sk.valid()) {
      if (uint32_t id = activeTask_->read(store_->typeNodes(), sk.file, sk.key); id != 0) {
        return storeTypeById(id);
      }
      if (TypeNodeLinks* existing = typeNodeLinks_.tryGet(node); existing != nullptr) {
        if (Type* published = std::atomic_ref(existing->resolvedType).load(std::memory_order_acquire);
            published != nullptr) {
          recordLinkedResult(store_->typeNodes(), sk.file, sk.key, published->id);
          return published;
        }
      }
      TSPP_CENSUS_NODE_MISS(TypeNode, node);
      store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
      Type* t = newObjectType(ObjectFlags::Mapped, ast::nodeSymbol(node));
      t->asMappedType()->declaration = node;
      t->alias = getAliasForTypeNode(node);
      activeTask_->writeProvisional(store_->typeNodes(), sk.file, sk.key, t->id);
      if (shareInstantiationMaps_ && holdsClaim(&typeNodeLinks_.get(node)->claim)) {
        std::atomic_ref(typeNodeLinks_.get(node)->resolvedType).store(t, std::memory_order_release);
      }
      // Eagerly resolve the constraint type which forces an error if the constraint type circularly
      // references itself through one or more type aliases.
      getConstraintTypeFromMappedType(t);
      activeTask_->writeWithPayloads(store_->typeNodes(), sk.file, sk.key, t->id, frame.peek());
      frame.commitAndDrop();
      return t;
    }
  } else if (hasCommittedToStore_) [[unlikely]] {
    if (StoreKey sk = store_->nodeKey(node); sk.valid()) {
      if (uint32_t id = store::cellValue(store_->typeNodes().load(sk.key)); id != 0) {
        return storeTypeById(id);
      }
    }
  }
  TypeNodeLinks* links = typeNodeLinks_.get(node);
  if (links->resolvedType == nullptr) {
    TSPP_CENSUS_NODE_MISS(TypeNode, node);
    Type* t = newObjectType(ObjectFlags::Mapped, ast::nodeSymbol(node));
    t->asMappedType()->declaration = node;
    t->alias = getAliasForTypeNode(node);
    links->resolvedType = t;
    // Eagerly resolve the constraint type which forces an error if the constraint type circularly
    // references itself through one or more type aliases.
    getConstraintTypeFromMappedType(t);
  }
  return links->resolvedType;
}

Type* Checker::getTypeFromConditionalTypeNode(ast::Node* node) {
  return cachedTypeNode(node, [&] {
    ast::ConditionalTypeNode* n = node->asConditionalTypeNode();
    Type* checkType = getTypeFromTypeNode(n->checkType);
    TypeAlias* alias = getAliasForTypeNode(node);
    std::vector<Type*> allOuterTypeParameters = getOuterTypeParameters(node, true /*includeThisTypes*/);
    std::vector<Type*> outerTypeParameters;
    if (alias != nullptr && !alias->typeArguments.empty()) {
      outerTypeParameters = std::move(allOuterTypeParameters);
    } else {
      for (Type* tp : allOuterTypeParameters) {
        if (isTypeParameterPossiblyReferenced(tp, node)) {
          outerTypeParameters.push_back(tp);
        }
      }
    }
    ConditionalRoot* root = arena_.make<ConditionalRoot>();
    root->node = node;
    root->checkType = checkType;
    root->extendsType = getTypeFromTypeNode(n->extendsType);
    root->isDistributive = core::hasFlag(checkType->flags, TypeFlags::TypeParameter);
    root->inferTypeParameters = arena_.copyArray<Type*>(getInferTypeParameters(node));
    root->outerTypeParameters = arena_.copyArray<Type*>(outerTypeParameters);
    root->alias = alias;
    Type* resolved = getConditionalType(root, nullptr /*mapper*/, false /*forConstraint*/, nullptr);
    if (!outerTypeParameters.empty()) {
      root->instantiations = newInstantiationMap();
      // The identity instantiation isn't the declared type itself when the type is declared in a
      // distributive context, as instantiation maps distributed type parameters back to their
      // non-distributed form.
      if (!isInDistributiveContext(node, nullptr /*symbol*/)) {
        root->instantiations->insert(
            getConditionalTypeKey(root->outerTypeParameters, nullptr /*alias*/, false /*forConstraint*/), resolved);
      }
    }
    return resolved;
  });
}

Type* Checker::getConditionalType(ConditionalRoot* root, TypeMapper* mapper, bool forConstraint, TypeAlias* alias,
                                  InferenceContext** reusable) {
  Type* result = nullptr;
  std::vector<Type*> extraTypes;
  int32_t tailCount = 0;
  // A tail call's mapper can be made of an earlier context's, so every context lasts until the loop is done. Most
  // types need only one.
  struct Contexts {
    Checker& c;
    InferenceContext* first = nullptr;
    std::vector<InferenceContext*> rest;

    void add(InferenceContext* n) {
      if (first == nullptr) {
        first = n;
      } else {
        rest.push_back(n);
      }
    }
    ~Contexts() {
      c.releaseInferenceContext(first);
      for (InferenceContext* n : rest) {
        c.releaseInferenceContext(n);
      }
    }
  } contexts{.c = *this};
  // We loop here for an immediately nested conditional type in the false position, effectively treating
  // types of the form 'A extends B ? X : C extends D ? Y : E extends F ? Z : ...' as a single construct for
  // purposes of resolution. We also loop here when resolution of a conditional type ends in resolution of
  // another (or, through recursion, possibly the same) conditional type. In the potentially tail-recursive
  // cases we increment the tail recursion counter and stop after 1000 iterations.
  while (true) {
    if (tailCount == 1000) {
      TSPP_CENSUS_RECORD(InstantiationLimit);
      noteOrderDependence();
      error(currentNode_, diagnostics::Type_instantiation_is_excessively_deep_and_possibly_infinite);
      return errorType_;
    }
    ast::ConditionalTypeNode* rootNode = root->node->asConditionalTypeNode();
    Type* checkType = instantiateType(getActualTypeVariable(root->checkType), mapper);
    Type* extendsType = instantiateType(root->extendsType, mapper);
    if (checkType == errorType_ || extendsType == errorType_) {
      return errorType_;
    }
    if (checkType == wildcardType_ || extendsType == wildcardType_) {
      return wildcardType_;
    }
    ast::Node* checkTypeNode = ast::skipTypeParentheses(rootNode->checkType);
    ast::Node* extendsTypeNode = ast::skipTypeParentheses(rootNode->extendsType);
    // When the check and extends types are simple tuple types of the same arity, we defer resolution of the
    // conditional type when any tuple elements are generic. This is such that non-distributable conditional
    // types can be written `[X] extends [Y] ? ...` and be deferred similarly to `X extends Y ? ...`.
    bool checkTuples = isSimpleTupleType(checkTypeNode) && isSimpleTupleType(extendsTypeNode) &&
                       checkTypeNode->elements().size() == extendsTypeNode->elements().size();
    bool checkTypeDeferred = isDeferredType(checkType, checkTuples);
    // Only the initial root is common to all members of this distribution. A tail call
    // may introduce a different set of infer parameters.
    InferenceContext** slot = std::exchange(reusable, nullptr);
    TypeMapper* combinedMapper = nullptr;
    InferenceContext* context = nullptr;
    TypeMapper* nonFixing = nullptr;
    if (!root->inferTypeParameters.empty()) {
      // When we're looking at making an inference for an infer type, when we get its constraint, it'll
      // automagically be instantiated with the context, so it doesn't need the mapper for the inference context -
      // however the constraint may refer to another _root_, _uncloned_ `infer` type parameter, or to something
      // mapped by `mapper`. So we combine `context.nonFixingMapper` with `mapper` and incorporate all of the
      // component mappers into the combined mapper for the true and false members.
      if (slot != nullptr && *slot != nullptr) {
        context = std::exchange(*slot, nullptr);
        resetConditionalInferences(arena_, context);
      } else {
        context = newInferenceContext(root->inferTypeParameters, nullptr /*signature*/, InferenceFlags::None, nullptr);
      }
      nonFixing = context->nonFixingMapper;
      if (mapper != nullptr) {
        setContextMapper(context, &InferenceContext::nonFixingMapper,
                         combineTypeMappers(context->nonFixingMapper, mapper));
      }
      if (!checkTypeDeferred) {
        // We don't want inferences from constraints as they may cause us to eagerly resolve the
        // conditional type instead of deferring resolution. Also, we always want strict function
        // types rules (i.e. proper contravariance) for inferences.
        inferTypes(context->inferences, checkType, extendsType,
                   InferencePriorityNoConstraints | InferencePriorityAlwaysStrict, false);
      }
      // It's possible for 'infer T' type parameters to be given uninstantiated constraints when the
      // those type parameters are used in type references (see getInferredTypeParameterConstraint). For
      // that reason we need context.mapper to be first in the combined mapper. See #42636 for examples.
      combinedMapper = mapper != nullptr ? combineTypeMappers(context->mapper, mapper) : context->mapper;
    }
    // Instantiate the extends type including inferences for 'infer T' type parameters
    Type* inferredExtendsType =
        combinedMapper != nullptr ? instantiateType(root->extendsType, combinedMapper) : extendsType;
    if (slot != nullptr && context != nullptr && saveFixedInferences(arena_, root, context, nonFixing)) {
      *slot = context;
    } else if (context != nullptr) {
      contexts.add(context);
    }
    // We attempt to resolve the conditional type only when the check and extends types are non-generic
    if (!checkTypeDeferred && !isDeferredType(inferredExtendsType, checkTuples)) {
      // Return falseType for a definitely false extends check. We check an instantiations of the two
      // types with type parameters mapped to the wildcard type, the most permissive instantiations
      // possible (the wildcard type is assignable to and from all types). If those are not related,
      // then no instantiations will be and we can just return the false branch type.
      if (!core::hasFlag(inferredExtendsType->flags, TypeFlags::AnyOrUnknown) &&
          (core::hasFlag(checkType->flags, TypeFlags::Any) ||
           !isTypeAssignableTo(getPermissiveInstantiation(checkType),
                               getPermissiveInstantiation(inferredExtendsType)))) {
        // Return union of trueType and falseType for 'any' since it matches anything. Furthermore, for a
        // distributive conditional type applied to the constraint of a type variable, include trueType if
        // there are possible values of the check type that are also possible values of the extends type.
        // We use a reverse assignability check as it is less expensive than the comparable relationship
        // and avoids false positives of a non-empty intersection check.
        if (core::hasFlag(checkType->flags, TypeFlags::Any) ||
            (forConstraint && !core::hasFlag(inferredExtendsType->flags, TypeFlags::Never) &&
             someType(getPermissiveInstantiation(inferredExtendsType),
                      [&](Type* t) { return isTypeAssignableTo(t, getPermissiveInstantiation(checkType)); }))) {
          extraTypes.push_back(instantiateType(getTypeFromTypeNode(rootNode->trueType),
                                               combinedMapper != nullptr ? combinedMapper : mapper));
        }
        // If falseType is an immediately nested conditional type that isn't distributive or has an
        // identical checkType, switch to that type and loop.
        Type* falseType = getTypeFromTypeNode(rootNode->falseType);
        if (core::hasFlag(falseType->flags, TypeFlags::Conditional)) {
          ConditionalRoot* newRoot = falseType->asConditionalType()->root;
          if (newRoot->node->parent == root->node &&
              (!newRoot->isDistributive || newRoot->checkType == root->checkType)) {
            root = newRoot;
            continue;
          }
          if (auto [tailRoot, tailMapper] = getTailRecursionRoot(falseType, mapper); tailRoot != nullptr) {
            root = tailRoot;
            mapper = tailMapper;
            alias = nullptr;
            if (tailRoot->alias != nullptr) {
              tailCount++;
            }
            continue;
          }
        }
        result = instantiateType(falseType, mapper);
        break;
      }
      // Return trueType for a definitely true extends check. We check instantiations of the two
      // types with type parameters mapped to their restrictive form, i.e. a form of the type parameter
      // that has no constraint. This ensures that, for example, the type
      //   type Foo<T extends { x: any }> = T extends { x: string } ? string : number
      // doesn't immediately resolve to 'string' instead of being deferred.
      if (core::hasFlag(inferredExtendsType->flags, TypeFlags::AnyOrUnknown) ||
          isTypeAssignableTo(getRestrictiveInstantiation(checkType),
                             getRestrictiveInstantiation(inferredExtendsType))) {
        Type* trueType = getTypeFromTypeNode(rootNode->trueType);
        TypeMapper* trueMapper = combinedMapper != nullptr ? combinedMapper : mapper;
        if (auto [tailRoot, tailMapper] = getTailRecursionRoot(trueType, trueMapper); tailRoot != nullptr) {
          root = tailRoot;
          mapper = tailMapper;
          alias = nullptr;
          if (tailRoot->alias != nullptr) {
            tailCount++;
          }
          continue;
        }
        result = instantiateType(trueType, trueMapper);
        break;
      }
    }
    // Return a deferred type for a check that is neither definitely true nor definitely false
    result = newConditionalType(root, mapper, combinedMapper);
    result->alias = alias != nullptr ? alias : instantiateTypeAlias(root->alias, mapper);
    break;
  }
  if (!extraTypes.empty()) {
    extraTypes.push_back(result);
    return getUnionType(extraTypes);
  }
  return result;
}

// We tail-recurse for generic conditional types that (a) have not already been evaluated and cached, and
// (b) are non distributive, have a check type that is unaffected by instantiation, or have a non-union check
// type. Note that recursion is possible only through aliased conditional types, so we only increment the tail
// recursion counter for those.
std::pair<ConditionalRoot*, TypeMapper*> Checker::getTailRecursionRoot(Type* newType, TypeMapper* newMapper) {
  if (core::hasFlag(newType->flags, TypeFlags::Conditional) && newMapper != nullptr) {
    ConditionalRoot* newRoot = newType->asConditionalType()->root;
    if (!newRoot->outerTypeParameters.empty()) {
      TypeMapper* typeParamMapper = combineTypeMappers(newType->asConditionalType()->mapper, newMapper);
      std::vector<Type*> typeArguments;
      typeArguments.reserve(newRoot->outerTypeParameters.size());
      for (Type* tp : newRoot->outerTypeParameters) {
        typeArguments.push_back(typeParamMapper->map(*this, tp));
      }
      TypeMapper* newRootMapper = newTypeMapper(arena_, newRoot->outerTypeParameters, typeArguments);
      Type* newCheckType = nullptr;
      if (newRoot->isDistributive) {
        newCheckType = getMappedType(*this, newRoot->checkType, newRootMapper);
      }
      if (newCheckType == nullptr || newCheckType == newRoot->checkType ||
          !core::hasFlag(newCheckType->flags, TypeFlags::Union | TypeFlags::Never)) {
        return {newRoot, newRootMapper};
      }
    }
  }
  return {nullptr, nullptr};
}

bool Checker::isSimpleTupleType(ast::Node* node) {
  return ast::isTupleTypeNode(node) && !node->elements().empty() &&
         !std::ranges::any_of(node->elements(), [](ast::Node* e) {
           return ast::isOptionalTypeNode(e) || ast::isRestTypeNode(e) ||
                  (ast::isNamedTupleMember(e) &&
                   (e->questionToken() != nullptr || e->asNamedTupleMember()->dotDotDotToken != nullptr));
         });
}

bool Checker::isDeferredType(Type* t, bool checkTuples) {
  return isGenericType(t) || (checkTuples && isTupleType(t) &&
                              std::ranges::any_of(getElementTypes(t), [this](Type* e) { return isGenericType(e); }));
}

Type* Checker::getPermissiveInstantiation(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Primitive | TypeFlags::AnyOrUnknown | TypeFlags::Never)) {
    return t;
  }
  CachedTypeKey key{CachedTypeKind::PermissiveInstantiation, t->id};
  if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* result = instantiateType(t, permissiveMapper_);
  return cacheResult(interns_->cachedTypes_, key, result);
}

Type* Checker::getRestrictiveInstantiation(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Primitive | TypeFlags::AnyOrUnknown | TypeFlags::Never)) {
    return t;
  }
  CachedTypeKey key{CachedTypeKind::RestrictiveInstantiation, t->id};
  if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* result = cacheResult(interns_->cachedTypes_, key, instantiateType(t, restrictiveMapper_));
  // We set the following so we don't attempt to set the restrictive instance of a restrictive instance
  // which is redundant - we'll produce new type identities, but all type params have already been mapped.
  // This also gives us a way to detect restrictive instances upon comparisons and _disable_ the "distributive
  // constraint" assignability check for them.
  return cacheResult(interns_->cachedTypes_, CachedTypeKey{CachedTypeKind::RestrictiveInstantiation, result->id},
                     result);
}

Type* Checker::getRestrictiveTypeParameter(Type* t) {
  Type* constraint = typeParameterConstraint(t->asTypeParameter());
  if ((constraint == nullptr && getConstraintDeclaration(t) == nullptr) || constraint == noConstraintType_) {
    return t;
  }
  CachedTypeKey key{CachedTypeKind::RestrictiveTypeParameter, t->id};
  if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* result = newTypeParameter(t->symbol);
  result->asTypeParameter()->constraint = noConstraintType_;
  return cacheResult(interns_->cachedTypes_, key, result);
}

Type* Checker::restrictiveMapperWorker(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
    return getRestrictiveTypeParameter(t);
  }
  return t;
}

Type* Checker::permissiveMapperWorker(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
    return wildcardType_;
  }
  return t;
}

Type* Checker::getTrueTypeFromConditionalType(Type* t) {
  ConditionalType* d = t->asConditionalType();
  Type* resolved = conditionalResolvedTrueType(d);
  if (resolved == nullptr) {
    resolved = instantiateType(getTypeFromTypeNode(d->root->node->asConditionalTypeNode()->trueType), d->mapper);
    setConditionalResolvedTrueType(d, resolved);
  }
  return resolved;
}

Type* Checker::getFalseTypeFromConditionalType(Type* t) {
  ConditionalType* d = t->asConditionalType();
  Type* resolved = conditionalResolvedFalseType(d);
  if (resolved == nullptr) {
    resolved = instantiateType(getTypeFromTypeNode(d->root->node->asConditionalTypeNode()->falseType), d->mapper);
    setConditionalResolvedFalseType(d, resolved);
  }
  return resolved;
}

Type* Checker::getInferredTrueTypeFromConditionalType(Type* t) {
  ConditionalType* d = t->asConditionalType();
  Type* resolved = conditionalResolvedInferredTrueType(d);
  if (resolved == nullptr) {
    if (TypeMapper* combined = conditionalCombinedMapper(d); combined != nullptr) {
      resolved = instantiateType(getTypeFromTypeNode(d->root->node->asConditionalTypeNode()->trueType), combined);
    } else {
      resolved = getTrueTypeFromConditionalType(t);
    }
    setConditionalResolvedInferredTrueType(d, resolved);
  }
  return resolved;
}

Type* Checker::getTypeFromTemplateTypeNode(ast::Node* node) {
  return cachedTypeNode(node, [&] {
    std::span<ast::Node* const> spans = node->asTemplateLiteralTypeNode()->templateSpans->nodes;
    std::vector<std::string_view> texts(spans.size() + 1);
    std::vector<Type*> types(spans.size());
    texts[0] = node->asTemplateLiteralTypeNode()->head->text();
    for (size_t i = 0; i < spans.size(); ++i) {
      texts[i + 1] = spans[i]->asTemplateLiteralTypeSpan()->literal->text();
      types[i] = getTypeFromTypeNode(spans[i]->type());
    }
    return getTemplateLiteralType(texts, types);
  });
}

Type* Checker::getTypeFromInferTypeNode(ast::Node* node) {
  return cachedTypeNode(
      node, [&] { return getDeclaredTypeOfSymbol(getSymbolOfDeclaration(node->asInferTypeNode()->typeParameter)); });
}

Type* Checker::getTypeFromImportTypeNode(ast::Node* node) {
  return cachedTypeNode(node, [&]() -> Type* {
    auto setResolvedSymbol = [&](ast::Node* n, ast::Symbol* sym) {
      SymbolNodeLinks* sl = symbolNodeLinks_.get(n);
      if (sl->resolvedSymbol == nullptr) {
        TSPP_CENSUS_NODE_MISS(ResolvedSymbol, n);
      }
      sl->resolvedSymbol = sym;
    };
    ast::ImportTypeNode* n = node->asImportTypeNode();
    if (!ast::isLiteralImportTypeNode(node)) {
      error(n->argument, diagnostics::String_literal_expected);
      setResolvedSymbol(node, unknownSymbol_);
      return errorType_;
    }
    ast::SymbolFlags targetMeaning = n->isTypeOf ? ast::SymbolFlags::Value : ast::SymbolFlags::Type;
    // TODO: Future work: support unions/generics/whatever via a deferred import-type
    ast::Symbol* innerModuleSymbol =
        resolveExternalModuleName(node, n->argument->asLiteralTypeNode()->literal, false /*ignoreErrors*/,
                                  getTypeFromImportAttributes(ast::getImportAttributes(node)));
    if (innerModuleSymbol == nullptr) {
      setResolvedSymbol(node, unknownSymbol_);
      return errorType_;
    }
    ast::Symbol* moduleSymbol = resolveExternalModuleSymbol(innerModuleSymbol, false /*dontResolveAlias*/);
    if (!ast::nodeIsMissing(n->qualifier)) {
      std::vector<ast::Node*> nameChain = getIdentifierChain(n->qualifier);
      ast::Symbol* currentNamespace = moduleSymbol;
      for (size_t i = 0; i < nameChain.size(); ++i) {
        ast::Node* current = nameChain[i];
        ast::SymbolFlags meaning = i == nameChain.size() - 1 ? targetMeaning : ast::SymbolFlags::Namespace;
        // typeof a.b.c is normally resolved using `checkExpression` which in turn defers to `checkQualifiedName`
        // That, in turn, ultimately uses `getPropertyOfType` on the type of the symbol, which differs slightly from
        // the `exports` lookup process that only looks up namespace members which is used for most type references
        ast::Symbol* mergedResolvedSymbol = getMergedSymbol(resolveSymbol(currentNamespace));
        ast::Symbol* symbolFromVariable = nullptr;
        ast::Symbol* symbolFromModule = nullptr;
        if (n->isTypeOf) {
          symbolFromVariable =
              getPropertyOfTypeEx(getTypeOfSymbol(mergedResolvedSymbol), current->text(),
                                  false /*skipObjectFunctionPropertyAugment*/, true /*includeTypeOnlyMembers*/);
        } else {
          symbolFromModule = getSymbol(getExportsOfSymbol(mergedResolvedSymbol), current->text(), meaning);
          if (symbolFromModule == nullptr) {
            // a CommonJS module might have typedefs exported alongside an export=
            ast::Symbol* immediateModuleSymbol =
                resolveExternalModuleSymbol(innerModuleSymbol, true /*dontResolveAlias*/);
            if (immediateModuleSymbol != nullptr &&
                std::ranges::any_of(immediateModuleSymbol->declarations(), [](ast::Node* d) {
                  return ast::getAssignmentDeclarationKind(d) == ast::JSDeclarationKind::ModuleExports;
                })) {
              symbolFromModule =
                  getSymbol(getExportsOfSymbol(immediateModuleSymbol->parent()), current->text(), meaning);
            }
          }
        }
        ast::Symbol* next = symbolFromModule != nullptr ? symbolFromModule : symbolFromVariable;
        if (next == nullptr) {
          error(current, diagnostics::Namespace_0_has_no_exported_member_1,
                {getFullyQualifiedName(currentNamespace, nullptr), scanner::declarationNameToString(current)});
          return errorType_;
        }
        setResolvedSymbol(current, next);
        setResolvedSymbol(current->parent, next);
        currentNamespace = next;
      }
      return resolveImportSymbolType(node, currentNamespace, targetMeaning);
    }
    if (core::hasFlag(getSymbolFlags(moduleSymbol), targetMeaning)) {
      return resolveImportSymbolType(node, moduleSymbol, targetMeaning);
    }
    const diagnostics::Message& message =
        targetMeaning == ast::SymbolFlags::Value
            ? diagnostics::Module_0_does_not_refer_to_a_value_but_is_used_as_a_value_here
            : diagnostics::Module_0_does_not_refer_to_a_type_but_is_used_as_a_type_here_Did_you_mean_typeof_import_0;
    error(node, message, {std::string(n->argument->asLiteralTypeNode()->literal->text())});
    setResolvedSymbol(node, unknownSymbol_);
    return errorType_;
  });
}

std::vector<ast::Node*> Checker::getIdentifierChain(ast::Node* node) {
  if (ast::isIdentifier(node)) {
    return {node};
  }
  std::vector<ast::Node*> chain = getIdentifierChain(node->asQualifiedName()->left);
  chain.push_back(node->asQualifiedName()->right);
  return chain;
}

Type* Checker::resolveImportSymbolType(ast::Node* node, ast::Symbol* symbol, ast::SymbolFlags meaning) {
  ast::Symbol* resolvedSymbol = resolveSymbol(symbol);
  SymbolNodeLinks* symLinks = symbolNodeLinks_.get(node);
  if (loadField(symLinks->resolvedSymbol) == nullptr) {
    TSPP_CENSUS_NODE_MISS(ResolvedSymbol, node);
  }
  storeField(symLinks->resolvedSymbol, resolvedSymbol);
  if (meaning == ast::SymbolFlags::Value) {
    // intentionally doesn't use resolved symbol so type is cached as expected on the alias
    return getInstantiationExpressionType(getTypeOfSymbol(symbol), node);
  }
  // getTypeReferenceType doesn't handle aliases - it must get the resolved symbol
  return getTypeReferenceType(node, resolvedSymbol);
}

Type* Checker::getESSymbolLikeTypeForNode(ast::Node* node) {
  bool valid = false;
  if (node != nullptr) {
    if (ast::isVariableDeclaration(node)) {
      valid = core::hasFlag(getCombinedNodeFlagsCached(node), ast::NodeFlags::Const) &&
              ast::isIdentifier(node->asVariableDeclaration()->name()) && node->parent != nullptr &&
              ast::isVariableDeclarationList(node->parent) && node->parent->parent != nullptr &&
              ast::isVariableStatement(node->parent->parent);
    } else if (ast::isPropertyDeclaration(node)) {
      valid = hasReadonlyModifier(node) && ast::hasStaticModifier(node);
    } else if (ast::isPropertySignatureDeclaration(node)) {
      valid = hasReadonlyModifier(node);
    }
  }
  if (valid) {
    ast::Symbol* symbol = getSymbolOfDeclaration(node);
    if (symbol != nullptr) {
      if (Type* found = interns_->uniqueESSymbolTypes_.find(symbol); found != nullptr) {
        return found;
      }
      std::string name;
      name.append(ast::internalSymbolNamePrefix);
      name.push_back('@');
      name.append(symbol->name());
      name.push_back('@');
      if (orderLayout_ != nullptr) {
        if (StoreKey sk = orderLayout_->symbolKey(symbol); sk.valid()) {
          name.append(std::to_string(sk.key));
        } else {
          // Merged and late-bound symbols (e.g. readonly [key]: unique symbol) have no direct CheckerStore key;
          // derive a deterministic key from the minimum canonical bound declaration across merged declarations.
          bool hasBoundKey = false;
          store::Key minBoundKey = 0;
          uint64_t minNodeKey = 0;
          for (ast::Node* decl : symbol->declarations()) {
            if (decl == nullptr) {
              continue;
            }
            if (ast::Symbol* rawSym = ast::nodeSymbol(decl); rawSym != nullptr) {
              if (StoreKey declSk = orderLayout_->symbolKey(rawSym); declSk.valid()) {
                if (!hasBoundKey || declSk.key < minBoundKey) {
                  minBoundKey = declSk.key;
                  hasBoundKey = true;
                }
              }
            }
            if (uint64_t nk = storeNodeOrderKey(decl); nk != 0 && (minNodeKey == 0 || nk < minNodeKey)) {
              minNodeKey = nk;
            }
          }
          if (hasBoundKey) {
            name.append(std::to_string(minBoundKey));
          } else if (minNodeKey != 0) {
            name.push_back('n');
            name.append(std::to_string(minNodeKey));
          } else {
            name.push_back('s');
            name.append(std::to_string(ast::getSymbolId(symbol)));
          }
        }
      } else {
        name.append(std::to_string(ast::getSymbolId(symbol)));
      }
      Type* uniqueType = newUniqueESSymbolType(symbol, name);
      return interns_->uniqueESSymbolTypes_.insert(symbol, uniqueType);
    }
  }
  return esSymbolType_;
}

Type* Checker::newUniqueESSymbolType(ast::Symbol* symbol, std::string_view name) {
  auto* t = arena_.make<UniqueESSymbolType>();
  newType(TypeFlags::UniqueESSymbol, ObjectFlags::None, t, TypeKind::UniqueESSymbol);
  t->symbol = symbol;
  t->name = arena_.copyString(name);
  return t;
}

Type* Checker::getTypeFromTypeReference(ast::Node* node) {
  return cachedTypeNode(node, [&]() -> Type* {
    if (ast::isConstTypeReference(node) && ast::isAssertionExpression(node->parent)) {
      return checkExpressionCached(node->parent->expression());
    }
    if (Type* t = getIntendedTypeFromJSDocTypeReference(node); t != nullptr) {
      return t;
    }
    return getDistributedTypeParameter(node, getTypeReferenceType(node, getSymbolFromTypeReference(node)));
  });
}

ast::Symbol* Checker::getSymbolFromTypeReference(ast::Node* node) {
  if (store_ != nullptr) {
    return cachedResolvedSymbol(node, store_->typeReferenceSymbols(), [&] {
      return resolveTypeReferenceName(node, ast::SymbolFlags::Type, false /*ignoreErrors*/);
    });
  }
  SymbolNodeLinks* links = symbolNodeLinks_.get(node);
  if (links->resolvedSymbol == nullptr) {
    TSPP_CENSUS_NODE_MISS(ResolvedSymbol, node);
    links->resolvedSymbol = resolveTypeReferenceName(node, ast::SymbolFlags::Type, false /*ignoreErrors*/);
  }
  return links->resolvedSymbol;
}

ast::Symbol* Checker::resolveTypeReferenceName(ast::Node* typeReference, ast::SymbolFlags meaning, bool ignoreErrors) {
  ast::Node* name = getTypeReferenceName(typeReference);
  if (name == nullptr) {
    return unknownSymbol_;
  }
  ast::Symbol* symbol = resolveEntityName(name, meaning, ignoreErrors, false /*dontResolveAlias*/, nullptr);
  if (symbol != nullptr && symbol != unknownSymbol_) {
    return symbol;
  }
  if (ignoreErrors) {
    return unknownSymbol_;
  }
  return getUnresolvedSymbolForEntityName(name);
}

ast::Symbol* Checker::getUnresolvedSymbolForEntityName(ast::Node* name) {
  ast::Node* identifier = nullptr;
  switch (name->kind) {
    case ast::Kind::QualifiedName:
      identifier = name->asQualifiedName()->right;
      break;
    case ast::Kind::PropertyAccessExpression:
      identifier = name->name();
      break;
    default:
      identifier = name;
      break;
  }
  std::string_view text = identifier->text();
  if (!text.empty()) {
    ast::Symbol* parentSymbol = nullptr;
    switch (name->kind) {
      case ast::Kind::QualifiedName:
        parentSymbol = getUnresolvedSymbolForEntityName(name->asQualifiedName()->left);
        break;
      case ast::Kind::PropertyAccessExpression:
        parentSymbol = getUnresolvedSymbolForEntityName(name->expression());
        break;
      default:
        break;
    }
    std::string path =
        parentSymbol != nullptr ? getSymbolPath(parentSymbol) + "." + std::string(text) : std::string(text);
    if (auto found = interns_->unresolvedSymbols_.find(path); found != nullptr) {
      return found;
    }
    // The symbol is complete before another task can find it.
    ast::Symbol* result = newSymbolEx(ast::SymbolFlags::TypeAlias, text, ast::CheckFlags::Unresolved);
    result->setParent(parentSymbol);
    typeAliasLinks_.get(result)->declaredType = unresolvedType_;
    return interns_->unresolvedSymbols_.insert(std::move(path), result);
  }
  return unknownSymbol_;
}

Type* Checker::getTypeReferenceType(ast::Node* node, ast::Symbol* symbol) {
  if (symbol == unknownSymbol_) {
    return errorType_;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class | ast::SymbolFlags::Interface)) {
    return getTypeFromClassOrInterfaceReference(node, symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeAlias)) {
    return getTypeFromTypeAliasReference(node, symbol);
  }
  Type* res = tryGetDeclaredTypeOfSymbol(symbol);
  if (res != nullptr && checkNoTypeArguments(node, symbol)) {
    return getRegularTypeOfLiteralType(res);
  }
  return errorType_;
}

Type* Checker::getTypeFromClassOrInterfaceReference(ast::Node* node, ast::Symbol* symbol) {
  Type* t = getDeclaredTypeOfSymbol(getMergedSymbol(symbol));
  InterfaceType* d = t->asInterfaceType();
  auto typeParameters = d->localTypeParameters();
  if (!typeParameters.empty()) {
    size_t numTypeArguments = node->typeArguments().size();
    int32_t minTypeArgumentCount = getMinTypeArgumentCount(typeParameters);
    bool isJs = ast::isInJSFile(node);
    bool isJsImplicitAny = !noImplicitAny_ && isJs;
    if (!isJsImplicitAny &&
        (static_cast<int32_t>(numTypeArguments) < minTypeArgumentCount || numTypeArguments > typeParameters.size())) {
      const diagnostics::Message* message = nullptr;
      bool missingAugmentsTag = isJs && ast::isExpressionWithTypeArguments(node);
      if (missingAugmentsTag) {
        message = &diagnostics::Expected_0_type_arguments_provide_these_with_an_extends_tag;
        if (static_cast<size_t>(minTypeArgumentCount) < typeParameters.size()) {
          message = &diagnostics::Expected_0_1_type_arguments_provide_these_with_an_extends_tag;
        }
      } else {
        message = &diagnostics::Generic_type_0_requires_1_type_argument_s;
        if (static_cast<size_t>(minTypeArgumentCount) < typeParameters.size()) {
          message = &diagnostics::Generic_type_0_requires_between_1_and_2_type_arguments;
        }
      }
      std::string typeStr =
          typeToStringEx(t, nullptr /*enclosingDeclaration*/, TypeFormatFlags::WriteArrayAsGenericType);
      error(node, *message,
            {std::move(typeStr), std::to_string(minTypeArgumentCount), std::to_string(typeParameters.size())});
      if (!isJs) {
        // TODO: Adopt same permissive behavior in TS as in JS to reduce follow-on editing experience failures
        // (requires editing fillMissingTypeArguments)
        return errorType_;
      }
    }
    if (node->kind == ast::Kind::TypeReference &&
        isDeferredTypeReferenceNode(node, numTypeArguments != typeParameters.size())) {
      return createDeferredTypeReference(t, node, nullptr /*mapper*/, nullptr /*alias*/);
    }
    // In a type reference, the outer type parameters of the referenced class or interface are automatically
    // supplied as type arguments and the type reference only specifies arguments for the local type parameters
    // of the class or interface.
    std::vector<Type*> localTypeArguments =
        fillMissingTypeArguments(getTypeArgumentsFromNode(node), typeParameters, minTypeArgumentCount, isJs);
    std::vector<Type*> typeArguments(d->outerTypeParameters().begin(), d->outerTypeParameters().end());
    typeArguments.insert(typeArguments.end(), localTypeArguments.begin(), localTypeArguments.end());
    return createTypeReferenceEx(t, typeArguments, ObjectFlags::FromTypeNode);
  }
  if (checkNoTypeArguments(node, symbol)) {
    return t;
  }
  return errorType_;
}

Type* Checker::getTypeFromTypeAliasReference(ast::Node* node, ast::Symbol* symbol) {
  std::span<ast::Node* const> typeArguments = node->typeArguments();
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Unresolved)) {
    std::vector<Type*> aliasTypeArguments;
    for (ast::Node* typeArgument : typeArguments) {
      aliasTypeArguments.push_back(getTypeFromTypeNode(typeArgument));
    }
    TypeAlias* alias = arena_.make<TypeAlias>();
    alias->symbol = symbol;
    alias->typeArguments = arena_.copyArray<Type*>(aliasTypeArguments);
    CacheHashKey key = getAliasKey(alias);
    if (Type* found = interns_->errorTypes_.find(key); found != nullptr) {
      return found;
    }
    Type* errorType = newIntrinsicType(TypeFlags::Any, "error");
    errorType->alias = alias;
    return interns_->errorTypes_.insert(key, errorType);
  }
  Type* t = getDeclaredTypeOfSymbol(symbol);
  std::span<Type* const> typeParameters = cachedTypeAliasParameters(symbol);
  if (!typeParameters.empty()) {
    size_t numTypeArguments = typeArguments.size();
    int32_t minTypeArgumentCount = getMinTypeArgumentCount(typeParameters);
    if (static_cast<int32_t>(numTypeArguments) < minTypeArgumentCount || numTypeArguments > typeParameters.size()) {
      const diagnostics::Message& message = static_cast<size_t>(minTypeArgumentCount) == typeParameters.size()
                                                ? diagnostics::Generic_type_0_requires_1_type_argument_s
                                                : diagnostics::Generic_type_0_requires_between_1_and_2_type_arguments;
      error(node, message,
            {symbolToString(symbol), std::to_string(minTypeArgumentCount), std::to_string(typeParameters.size())});
      return errorType_;
    }
    // We refrain from associating a local type alias with an instantiation of a top-level type alias
    // because the local alias may end up being referenced in an inferred return type where it is not
    // accessible--which in turn may lead to a large structural expansion of the type when generating
    // a .d.ts file. See #43622 for an example.
    ast::Symbol* aliasSymbol = getAliasSymbolForTypeNode(node);
    ast::Symbol* newAliasSymbol = nullptr;
    if (aliasSymbol != nullptr && (isLocalTypeAlias(symbol) || !isLocalTypeAlias(aliasSymbol))) {
      newAliasSymbol = aliasSymbol;
    }
    std::vector<Type*> aliasTypeArguments;
    if (newAliasSymbol != nullptr) {
      aliasTypeArguments = getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(newAliasSymbol);
    } else if (ast::isTypeReferenceType(node)) {
      ast::Symbol* importAlias = resolveTypeReferenceName(node, ast::SymbolFlags::Alias, true /*ignoreErrors*/);
      // refers to an alias import/export/reexport - by making sure we use the target as an aliasSymbol,
      // we ensure the exported symbol is used to refer to the type when it is reserialized later
      if (importAlias != nullptr && importAlias != unknownSymbol_) {
        ast::Symbol* resolved = resolveAlias(importAlias);
        if (resolved != nullptr && core::hasFlag(resolved->flags(), ast::SymbolFlags::TypeAlias)) {
          newAliasSymbol = resolved;
          aliasTypeArguments = getTypeArgumentsFromNode(node);
        }
      }
    }
    TypeAlias* newAlias = nullptr;
    if (newAliasSymbol != nullptr) {
      newAlias = arena_.make<TypeAlias>();
      newAlias->symbol = newAliasSymbol;
      newAlias->typeArguments = arena_.copyArray<Type*>(aliasTypeArguments);
    }
    return getTypeAliasInstantiation(symbol, getTypeArgumentsFromNode(node), newAlias);
  }
  if (checkNoTypeArguments(node, symbol)) {
    return t;
  }
  return errorType_;
}

Type* Checker::getTypeAliasInstantiation(ast::Symbol* symbol, std::span<Type* const> typeArguments, TypeAlias* alias) {
  Type* t = getDeclaredTypeOfSymbol(symbol);
  if (t == intrinsicMarkerType_) {
    std::string_view name = symbol->name();
    if (name == "NoInfer" && typeArguments.size() == 1) {
      return getNoInferType(typeArguments[0]);
    }
    if ((name == "Uppercase" || name == "Lowercase" || name == "Capitalize" || name == "Uncapitalize") &&
        typeArguments.size() == 1) {
      return getStringMappingType(symbol, typeArguments[0]);
    }
  }
  TypeAliasLinks* links = typeAliasLinks_.get(symbol);
  InstantiationMap* instantiations = loadField(links->instantiations);
  if (instantiations == nullptr) {
    // The alias is still being declared on the other side of a wait cycle.
    return errorType_;
  }
  std::span<Type* const> typeParameters = links->typeParameters;
  CacheHashKey key = getTypeInstantiationKey(typeArguments, alias, false);
  if (Type* found = instantiations->find(key); found != nullptr) {
    return found;
  }
  TSPP_CENSUS_TYPE_MISS(TypeAliasInstantiation);
  std::vector<Type*> filled =
      fillMissingTypeArguments(typeArguments, typeParameters, getMinTypeArgumentCount(typeParameters),
                               ast::isInJSFile(symbol->valueDeclaration()));
  TypeMapper* mapper = newTypeMapper(arena_, typeParameters, filled);
  Type* instantiation = instantiateTypeWithAlias(t, mapper, alias);
  return instantiations->insert(key, instantiation);
}

bool isLocalTypeAlias(ast::Symbol* symbol) {
  for (ast::Node* declaration : symbol->declarations()) {
    if (isTypeAlias(declaration)) {
      return ast::getContainingFunction(declaration) != nullptr;
    }
  }
  return false;
}

TypeAlias* Checker::getAliasForTypeNode(ast::Node* node) {
  ast::Symbol* symbol = getAliasSymbolForTypeNode(node);
  if (symbol != nullptr) {
    auto typeArgs = getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(symbol);
    TypeAlias* alias = arena_.make<TypeAlias>();
    alias->symbol = symbol;
    alias->typeArguments = arena_.copyArray<Type*>(typeArgs);
    return alias;
  }
  return nullptr;
}

ast::Symbol* Checker::getAliasSymbolForTypeNode(ast::Node* node) {
  ast::Node* host = node->parent;
  while (host != nullptr &&
         (ast::isParenthesizedTypeNode(host) ||
          (ast::isTypeOperatorNode(host) && host->asTypeOperatorNode()->operator_ == ast::Kind::ReadonlyKeyword))) {
    host = host->parent;
  }
  if (host != nullptr && isTypeAlias(host)) {
    return getSymbolOfDeclaration(host);
  }
  return nullptr;
}

std::vector<Type*> Checker::getLocalTypeParametersOfClassOrInterfaceOrTypeAlias(ast::Symbol* symbol) {
  return appendLocalTypeParametersOfClassOrInterfaceOrTypeAlias({}, symbol);
}

bool Checker::isDeferredTypeReferenceNode(ast::Node* node, bool hasDefaultTypeArguments) {
  if (getAliasSymbolForTypeNode(node) != nullptr) {
    return true;
  }
  if (isResolvedByTypeAlias(node)) {
    switch (node->kind) {
      case ast::Kind::ArrayType:
        return mayResolveTypeAlias(node->asArrayTypeNode()->elementType);
      case ast::Kind::TupleType:
        return std::ranges::any_of(node->elements(), [this](ast::Node* e) { return mayResolveTypeAlias(e); });
      case ast::Kind::TypeReference:
        return hasDefaultTypeArguments ||
               std::ranges::any_of(node->typeArguments(), [this](ast::Node* a) { return mayResolveTypeAlias(a); });
      default:
        break;
    }
    core::fatal("Unhandled case in isDeferredTypeReferenceNode");
  }
  return false;
}

bool Checker::isResolvedByTypeAlias(ast::Node* node) {
  ast::Node* parent = node->parent;
  switch (parent->kind) {
    case ast::Kind::ParenthesizedType:
    case ast::Kind::NamedTupleMember:
    case ast::Kind::TypeReference:
    case ast::Kind::UnionType:
    case ast::Kind::IntersectionType:
    case ast::Kind::IndexedAccessType:
    case ast::Kind::ConditionalType:
    case ast::Kind::TypeOperator:
    case ast::Kind::ArrayType:
    case ast::Kind::TupleType:
      return isResolvedByTypeAlias(parent);
    case ast::Kind::TypeAliasDeclaration:
    case ast::Kind::JSTypeAliasDeclaration:
      return true;
    default:
      return false;
  }
}

bool Checker::mayResolveTypeAlias(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::TypeReference:
      return core::hasFlag(resolveTypeReferenceName(node, ast::SymbolFlags::Type, false)->flags(),
                           ast::SymbolFlags::TypeAlias);
    case ast::Kind::TypeQuery:
      return true;
    case ast::Kind::TypeOperator:
      return node->asTypeOperatorNode()->operator_ != ast::Kind::UniqueKeyword && mayResolveTypeAlias(node->type());
    case ast::Kind::ParenthesizedType:
    case ast::Kind::OptionalType:
    case ast::Kind::NamedTupleMember:
      return mayResolveTypeAlias(node->type());
    case ast::Kind::RestType:
      return node->type()->kind != ast::Kind::ArrayType ||
             mayResolveTypeAlias(node->type()->asArrayTypeNode()->elementType);
    case ast::Kind::UnionType:
      return std::ranges::any_of(node->asUnionTypeNode()->types->nodes,
                                 [this](ast::Node* t) { return mayResolveTypeAlias(t); });
    case ast::Kind::IntersectionType:
      return std::ranges::any_of(node->asIntersectionTypeNode()->types->nodes,
                                 [this](ast::Node* t) { return mayResolveTypeAlias(t); });
    case ast::Kind::IndexedAccessType:
      return mayResolveTypeAlias(node->asIndexedAccessTypeNode()->objectType) ||
             mayResolveTypeAlias(node->asIndexedAccessTypeNode()->indexType);
    case ast::Kind::ConditionalType:
      return mayResolveTypeAlias(node->asConditionalTypeNode()->checkType) ||
             mayResolveTypeAlias(node->asConditionalTypeNode()->extendsType) ||
             mayResolveTypeAlias(node->asConditionalTypeNode()->trueType) ||
             mayResolveTypeAlias(node->asConditionalTypeNode()->falseType);
    default:
      return false;
  }
}

bool Checker::checkNoTypeArguments(ast::Node* node, ast::Symbol* symbol) {
  if (!node->typeArguments().empty()) {
    std::string typeName = symbol != nullptr ? symbolToString(symbol)
                                             : scanner::declarationNameToString(node->asTypeReferenceNode()->typeName);
    error(node, diagnostics::Type_0_is_not_generic, {std::move(typeName)});
    return false;
  }
  return true;
}

Type* Checker::getTypeFromUnionTypeNode(ast::Node* node) {
  return cachedTypeNode(node, [&] {
    auto typeNodes = node->asUnionTypeNode()->types->nodes;
    std::vector<Type*> types;
    types.reserve(typeNodes.size());
    for (ast::Node* tn : typeNodes) {
      types.push_back(getTypeFromTypeNode(tn));
    }
    return getUnionTypeEx(types, UnionReduction::Literal, getAliasForTypeNode(node), nullptr /*origin*/);
  });
}

Type* Checker::getTypeFromIntersectionTypeNode(ast::Node* node) {
  return cachedTypeNode(node, [&] {
    TypeAlias* alias = getAliasForTypeNode(node);
    auto typeNodes = node->asIntersectionTypeNode()->types->nodes;
    std::vector<Type*> types;
    types.reserve(typeNodes.size());
    for (ast::Node* tn : typeNodes) {
      types.push_back(getTypeFromTypeNode(tn));
    }
    // We perform no supertype reduction for X & {} or {} & X, where X is one of string, number, bigint,
    // or a pattern literal template type. This enables union types like "a" | "b" | string & {} or
    // "aa" | "ab" | `a${string}` which preserve the literal types for purposes of statement completion.
    bool noSupertypeReduction = false;
    if (types.size() == 2) {
      auto it = std::ranges::find(types, emptyTypeLiteralType_);
      if (it != types.end()) {
        Type* t = types[1 - static_cast<size_t>(it - types.begin())];
        noSupertypeReduction = core::hasFlag(t->flags, TypeFlags::String | TypeFlags::Number | TypeFlags::BigInt) ||
                               (core::hasFlag(t->flags, TypeFlags::TemplateLiteral) && isPatternLiteralType(t));
      }
    }
    return getIntersectionTypeEx(
        types, noSupertypeReduction ? IntersectionFlags::NoSupertypeReduction : IntersectionFlags::None, alias);
  });
}

Type* Checker::getDeclaredTypeOfEnum(ast::Symbol* symbol) {
  if (activeTask_ != nullptr) {
    if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
      if (uint32_t id = activeTask_->read(store_->declaredTypes(), sk.file, sk.key); id != 0) {
        return storeTypeById(id);
      }
      if (const DeclaredTypeLinks* existing = declaredTypeLinks_.tryGet(symbol); existing != nullptr) {
        if (Type* published = loadField(existing->declaredType); published != nullptr) {
          recordLinkedResult(store_->declaredTypes(), sk.file, sk.key, published->id);
          return published;
        }
      }
      TSPP_CENSUS_SYMBOL_MISS(DeclaredType, symbol);
      // An enum member initializer (e.g. `B = E.A.valueOf()`) can re-enter getDeclaredTypeOfEnum(E) while
      // computeEnumMemberValues(E) is still mid-loop. Re-entrant calls write provisional placeholders so the outer
      // call overwrites them with the final post-computeEnumMemberValues types, matching tsgo's overwrite semantics.
      bool isReentrant =
          !activeStoreEnums_.empty() && std::ranges::find(activeStoreEnums_, symbol) != activeStoreEnums_.end();
      if (!isReentrant) {
        activeStoreEnums_.push_back(symbol);
      }
      struct EnumGuard {
        std::vector<ast::Symbol*>& stack;
        bool pushed;
        ~EnumGuard() {
          if (pushed) {
            stack.pop_back();
          }
        }
      } enumGuard{activeStoreEnums_, !isReentrant};
      store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
      std::vector<Type*> memberTypeList;
      std::vector<std::pair<ast::Symbol*, Type*>> memberDeclaredTypes;
      ankerl::unordered_dense::map<ast::Symbol*, size_t> memberIndex;
      for (ast::Node* declaration : symbol->declarations()) {
        if (declaration->kind == ast::Kind::EnumDeclaration) {
          for (ast::Node* member : declaration->members()) {
            if (!ast::hasDynamicName(member)) {
              ast::Symbol* memberSymbol = getSymbolOfDeclaration(member);
              evaluator::Value value = getEnumMemberValue(member).value;
              Type* memberType = nullptr;
              if (!evaluator::isNilValue(value)) {
                memberType = getEnumLiteralType(value, symbol, memberSymbol);
              } else {
                memberType = createComputedEnumType(memberSymbol);
              }
              Type* freshType = getFreshTypeOfLiteralType(memberType);
              auto [it, inserted] = memberIndex.try_emplace(memberSymbol, memberDeclaredTypes.size());
              if (inserted) {
                memberDeclaredTypes.emplace_back(memberSymbol, freshType);
              } else {
                memberDeclaredTypes[it->second].second = freshType;
              }
              memberTypeList.push_back(memberType);
            }
          }
        }
      }
      Type* enumType = nullptr;
      if (!memberTypeList.empty()) {
        TypeAlias* alias = arena_.make<TypeAlias>();
        alias->symbol = symbol;
        enumType = getUnionTypeEx(memberTypeList, UnionReduction::Literal, alias, nullptr /*origin*/);
      } else {
        enumType = createComputedEnumType(symbol);
      }
      if (core::hasFlag(enumType->flags, TypeFlags::Union)) {
        enumType->flags |= TypeFlags::EnumLiteral;
        enumType->symbol = symbol;
      }
      if (isReentrant) {
        for (auto [memberSymbol, freshType] : memberDeclaredTypes) {
          if (StoreKey msk = store_->symbolKey(memberSymbol); msk.valid()) {
            activeTask_->writeProvisional(store_->declaredTypes(), msk.file, msk.key, freshType->id);
          } else {
            storeField(declaredTypeLinks_.get(memberSymbol)->declaredType, freshType);
          }
        }
        activeTask_->writeProvisional(store_->declaredTypes(), sk.file, sk.key, enumType->id);
        // Leave frame uncommitted so diagnostics bubble to the outer getDeclaredTypeOfEnum frame.
        return enumType;
      }
      for (auto [memberSymbol, freshType] : memberDeclaredTypes) {
        if (StoreKey msk = store_->symbolKey(memberSymbol); msk.valid()) {
          TSPP_CENSUS_SYMBOL_MISS(DeclaredType, memberSymbol);
          activeTask_->writeWithPayloads(store_->declaredTypes(), msk.file, msk.key, freshType->id, {});
        } else {
          DeclaredTypeLinks* memberLinks = declaredTypeLinks_.get(memberSymbol);
          if (loadField(memberLinks->declaredType) == nullptr) {
            TSPP_CENSUS_SYMBOL_MISS(DeclaredType, memberSymbol);
          }
          storeField(memberLinks->declaredType, freshType);
        }
      }
      if (shareInstantiationMaps_) {
        // The enum's claim (tryGetDeclaredTypeOfSymbol) lets one task compute it; publish the enum and its members'
        // types for the others, whose own tables do not have them until this task commits.
        for (auto [memberSymbol, freshType] : memberDeclaredTypes) {
          if (store_->symbolKey(memberSymbol).valid()) {
            publishOnce(declaredTypeLinks_.get(memberSymbol)->declaredType, freshType);
          }
        }
        enumType = publishOnce(declaredTypeLinks_.get(symbol)->declaredType, enumType);
      }
      activeTask_->writeWithPayloads(store_->declaredTypes(), sk.file, sk.key, enumType->id, frame.peek());
      frame.commitAndDrop();
      return enumType;
    }
  } else if (hasCommittedToStore_) [[unlikely]] {
    if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
      if (uint32_t id = store::cellValue(store_->declaredTypes().load(sk.key)); id != 0) {
        return storeTypeById(id);
      }
    }
  }
  DeclaredTypeLinks* links = declaredTypeLinks_.get(symbol);
  if (loadField(links->declaredType) == nullptr) {
    TSPP_CENSUS_SYMBOL_MISS(DeclaredType, symbol);
    std::vector<Type*> memberTypeList;
    for (ast::Node* declaration : symbol->declarations()) {
      if (declaration->kind == ast::Kind::EnumDeclaration) {
        for (ast::Node* member : declaration->members()) {
          if (!ast::hasDynamicName(member)) {
            ast::Symbol* memberSymbol = getSymbolOfDeclaration(member);
            evaluator::Value value = getEnumMemberValue(member).value;
            Type* memberType = nullptr;
            if (!evaluator::isNilValue(value)) {
              memberType = getEnumLiteralType(value, symbol, memberSymbol);
            } else {
              memberType = createComputedEnumType(memberSymbol);
            }
            DeclaredTypeLinks* memberLinks = declaredTypeLinks_.get(memberSymbol);
            // A merged enum can lack a store key even when its members have
            // keys. Readers of those members look here before claiming the enum.
            if (loadField(memberLinks->declaredType) == nullptr) {
              TSPP_CENSUS_SYMBOL_MISS(DeclaredType, memberSymbol);
            }
            storeField(memberLinks->declaredType, getFreshTypeOfLiteralType(memberType));
            memberTypeList.push_back(memberType);
          }
        }
      }
    }
    Type* enumType = nullptr;
    if (!memberTypeList.empty()) {
      TypeAlias* alias = arena_.make<TypeAlias>();
      alias->symbol = symbol;
      enumType = getUnionTypeEx(memberTypeList, UnionReduction::Literal, alias, nullptr /*origin*/);
    } else {
      enumType = createComputedEnumType(symbol);
    }
    if (core::hasFlag(enumType->flags, TypeFlags::Union)) {
      enumType->flags |= TypeFlags::EnumLiteral;
      enumType->symbol = symbol;
    }
    storeField(links->declaredType, enumType);
  }
  return loadField(links->declaredType);
}

evaluator::Result Checker::getEnumMemberValue(ast::Node* node) {
  if (!computeEnumMemberValues(node->parent)) {
    return {};
  }
  const EnumMemberLinks* links = enumMemberLinks_.tryGet(node);
  return links != nullptr ? links->value : evaluator::Result{};
}

Type* Checker::createComputedEnumType(ast::Symbol* symbol) {
  Type* regularType = newLiteralType(TypeFlags::Enum, std::monostate{}, nullptr);
  regularType->symbol = symbol;
  Type* freshType = newLiteralType(TypeFlags::Enum, std::monostate{}, regularType);
  freshType->symbol = symbol;
  regularType->asLiteralType()->freshType = freshType;
  freshType->asLiteralType()->freshType = freshType;
  return regularType;
}

Type* Checker::getDeclaredTypeOfEnumMember(ast::Symbol* symbol) {
  if (activeTask_ != nullptr) {
    if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
      if (uint32_t id = activeTask_->read(store_->declaredTypes(), sk.file, sk.key); id != 0) {
        return storeTypeById(id);
      }
      if (const DeclaredTypeLinks* existing = declaredTypeLinks_.tryGet(symbol); existing != nullptr) {
        if (Type* published = loadField(existing->declaredType); published != nullptr) {
          recordLinkedResult(store_->declaredTypes(), sk.file, sk.key, published->id);
          return published;
        }
      }
      store::Task::QueryFrameScope<store::DiagnosticPayload> frame(*activeTask_, diagnosticFrames_);
      // Through getDeclaredTypeOfSymbol, so the parent enum's claim decides which task computes it.
      Type* enumType = shareInstantiationMaps_ ? getDeclaredTypeOfSymbol(getParentOfSymbol(symbol))
                                               : getDeclaredTypeOfEnum(getParentOfSymbol(symbol));
      if (uint32_t id = activeTask_->read(store_->declaredTypes(), sk.file, sk.key); id != 0) {
        return storeTypeById(id);
      }
      Type* resolved = enumType;
      if (const DeclaredTypeLinks* existing = declaredTypeLinks_.tryGet(symbol);
          existing != nullptr && loadField(existing->declaredType) != nullptr) {
        resolved = loadField(existing->declaredType);
      } else {
        TSPP_CENSUS_SYMBOL_MISS(DeclaredType, symbol);
      }
      activeTask_->writeWithPayloads(store_->declaredTypes(), sk.file, sk.key, resolved->id, frame.peek());
      frame.commitAndDrop();
      return resolved;
    }
  } else if (hasCommittedToStore_) [[unlikely]] {
    if (StoreKey sk = store_->symbolKey(symbol); sk.valid()) {
      if (uint32_t id = store::cellValue(store_->declaredTypes().load(sk.key)); id != 0) {
        return storeTypeById(id);
      }
    }
  }
  DeclaredTypeLinks* links = declaredTypeLinks_.get(symbol);
  if (loadField(links->declaredType) == nullptr) {
    Type* enumType = sharesClaims() ? getDeclaredTypeOfSymbol(getParentOfSymbol(symbol))
                                    : getDeclaredTypeOfEnum(getParentOfSymbol(symbol));
    if (loadField(links->declaredType) == nullptr) {
      TSPP_CENSUS_SYMBOL_MISS(DeclaredType, symbol);
      storeField(links->declaredType, enumType);
    }
  }
  return loadField(links->declaredType);
}

bool Checker::computeEnumMemberValues(ast::Node* node) {
  if (shareInstantiationMaps_) {
    // EnumValuesComputed stops recursion before the values are filled in. Only the task holding the
    // declared-type claim can read those partial results. A wait cycle forces a recheck, so the caller
    // can use an unknown value for this pass without reading the other task's links.
    ast::Symbol* symbol = getSymbolOfDeclaration(node);
    std::atomic<uint8_t>& state = declaredTypeLinks_.get(symbol)->declaredState;
    if (state.load(std::memory_order_acquire) != 2 && !holdsClaim(&state)) {
      getDeclaredTypeOfSymbol(symbol);
      if (state.load(std::memory_order_acquire) != 2) {
        return false;
      }
    }
  }
  NodeLinks* nodeLinks = nodeLinks_.get(node);
  if (!core::hasFlag(nodeLinks->flags, NodeCheckFlags::EnumValuesComputed)) {
    nodeLinks->flags |= NodeCheckFlags::EnumValuesComputed;
    std::optional<jsnum::Number> autoValue = jsnum::Number(0.0);
    ast::Node* previous = nullptr;
    for (ast::Node* member : node->members()) {
      evaluator::Result result = computeEnumMemberValue(member, autoValue, previous);
      enumMemberLinks_.get(member)->value = result;
      if (const auto* numVal = std::get_if<jsnum::Number>(&result.value)) {
        autoValue = jsnum::Number(numVal->value + 1.0);
      } else {
        autoValue = std::nullopt;
      }
      previous = member;
    }
  }
  return true;
}

evaluator::Result Checker::computeEnumMemberValue(ast::Node* member, std::optional<jsnum::Number> autoValue,
                                                  ast::Node* previous) {
  if (ast::isComputedNonLiteralName(member->name())) {
    error(member->name(), diagnostics::Computed_property_names_are_not_allowed_in_enums);
  } else if (ast::isBigIntLiteral(member->name())) {
    error(member->name(), diagnostics::An_enum_member_cannot_have_a_numeric_name);
  } else {
    std::string text = ast::getTextOfPropertyName(member->name());
    if (jsnum::isNumericLiteralName(text) && !ast::isInfinityOrNaNString(text)) {
      error(member->name(), diagnostics::An_enum_member_cannot_have_a_numeric_name);
    }
  }
  if (member->initializer() != nullptr) {
    return computeConstantEnumMemberValue(member);
  }
  // In ambient non-const numeric enum declarations, enum members without initializers are
  // considered computed members (as opposed to having auto-incremented values).
  if (core::hasFlag(member->parent->flags, ast::NodeFlags::Ambient) && !ast::isEnumConst(member->parent)) {
    return evaluator::newResult(std::monostate{}, false, false, false);
  }
  // If the member declaration specifies no value, the member is considered a constant enum member.
  // If the member is the first member in the enum declaration, it is assigned the value zero.
  // Otherwise, it is assigned the value of the immediately preceding member plus one, and an error
  // occurs if the immediately preceding member is not a constant enum member.
  if (!autoValue.has_value()) {
    error(member->name(), diagnostics::Enum_member_must_have_initializer);
    return evaluator::newResult(std::monostate{}, false, false, false);
  }
  if (core::getIsolatedModules(compilerOptions_) && previous != nullptr && previous->initializer() != nullptr) {
    evaluator::Result prevValue = getEnumMemberValue(previous);
    bool prevIsNum = std::holds_alternative<jsnum::Number>(prevValue.value);
    if (!prevIsNum || prevValue.resolvedOtherFiles) {
      error(
          member->name(),
          diagnostics::
              Enum_member_following_a_non_literal_numeric_member_must_have_an_initializer_when_isolatedModules_is_enabled);
    }
  }
  return evaluator::newResult(*autoValue, false, false, false);
}

evaluator::Result Checker::computeConstantEnumMemberValue(ast::Node* member) {
  bool isConstEnum = ast::isEnumConst(member->parent);
  ast::Node* initializer = member->initializer();
  evaluator::Result result = evaluator_(initializer, member);
  if (!evaluator::isNilValue(result.value)) {
    if (isConstEnum) {
      if (const auto* numValue = std::get_if<jsnum::Number>(&result.value);
          numValue != nullptr && (numValue->isInf() || numValue->isNaN())) {
        error(initializer, numValue->isNaN()
                               ? diagnostics::X_const_enum_member_initializer_was_evaluated_to_disallowed_value_NaN
                               : diagnostics::X_const_enum_member_initializer_was_evaluated_to_a_non_finite_value);
      }
    }
    if (core::getIsolatedModules(compilerOptions_)) {
      if (std::holds_alternative<std::string>(result.value) && !result.isSyntacticallyString) {
        std::string memberName =
            std::string(member->parent->name()->text()) + "." + std::string(member->name()->text());
        error(
            initializer,
            diagnostics::
                X_0_has_a_string_type_but_must_have_syntactically_recognizable_string_syntax_when_isolatedModules_is_enabled,
            {std::move(memberName)});
      }
    }
  } else if (isConstEnum) {
    error(initializer, diagnostics::X_const_enum_member_initializers_must_be_constant_expressions);
  } else if (core::hasFlag(member->parent->flags, ast::NodeFlags::Ambient)) {
    error(initializer, diagnostics::In_ambient_enum_declarations_member_initializer_must_be_constant_expression);
  } else {
    checkTypeAssignableTo(checkExpression(initializer), numberType_, initializer,
                          &diagnostics::Type_0_is_not_assignable_to_type_1_as_required_for_computed_enum_member_values);
  }
  return result;
}

evaluator::Result Checker::evaluateEntity(ast::Node* expr, ast::Node* location) {
  switch (expr->kind) {
    case ast::Kind::Identifier:
    case ast::Kind::PropertyAccessExpression: {
      ast::Symbol* symbol = resolveEntityName(expr, ast::SymbolFlags::Value, true /*ignoreErrors*/, false, nullptr);
      if (symbol == nullptr) {
        return evaluator::newResult(std::monostate{}, false, false, false);
      }
      if (expr->kind == ast::Kind::Identifier) {
        if (ast::isInfinityOrNaNString(expr->text()) &&
            symbol == getGlobalSymbol(expr->text(), ast::SymbolFlags::Value, nullptr /*diagnostic*/)) {
          return evaluator::newResult(jsnum::fromString(expr->text()), false, false, false);
        }
      }
      if (core::hasFlag(symbol->flags(), ast::SymbolFlags::EnumMember)) {
        if (location != nullptr) {
          return evaluateEnumMember(expr, symbol, location);
        }
        return getEnumMemberValue(symbol->valueDeclaration());
      }
      if (isConstantVariable(symbol)) {
        ast::Node* declaration = symbol->valueDeclaration();
        if (declaration != nullptr && ast::isVariableDeclaration(declaration) && declaration->type() == nullptr &&
            declaration->initializer() != nullptr &&
            (location == nullptr ||
             (declaration != location && isBlockScopedNameDeclaredBeforeUse(declaration, location)))) {
          evaluator::Result result = evaluator_(declaration->initializer(), declaration);
          if (location != nullptr && ast::getSourceFileOfNode(location) != ast::getSourceFileOfNode(declaration)) {
            return evaluator::newResult(std::move(result.value), false, true, true);
          }
          return evaluator::newResult(std::move(result.value), result.isSyntacticallyString, result.resolvedOtherFiles,
                                      true /*hasExternalReferences*/);
        }
      }
      return evaluator::newResult(std::monostate{}, false, false, false);
    }
    case ast::Kind::ElementAccessExpression: {
      ast::Node* root = expr->expression();
      ast::Node* argExpr = expr->asElementAccessExpression()->argumentExpression;
      if (ast::isEntityNameExpression(root) && ast::isStringLiteralLike(argExpr)) {
        ast::Symbol* rootSymbol =
            resolveEntityName(root, ast::SymbolFlags::Value, true /*ignoreErrors*/, false, nullptr);
        if (rootSymbol != nullptr && core::hasFlag(rootSymbol->flags(), ast::SymbolFlags::Enum)) {
          std::string_view name = argExpr->text();
          ast::Symbol* member = ast::symbolTableGet(rootSymbol->exports(), name);
          if (member != nullptr && core::hasFlag(member->flags(), ast::SymbolFlags::EnumMember)) {
            if (location != nullptr) {
              return evaluateEnumMember(expr, member, location);
            }
            return getEnumMemberValue(member->valueDeclaration());
          }
        }
      }
      return evaluator::newResult(std::monostate{}, false, false, false);
    }
    default:
      core::fatal("Unhandled case in evaluateEntity");
  }
}

evaluator::Result Checker::evaluateEnumMember(ast::Node* expr, ast::Symbol* symbol, ast::Node* location) {
  ast::Node* declaration = symbol->valueDeclaration();
  if (declaration == nullptr || declaration == location) {
    error(expr, diagnostics::Property_0_is_used_before_being_assigned, {symbolToString(symbol)});
    return evaluator::newResult(std::monostate{}, false, false, false);
  }
  if (!isBlockScopedNameDeclaredBeforeUse(declaration, location)) {
    error(
        expr,
        diagnostics::
            A_member_initializer_in_a_enum_declaration_cannot_reference_members_declared_after_it_including_members_defined_in_other_enums);
    return evaluator::newResult(jsnum::Number(0.0), false, false, false);
  }
  evaluator::Result value = getEnumMemberValue(declaration);
  if (location->parent != declaration->parent) {
    return evaluator::newResult(std::move(value.value), value.isSyntacticallyString, value.resolvedOtherFiles,
                                true /*hasExternalReferences*/);
  }
  return value;
}

Type* Checker::getDeclaredTypeOfAlias(ast::Symbol* symbol) {
  return cachedDeclaredType(symbol, [&] { return getDeclaredTypeOfSymbol(resolveAlias(symbol)); });
}

Type* Checker::getTypeFromTypeQueryNode(ast::Node* node) {
  return cachedTypeNode(node, [&] {
    Type* t = checkExpressionWithTypeArguments(node);
    return getRegularTypeOfLiteralType(getWidenedType(t));
  });
}

Type* Checker::getTypeFromArrayOrTupleTypeNode(ast::Node* node) {
  return cachedTypeNode(node, [&]() -> Type* {
    Type* target = getArrayOrTupleTargetType(node);
    if (target == emptyGenericType_) {
      return emptyObjectType_;
    }
    if (!(node->kind == ast::Kind::TupleType &&
          std::ranges::any_of(node->elements(), [this](ast::Node* e) { return isVariadicTupleElement(e); })) &&
        isDeferredTypeReferenceNode(node, false)) {
      if (node->kind == ast::Kind::TupleType && node->elements().empty()) {
        return target;
      }
      return createDeferredTypeReference(target, node, nullptr /*mapper*/, nullptr /*alias*/);
    }
    std::vector<Type*> elementTypes;
    if (node->kind == ast::Kind::ArrayType) {
      elementTypes.push_back(getTypeFromTypeNode(node->asArrayTypeNode()->elementType));
    } else {
      for (ast::Node* e : node->elements()) {
        elementTypes.push_back(getTypeFromTypeNode(e));
      }
    }
    if (core::hasFlag(target->objectFlags, ObjectFlags::Tuple)) {
      return createNormalizedTupleTypeEx(target, elementTypes, ObjectFlags::FromTypeNode);
    }
    return createTypeReferenceEx(target, elementTypes, ObjectFlags::FromTypeNode);
  });
}

bool Checker::isVariadicTupleElement(ast::Node* node) {
  return core::hasFlag(getTupleElementFlags(node), ElementFlags::Variadic);
}

Type* Checker::getArrayOrTupleTargetType(ast::Node* node) {
  bool readonly = isReadonlyTypeOperator(node->parent);
  ast::Node* elementType = getArrayElementTypeNode(node);
  if (elementType != nullptr) {
    return readonly ? globalReadonlyArrayType_ : globalArrayType_;
  }
  std::vector<TupleElementInfo> elementInfos;
  for (ast::Node* e : node->elements()) {
    elementInfos.push_back(getTupleElementInfo(e));
  }
  return getTupleTargetType(elementInfos, readonly);
}

bool Checker::isReadonlyTypeOperator(ast::Node* node) {
  return ast::isTypeOperatorNode(node) && node->asTypeOperatorNode()->operator_ == ast::Kind::ReadonlyKeyword;
}

Type* Checker::getTypeFromNamedTupleTypeNode(ast::Node* node) {
  return cachedTypeNode(node, [&]() -> Type* {
    if (node->asNamedTupleMember()->dotDotDotToken != nullptr) {
      return getTypeFromRestTypeNode(node);
    }
    return addOptionalityEx(getTypeFromTypeNode(node->type()), true /*isProperty*/,
                            node->asNamedTupleMember()->questionToken != nullptr);
  });
}

Type* Checker::getTypeFromRestTypeNode(ast::Node* node) {
  ast::Node* typeNode = node->type();
  if (ast::Node* elementTypeNode = getArrayElementTypeNode(typeNode); elementTypeNode != nullptr) {
    typeNode = elementTypeNode;
  }
  return getTypeFromTypeNode(typeNode);
}

ast::Node* Checker::getArrayElementTypeNode(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::ParenthesizedType:
      return getArrayElementTypeNode(node->type());
    case ast::Kind::TupleType:
      if (node->elements().size() == 1) {
        node = node->elements()[0];
        if (node->kind == ast::Kind::RestType) {
          return getArrayElementTypeNode(node->type());
        }
        if (node->kind == ast::Kind::NamedTupleMember && node->asNamedTupleMember()->dotDotDotToken != nullptr) {
          return getArrayElementTypeNode(node->type());
        }
      }
      break;
    case ast::Kind::ArrayType:
      return node->asArrayTypeNode()->elementType;
    default:
      break;
  }
  return nullptr;
}

Type* Checker::getTypeFromOptionalTypeNode(ast::Node* node) {
  return addOptionalityEx(getTypeFromTypeNode(node->type()), true /*isProperty*/, true /*isOptional*/);
}

IndexInfo* Checker::newIndexInfo(Type* keyType, Type* valueType, bool isReadonly, ast::Node* declaration,
                                 std::span<ast::Node* const> components) {
  IndexInfo* info = arena_.make<IndexInfo>();
  info->keyType = keyType;
  info->valueType = valueType;
  info->isReadonly = isReadonly;
  info->declaration = declaration;
  info->components = arena_.copyArray(components);
  return info;
}

Type* Checker::getConditionalFlowTypeOfType(Type* t, ast::Node* node) {
  std::vector<Type*> constraints;
  bool covariant = true;
  while (node != nullptr && !ast::isStatement(node) && node->kind != ast::Kind::JSDoc) {
    ast::Node* parent = node->parent;
    // only consider variance flipped by parameter locations - `keyof` types would usually be considered variance
    // inverting, but often get used in indexed accesses where they behave sortof invariantly, but our checking is
    // lax
    if (ast::isParameterDeclaration(parent)) {
      covariant = !covariant;
    }
    // Always substitute on type parameters, regardless of variance, since even
    // in contravariant positions, they may rely on substituted constraints to be valid
    if ((covariant || core::hasFlag(t->flags, TypeFlags::TypeVariable)) && ast::isConditionalTypeNode(parent) &&
        node == parent->asConditionalTypeNode()->trueType) {
      if (Type* constraint = getImpliedConstraint(t, parent->asConditionalTypeNode()->checkType,
                                                  parent->asConditionalTypeNode()->extendsType);
          constraint != nullptr) {
        constraints.push_back(constraint);
      }
    } else if (core::hasFlag(t->flags, TypeFlags::TypeParameter) && ast::isMappedTypeNode(parent) &&
               parent->asMappedTypeNode()->nameType == nullptr && node == parent->asMappedTypeNode()->type) {
      Type* mappedType = getTypeFromTypeNode(parent);
      if (getTypeParameterFromMappedType(mappedType) == getActualTypeVariable(t)) {
        if (Type* typeParameter = getHomomorphicTypeVariable(mappedType); typeParameter != nullptr) {
          Type* constraint = getConstraintOfTypeParameter(typeParameter);
          if (constraint != nullptr && everyType(constraint, [this](Type* m) { return isArrayOrTupleType(m); })) {
            Type* types[] = {numberType_, numericStringType_};
            constraints.push_back(getUnionType(types));
          }
        }
      }
    }
    node = parent;
  }
  if (!constraints.empty()) {
    return getSubstitutionType(t, getIntersectionType(constraints));
  }
  return t;
}

Type* Checker::getImpliedConstraint(Type* t, ast::Node* checkNode, ast::Node* extendsNode) {
  if (isUnaryTupleTypeNode(checkNode) && isUnaryTupleTypeNode(extendsNode)) {
    return getImpliedConstraint(t, checkNode->elements()[0], extendsNode->elements()[0]);
  }
  if (getActualTypeVariable(getTypeFromTypeNode(checkNode)) == getActualTypeVariable(t)) {
    return getTypeFromTypeNode(extendsNode);
  }
  return nullptr;
}

bool isUnaryTupleTypeNode(ast::Node* node) { return ast::isTupleTypeNode(node) && node->elements().size() == 1; }

Type* Checker::newType(TypeFlags flags, ObjectFlags objectFlags, Type* t, TypeKind kind) {
  typeCount_++;
  t->flags = flags;
  t->objectFlags = objectFlags & ~(ObjectFlags::CouldContainTypeVariablesComputed |
                                   ObjectFlags::CouldContainTypeVariables | ObjectFlags::MembersResolved);
  t->id = typeCount_;
  t->kind = kind;
  if (store_ != nullptr) {
    // Store mode: a program-wide id, so the shared tables name the same type to every task.
    if (storeTypeIds_.next == storeTypeIds_.end) {
      storeTypeIds_.next = store_->types().reserve(kStoreIdBlock);
      storeTypeIds_.end = storeTypeIds_.next + kStoreIdBlock;
      if (shareInstantiationMaps_) {
        size_t block = typeBlock(storeTypeIds_.next);
        ownTypeBlocks_.resize(block + 1);
        ownTypeBlocks_[block] = 1;
      }
    }
    t->id = storeTypeIds_.next++;
    store_->types().set(t->id, t);
  }
  if (recordPreludeTypes_ != nullptr) {
    recordPreludeTypes_->push_back(t);
  }
  return t;
}

Type* Checker::newIntrinsicType(TypeFlags flags, std::string_view intrinsicName) {
  return newIntrinsicTypeEx(flags, intrinsicName, ObjectFlags::None);
}

Type* Checker::newIntrinsicTypeEx(TypeFlags flags, std::string_view intrinsicName, ObjectFlags objectFlags) {
  IntrinsicType* data = arena_.make<IntrinsicType>();
  data->intrinsicName = intrinsicName;
  return newType(flags, objectFlags, data->asType(), TypeKind::Intrinsic);
}

Type* Checker::createWideningType(Type* nonWideningType) {
  if (strictNullChecks_) {
    return nonWideningType;
  }
  Type* t = newIntrinsicType(nonWideningType->flags, nonWideningType->asIntrinsicType()->intrinsicName);
  t->objectFlags |= ObjectFlags::ContainsWideningType;
  return t;
}

Type* Checker::createUnknownUnionType() {
  if (strictNullChecks_) {
    std::array<Type*, 3> parts = {undefinedType_, nullType_, unknownEmptyObjectType_};
    return getUnionType(parts);
  }
  return unknownType_;
}

Type* Checker::newLiteralType(TypeFlags flags, LiteralValue value, Type* regularType) {
  LiteralType* data = arena_.make<LiteralType>();
  data->value = value;
  Type* t = newType(flags, ObjectFlags::None, data->asType(), TypeKind::Literal);
  data->regularType = regularType != nullptr ? regularType : t;
  return t;
}

Type* Checker::newObjectType(ObjectFlags objectFlags, ast::Symbol* symbol) {
  Type* t = nullptr;
  TypeKind kind = TypeKind::Object;
  if (core::hasFlag(objectFlags, ObjectFlags::ClassOrInterface)) {
    t = arena_.make<InterfaceType>()->asType();
    kind = TypeKind::Interface;
  } else if (core::hasFlag(objectFlags, ObjectFlags::Tuple)) {
    t = arena_.make<TupleType>()->asType();
    kind = TypeKind::Tuple;
  } else if (core::hasFlag(objectFlags, ObjectFlags::Reference)) {
    t = arena_.make<TypeReference>()->asType();
    kind = TypeKind::TypeReference;
  } else if (core::hasFlag(objectFlags, ObjectFlags::Mapped)) {
    t = arena_.make<MappedType>()->asType();
    kind = TypeKind::Mapped;
  } else if (core::hasFlag(objectFlags, ObjectFlags::ReverseMapped)) {
    t = arena_.make<ReverseMappedType>()->asType();
    kind = TypeKind::ReverseMapped;
  } else if (core::hasFlag(objectFlags, ObjectFlags::EvolvingArray)) {
    t = arena_.make<EvolvingArrayType>()->asType();
    kind = TypeKind::EvolvingArray;
  } else if (core::hasFlag(objectFlags, ObjectFlags::InstantiationExpressionType)) {
    t = arena_.make<InstantiationExpressionType>()->asType();
    kind = TypeKind::InstantiationExpression;
  } else if (core::hasFlag(objectFlags, ObjectFlags::Anonymous)) {
    t = arena_.make<ObjectType>()->asType();
    kind = TypeKind::Object;
  } else {
    core::fatal("Unhandled case in newObjectType");
  }
  newType(TypeFlags::Object, objectFlags, t, kind);
  t->symbol = symbol;
  return t;
}

Type* Checker::newAnonymousType(ast::Symbol* symbol, ast::SymbolTable* members,
                                std::span<Signature* const> callSignatures,
                                std::span<Signature* const> constructSignatures,
                                std::span<IndexInfo* const> indexInfos) {
  Type* t = newObjectType(ObjectFlags::Anonymous, symbol);
  setStructuredTypeMembers(t, members, callSignatures, constructSignatures, indexInfos);
  return t;
}

Type* Checker::tryCreateTypeReference(Type* target, std::span<Type* const> typeArguments) {
  if (!typeArguments.empty() && target == emptyGenericType_) {
    return unknownType_;
  }
  return createTypeReference(target, typeArguments);
}

Type* Checker::createTypeReference(Type* target, std::span<Type* const> typeArguments) {
  return createTypeReferenceEx(target, typeArguments, ObjectFlags::None);
}

Type* Checker::createTypeReferenceEx(Type* target, std::span<Type* const> typeArguments, ObjectFlags objectFlags) {
  CacheHashKey id = getTypeListKey(typeArguments);
  InterfaceType* intf = target->asInterfaceType();
  InstantiationMap& inst = ensureInstantiations(intf);
  if (Type* found = inst.find(id); found != nullptr) {
    return found;
  }
  TSPP_CENSUS_TYPE_MISS(TypeReference);
  Type* t =
      newObjectType(ObjectFlags::Reference | objectFlags | getPropagatingFlagsOfTypes(typeArguments, TypeFlags::None),
                    target->symbol);
  TypeReference* d = t->asTypeReference();
  d->target = target;
  setResolvedTypeArguments(d, arena_.copyArray(typeArguments));
  t = inst.insert(id, t);
  return t;
}

void Checker::setStructuredTypeMembers(Type* t, ast::SymbolTable* members, std::span<Signature* const> callSignatures,
                                       std::span<Signature* const> constructSignatures,
                                       std::span<IndexInfo* const> indexInfos) {
  addTypeObjectFlags(t, ObjectFlags::MembersResolved);
  StructuredType* data = t->asStructuredType();
  setStructuredMembers(data, members);
  setStructuredProperties(data, getNamedMembers(members));
  setStructuredTypeSignatures(data, callSignatures, constructSignatures, indexInfos);
}

void Checker::setStructuredTypeSignatures(StructuredType* data, std::span<Signature* const> callSignatures,
                                          std::span<Signature* const> constructSignatures,
                                          std::span<IndexInfo* const> indexInfos) {
  if (structuredExtra(data) == nullptr && callSignatures.empty() && constructSignatures.empty() && indexInfos.empty()) {
    return;
  }
  StructuredTypeExtra* extra = ensureStructuredExtra(data);
  if (!callSignatures.empty()) {
    if (!constructSignatures.empty()) {
      std::vector<Signature*> combined;
      combined.reserve(callSignatures.size() + constructSignatures.size());
      combined.insert(combined.end(), callSignatures.begin(), callSignatures.end());
      combined.insert(combined.end(), constructSignatures.begin(), constructSignatures.end());
      extra->signatures = arena_.copyArray<Signature*>(combined);
    } else {
      extra->signatures = arena_.copyArray(callSignatures);
    }
    extra->callSignatureCount = static_cast<int32_t>(callSignatures.size());
  } else {
    extra->signatures =
        constructSignatures.empty() ? std::span<Signature* const>{} : arena_.copyArray(constructSignatures);
    extra->callSignatureCount = 0;
  }
  extra->indexInfos = indexInfos.empty() ? std::span<IndexInfo* const>{} : arena_.copyArray(indexInfos);
}

Type* Checker::newTypeParameter(ast::Symbol* symbol) {
  Type* t = newType(TypeFlags::TypeParameter, ObjectFlags::None, arena_.make<TypeParameter>()->asType(),
                    TypeKind::TypeParameter);
  t->symbol = symbol;
  return t;
}

ObjectFlags Checker::getPropagatingFlagsOfTypes(std::span<Type* const> types, TypeFlags excludeKinds) {
  ObjectFlags result = ObjectFlags::None;
  for (const Type* t : types) {
    if (!core::hasFlag(t->flags, excludeKinds)) {
      result |= t->objectFlags;
    }
  }
  return result & ObjectFlags::PropagatingFlags;
}

Type* Checker::newUnionType(ObjectFlags objectFlags, std::span<Type* const> types) {
  UnionType* data = arena_.make<UnionType>();
  data->types = arena_.copyArray(types);
  return newType(TypeFlags::Union, objectFlags, data->asType(), TypeKind::Union);
}

Type* Checker::newIntersectionType(ObjectFlags objectFlags, std::span<Type* const> types) {
  IntersectionType* data = arena_.make<IntersectionType>();
  data->types = arena_.copyArray(types);
  return newType(TypeFlags::Intersection, objectFlags, data->asType(), TypeKind::Intersection);
}

Type* Checker::newTemplateLiteralType(std::span<std::string_view const> texts, std::span<Type* const> types) {
  TemplateLiteralType* data = arena_.make<TemplateLiteralType>();
  std::span<std::string_view> copiedTexts = arena_.makeArray<std::string_view>(texts.size());
  for (size_t i = 0; i < texts.size(); ++i) {
    copiedTexts[i] = arena_.copyString(texts[i]);
  }
  data->texts = copiedTexts;
  data->types = arena_.copyArray(types);
  return newType(TypeFlags::TemplateLiteral, ObjectFlags::None, data->asType(), TypeKind::TemplateLiteral);
}

Type* Checker::newStringMappingType(ast::Symbol* symbol, Type* target) {
  StringMappingType* data = arena_.make<StringMappingType>();
  data->target = target;
  Type* t = newType(TypeFlags::StringMapping, ObjectFlags::None, data->asType(), TypeKind::StringMapping);
  t->symbol = symbol;
  return t;
}

Signature* Checker::newSignature(SignatureFlags flags, ast::Node* declaration, std::span<Type* const> typeParameters,
                                 ast::Symbol* thisParameter, std::span<ast::Symbol* const> parameters,
                                 Type* resolvedReturnType, TypePredicate* resolvedTypePredicate,
                                 int32_t minArgumentCount) {
  signatureCount_++;
  Signature* sig = arena_.make<Signature>();
  sig->id = signatureCount_;
  sig->flags = flags;
  sig->declaration = declaration;
  setSignatureTypeParameters(sig, typeParameters);
  sig->parameters = arena_.copyArray(parameters);
  setSignatureThisParameter(sig, thisParameter);
  sig->resolvedReturnType = resolvedReturnType;
  setSignatureResolvedTypePredicate(sig, resolvedTypePredicate);
  sig->minArgumentCount = minArgumentCount;
  sig->resolvedMinArgumentCount = -1;
  if (store_ != nullptr) {
    if (storeSignatureIds_.next == storeSignatureIds_.end) {
      storeSignatureIds_.next = store_->signatures().reserve(kStoreIdBlock);
      storeSignatureIds_.end = storeSignatureIds_.next + kStoreIdBlock;
    }
    sig->id = storeSignatureIds_.next++;
    store_->signatures().set(sig->id, sig);
  }
  if (recordPreludeSignatures_ != nullptr) {
    recordPreludeSignatures_->push_back(sig);
  }
  return sig;
}

Type* Checker::getRegularTypeOfLiteralType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Freshable)) {
    return t->asLiteralType()->regularType;
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    UnionType* u = t->asUnionType();
    if (unionRegularType(u) == nullptr) {
      setUnionRegularType(u, mapType(t, [this](Type* m) { return getRegularTypeOfLiteralType(m); }));
    }
    return unionRegularType(u);
  }
  return t;
}

Type* Checker::getFreshTypeOfLiteralType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Freshable)) {
    LiteralType* d = t->asLiteralType();
    Type* fresh = literalFreshType(d);
    if (fresh == nullptr) {
      fresh = newLiteralType(t->flags, d->value, t);
      fresh->symbol = t->symbol;
      fresh->asLiteralType()->freshType = fresh;
      setLiteralFreshType(d, fresh);
    }
    return fresh;
  }
  return t;
}

Type* Checker::getStringLiteralType(std::string_view value) {
  if (auto found = interns_->stringLiteralTypes_.find(value); found != nullptr) {
    return found;
  }
  std::string_view owned = arena_.copyString(value);
  Type* t = newLiteralType(TypeFlags::StringLiteral, owned, nullptr);
  t = interns_->stringLiteralTypes_.insert(owned, t);
  return t;
}

Type* Checker::getNumberLiteralType(jsnum::Number value) {
  if (value.isNaN()) {
    if (nanType_ == nullptr) {
      nanType_ = newLiteralType(TypeFlags::NumberLiteral, value, nullptr);
    }
    return nanType_;
  }
  if (auto found = interns_->numberLiteralTypes_.find(value); found != nullptr) {
    return found;
  }
  Type* t = newLiteralType(TypeFlags::NumberLiteral, value, nullptr);
  t = interns_->numberLiteralTypes_.insert(value, t);
  return t;
}

Type* Checker::getBigIntLiteralType(BigIntValue value) {
  if (auto found = interns_->bigintLiteralTypes_.find(value); found != nullptr) {
    return found;
  }
  BigIntValue owned{value.negative, arena_.copyString(value.base10Value)};
  Type* t = newLiteralType(TypeFlags::BigIntLiteral, owned, nullptr);
  t = interns_->bigintLiteralTypes_.insert(owned, t);
  return t;
}

Type* Checker::getEnumLiteralType(const evaluator::Value& value, ast::Symbol* enumSymbol, ast::Symbol* symbol) {
  TypeFlags flags = TypeFlags::None;
  EnumLiteralKey key{};
  key.enumSymbol = enumSymbol;
  if (const auto* s = std::get_if<std::string>(&value)) {
    flags = TypeFlags::EnumLiteral | TypeFlags::StringLiteral;
    key.tag = 0;
    key.stringValue = *s;
    if (auto found = interns_->enumLiteralTypes_.find(key); found != nullptr) {
      return found;
    }
    std::string_view owned = arena_.copyString(*s);
    key.stringValue = owned;
    Type* t = newLiteralType(flags, owned, nullptr);
    t->symbol = symbol;
    t = interns_->enumLiteralTypes_.insert(key, t);
    return t;
  }
  if (const auto* num = std::get_if<jsnum::Number>(&value)) {
    flags = TypeFlags::EnumLiteral | TypeFlags::NumberLiteral;
    if (num->isNaN()) {
      if (auto found = interns_->enumNaNLiteralTypes_.find(enumSymbol); found != nullptr) {
        return found;
      }
      Type* t = newLiteralType(flags, *num, nullptr);
      t->symbol = symbol;
      t = interns_->enumNaNLiteralTypes_.insert(enumSymbol, t);
      return t;
    }
    key.tag = 1;
    key.numberValue = num->value == 0.0 ? 0.0 : num->value;
    if (auto found = interns_->enumLiteralTypes_.find(key); found != nullptr) {
      return found;
    }
    Type* t = newLiteralType(flags, *num, nullptr);
    t->symbol = symbol;
    t = interns_->enumLiteralTypes_.insert(key, t);
    return t;
  }
  core::fatal("Unhandled case in getEnumLiteralType");
}

Type* Checker::getMatchingNonEnumLiteral(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::EnumLiteral)) {
    if (core::hasFlag(t->flags, TypeFlags::StringLiteral)) {
      return interns_->stringLiteralTypes_.find(getStringLiteralValue(t));
    }
    if (core::hasFlag(t->flags, TypeFlags::NumberLiteral)) {
      return interns_->numberLiteralTypes_.find(getNumberLiteralValue(t));
    }
  }
  return nullptr;
}

bool isNeitherUnitTypeNorNever(Type* t) { return !core::hasFlag(t->flags, TypeFlags::Unit | TypeFlags::Never); }

bool Checker::isUnitLikeType(Type* t) {
  // Intersections that reduce to 'never' (e.g. 'T & null' where 'T extends {}') are not unit types.
  t = getBaseConstraintOrType(t);
  // Scan intersections such that tagged literal types are considered unit types.
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    return std::ranges::any_of(t->types(), [](Type* m) { return isUnitType(m); });
  }
  return isUnitType(t);
}

Type* Checker::extractUnitType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    if (auto it = std::ranges::find_if(t->types(), [](Type* m) { return isUnitType(m); }); it != t->types().end()) {
      return *it;
    }
  }
  return t;
}

Type* Checker::getBaseTypeOfLiteralType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::EnumLike)) {
    return getBaseTypeOfEnumLikeType(t);
  }
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral | TypeFlags::TemplateLiteral | TypeFlags::StringMapping)) {
    return stringType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::NumberLiteral)) {
    return numberType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::BigIntLiteral)) {
    return bigintType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::BooleanLiteral)) {
    return booleanType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    return getBaseTypeOfLiteralTypeUnion(t);
  }
  return t;
}

Type* Checker::getBaseTypeOfLiteralTypeForComparison(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral | TypeFlags::TemplateLiteral | TypeFlags::StringMapping)) {
    return stringType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::NumberLiteral | TypeFlags::Enum)) {
    return numberType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::BigIntLiteral)) {
    return bigintType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::BooleanLiteral)) {
    return booleanType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    return mapType(t, [this](Type* m) { return getBaseTypeOfLiteralTypeForComparison(m); });
  }
  return t;
}

Type* Checker::getBaseTypeOfEnumLikeType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::EnumLike) && t->symbol != nullptr &&
      core::hasFlag(t->symbol->flags(), ast::SymbolFlags::EnumMember)) {
    return getDeclaredTypeOfSymbol(getParentOfSymbol(t->symbol));
  }
  return t;
}

Type* Checker::getBaseTypeOfLiteralTypeUnion(Type* t) {
  CachedTypeKey key{CachedTypeKind::LiteralUnionBaseType, t->id};
  if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* result = mapType(t, [this](Type* m) { return getBaseTypeOfLiteralType(m); });
  return cacheResult(interns_->cachedTypes_, key, result);
}

Type* Checker::getWidenedLiteralType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::EnumLike) && isFreshLiteralType(t)) {
    return getBaseTypeOfEnumLikeType(t);
  }
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral) && isFreshLiteralType(t)) {
    return stringType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::NumberLiteral) && isFreshLiteralType(t)) {
    return numberType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::BigIntLiteral) && isFreshLiteralType(t)) {
    return bigintType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::BooleanLiteral) && isFreshLiteralType(t)) {
    return booleanType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    return mapType(t, [this](Type* m) { return getWidenedLiteralType(m); });
  }
  return t;
}

Type* Checker::getUnionOrIntersectionType(std::span<Type* const> types, bool isUnion, UnionReduction unionReduction) {
  if (isUnion) {
    return getUnionTypeEx(types, unionReduction, nullptr, nullptr);
  }
  return getIntersectionType(types);
}

Type* Checker::getUnionType(std::span<Type* const> types) {
  return getUnionTypeEx(types, UnionReduction::Literal, nullptr, nullptr);
}

Type* Checker::getUnionTypeEx(std::span<Type* const> types, UnionReduction unionReduction, TypeAlias* alias,
                              Type* origin) {
  if (types.empty()) {
    return neverType_;
  }
  if (types.size() == 1) {
    return types[0];
  }
  if (types.size() == 2 && origin == nullptr &&
      (core::hasFlag(types[0]->flags, TypeFlags::Union) || core::hasFlag(types[1]->flags, TypeFlags::Union))) {
    TypeId id1 = types[0]->id;
    TypeId id2 = types[1]->id;
    if (id1 > id2) {
      std::swap(id1, id2);
    }
    UnionOfUnionKey key{id1, id2, unionReduction, getAliasKey(alias)};
    if (auto found = interns_->unionOfUnionTypes_.find(key); found != nullptr) {
      return found;
    }
    Type* t = getUnionTypeWorker(types, unionReduction, alias, nullptr);
    t = interns_->unionOfUnionTypes_.insert(key, t);
    return t;
  }
  return getUnionTypeWorker(types, unionReduction, alias, origin);
}

Type* Checker::getUnionTypeWorker(std::span<Type* const> types, UnionReduction unionReduction, TypeAlias* alias,
                                  Type* origin) {
  auto [typeSet, includes] = addTypesToUnion(types);
  if (unionReduction != UnionReduction::None) {
    if (core::hasFlag(includes, TypeFlags::AnyOrUnknown)) {
      if (core::hasFlag(includes, TypeFlags::Any)) {
        if (core::hasFlag(includes, TypeFlags::IncludesWildcard)) {
          return wildcardType_;
        }
        if (core::hasFlag(includes, TypeFlags::IncludesError)) {
          return errorType_;
        }
        return anyType_;
      }
      return unknownType_;
    }
    if (core::hasFlag(includes, TypeFlags::Undefined)) {
      if (typeSet.size() >= 2 && typeSet[0] == undefinedType_ && typeSet[1] == missingType_) {
        typeSet.erase(typeSet.begin() + 1);
      }
    }
    if (core::hasFlag(includes, TypeFlags::Enum | TypeFlags::Literal | TypeFlags::UniqueESSymbol |
                                    TypeFlags::TemplateLiteral | TypeFlags::StringMapping) ||
        (core::hasFlag(includes, TypeFlags::Void) && core::hasFlag(includes, TypeFlags::Undefined))) {
      removeRedundantLiteralTypes(typeSet, includes, unionReduction == UnionReduction::Subtype);
    }
    if (core::hasFlag(includes, TypeFlags::StringLiteral) &&
        core::hasFlag(includes, TypeFlags::TemplateLiteral | TypeFlags::StringMapping)) {
      removeStringLiteralsMatchedByTemplateLiterals(typeSet);
    }
    if (core::hasFlag(includes, TypeFlags::IncludesConstrainedTypeVariable)) {
      removeConstrainedTypeVariables(typeSet);
    }
    if (unionReduction == UnionReduction::Subtype) {
      if (!removeSubtypes(typeSet, core::hasFlag(includes, TypeFlags::Object))) {
        return errorType_;
      }
    }
    if (typeSet.empty()) {
      if (core::hasFlag(includes, TypeFlags::Null)) {
        return core::hasFlag(includes, TypeFlags::IncludesNonWideningType) ? nullType_ : nullWideningType_;
      }
      if (core::hasFlag(includes, TypeFlags::Undefined)) {
        return core::hasFlag(includes, TypeFlags::IncludesNonWideningType) ? undefinedType_ : undefinedWideningType_;
      }
      return neverType_;
    }
  }
  if (origin == nullptr && core::hasFlag(includes, TypeFlags::Union)) {
    std::vector<Type*> namedUnions = addNamedUnions({}, types);
    ankerl::unordered_dense::set<Type*> namedTypes;
    for (Type* u : namedUnions) {
      for (Type* member : u->types()) {
        namedTypes.insert(member);
      }
    }
    std::vector<Type*> reducedTypes;
    for (Type* member : typeSet) {
      if (!namedTypes.contains(member)) {
        reducedTypes.push_back(member);
      }
    }
    if (alias == nullptr && namedUnions.size() == 1 && reducedTypes.empty()) {
      return namedUnions[0];
    }
    size_t namedTypesCount = 0;
    for (Type* u : namedUnions) {
      namedTypesCount += u->types().size();
    }
    if (namedTypesCount + reducedTypes.size() == typeSet.size()) {
      for (Type* u : namedUnions) {
        insertType(reducedTypes, u);
      }
      origin = newUnionType(ObjectFlags::None, reducedTypes);
    }
  }
  ObjectFlags objectFlags =
      (core::hasFlag(includes, TypeFlags::NotPrimitiveUnion) ? ObjectFlags::None : ObjectFlags::PrimitiveUnion) |
      (core::hasFlag(includes, TypeFlags::Intersection) ? ObjectFlags::ContainsIntersections : ObjectFlags::None);
  return getUnionTypeFromSortedList(typeSet, objectFlags, alias, origin);
}

Type* Checker::getUnionTypeFromSortedList(std::span<Type* const> types, ObjectFlags precomputedObjectFlags,
                                          TypeAlias* alias, Type* origin) {
  if (types.empty()) {
    return neverType_;
  }
  if (types.size() == 1) {
    return types[0];
  }
  CacheHashKey key = getUnionKey(types, origin, alias);
  if (auto found = interns_->unionTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* t = newUnionType(precomputedObjectFlags | getPropagatingFlagsOfTypes(types, TypeFlags::Nullable), types);
  t->asUnionType()->origin = origin;
  t->alias = alias;
  if (types.size() == 2 && core::hasFlag(types[0]->flags, TypeFlags::BooleanLiteral) &&
      core::hasFlag(types[1]->flags, TypeFlags::BooleanLiteral)) {
    t->flags |= TypeFlags::Boolean;
  }
  t = interns_->unionTypes_.insert(key, t);
  return t;
}

std::pair<std::vector<Type*>, TypeFlags> Checker::addTypesToUnion(std::span<Type* const> sourceTypes) {
  std::vector<Type*> types;
  types.reserve(sourceTypes.size());
  TypeFlags includes = TypeFlags::None;

  auto addType = [&](Type* t) {
    TypeFlags flags = t->flags;
    if (core::hasFlag(flags, TypeFlags::Never)) {
      return;
    }
    includes |= flags & TypeFlags::IncludesMask;
    if (core::hasFlag(flags, TypeFlags::Instantiable)) {
      includes |= TypeFlags::IncludesInstantiable;
    }
    if (core::hasFlag(flags, TypeFlags::Intersection) &&
        core::hasFlag(t->objectFlags, ObjectFlags::IsConstrainedTypeVariable)) {
      includes |= TypeFlags::IncludesConstrainedTypeVariable;
    }
    if (t == wildcardType_) {
      includes |= TypeFlags::IncludesWildcard;
    }
    if (isErrorType(t)) {
      includes |= TypeFlags::IncludesError;
    }
    if (!strictNullChecks_ && core::hasFlag(flags, TypeFlags::Nullable)) {
      if (!core::hasFlag(t->objectFlags, ObjectFlags::ContainsWideningType)) {
        includes |= TypeFlags::IncludesNonWideningType;
      }
      return;
    }
    types.push_back(t);
  };

  Type* lastType = nullptr;
  for (Type* t : sourceTypes) {
    if (t != lastType) {
      if (core::hasFlag(t->flags, TypeFlags::Union)) {
        UnionType* u = t->asUnionType();
        if (t->alias != nullptr || u->origin != nullptr) {
          includes |= TypeFlags::Union;
        }
        for (Type* s : u->types) {
          addType(s);
        }
      } else {
        addType(t);
      }
      lastType = t;
    }
  }
  if (types.size() >= 2) {
    // Large unions of literals often arrive in order. A linear scan avoids sorting them again.
    // Only a type compares equal to itself, so an unstable sort preserves the order of distinct types.
    auto less = [this](Type* a, Type* b) { return compareTypes(a, b) < 0; };
    if (types.size() < 64 || !std::is_sorted(types.begin(), types.end(), less)) {
      std::sort(types.begin(), types.end(), less);
    }
    size_t unique = 1;
    for (size_t i = 1; i < types.size(); ++i) {
      if (types[i] != types[unique - 1]) {
        types[unique++] = types[i];
      }
    }
    types.resize(unique);
  }
  return {std::move(types), includes};
}

std::vector<Type*> Checker::addNamedUnions(std::vector<Type*> namedUnions, std::span<Type* const> types) {
  for (Type* t : types) {
    if (core::hasFlag(t->flags, TypeFlags::Union)) {
      UnionType* u = t->asUnionType();
      if (t->alias != nullptr || (u->origin != nullptr && !core::hasFlag(u->origin->flags, TypeFlags::Union))) {
        if (std::ranges::find(namedUnions, t) == namedUnions.end()) {
          namedUnions.push_back(t);
        }
      } else if (u->origin != nullptr && core::hasFlag(u->origin->flags, TypeFlags::Union)) {
        namedUnions = addNamedUnions(std::move(namedUnions), u->origin->types());
      }
    }
  }
  return namedUnions;
}

void Checker::removeRedundantLiteralTypes(std::vector<Type*>& types, TypeFlags includes, bool reduceVoidUndefined) {
  for (size_t i = types.size(); i > 0;) {
    --i;
    Type* t = types[i];
    TypeFlags flags = t->flags;
    bool remove =
        (core::hasFlag(flags, TypeFlags::StringLiteral | TypeFlags::TemplateLiteral | TypeFlags::StringMapping) &&
         core::hasFlag(includes, TypeFlags::String)) ||
        (core::hasFlag(flags, TypeFlags::NumberLiteral) && core::hasFlag(includes, TypeFlags::Number)) ||
        (core::hasFlag(flags, TypeFlags::BigIntLiteral) && core::hasFlag(includes, TypeFlags::BigInt)) ||
        (core::hasFlag(flags, TypeFlags::UniqueESSymbol) && core::hasFlag(includes, TypeFlags::ESSymbol)) ||
        (reduceVoidUndefined && core::hasFlag(flags, TypeFlags::Undefined) &&
         core::hasFlag(includes, TypeFlags::Void)) ||
        (isFreshLiteralType(t) && containsType(types, t->asLiteralType()->regularType));
    if (remove) {
      types.erase(types.begin() + static_cast<ptrdiff_t>(i));
    }
  }
}

void Checker::removeStringLiteralsMatchedByTemplateLiterals(std::vector<Type*>& types) {
  std::vector<Type*> templates;
  for (Type* t : types) {
    if (isPatternLiteralType(t)) {
      templates.push_back(t);
    }
  }
  if (!templates.empty()) {
    size_t i = types.size();
    while (i > 0) {
      i--;
      Type* t = types[i];
      if (core::hasFlag(t->flags, TypeFlags::StringLiteral) && std::ranges::any_of(templates, [&](Type* templ) {
            return isTypeMatchedByTemplateLiteralOrStringMapping(t, templ);
          })) {
        types.erase(types.begin() + static_cast<ptrdiff_t>(i));
      }
    }
  }
}

bool Checker::isTypeMatchedByTemplateLiteralOrStringMapping(Type* t, Type* templ) {
  if (core::hasFlag(templ->flags, TypeFlags::TemplateLiteral)) {
    return isTypeMatchedByTemplateLiteralType(
        t, templ->asTemplateLiteralType(),
        [this](Type* s, Type* target, bool reportErrors) { return compareTypesAssignable(s, target, reportErrors); });
  }
  return isMemberOfStringMapping(t, templ);
}

void Checker::removeConstrainedTypeVariables(std::vector<Type*>& types) {
  auto constrainedIndex = [](Type* t) -> size_t {
    return core::hasFlag(t->types()[0]->flags, TypeFlags::TypeVariable) ? 0 : 1;
  };
  auto isConstrainingIntersection = [](Type* t) {
    return core::hasFlag(t->flags, TypeFlags::Intersection) &&
           core::hasFlag(t->objectFlags, ObjectFlags::IsConstrainedTypeVariable);
  };
  std::vector<Type*> typeVariables;
  // First collect a list of the type variables occurring in constraining intersections.
  for (Type* t : types) {
    if (isConstrainingIntersection(t)) {
      Type* typeVariable = t->types()[constrainedIndex(t)];
      if (std::ranges::find(typeVariables, typeVariable) == typeVariables.end()) {
        typeVariables.push_back(typeVariable);
      }
    }
  }
  // For each type variable, check if the constraining intersections for that type variable fully
  // cover the constraint of the type variable; if so, remove the constraining intersections and
  // substitute the type variable.
  for (Type* typeVariable : typeVariables) {
    std::vector<Type*> primitives;
    // First collect the primitive types from the constraining intersections.
    for (Type* t : types) {
      if (isConstrainingIntersection(t)) {
        size_t index = constrainedIndex(t);
        if (t->types()[index] == typeVariable) {
          insertType(primitives, t->types()[1 - index]);
        }
      }
    }
    // If every constituent in the type variable's constraint is covered by an intersection of the type
    // variable and that constituent, remove those intersections and substitute the type variable.
    Type* constraint = getBaseConstraintOfType(typeVariable);
    if (constraint == nullptr) {
      // Another task can resolve a circular constraint after we marked the intersection
      // as constraining. Keep its members and let one task recheck in program order.
      noteOrderDependence();
      continue;
    }
    if (everyType(constraint, [&](Type* t) { return containsType(primitives, t); })) {
      size_t i = types.size();
      while (i > 0) {
        i--;
        Type* t = types[i];
        if (isConstrainingIntersection(t)) {
          size_t index = constrainedIndex(t);
          if (t->types()[index] == typeVariable && containsType(primitives, t->types()[1 - index])) {
            types.erase(types.begin() + static_cast<ptrdiff_t>(i));
          }
        }
      }
      insertType(types, typeVariable);
    }
  }
}

// Returns false when the union is too complex to represent.
bool Checker::removeSubtypes(std::vector<Type*>& types, bool hasObjectTypes) {
  // [] and [T] immediately reduce to [] and [T] respectively
  if (types.size() < 2) {
    return true;
  }
  CacheHashKey key = getTypeListKey(types);
  if (auto it = subtypeReductionCache_.find(key); it != subtypeReductionCache_.end()) {
    types = it->second;
    return true;
  }
  // We assume that redundant primitive types have already been removed from the types array and that there
  // are no any and unknown types in the array. Thus, the only possible supertypes for primitive types are empty
  // object types, and if none of those are present we can exclude primitive types from the subtype check.
  bool hasEmptyObject = hasObjectTypes && std::ranges::any_of(types, [this](Type* t) {
                          return core::hasFlag(t->flags, TypeFlags::Object) && !isGenericMappedType(t) &&
                                 isEmptyResolvedType(resolveStructuredTypeMembers(t));
                        });
  size_t length = types.size();
  size_t i = length;
  size_t count = 0;
  while (i > 0) {
    i--;
    Type* source = types[i];
    if (hasEmptyObject || core::hasFlag(source->flags, TypeFlags::StructuredOrInstantiable)) {
      // A type parameter with a union constraint may be a subtype of some union, but not a subtype of the
      // individual constituents of that union. For example, `T extends A | B` is a subtype of `A | B`, but not
      // a subtype of just `A` or just `B`. When we encounter such a type parameter, we therefore check if the
      // type parameter is a subtype of a union of all the other types.
      if (core::hasFlag(source->flags, TypeFlags::TypeParameter) &&
          core::hasFlag(getBaseConstraintOrType(source)->flags, TypeFlags::Union)) {
        std::vector<Type*> others;
        for (Type* t : types) {
          others.push_back(t == source ? neverType_ : t);
        }
        if (isTypeRelatedTo(source, getUnionType(others), &strictSubtypeRelation_)) {
          types.erase(types.begin() + static_cast<ptrdiff_t>(i));
        }
        continue;
      }
      // Find the first property with a unit type, if any. When constituents have a property by the same name
      // but of a different unit type, we can quickly disqualify them from subtype checks. This helps subtype
      // reduction of large discriminated union types.
      ast::Symbol* keyProperty = nullptr;
      Type* keyPropertyType = nullptr;
      if (core::hasFlag(source->flags,
                        TypeFlags::Object | TypeFlags::Intersection | TypeFlags::InstantiableNonPrimitive)) {
        for (ast::Symbol* p : getPropertiesOfType(source)) {
          if (isUnitType(getTypeOfSymbol(p))) {
            keyProperty = p;
            break;
          }
        }
      }
      if (keyProperty != nullptr) {
        keyPropertyType = getRegularTypeOfLiteralType(getTypeOfSymbol(keyProperty));
      }
      for (Type* target : types) {
        if (source != target) {
          if (count == 100000) {
            // After 100000 subtype checks we estimate the remaining amount of work by assuming the
            // same ratio of checks per element. If the estimated number of remaining type checks is
            // greater than 1M we deem the union type too complex to represent. This for example
            // caps union types at 1000 unique object types.
            size_t estimatedCount = (count / (length - i)) * length;
            if (estimatedCount > 1000000) {
              TSPP_CENSUS_RECORD(TypeTooLarge);
              noteOrderDependence();
              error(currentNode_, diagnostics::Expression_produces_a_union_type_that_is_too_complex_to_represent);
              return false;
            }
          }
          count++;
          if (keyProperty != nullptr && core::hasFlag(target->flags, TypeFlags::Object | TypeFlags::Intersection |
                                                                         TypeFlags::InstantiableNonPrimitive)) {
            Type* t = getTypeOfPropertyOfType(target, keyProperty->name());
            if (t != nullptr && isUnitType(t) && getRegularTypeOfLiteralType(t) != keyPropertyType) {
              continue;
            }
          }
          if ((source == emptyObjectType_ || source == unknownEmptyObjectType_) && target->symbol != nullptr &&
              isEmptyAnonymousObjectType(target)) {
            continue;
          }
          if (isTypeRelatedTo(source, target, &strictSubtypeRelation_) &&
              (!core::hasFlag(getTargetType(source)->objectFlags, ObjectFlags::Class) ||
               !core::hasFlag(getTargetType(target)->objectFlags, ObjectFlags::Class) ||
               isTypeDerivedFrom(source, target))) {
            types.erase(types.begin() + static_cast<ptrdiff_t>(i));
            break;
          }
        }
      }
    }
  }
  subtypeReductionCache_[key] = types;
  return true;
}

Type* Checker::intersectTypes(Type* type1, Type* type2) {
  if (type1 == nullptr) {
    return type2;
  }
  if (type2 == nullptr) {
    return type1;
  }
  Type* types[] = {type1, type2};
  return getIntersectionType(types);
}

Type* Checker::getIntersectionType(std::span<Type* const> types) {
  return getIntersectionTypeEx(types, IntersectionFlags::None, nullptr /*alias*/);
}

Type* Checker::getIntersectionTypeEx(std::span<Type* const> types, IntersectionFlags flags, TypeAlias* alias) {
  std::vector<Type*> typeSet;
  TypeFlags includes = addTypesToIntersection(typeSet, TypeFlags::None, types);
  ObjectFlags objectFlags = ObjectFlags::None;
  // An intersection type is considered empty if it contains
  // the type never, or
  // more than one unit type or,
  // an object type and a nullable type (null or undefined), or
  // a string-like type and a type known to be non-string-like, or
  // a number-like type and a type known to be non-number-like, or
  // a symbol-like type and a type known to be non-symbol-like, or
  // a void-like type and a type known to be non-void-like, or
  // a non-primitive type and a type known to be primitive.
  if (core::hasFlag(includes, TypeFlags::Never)) {
    if (std::ranges::find(typeSet, silentNeverType_) != typeSet.end()) {
      return silentNeverType_;
    }
    return neverType_;
  }
  auto disjoint = [&](TypeFlags domain) {
    return core::hasFlag(includes, domain) && core::hasFlag(includes, TypeFlags::DisjointDomains & ~domain);
  };
  if ((strictNullChecks_ && core::hasFlag(includes, TypeFlags::Nullable) &&
       core::hasFlag(includes, TypeFlags::Object | TypeFlags::NonPrimitive | TypeFlags::IncludesEmptyObject)) ||
      disjoint(TypeFlags::NonPrimitive) || disjoint(TypeFlags::StringLike) || disjoint(TypeFlags::NumberLike) ||
      disjoint(TypeFlags::BigIntLike) || disjoint(TypeFlags::ESSymbolLike) || disjoint(TypeFlags::VoidLike)) {
    return neverType_;
  }
  if (core::hasFlag(includes, TypeFlags::TemplateLiteral | TypeFlags::StringMapping) &&
      core::hasFlag(includes, TypeFlags::StringLiteral)) {
    if (extractRedundantTemplateLiterals(typeSet)) {
      return neverType_;
    }
  }
  if (core::hasFlag(includes, TypeFlags::Any)) {
    if (core::hasFlag(includes, TypeFlags::IncludesWildcard)) {
      return wildcardType_;
    }
    if (core::hasFlag(includes, TypeFlags::IncludesError)) {
      return errorType_;
    }
    return anyType_;
  }
  if (!strictNullChecks_ && core::hasFlag(includes, TypeFlags::Nullable)) {
    if (core::hasFlag(includes, TypeFlags::IncludesEmptyObject)) {
      return neverType_;
    }
    if (core::hasFlag(includes, TypeFlags::Undefined)) {
      return undefinedType_;
    }
    return nullType_;
  }
  if ((core::hasFlag(includes, TypeFlags::String) &&
       core::hasFlag(includes, TypeFlags::StringLiteral | TypeFlags::TemplateLiteral | TypeFlags::StringMapping)) ||
      (core::hasFlag(includes, TypeFlags::Number) && core::hasFlag(includes, TypeFlags::NumberLiteral)) ||
      (core::hasFlag(includes, TypeFlags::BigInt) && core::hasFlag(includes, TypeFlags::BigIntLiteral)) ||
      (core::hasFlag(includes, TypeFlags::ESSymbol) && core::hasFlag(includes, TypeFlags::UniqueESSymbol)) ||
      (core::hasFlag(includes, TypeFlags::Void) && core::hasFlag(includes, TypeFlags::Undefined)) ||
      (core::hasFlag(includes, TypeFlags::IncludesEmptyObject) &&
       core::hasFlag(includes, TypeFlags::DefinitelyNonNullable))) {
    if (!core::hasFlag(flags, IntersectionFlags::NoSupertypeReduction)) {
      removeRedundantSupertypes(typeSet, includes);
    }
  }
  if (core::hasFlag(includes, TypeFlags::IncludesMissingType)) {
    *std::ranges::find(typeSet, undefinedType_) = missingType_;
  }
  if (typeSet.empty()) {
    return unknownType_;
  }
  if (typeSet.size() == 1) {
    return typeSet[0];
  }
  if (typeSet.size() == 2 && !core::hasFlag(flags, IntersectionFlags::NoConstraintReduction)) {
    size_t typeVarIndex = core::hasFlag(typeSet[0]->flags, TypeFlags::TypeVariable) ? 0 : 1;
    Type* typeVariable = typeSet[typeVarIndex];
    Type* primitiveType = typeSet[1 - typeVarIndex];
    if (core::hasFlag(typeVariable->flags, TypeFlags::TypeVariable) &&
        ((core::hasFlag(primitiveType->flags, TypeFlags::Primitive | TypeFlags::NonPrimitive) &&
          !isGenericStringLikeType(primitiveType)) ||
         core::hasFlag(includes, TypeFlags::IncludesEmptyObject))) {
      // We have an intersection T & P or P & T, where T is a type variable and P is a primitive type, the object
      // type, or {}.
      Type* constraint = getBaseConstraintOfType(typeVariable);
      // Check that T's constraint is similarly composed of primitive types, the object type, or {}.
      if (constraint != nullptr && everyType(constraint, [this](Type* t) {
            return core::hasFlag(t->flags, TypeFlags::Primitive | TypeFlags::NonPrimitive) ||
                   isEmptyAnonymousObjectType(t);
          })) {
        // If T's constraint is a subtype of P, simply return T. For example, given `T extends "a" | "b"`,
        // the intersection `T & string` reduces to just T.
        if (isTypeStrictSubtypeOf(constraint, primitiveType)) {
          return typeVariable;
        }
        if (!(core::hasFlag(constraint->flags, TypeFlags::Union) &&
              someType(constraint, [&](Type* n) { return isTypeStrictSubtypeOf(n, primitiveType); }))) {
          // No constituent of T's constraint is a subtype of P. If P is also not a subtype of T's constraint,
          // then the constraint and P are unrelated, and the intersection reduces to never. For example, given
          // `T extends "a" | "b"`, the intersection `T & number` reduces to never.
          if (!isTypeStrictSubtypeOf(primitiveType, constraint)) {
            return neverType_;
          }
        }
        // Some constituent of T's constraint is a subtype of P, or P is a subtype of T's constraint. Thus,
        // the intersection further constrains the type variable.
        objectFlags = ObjectFlags::IsConstrainedTypeVariable;
      }
    }
  }
  CacheHashKey key = getIntersectionKey(typeSet, flags, alias);
  if (auto found = interns_->intersectionTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* result = nullptr;
  if (core::hasFlag(includes, TypeFlags::Union)) {
    bool reduced = intersectUnionsOfPrimitiveTypes(typeSet);
    auto isUnionWithUndefined = [](Type* t) {
      return core::hasFlag(t->flags, TypeFlags::Union) && core::hasFlag(t->types()[0]->flags, TypeFlags::Undefined);
    };
    auto isUnionWithNull = [](Type* t) {
      return core::hasFlag(t->flags, TypeFlags::Union) && (core::hasFlag(t->types()[0]->flags, TypeFlags::Null) ||
                                                           core::hasFlag(t->types()[1]->flags, TypeFlags::Null));
    };
    if (reduced) {
      // When the intersection creates a reduced set (which might mean that *all* union types have
      // disappeared), we restart the operation to get a new set of combined flags. Once we have
      // reduced we'll never reduce again, so this occurs at most once.
      result = getIntersectionTypeEx(typeSet, flags, alias);
    } else if (std::ranges::all_of(typeSet, isUnionWithUndefined)) {
      Type* containedUndefinedType = std::ranges::any_of(typeSet, [this](Type* t) { return containsMissingType(t); })
                                         ? missingType_
                                         : undefinedType_;
      for (Type*& t : typeSet) {
        t = filterType(t, [](Type* m) { return !core::hasFlag(m->flags, TypeFlags::Undefined); });
      }
      std::array<Type*, 2> parts = {getIntersectionTypeEx(typeSet, flags, nullptr), containedUndefinedType};
      result = getUnionTypeEx(parts, UnionReduction::Literal, alias, nullptr);
    } else if (std::ranges::all_of(typeSet, isUnionWithNull)) {
      for (Type*& t : typeSet) {
        t = filterType(t, [](Type* m) { return !core::hasFlag(m->flags, TypeFlags::Null); });
      }
      std::array<Type*, 2> parts = {getIntersectionTypeEx(typeSet, flags, nullptr), nullType_};
      result = getUnionTypeEx(parts, UnionReduction::Literal, alias, nullptr);
    } else if (typeSet.size() >= 3 && types.size() > 2) {
      // When we have three or more constituents, more than two inputs (to head off infinite reexpansion), some of
      // which are unions, we employ a "divide and conquer" strategy where A & B & C & D is processed as
      // (A & B) & (C & D).
      size_t middle = typeSet.size() / 2;
      std::span<Type* const> all = typeSet;
      std::array<Type*, 2> halves = {getIntersectionTypeEx(all.subspan(0, middle), flags, nullptr),
                                     getIntersectionTypeEx(all.subspan(middle), flags, nullptr)};
      result = getIntersectionTypeEx(halves, flags, alias);
    } else {
      // We are attempting to construct a type of the form X & (A | B) & (C | D). Transform this into a type of
      // the form X & A & C | X & A & D | X & B & C | X & B & D. If the estimated size of the resulting union type
      // exceeds 100000 constituents, report an error.
      if (!checkCrossProductUnion(typeSet)) {
        return errorType_;
      }
      std::vector<Type*> constituents = getCrossProductIntersections(typeSet, flags);
      // We attach a denormalized origin type when at least one constituent of the cross-product union is an
      // intersection (i.e. when the intersection didn't just reduce one or more unions to smaller unions) and
      // the denormalized origin has fewer constituents than the union itself.
      Type* origin = nullptr;
      if (std::ranges::any_of(constituents, [](Type* t) { return core::hasFlag(t->flags, TypeFlags::Intersection); }) &&
          getConstituentCountOfTypes(constituents) > getConstituentCountOfTypes(typeSet)) {
        origin = newIntersectionType(ObjectFlags::None, typeSet);
      }
      result = getUnionTypeEx(constituents, UnionReduction::Literal, alias, origin);
    }
  } else {
    result = newIntersectionType(objectFlags | getPropagatingFlagsOfTypes(types, TypeFlags::Nullable), typeSet);
    result->alias = alias;
  }
  result = interns_->intersectionTypes_.insert(key, result);
  return result;
}

// Add the given types to the given type set. Order is preserved, freshness is removed from literal
// types, duplicates are removed, and nested types of the given kind are flattened into the set.
TypeFlags Checker::addTypesToIntersection(std::vector<Type*>& typeSet, TypeFlags includes,
                                          std::span<Type* const> types) {
  for (Type* t : types) {
    includes = addTypeToIntersection(typeSet, includes, getRegularTypeOfLiteralType(t));
  }
  return includes;
}

TypeFlags Checker::addTypeToIntersection(std::vector<Type*>& typeSet, TypeFlags includes, Type* t) {
  TypeFlags flags = t->flags;
  if (core::hasFlag(flags, TypeFlags::Intersection)) {
    return addTypesToIntersection(typeSet, includes, t->types());
  }
  if (isEmptyAnonymousObjectType(t)) {
    if (!core::hasFlag(includes, TypeFlags::IncludesEmptyObject)) {
      includes |= TypeFlags::IncludesEmptyObject;
      typeSet.push_back(t);
    }
  } else {
    if (core::hasFlag(flags, TypeFlags::AnyOrUnknown)) {
      if (t == wildcardType_) {
        includes |= TypeFlags::IncludesWildcard;
      }
      if (isErrorType(t)) {
        includes |= TypeFlags::IncludesError;
      }
    } else if (strictNullChecks_ || !core::hasFlag(flags, TypeFlags::Nullable)) {
      if (t == missingType_) {
        includes |= TypeFlags::IncludesMissingType;
        t = undefinedType_;
      }
      if (std::ranges::find(typeSet, t) == typeSet.end()) {
        if (core::hasFlag(t->flags, TypeFlags::Unit) && core::hasFlag(includes, TypeFlags::Unit)) {
          // An enum member is a subtype of the plain literal with the same value.
          if (core::hasFlag(flags, TypeFlags::EnumLiteral)) {
            if (Type* literal = getMatchingNonEnumLiteral(t); literal != nullptr) {
              if (auto it = std::ranges::find(typeSet, literal); it != typeSet.end()) {
                *it = t;
                return includes | (flags & TypeFlags::IncludesMask);
              }
            }
          } else if (core::hasFlag(flags, TypeFlags::StringOrNumberLiteral) &&
                     core::hasFlag(includes, TypeFlags::EnumLiteral)) {
            for (Type* existing : typeSet) {
              if (getMatchingNonEnumLiteral(existing) == t) {
                return includes;
              }
            }
          }
          // We have seen two distinct unit types which means we should reduce to an
          // empty intersection. Adding TypeFlags.NonPrimitive causes that to happen.
          includes |= TypeFlags::NonPrimitive;
        }
        typeSet.push_back(t);
      }
    }
    includes |= flags & TypeFlags::IncludesMask;
  }
  return includes;
}

void Checker::removeRedundantSupertypes(std::vector<Type*>& types, TypeFlags includes) {
  for (size_t i = types.size(); i > 0; --i) {
    Type* t = types[i - 1];
    bool remove =
        (core::hasFlag(t->flags, TypeFlags::String) &&
         core::hasFlag(includes, TypeFlags::StringLiteral | TypeFlags::TemplateLiteral | TypeFlags::StringMapping)) ||
        (core::hasFlag(t->flags, TypeFlags::Number) && core::hasFlag(includes, TypeFlags::NumberLiteral)) ||
        (core::hasFlag(t->flags, TypeFlags::BigInt) && core::hasFlag(includes, TypeFlags::BigIntLiteral)) ||
        (core::hasFlag(t->flags, TypeFlags::ESSymbol) && core::hasFlag(includes, TypeFlags::UniqueESSymbol)) ||
        (core::hasFlag(t->flags, TypeFlags::Void) && core::hasFlag(includes, TypeFlags::Undefined)) ||
        (isEmptyAnonymousObjectType(t) && core::hasFlag(includes, TypeFlags::DefinitelyNonNullable));
    if (remove) {
      types.erase(types.begin() + static_cast<ptrdiff_t>(i - 1));
    }
  }
}

// Returns true if the types contain a pattern literal that no string literal in them matches, for example
// `get${string}` & "setX", which should reduce to never.
bool Checker::extractRedundantTemplateLiterals(std::vector<Type*>& types) {
  std::vector<Type*> literals;
  for (Type* t : types) {
    if (core::hasFlag(t->flags, TypeFlags::StringLiteral)) {
      literals.push_back(t);
    }
  }
  size_t i = types.size();
  while (i > 0) {
    i--;
    Type* t = types[i];
    if (!core::hasFlag(t->flags, TypeFlags::TemplateLiteral | TypeFlags::StringMapping)) {
      continue;
    }
    for (Type* t2 : literals) {
      if (isTypeSubtypeOf(t2, t)) {
        // For example, `get${T}` & "getX" is just "getX", and Lowercase<string> & "foo" is just "foo"
        types.erase(types.begin() + static_cast<ptrdiff_t>(i));
        break;
      }
      if (isPatternLiteralType(t)) {
        return true;
      }
    }
  }
  return false;
}

// If the given list of types contains more than one union of primitive types, replace the
// first with a union containing an intersection of those primitive types, then remove the
// other unions and return true. Otherwise, do nothing and return false.
bool Checker::intersectUnionsOfPrimitiveTypes(std::vector<Type*>& types) {
  auto isPrimitiveUnion = [](Type* t) { return core::hasFlag(t->objectFlags, ObjectFlags::PrimitiveUnion); };
  auto first = std::ranges::find_if(types, isPrimitiveUnion);
  if (first == types.end()) {
    return false;
  }
  size_t index = static_cast<size_t>(first - types.begin());
  // Remove all but the first union of primitive types and collect them in
  // the unionTypes array.
  std::vector<Type*> unionTypes = {types[index]};
  size_t i = index + 1;
  while (i < types.size()) {
    if (isPrimitiveUnion(types[i])) {
      unionTypes.push_back(types[i]);
      types.erase(types.begin() + static_cast<ptrdiff_t>(i));
    } else {
      ++i;
    }
  }
  // Return false if there was only one union of primitive types
  if (unionTypes.size() == 1) {
    return false;
  }
  // We have more than one union of primitive types, now intersect them. For each
  // type in each union we check if the type is matched in every union and if so
  // we include it in the result.
  std::vector<Type*> checked;
  std::vector<Type*> result;
  for (Type* u : unionTypes) {
    for (Type* t : u->types()) {
      if (containsType(checked, t)) {
        continue;
      }
      insertType(checked, t);
      if (eachUnionContains(unionTypes, t)) {
        // undefinedType/missingType are always sorted first so we leverage that here
        if (t == undefinedType_ && !result.empty() && result[0] == missingType_) {
          continue;
        }
        if (t == missingType_ && !result.empty() && result[0] == undefinedType_) {
          result[0] = missingType_;
          continue;
        }
        insertType(result, t);
      }
    }
  }
  // Finally replace the first union with the result
  types[index] = getUnionTypeFromSortedList(result, ObjectFlags::PrimitiveUnion, nullptr, nullptr);
  return true;
}

// Check that the given type has a match in every union. A given type is matched by
// an identical type, a literal type by its corresponding primitive type, an enum member
// by its plain literal, and missingType by undefinedType (and vice versa).
bool Checker::eachUnionContains(std::span<Type* const> unionTypes, Type* t) {
  Type* literal = getMatchingNonEnumLiteral(t);
  for (Type* u : unionTypes) {
    if (!unionContainsType(u, t, true /*matchSymbol*/) && (literal == nullptr || !containsType(u->types(), literal))) {
      return false;
    }
  }
  return true;
}

bool Checker::unionContainsType(Type* unionType, Type* t, bool matchSymbol) {
  std::span<Type* const> types = unionType->types();
  if (containsType(types, t)) {
    return true;
  }
  if (t == missingType_) {
    return containsType(types, undefinedType_);
  }
  if (t == undefinedType_) {
    return containsType(types, missingType_);
  }
  Type* primitive = nullptr;
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral)) {
    primitive = stringType_;
  } else if (core::hasFlag(t->flags, TypeFlags::Enum | TypeFlags::NumberLiteral)) {
    primitive = numberType_;
  } else if (core::hasFlag(t->flags, TypeFlags::BigIntLiteral)) {
    primitive = bigintType_;
  } else if (core::hasFlag(t->flags, TypeFlags::UniqueESSymbol) && matchSymbol) {
    primitive = esSymbolType_;
  }
  return primitive != nullptr && containsType(types, primitive);
}

std::vector<Type*> Checker::getCrossProductIntersections(std::span<Type* const> types, IntersectionFlags flags) {
  int64_t count = getCrossProductUnionSize(types);
  std::vector<Type*> intersections;
  for (int64_t i = 0; i < count; ++i) {
    std::vector<Type*> constituents(types.begin(), types.end());
    int64_t n = i;
    for (size_t j = types.size(); j > 0; --j) {
      if (core::hasFlag(types[j - 1]->flags, TypeFlags::Union)) {
        std::span<Type* const> sourceTypes = types[j - 1]->types();
        auto length = static_cast<int64_t>(sourceTypes.size());
        constituents[j - 1] = sourceTypes[static_cast<size_t>(n % length)];
        n = n / length;
      }
    }
    Type* t = getIntersectionTypeEx(constituents, flags, nullptr);
    if (!core::hasFlag(t->flags, TypeFlags::Never)) {
      intersections.push_back(t);
    }
  }
  return intersections;
}

int32_t getConstituentCount(Type* t) {
  if (!core::hasFlag(t->flags, TypeFlags::UnionOrIntersection) || t->alias != nullptr) {
    return 1;
  }
  if (core::hasFlag(t->flags, TypeFlags::Union) && t->asUnionType()->origin != nullptr) {
    return getConstituentCount(t->asUnionType()->origin);
  }
  return getConstituentCountOfTypes(t->types());
}

int32_t getConstituentCountOfTypes(std::span<Type* const> types) {
  int32_t n = 0;
  for (Type* t : types) {
    n += getConstituentCount(t);
  }
  return n;
}

bool Checker::isPatternLiteralPlaceholderType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    bool seenPlaceholder = false;
    for (Type* s : t->types()) {
      if (core::hasFlag(s->flags, TypeFlags::Literal | TypeFlags::Nullable) || isPatternLiteralPlaceholderType(s)) {
        seenPlaceholder = true;
      } else if (!core::hasFlag(s->flags, TypeFlags::Object)) {
        return false;
      }
    }
    return seenPlaceholder;
  }
  return core::hasFlag(t->flags, TypeFlags::Any | TypeFlags::String | TypeFlags::Number | TypeFlags::BigInt) ||
         isPatternLiteralType(t);
}

bool Checker::isGenericStringLikeType(Type* t) {
  return core::hasFlag(t->flags, TypeFlags::TemplateLiteral | TypeFlags::StringMapping) && !isPatternLiteralType(t);
}

bool Checker::isPatternLiteralType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::TemplateLiteral)) {
    return std::ranges::all_of(t->asTemplateLiteralType()->types,
                               [this](Type* sub) { return isPatternLiteralPlaceholderType(sub); });
  }
  if (core::hasFlag(t->flags, TypeFlags::StringMapping)) {
    return isPatternLiteralPlaceholderType(t->target());
  }
  return false;
}

bool Checker::isTypeAssignableToKind(Type* source, TypeFlags kind) {
  return isTypeAssignableToKindEx(source, kind, false /*strict*/);
}

bool Checker::allTypesAssignableToKind(Type* source, TypeFlags kind) {
  return allTypesAssignableToKindEx(source, kind, false);
}

bool Checker::allTypesAssignableToKindEx(Type* source, TypeFlags kind, bool strict) {
  if (core::hasFlag(source->flags, TypeFlags::Union)) {
    return std::ranges::all_of(source->types(),
                               [&](Type* subType) { return allTypesAssignableToKindEx(subType, kind, strict); });
  }
  return isTypeAssignableToKindEx(source, kind, strict);
}

bool Checker::isTypeAssignableToKindEx(Type* source, TypeFlags kind, bool strict) {
  if (core::hasFlag(source->flags, kind)) {
    return true;
  }
  if (strict && core::hasFlag(source->flags,
                              TypeFlags::AnyOrUnknown | TypeFlags::Void | TypeFlags::Undefined | TypeFlags::Null)) {
    return false;
  }
  return (core::hasFlag(kind, TypeFlags::NumberLike) && isTypeAssignableTo(source, numberType_)) ||
         (core::hasFlag(kind, TypeFlags::BigIntLike) && isTypeAssignableTo(source, bigintType_)) ||
         (core::hasFlag(kind, TypeFlags::StringLike) && isTypeAssignableTo(source, stringType_)) ||
         (core::hasFlag(kind, TypeFlags::BooleanLike) && isTypeAssignableTo(source, booleanType_)) ||
         (core::hasFlag(kind, TypeFlags::Void) && isTypeAssignableTo(source, voidType_)) ||
         (core::hasFlag(kind, TypeFlags::Never) && isTypeAssignableTo(source, neverType_)) ||
         (core::hasFlag(kind, TypeFlags::Null) && isTypeAssignableTo(source, nullType_)) ||
         (core::hasFlag(kind, TypeFlags::Undefined) && isTypeAssignableTo(source, undefinedType_)) ||
         (core::hasFlag(kind, TypeFlags::ESSymbol) && isTypeAssignableTo(source, esSymbolType_)) ||
         (core::hasFlag(kind, TypeFlags::NonPrimitive) && isTypeAssignableTo(source, nonPrimitiveType_));
}

Type* Checker::getNoInferType(Type* t) {
  if (isNoInferTargetType(t)) {
    return getOrCreateSubstitutionType(t, unknownType_);
  }
  return t;
}

bool Checker::isNoInferTargetType(Type* t) {
  // This is effectively a more conservative and predictable form of couldContainTypeVariables. We want to
  // preserve NoInfer<T> only for types that could contain type variables, but we don't want to exhaustively
  // examine all object type members.
  return (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection) &&
          std::ranges::any_of(t->types(), [this](Type* m) { return isNoInferTargetType(m); })) ||
         (core::hasFlag(t->flags, TypeFlags::Substitution) && !isNoInferType(t) &&
          isNoInferTargetType(t->asSubstitutionType()->baseType)) ||
         (core::hasFlag(t->flags, TypeFlags::Object) && !isEmptyAnonymousObjectType(t)) ||
         (core::hasFlag(t->flags, TypeFlags::Instantiable & ~TypeFlags::Substitution) && !isPatternLiteralType(t));
}

Type* Checker::getSubstitutionType(Type* baseType, Type* constraint) {
  if (core::hasFlag(constraint->flags, TypeFlags::AnyOrUnknown) || constraint == baseType ||
      core::hasFlag(baseType->flags, TypeFlags::Any)) {
    return baseType;
  }
  return getOrCreateSubstitutionType(baseType, constraint);
}

Type* Checker::getOrCreateSubstitutionType(Type* baseType, Type* constraint) {
  SubstitutionTypeKey key{baseType->id, constraint->id};
  if (auto found = interns_->substitutionTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* result = newSubstitutionType(baseType, constraint);
  result = interns_->substitutionTypes_.insert(key, result);
  return result;
}

Type* Checker::getBaseConstraintOrType(Type* t) {
  Type* constraint = getBaseConstraintOfType(t);
  if (constraint != nullptr) {
    return constraint;
  }
  return t;
}

Type* Checker::getBaseConstraintOfType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::InstantiableNonPrimitive | TypeFlags::UnionOrIntersection |
                                  TypeFlags::TemplateLiteral | TypeFlags::StringMapping | TypeFlags::Index) ||
      isGenericTupleType(t)) {
    std::vector<BaseConstraintFrame> stack;
    Type* constraint = getResolvedBaseConstraint(t, stack);
    if (constraint != noConstraintType_ && constraint != circularConstraintType_) {
      return constraint;
    }
    return nullptr;
  }
  return nullptr;
}

namespace {

// repeatsInBaseConstraintWalk reports whether the candidate type shares a recursion identity with a frame on stack
// and has an equal or higher type ID. Type IDs are assigned in creation order: expanding instantiations
// (Foo<T> -> Foo<Foo<T>>) create types with higher IDs, while walking into component types with the same identity,
// such as the object type of an indexed access (T["a"]["a"] -> T["a"]), moves to lower IDs and terminates.
bool repeatsInBaseConstraintWalk(RecursionId identity, TypeId id, const std::vector<BaseConstraintFrame>& stack) {
  for (const BaseConstraintFrame& f : stack) {
    if (f.identity == identity && id >= f.id) {
      return true;
    }
  }
  return false;
}

}  // namespace

Type* Checker::getResolvedBaseConstraint(Type* t, std::vector<BaseConstraintFrame>& stack) {
  ConstrainedType* constrained = t->asConstrainedType();
  if (constrained == nullptr) {
    return t;
  }
  if (Type* cached = resolvedBaseConstraint(constrained); cached != nullptr) {
    return cached;
  }
  if (!pushTypeResolution(t, TypeSystemPropertyName::ResolvedBaseConstraint)) {
    return circularConstraintType_;
  }
  Type* constraint = nullptr;
  // We always explore at least 10 levels of nested constraints. Thereafter, we continue to explore
  // up to 50 levels of nested constraints provided there are no "deeply nested" types on the stack
  // (i.e. no types for which five instantiations have been recorded on the stack). If we reach 50
  // levels of nesting, we are presumably exploring a repeating pattern with a long cycle that hasn't
  // yet triggered the deeply nested limiter. We have no test cases that actually get to 50 levels of
  // nesting, so it is effectively just a safety stop.
  RecursionId identity = getRecursionIdentity(t);
  if (stack.size() < 10 || (stack.size() < 50 && !repeatsInBaseConstraintWalk(identity, t->id, stack))) {
    // Go appends to a slice the callee may not grow past this frame; push and pop keeps the same view.
    stack.push_back(BaseConstraintFrame{identity, t->id});
    constraint = computeBaseConstraint(getSimplifiedType(t, false /*writing*/), stack);
    stack.pop_back();
  }
  if (!popTypeResolution()) {
    if (core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
      ast::Node* errorNode = getConstraintDeclaration(t);
      if (errorNode != nullptr) {
        ast::DiagnosticPtr diagnostic =
            error(errorNode, diagnostics::Type_parameter_0_has_a_circular_constraint, {typeToString(t)});
        if (currentNode_ != nullptr && !ast::isNodeDescendantOf(errorNode, currentNode_) &&
            !ast::isNodeDescendantOf(currentNode_, errorNode)) {
          diagnostic->addRelatedInfo(
              newDiagnosticForNode(currentNode_, diagnostics::Circularity_originates_in_type_at_this_location, {}));
        }
      }
    }
    constraint = circularConstraintType_;
  }
  if (constraint == nullptr) {
    constraint = noConstraintType_;
  }
  if (resolvedBaseConstraint(constrained) == nullptr) {
    setResolvedBaseConstraint(constrained, constraint);
  }
  return constraint;
}

Type* Checker::computeBaseConstraint(Type* t, std::vector<BaseConstraintFrame>& stack) {
  if (core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
    Type* constraint = getConstraintFromTypeParameter(t);
    if (t->asTypeParameter()->isThisType) {
      return constraint;
    }
    return getNextBaseConstraint(constraint, stack);
  }
  if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
    std::span<Type* const> types = t->types();
    std::vector<Type*> constraints;
    constraints.reserve(types.size());
    bool different = false;
    for (Type* s : types) {
      Type* constraint = getNextBaseConstraint(s, stack);
      if (constraint != nullptr) {
        if (constraint != s) {
          different = true;
        }
        constraints.push_back(constraint);
      } else {
        different = true;
      }
    }
    if (!different) {
      return t;
    }
    if (core::hasFlag(t->flags, TypeFlags::Union) && constraints.size() == types.size()) {
      return getUnionType(constraints);
    }
    if (core::hasFlag(t->flags, TypeFlags::Intersection) && !constraints.empty()) {
      return getIntersectionType(constraints);
    }
    return nullptr;
  }
  if (core::hasFlag(t->flags, TypeFlags::Index)) {
    if (isGenericMappedType(t->asIndexType()->target)) {
      Type* mappedType = t->asIndexType()->target;
      if (getNameTypeFromMappedType(mappedType) != nullptr && !isMappedTypeWithKeyofConstraintDeclaration(mappedType)) {
        return getNextBaseConstraint(getIndexTypeForMappedType(mappedType, IndexFlags::None), stack);
      }
    }
    return stringNumberSymbolType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::IndexedAccess)) {
    if (isMappedTypeGenericIndexedAccess(t)) {
      // For indexed access types of the form { [P in K]: E }[X], where K is non-generic and X is generic,
      // we substitute an instantiation of E where P is replaced with X.
      return getNextBaseConstraint(
          substituteIndexedMappedType(t->asIndexedAccessType()->objectType, t->asIndexedAccessType()->indexType),
          stack);
    }
    Type* baseObjectType = getNextBaseConstraint(t->asIndexedAccessType()->objectType, stack);
    Type* baseIndexType = getNextBaseConstraint(t->asIndexedAccessType()->indexType, stack);
    if (baseObjectType == nullptr || baseIndexType == nullptr) {
      return nullptr;
    }
    return getNextBaseConstraint(
        getIndexedAccessTypeOrUndefined(baseObjectType, baseIndexType, t->asIndexedAccessType()->accessFlags, nullptr,
                                        nullptr),
        stack);
  }
  if (core::hasFlag(t->flags, TypeFlags::Conditional)) {
    if (conditionalConstraintDepth_ >= 100) {
      TSPP_CENSUS_RECORD(ConditionalDepth);
      noteOrderDependence();
      return nullptr;
    }
    conditionalConstraintDepth_++;
    Type* constraint = getConstraintFromConditionalType(t);
    conditionalConstraintDepth_--;
    return getNextBaseConstraint(constraint, stack);
  }
  if (core::hasFlag(t->flags, TypeFlags::Substitution)) {
    return getNextBaseConstraint(getSubstitutionIntersection(t), stack);
  }
  if (core::hasFlag(t->flags, TypeFlags::TemplateLiteral)) {
    std::span<Type* const> types = t->asTemplateLiteralType()->types;
    std::vector<Type*> constraints;
    for (Type* s : types) {
      if (Type* constraint = getNextBaseConstraint(s, stack); constraint != nullptr) {
        constraints.push_back(constraint);
      }
    }
    if (constraints.size() == types.size()) {
      return getTemplateLiteralType(t->asTemplateLiteralType()->texts, constraints);
    }
    return stringType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::StringMapping)) {
    Type* target = t->asStringMappingType()->target;
    Type* constraint = getNextBaseConstraint(target, stack);
    if (constraint != nullptr && constraint != target) {
      return getStringMappingType(t->symbol, constraint);
    }
    return stringType_;
  }
  if (isGenericTupleType(t)) {
    // We substitute constraints for variadic elements only when the constraints are array types or non-variadic
    // tuple types as we want to avoid further (possibly unbounded) recursion.
    std::span<Type* const> elementTypes = getElementTypes(t);
    TupleType* target = t->target()->asTupleType();
    std::span<TupleElementInfo const> elementInfos = target->elementInfos;
    std::vector<Type*> newElements;
    newElements.reserve(elementTypes.size());
    for (size_t i = 0; i < elementTypes.size(); ++i) {
      Type* v = elementTypes[i];
      Type* newElement = v;
      if (core::hasFlag(v->flags, TypeFlags::TypeParameter) &&
          core::hasFlag(elementInfos[i].flags, ElementFlags::Variadic)) {
        Type* constraint = getNextBaseConstraint(v, stack);
        if (constraint != nullptr && constraint != v &&
            everyType(constraint, [this](Type* n) { return isArrayOrTupleType(n) && !isGenericTupleType(n); })) {
          newElement = constraint;
        }
      }
      newElements.push_back(newElement);
    }
    return createTupleTypeEx(newElements, elementInfos, target->readonly);
  }
  return t;
}

Type* Checker::getNextBaseConstraint(Type* t, std::vector<BaseConstraintFrame>& stack) {
  if (t == nullptr) {
    return nullptr;
  }
  Type* constraint = getResolvedBaseConstraint(t, stack);
  if (constraint == noConstraintType_ || constraint == circularConstraintType_) {
    return nullptr;
  }
  return constraint;
}

bool Checker::maybeTypeOfKind(Type* t, TypeFlags flags) {
  if (core::hasFlag(t->flags, flags)) {
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
    return std::ranges::any_of(t->types(), [&](Type* m) { return maybeTypeOfKind(m, flags); });
  }
  return false;
}

bool Checker::maybeTypeOfKindConsideringBaseConstraint(Type* t, TypeFlags kind) {
  if (maybeTypeOfKind(t, kind)) {
    return true;
  }
  Type* baseConstraint = getBaseConstraintOrType(t);
  return baseConstraint != nullptr && maybeTypeOfKind(baseConstraint, kind);
}

Type* Checker::removeDefinitelyFalsyTypes(Type* t) {
  return strictNullChecks_ ? getTypeWithFacts(t, TypeFacts::Truthy) : t;
}

Type* Checker::extractDefinitelyFalsyTypes(Type* t) {
  return mapType(t, [this](Type* m) -> Type* {
    if (core::hasFlag(m->flags, TypeFlags::String)) {
      return emptyStringType_;
    }
    if (core::hasFlag(m->flags, TypeFlags::Number)) {
      return zeroType_;
    }
    if (core::hasFlag(m->flags, TypeFlags::BigInt)) {
      return zeroBigIntType_;
    }
    if (m == regularFalseType_ || m == falseType_ ||
        core::hasFlag(m->flags, TypeFlags::Void | TypeFlags::Undefined | TypeFlags::Null | TypeFlags::AnyOrUnknown) ||
        (core::hasFlag(m->flags, TypeFlags::StringLiteral) && getStringLiteralValue(m).empty()) ||
        (core::hasFlag(m->flags, TypeFlags::NumberLiteral) && getNumberLiteralValue(m) == jsnum::Number(0.0)) ||
        (core::hasFlag(m->flags, TypeFlags::BigIntLiteral) && isZeroBigInt(m))) {
      return m;
    }
    return neverType_;
  });
}

ast::Node* Checker::getConstraintDeclaration(Type* t) {
  if (t->symbol != nullptr) {
    for (ast::Node* d : t->symbol->declarations()) {
      if (ast::isTypeParameterDeclaration(d)) {
        if (ast::Node* constraint = d->asTypeParameterDeclaration()->constraint; constraint != nullptr) {
          return constraint;
        }
      }
    }
  }
  return nullptr;
}

Type* Checker::getTemplateLiteralType(std::span<std::string_view const> texts, std::span<Type* const> types) {
  for (size_t unionIndex = 0; unionIndex < types.size(); ++unionIndex) {
    if (core::hasFlag(types[unionIndex]->flags, TypeFlags::Never | TypeFlags::Union)) {
      if (!checkCrossProductUnion(types)) {
        return errorType_;
      }
      std::vector<std::string> ownedTexts(texts.begin(), texts.end());
      std::vector<Type*> ownedTypes(types.begin(), types.end());
      return mapType(types[unionIndex], [&](Type* t) {
        std::vector<Type*> replaced = ownedTypes;
        replaced[unionIndex] = t;
        std::vector<std::string_view> textViews(ownedTexts.begin(), ownedTexts.end());
        return getTemplateLiteralType(textViews, replaced);
      });
    }
  }
  if (std::ranges::find(types, wildcardType_) != types.end()) {
    return wildcardType_;
  }
  std::vector<Type*> newTypes;
  std::vector<std::string> newTextsOwned;
  std::string sb(texts[0]);
  size_t textLength = 0;
  bool tooLarge = false;

  std::function<bool(std::span<std::string_view const>, std::span<Type* const>)> addSpans =
      [&](std::span<std::string_view const> curTexts, std::span<Type* const> curTypes) -> bool {
    for (size_t i = 0; i < curTypes.size(); ++i) {
      Type* t = curTypes[i];
      if (core::hasFlag(t->flags, TypeFlags::Literal | TypeFlags::Null | TypeFlags::Undefined)) {
        sb += getTemplateStringForType(t);
        sb += curTexts[i + 1];
      } else if (core::hasFlag(t->flags, TypeFlags::TemplateLiteral)) {
        TemplateLiteralType* tpl = t->asTemplateLiteralType();
        sb += tpl->texts[0];
        if (!addSpans(tpl->texts, tpl->types)) {
          return false;
        }
        sb += curTexts[i + 1];
      } else if (isGenericIndexType(t) || isPatternLiteralPlaceholderType(t)) {
        newTypes.push_back(t);
        newTextsOwned.push_back(stringutil::combineSurrogatePairs(sb));
        textLength += sb.size();
        sb.clear();
        sb += curTexts[i + 1];
      } else {
        return false;
      }
      if (textLength + sb.size() > maxTemplateLiteralTypeLength || newTypes.size() > maxTemplateLiteralTypeSpans) {
        tooLarge = true;
        return false;
      }
    }
    return true;
  };

  if (!addSpans(texts, types)) {
    if (tooLarge) {
      TSPP_CENSUS_RECORD(TypeTooLarge);
      noteOrderDependence();
      error(currentNode_, diagnostics::Type_instantiation_is_excessively_deep_and_possibly_infinite);
      return errorType_;
    }
    return stringType_;
  }
  if (newTypes.empty()) {
    return getStringLiteralType(stringutil::combineSurrogatePairs(sb));
  }
  newTextsOwned.push_back(stringutil::combineSurrogatePairs(sb));
  std::vector<std::string_view> newTexts;
  newTexts.reserve(newTextsOwned.size());
  for (const std::string& s : newTextsOwned) {
    newTexts.push_back(s);
  }
  if (std::ranges::all_of(newTexts, [](std::string_view s) { return s.empty(); })) {
    if (std::ranges::all_of(newTypes, [](const Type* t) { return core::hasFlag(t->flags, TypeFlags::String); })) {
      return stringType_;
    }
    if (newTypes.size() == 1 && isPatternLiteralType(newTypes[0])) {
      return newTypes[0];
    }
  }
  CacheHashKey key = getTemplateTypeKey(newTexts, newTypes);
  if (auto found = interns_->templateLiteralTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* t = newTemplateLiteralType(newTexts, newTypes);
  t = interns_->templateLiteralTypes_.insert(key, t);
  return t;
}

std::string Checker::getTemplateStringForType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral)) {
    return std::string(getStringLiteralValue(t));
  }
  if (core::hasFlag(t->flags, TypeFlags::NumberLiteral)) {
    return getNumberLiteralValue(t).toString();
  }
  if (core::hasFlag(t->flags, TypeFlags::BooleanLiteral)) {
    return std::get<bool>(t->asLiteralType()->value) ? "true" : "false";
  }
  if (core::hasFlag(t->flags, TypeFlags::BigIntLiteral)) {
    return getBigIntLiteralValue(t).toPseudoBigInt().toString();
  }
  if (core::hasFlag(t->flags, TypeFlags::Nullable)) {
    return std::string(t->asIntrinsicType()->intrinsicName);
  }
  return "";
}

Type* Checker::getStringMappingType(ast::Symbol* symbol, Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Union | TypeFlags::Never)) {
    return mapType(t, [&](Type* m) { return getStringMappingType(symbol, m); });
  }
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral)) {
    return getStringLiteralType(applyStringMapping(symbol, getStringLiteralValue(t)));
  }
  if (core::hasFlag(t->flags, TypeFlags::TemplateLiteral)) {
    auto [texts, types] =
        applyTemplateStringMapping(symbol, t->asTemplateLiteralType()->texts, t->asTemplateLiteralType()->types);
    std::vector<std::string_view> textViews(texts.begin(), texts.end());
    return getTemplateLiteralType(textViews, types);
  }
  if (core::hasFlag(t->flags, TypeFlags::StringMapping) && symbol == t->symbol) {
    return t;
  }
  if (core::hasFlag(t->flags, TypeFlags::Any | TypeFlags::String | TypeFlags::StringMapping) || isGenericIndexType(t)) {
    return getStringMappingTypeForGenericType(symbol, t);
  }
  if (isPatternLiteralPlaceholderType(t)) {
    std::array<std::string_view, 2> texts{"", ""};
    std::array<Type*, 1> types{t};
    return getStringMappingTypeForGenericType(symbol, getTemplateLiteralType(texts, types));
  }
  return t;
}

std::string Checker::applyStringMapping(ast::Symbol* symbol, std::string_view str) {
  std::string_view name = symbol->name();
  if (name == "Uppercase") {
    return stringutil::toUpperJS(str);
  }
  if (name == "Lowercase") {
    return stringutil::toLowerJS(str);
  }
  if (name == "Capitalize" || name == "Uncapitalize") {
    auto size = static_cast<size_t>(stringutil::decodeJSStringRune(str).size);
    std::string first =
        name == "Capitalize" ? stringutil::toUpperJS(str.substr(0, size)) : stringutil::toLowerJS(str.substr(0, size));
    return first + std::string(str.substr(size));
  }
  return std::string(str);
}

std::pair<std::vector<std::string>, std::vector<Type*>> Checker::applyTemplateStringMapping(
    ast::Symbol* symbol, std::span<std::string_view const> texts, std::span<Type* const> types) {
  std::string_view name = symbol->name();
  std::vector<std::string> newTexts(texts.begin(), texts.end());
  std::vector<Type*> newTypes(types.begin(), types.end());
  if (name == "Uppercase" || name == "Lowercase") {
    for (std::string& t : newTexts) {
      t = applyStringMapping(symbol, t);
    }
    for (Type*& t : newTypes) {
      t = getStringMappingType(symbol, t);
    }
  } else if (name == "Capitalize" || name == "Uncapitalize") {
    if (!newTexts[0].empty()) {
      newTexts[0] = applyStringMapping(symbol, newTexts[0]);
    } else {
      newTypes[0] = getStringMappingType(symbol, newTypes[0]);
    }
  }
  return {std::move(newTexts), std::move(newTypes)};
}

Type* Checker::getStringMappingTypeForGenericType(ast::Symbol* symbol, Type* t) {
  std::pair<ast::Symbol*, Type*> key{symbol, t};
  if (auto found = interns_->stringMappingTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* result = newStringMappingType(symbol, t);
  result = interns_->stringMappingTypes_.insert(key, result);
  return result;
}

MappedTypeModifiers getMappedTypeModifiers(Type* t) {
  ast::MappedTypeNode* declaration = t->asMappedType()->declaration->asMappedTypeNode();
  MappedTypeModifiers modifiers = MappedTypeModifiers::None;
  if (declaration->readonlyToken != nullptr) {
    modifiers |= declaration->readonlyToken->kind == ast::Kind::MinusToken ? MappedTypeModifiers::ExcludeReadonly
                                                                           : MappedTypeModifiers::IncludeReadonly;
  }
  if (declaration->questionToken != nullptr) {
    modifiers |= declaration->questionToken->kind == ast::Kind::MinusToken ? MappedTypeModifiers::ExcludeOptional
                                                                           : MappedTypeModifiers::IncludeOptional;
  }
  return modifiers;
}

// Return -1, 0, or 1, where -1 means optionality is stripped (i.e. -?), 0 means optionality is unchanged, and 1 means
// optionality is added (i.e. +?).
int32_t getMappedTypeOptionality(Type* t) {
  MappedTypeModifiers modifiers = getMappedTypeModifiers(t);
  if (core::hasFlag(modifiers, MappedTypeModifiers::ExcludeOptional)) {
    return -1;
  }
  if (core::hasFlag(modifiers, MappedTypeModifiers::IncludeOptional)) {
    return 1;
  }
  return 0;
}

// Return -1, 0, or 1, for stripped, unchanged, or added optionality respectively. When a homomorphic mapped type
// doesn't modify optionality, recursively consult the optionality of the type being mapped over to see if it strips or
// adds optionality. For intersections, return -1 or 1 when all constituents strip or add optionality, otherwise
// return 0.
int32_t Checker::getCombinedMappedTypeOptionality(Type* t) {
  if (core::hasFlag(t->objectFlags, ObjectFlags::Mapped)) {
    int32_t optionality = getMappedTypeOptionality(t);
    if (optionality != 0) {
      return optionality;
    }
    return getCombinedMappedTypeOptionality(getModifiersTypeFromMappedType(t));
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    auto types = t->types();
    int32_t optionality = getCombinedMappedTypeOptionality(types[0]);
    for (size_t i = 1; i < types.size(); ++i) {
      if (getCombinedMappedTypeOptionality(types[i]) != optionality) {
        return 0;
      }
    }
    return optionality;
  }
  return 0;
}

bool isPartialMappedType(Type* t) {
  return core::hasFlag(t->objectFlags, ObjectFlags::Mapped) &&
         core::hasFlag(getMappedTypeModifiers(t), MappedTypeModifiers::IncludeOptional);
}

Type* Checker::getOptionalExpressionType(Type* exprType, ast::Node* expression) {
  if (ast::isExpressionOfOptionalChainRoot(expression)) {
    return getNonNullableType(exprType);
  }
  if (ast::isOptionalChain(expression)) {
    return removeOptionalTypeMarker(exprType);
  }
  return exprType;
}

Type* Checker::removeOptionalTypeMarker(Type* t) {
  if (strictNullChecks_) {
    return removeType(t, optionalType_);
  }
  return t;
}

Type* Checker::propagateOptionalTypeMarker(Type* t, ast::Node* node, bool wasOptional) {
  if (wasOptional) {
    if (ast::isOutermostOptionalChain(node)) {
      return getOptionalType(t, false);
    }
    return addOptionalTypeMarker(t);
  }
  return t;
}

Type* Checker::substituteIndexedMappedType(Type* objectType, Type* index) {
  TypeMapper* mapper = newSimpleTypeMapper(arena_, getTypeParameterFromMappedType(objectType), index);
  TypeMapper* templateMapper = combineTypeMappers(objectType->asMappedType()->mapper, mapper);
  Type* target = objectType->asMappedType()->target != nullptr ? objectType->asMappedType()->target : objectType;
  Type* instantiatedTemplateType = instantiateType(getTemplateTypeFromMappedType(target), templateMapper);
  bool isOptional = getMappedTypeOptionality(objectType) > 0;
  if (!isOptional) {
    if (isGenericType(objectType)) {
      isOptional = getCombinedMappedTypeOptionality(getModifiersTypeFromMappedType(objectType)) > 0;
    } else {
      isOptional = couldAccessOptionalProperty(objectType, index);
    }
  }
  return addOptionalityEx(instantiatedTemplateType, true /*isProperty*/, isOptional);
}

// Return true if an indexed access with the given object and index types could access an optional property.
bool Checker::couldAccessOptionalProperty(Type* objectType, Type* indexType) {
  Type* indexConstraint = getBaseConstraintOfType(indexType);
  return indexConstraint != nullptr && std::ranges::any_of(getPropertiesOfType(objectType), [&](ast::Symbol* p) {
           return core::hasFlag(p->flags(), ast::SymbolFlags::Optional) &&
                  isTypeAssignableTo(getLiteralTypeFromProperty(p, TypeFlags::StringOrNumberLiteralOrUnique, false),
                                     indexConstraint);
         });
}

Type* Checker::getTypeOfPropertyOrIndexSignatureOfType(Type* t, std::string_view name) {
  if (Type* propType = getTypeOfPropertyOfType(t, name); propType != nullptr) {
    return propType;
  }
  if (IndexInfo* indexInfo = getApplicableIndexInfoForName(t, name); indexInfo != nullptr) {
    return addOptionalityEx(indexInfo->valueType, true /*isProperty*/, true /*isOptional*/);
  }
  return nullptr;
}

Type* Checker::mapTypeWithAlias(Type* t, core::FunctionRef<Type*(Type*)> f, TypeAlias* alias) {
  if (core::hasFlag(t->flags, TypeFlags::Union) && alias != nullptr) {
    std::vector<Type*> types;
    types.reserve(t->types().size());
    for (Type* m : t->types()) {
      types.push_back(f(m));
    }
    return getUnionTypeEx(types, UnionReduction::Literal, alias, nullptr);
  }
  return mapType(t, f);
}

Type* Checker::mapType(Type* t, core::FunctionRef<Type*(Type*)> mapper) {
  return mapTypeEx(t, mapper, false /*noReductions*/);
}

Type* Checker::mapTypeEx(Type* t, core::FunctionRef<Type*(Type*)> mapper, bool noReductions) {
  if (core::hasFlag(t->flags, TypeFlags::Never)) {
    return t;
  }
  if (!core::hasFlag(t->flags, TypeFlags::Union)) {
    return mapper(t);
  }
  UnionType* u = t->asUnionType();
  auto members = u->types;
  if (u->origin != nullptr && core::hasFlag(u->origin->flags, TypeFlags::Union)) {
    members = u->origin->types();
  }
  std::vector<Type*> mappedTypes;
  bool changed = false;
  for (size_t i = 0; i < members.size(); ++i) {
    Type* s = members[i];
    Type* mapped = core::hasFlag(s->flags, TypeFlags::Union) ? mapTypeEx(s, mapper, noReductions) : mapper(s);
    if (mapped != s && !changed) {
      changed = true;
      mappedTypes.reserve(members.size());
      mappedTypes.insert(mappedTypes.end(), members.begin(), members.begin() + static_cast<ptrdiff_t>(i));
    }
    if (changed && mapped != nullptr) {
      mappedTypes.push_back(mapped);
    }
  }
  if (changed) {
    if (mappedTypes.empty()) {
      return nullptr;
    }
    return getUnionTypeEx(mappedTypes, noReductions ? UnionReduction::None : UnionReduction::Literal, nullptr /*alias*/,
                          nullptr /*origin*/);
  }
  return t;
}

bool Checker::checkCrossProductUnion(std::span<Type* const> types) {
  int64_t size = getCrossProductUnionSize(types);
  if (size >= 100'000) {
    TSPP_CENSUS_RECORD(TypeTooLarge);
    noteOrderDependence();
    error(currentNode_, diagnostics::Expression_produces_a_union_type_that_is_too_complex_to_represent);
    return false;
  }
  return true;
}

int64_t Checker::getCrossProductUnionSize(std::span<Type* const> types) {
  int64_t size = 1;
  for (Type* t : types) {
    if (core::hasFlag(t->flags, TypeFlags::Union)) {
      auto n = static_cast<int64_t>(t->types().size());
      // Cap the result to avoid integer overflow when computing the cross product of many large unions.
      if (n > 0 && size > std::numeric_limits<int64_t>::max() / n) {
        return std::numeric_limits<int64_t>::max();
      }
      size *= n;
    } else if (core::hasFlag(t->flags, TypeFlags::Never)) {
      return 0;
    }
  }
  return size;
}

Type* Checker::filterType(Type* t, core::FunctionRef<bool(Type*)> predicate) {
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    auto members = t->types();
    std::vector<Type*> filtered;
    filtered.reserve(members.size());
    for (Type* member : members) {
      if (predicate(member)) {
        filtered.push_back(member);
      }
    }
    if (filtered.size() == members.size()) {
      return t;
    }
    Type* origin = t->asUnionType()->origin;
    Type* newOrigin = nullptr;
    if (origin != nullptr && core::hasFlag(origin->flags, TypeFlags::Union)) {
      // If the origin type is a (denormalized) union type, filter its non-union constituents. If that ends
      // up removing a smaller number of types than in the normalized constituent set (meaning some of the
      // filtered types are within nested unions in the origin), then we can't construct a new origin type.
      // Otherwise, if we have exactly one type left in the origin set, return that as the filtered type.
      // Otherwise, construct a new filtered origin type.
      std::span<Type* const> originTypes = origin->types();
      std::vector<Type*> originFiltered;
      for (Type* u : originTypes) {
        if (core::hasFlag(u->flags, TypeFlags::Union) || predicate(u)) {
          originFiltered.push_back(u);
        }
      }
      if (originTypes.size() - originFiltered.size() == members.size() - filtered.size()) {
        if (originFiltered.size() == 1) {
          return originFiltered[0];
        }
        newOrigin = newUnionType(ObjectFlags::None, originFiltered);
      }
    }
    // filtering could remove intersections so `ContainsIntersections` might be forwarded "incorrectly"
    // it is purely an optimization hint so there is no harm in accidentally forwarding it
    return getUnionTypeFromSortedList(
        filtered, t->objectFlags & (ObjectFlags::PrimitiveUnion | ObjectFlags::ContainsIntersections), nullptr,
        newOrigin);
  }
  if (core::hasFlag(t->flags, TypeFlags::Never) || predicate(t)) {
    return t;
  }
  return neverType_;
}

Type* Checker::removeType(Type* t, Type* targetType) {
  if (!core::hasFlag(t->flags, TypeFlags::Union)) {
    if (t == targetType) {
      return neverType_;
    }
    return t;
  }
  if (Type* origin = t->asUnionType()->origin; origin != nullptr && core::hasFlag(origin->flags, TypeFlags::Union) &&
                                               containsType(origin->types(), targetType)) {
    return filterType(t, [&](Type* m) { return m != targetType; });
  }
  std::span<Type* const> types = t->types();
  if (types.size() == 2) {
    if (targetType == types[0]) {
      return types[1];
    }
    if (targetType == types[1]) {
      return types[0];
    }
    return t;
  }
  auto it = std::lower_bound(types.begin(), types.end(), targetType,
                             [this](Type* a, Type* b) { return compareTypes(a, b) < 0; });
  if (it != types.end() && *it == targetType) {
    // Remove the target type from the slice.
    std::vector<Type*> filtered;
    filtered.reserve(types.size() - 1);
    filtered.insert(filtered.end(), types.begin(), it);
    filtered.insert(filtered.end(), it + 1, types.end());
    return getUnionTypeFromSortedList(
        filtered, t->objectFlags & (ObjectFlags::PrimitiveUnion | ObjectFlags::ContainsIntersections), nullptr,
        nullptr);
  }
  return t;
}

Type* Checker::extractTypesOfKind(Type* t, TypeFlags kind) {
  return filterType(t, [kind](Type* m) { return core::hasFlag(m->flags, kind); });
}

Type* Checker::convertAutoToAny(Type* t) {
  if (t == autoType_) {
    return anyType_;
  }
  if (t == autoArrayType_) {
    return anyArrayType_;
  }
  return t;
}

Type* Checker::getNormalizedType(Type* t, bool writing) {
  for (;;) {
    Type* n = nullptr;
    if (isFreshLiteralType(t)) {
      n = t->asLiteralType()->regularType;
    } else if (isGenericTupleType(t)) {
      n = getNormalizedTupleType(t, writing);
    } else if (core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {
      if (t->asTypeReference()->node != nullptr) {
        n = createTypeReference(t->target(), getTypeArguments(t));
      } else {
        n = getSingleBaseForNonAugmentingSubtype(t);
        if (n == nullptr) {
          n = t;
        }
      }
    } else if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
      n = getNormalizedUnionOrIntersectionType(t, writing);
    } else if (core::hasFlag(t->flags, TypeFlags::Substitution)) {
      n = writing ? t->asSubstitutionType()->baseType : getSubstitutionIntersection(t);
    } else if (core::hasFlag(t->flags, TypeFlags::Simplifiable)) {
      n = getSimplifiedType(t, writing);
    } else {
      return t;
    }
    if (n == t) {
      return n;
    }
    t = n;
  }
}

Type* Checker::getSimplifiedType(Type* t, bool writing) {
  if (core::hasFlag(t->flags, TypeFlags::IndexedAccess)) {
    return getSimplifiedIndexedAccessType(t, writing);
  }
  if (core::hasFlag(t->flags, TypeFlags::Conditional)) {
    return getSimplifiedConditionalType(t, writing);
  }
  if (core::hasFlag(t->flags, TypeFlags::Index)) {
    return getSimplifiedIndexType(t);
  }
  return t;
}

Type* Checker::getSimplifiedIndexType(Type* t) {
  Type* target = t->asIndexType()->target;
  if (isGenericMappedType(target) && getNameTypeFromMappedType(target) != nullptr &&
      !isMappedTypeWithKeyofConstraintDeclaration(target)) {
    return getIndexTypeForMappedType(target, IndexFlags::None);
  }
  return t;
}

// Transform an indexed access to a simpler form, if possible. Return the simpler form, or return
// the type itself if no transformation is possible. The writing flag indicates that the type is
// the target of an assignment.
Type* Checker::getSimplifiedIndexedAccessType(Type* t, bool writing) {
  CachedTypeKey key{writing ? CachedTypeKind::IndexedAccessForWriting : CachedTypeKind::IndexedAccessForReading, t->id};
  if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found == circularConstraintType_ ? t : found;
  }
  if (shareInstantiationMaps_) {
    // The placeholder below stands for t while this task simplifies it. Tasks on other threads must not see it, so
    // it lives on this task's stack, and the shared cache gets only the result.
    if (std::ranges::find(simplifyingIndexedAccess_, key) != simplifyingIndexedAccess_.end()) {
      return t;
    }
    simplifyingIndexedAccess_.push_back(key);
    Type* result = getSimplifiedIndexedAccessTypeWorker(t, writing);
    simplifyingIndexedAccess_.pop_back();
    return cacheResult(interns_->cachedTypes_, key, result != t ? removeType(result, t) : t);
  }
  interns_->cachedTypes_.assign(key, t);
  Type* result = getSimplifiedIndexedAccessTypeWorker(t, writing);
  if (result != t) {
    // If the simplification is a union type that includes t, remove t from the type.
    result = removeType(result, t);
    interns_->cachedTypes_.assign(key, result);
  }
  return result;
}

Type* Checker::getSimplifiedIndexedAccessTypeWorker(Type* t, bool writing) {
  // We recursively simplify the object type as it may in turn be an indexed access type. For example, with
  // '{ [P in T]: { [Q in U]: number } }[T][U]' we want to first simplify the inner indexed access type.
  Type* objectType = getSimplifiedType(t->asIndexedAccessType()->objectType, writing);
  Type* indexType = getSimplifiedType(t->asIndexedAccessType()->indexType, writing);
  // T[A | B] -> T[A] | T[B] (reading)
  // T[A | B] -> T[A] & T[B] (writing)
  if (Type* distributedOverIndex = distributeObjectOverIndexType(objectType, indexType, writing);
      distributedOverIndex != nullptr) {
    return distributedOverIndex;
  }
  // Only do the inner distributions if the index can no longer be instantiated to cause index distribution again
  if (!core::hasFlag(indexType->flags, TypeFlags::Instantiable)) {
    // (T | U)[K] -> T[K] | U[K] (reading)
    // (T | U)[K] -> T[K] & U[K] (writing)
    // (T & U)[K] -> T[K] & U[K]
    if (Type* distributedOverObject = distributeIndexOverObjectType(objectType, indexType, writing);
        distributedOverObject != nullptr) {
      return distributedOverObject;
    }
  }
  // A generic tuple type indexed by a number exists only when the index type doesn't select a
  // fixed element. We simplify to either the combined type of all elements (when the index type
  // the actual number type) or to the combined type of all non-fixed elements.
  if (isGenericTupleType(objectType) && core::hasFlag(indexType->flags, TypeFlags::NumberLike)) {
    if (Type* elementType = getElementTypeOfSliceOfTupleType(
            objectType,
            core::hasFlag(indexType->flags, TypeFlags::Number) ? 0 : objectType->targetTupleType()->fixedLength,
            0 /*endSkipCount*/, writing, false);
        elementType != nullptr) {
      return elementType;
    }
  }
  // If the object type is a mapped type { [P in K]: E }, where K is generic, or { [P in K as N]: E }, where
  // K is generic and N is assignable to P, instantiate E using a mapper that substitutes the index type for P.
  if (isGenericMappedType(objectType)) {
    if (getMappedTypeNameTypeKind(objectType) != MappedTypeNameTypeKind::Remapping) {
      return mapType(substituteIndexedMappedType(objectType, t->asIndexedAccessType()->indexType),
                     [&](Type* m) { return getSimplifiedType(m, writing); });
    }
  }
  return t;
}

Type* Checker::distributeObjectOverIndexType(Type* objectType, Type* indexType, bool writing) {
  // T[A | B] -> T[A] | T[B] (reading)
  // T[A | B] -> T[A] & T[B] (writing)
  if (core::hasFlag(indexType->flags, TypeFlags::Union)) {
    std::vector<Type*> types;
    for (Type* t : indexType->types()) {
      types.push_back(getSimplifiedType(getIndexedAccessType(objectType, t), writing));
    }
    return writing ? getIntersectionType(types) : getUnionType(types);
  }
  return nullptr;
}

Type* Checker::distributeIndexOverObjectType(Type* objectType, Type* indexType, bool writing) {
  // (T | U)[K] -> T[K] | U[K] (reading)
  // (T | U)[K] -> T[K] & U[K] (writing)
  // (T & U)[K] -> T[K] & U[K]
  if (core::hasFlag(objectType->flags, TypeFlags::Union) ||
      (core::hasFlag(objectType->flags, TypeFlags::Intersection) &&
       !shouldDeferIndexType(objectType, IndexFlags::None))) {
    std::vector<Type*> types;
    for (Type* t : objectType->types()) {
      types.push_back(getSimplifiedType(getIndexedAccessType(t, indexType), writing));
    }
    if (core::hasFlag(objectType->flags, TypeFlags::Intersection) || writing) {
      return getIntersectionType(types);
    }
    return getUnionType(types);
  }
  return nullptr;
}

Type* Checker::getSimplifiedConditionalType(Type* t, bool writing) {
  CachedTypeKey key{writing ? CachedTypeKind::SimplifiedConditionalTypeForWriting
                            : CachedTypeKind::SimplifiedConditionalTypeForReading,
                    t->id};
  if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* result = getSimplifiedConditionalTypeWorker(t, writing);
  return cacheResult(interns_->cachedTypes_, key, result);
}

Type* Checker::getSimplifiedConditionalTypeWorker(Type* t, bool writing) {
  Type* checkType = t->asConditionalType()->checkType;
  Type* extendsType = t->asConditionalType()->extendsType;
  Type* trueType = getTrueTypeFromConditionalType(t);
  Type* falseType = getFalseTypeFromConditionalType(t);
  // Simplifications for types of the form `T extends U ? T : never` and `T extends U ? never : T`.
  if (core::hasFlag(falseType->flags, TypeFlags::Never) &&
      getActualTypeVariable(trueType) == getActualTypeVariable(checkType)) {
    if (core::hasFlag(checkType->flags, TypeFlags::Any) ||
        isTypeAssignableTo(getRestrictiveInstantiation(checkType), getRestrictiveInstantiation(extendsType))) {
      return getSimplifiedType(trueType, writing);
    }
    if (isIntersectionEmpty(checkType, extendsType)) {
      return neverType_;
    }
  } else if (core::hasFlag(trueType->flags, TypeFlags::Never) &&
             getActualTypeVariable(falseType) == getActualTypeVariable(checkType)) {
    if (!core::hasFlag(checkType->flags, TypeFlags::Any) &&
        isTypeAssignableTo(getRestrictiveInstantiation(checkType), getRestrictiveInstantiation(extendsType))) {
      return neverType_;
    }
    if (core::hasFlag(checkType->flags, TypeFlags::Any) || isIntersectionEmpty(checkType, extendsType)) {
      return getSimplifiedType(falseType, writing);
    }
  }
  return t;
}

// Invokes union simplification logic to determine if an intersection is considered empty as a union constituent
bool Checker::isIntersectionEmpty(Type* type1, Type* type2) {
  Type* types[] = {intersectTypes(type1, type2), neverType_};
  return core::hasFlag(getUnionType(types)->flags, TypeFlags::Never);
}

Type* Checker::getSimplifiedTypeOrConstraint(Type* t) {
  if (Type* simplified = getSimplifiedType(t, false /*writing*/); simplified != t) {
    return simplified;
  }
  return getConstraintOfType(t);
}

Type* Checker::getModifiersTypeFromMappedType(Type* t) {
  MappedType* m = t->asMappedType();
  Type* modifiersType = mappedModifiersType(m);
  if (modifiersType == nullptr) {
    if (isMappedTypeWithKeyofConstraintDeclaration(t)) {
      // If the constraint declaration is a 'keyof T' node, the modifiers type is T. We check
      // AST nodes here because, when T is a non-generic type, the logic below eagerly resolves
      // 'keyof T' to a literal union type and we can't recover T from that type.
      modifiersType = instantiateType(getTypeFromTypeNode(getConstraintDeclarationForMappedType(t)->type()), m->mapper);
    } else {
      // Otherwise, get the declared constraint type, and if the constraint type is a type parameter,
      // get the constraint of that type parameter. If the resulting type is an indexed type 'keyof T',
      // the modifiers type is T. Otherwise, the modifiers type is unknown.
      Type* declaredType = getTypeFromMappedTypeNode(m->declaration);
      Type* constraint = getConstraintTypeFromMappedType(declaredType);
      Type* extendedConstraint = constraint;
      if (constraint != nullptr && core::hasFlag(constraint->flags, TypeFlags::TypeParameter)) {
        extendedConstraint = getConstraintOfTypeParameter(getNonDistributedTypeParameter(constraint));
      }
      if (extendedConstraint != nullptr && core::hasFlag(extendedConstraint->flags, TypeFlags::Index)) {
        modifiersType = instantiateType(extendedConstraint->asIndexType()->target, m->mapper);
      } else {
        modifiersType = unknownType_;
      }
    }
    setMappedModifiersType(m, modifiersType);
  }
  return modifiersType;
}

Type* Checker::newIndexedAccessType(Type* objectType, Type* indexType, AccessFlags accessFlags) {
  IndexedAccessType* data = arena_.make<IndexedAccessType>();
  data->objectType = objectType;
  data->indexType = indexType;
  data->accessFlags = accessFlags;
  return newType(TypeFlags::IndexedAccess, ObjectFlags::None, data->asType(), TypeKind::IndexedAccess);
}

Type* Checker::newIndexType(Type* target, IndexFlags indexFlags) {
  IndexType* data = arena_.make<IndexType>();
  data->target = target;
  data->indexFlags = indexFlags;
  return newType(TypeFlags::Index, ObjectFlags::None, data->asType(), TypeKind::Index);
}

Type* Checker::newConditionalType(ConditionalRoot* root, TypeMapper* mapper, TypeMapper* combinedMapper) {
  ConditionalType* data = arena_.make<ConditionalType>();
  data->root = root;
  data->checkType = instantiateType(root->checkType, mapper);
  data->extendsType = instantiateType(root->extendsType, mapper);
  data->mapper = mapper;
  data->combinedMapper = combinedMapper;
  return newType(TypeFlags::Conditional, ObjectFlags::None, data->asType(), TypeKind::Conditional);
}

Type* Checker::newSubstitutionType(Type* baseType, Type* constraint) {
  SubstitutionType* data = arena_.make<SubstitutionType>();
  data->baseType = baseType;
  data->constraint = constraint;
  return newType(TypeFlags::Substitution, ObjectFlags::None, data->asType(), TypeKind::Substitution);
}

Type* Checker::getNormalizedUnionOrIntersectionType(Type* t, bool writing) {
  if (Type* reduced = getReducedType(t); reduced != t) {
    return reduced;
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection) && shouldNormalizeIntersection(t)) {
    // Normalization handles cases like
    // Partial<T>[K] & ({} | null) ==>
    // Partial<T>[K] & {} | Partial<T>[K} & null ==>
    // (T[K] | undefined) & {} | (T[K] | undefined) & null ==>
    // T[K] & {} | undefined & {} | T[K] & null | undefined & null ==>
    // T[K] & {} | T[K] & null
    std::span<Type* const> types = t->types();
    std::vector<Type*> normalizedTypes;
    normalizedTypes.reserve(types.size());
    bool changed = false;
    for (Type* u : types) {
      Type* n = getNormalizedType(u, writing);
      changed = changed || n != u;
      normalizedTypes.push_back(n);
    }
    if (changed) {
      return getIntersectionType(normalizedTypes);
    }
  }
  return t;
}

bool Checker::shouldNormalizeIntersection(Type* t) {
  bool hasInstantiable = false;
  bool hasNullableOrEmpty = false;
  for (Type* m : t->types()) {
    hasInstantiable = hasInstantiable || core::hasFlag(m->flags, TypeFlags::Instantiable);
    hasNullableOrEmpty =
        hasNullableOrEmpty || core::hasFlag(m->flags, TypeFlags::Nullable) || isEmptyAnonymousObjectType(m);
    if (hasInstantiable && hasNullableOrEmpty) {
      return true;
    }
  }
  return false;
}

Type* Checker::getNormalizedTupleType(Type* t, bool writing) {
  std::span<Type* const> elements = getElementTypes(t);
  std::vector<Type*> normalizedElements(elements.begin(), elements.end());
  bool changed = false;
  for (Type*& e : normalizedElements) {
    if (core::hasFlag(e->flags, TypeFlags::Simplifiable)) {
      Type* simplified = getSimplifiedType(e, writing);
      changed = changed || simplified != e;
      e = simplified;
    }
  }
  if (changed) {
    return createNormalizedTupleType(t->target(), normalizedElements);
  }
  return t;
}

Type* Checker::getSingleBaseForNonAugmentingSubtype(Type* t) {
  if (!core::hasFlag(t->objectFlags, ObjectFlags::Reference) ||
      !core::hasFlag(t->target()->objectFlags, ObjectFlags::ClassOrInterface)) {
    return nullptr;
  }
  CachedTypeKey key{.kind = CachedTypeKind::EquivalentBaseType, .typeId = t->id};
  if (core::hasFlag(typeObjectFlags(t), ObjectFlags::IdenticalBaseTypeCalculated)) {
    return interns_->cachedTypes_.find(key);
  }
  addTypeObjectFlags(t, ObjectFlags::IdenticalBaseTypeCalculated);
  Type* target = t->target();
  if (core::hasFlag(target->objectFlags, ObjectFlags::Class)) {
    ast::Node* baseTypeNode = getBaseTypeNodeOfClass(target);
    // A base type expression may circularly reference the class itself (e.g. as an argument to function call), so
    // we only check for base types specified as simple qualified names.
    if (baseTypeNode != nullptr && !ast::isIdentifier(baseTypeNode->expression()) &&
        !ast::isPropertyAccessExpression(baseTypeNode->expression())) {
      return nullptr;
    }
  }
  auto bases = getBaseTypes(target);
  if (bases.size() != 1) {
    return nullptr;
  }
  if (ast::symbolTableSize(getMembersOfSymbol(t->symbol)) != 0) {
    // If the interface has any members, they may subtype members in the base, so we should do a full structural
    // comparison
    return nullptr;
  }
  Type* instantiatedBase = nullptr;
  std::span<Type* const> typeParameters = target->asInterfaceType()->typeParameters();
  std::span<Type* const> typeArguments = getTypeArguments(t);
  if (typeParameters.empty()) {
    instantiatedBase = bases[0];
  } else {
    instantiatedBase = instantiateType(
        bases[0], newTypeMapper(arena_, typeParameters, typeArguments.subspan(0, typeParameters.size())));
  }
  if (typeArguments.size() > typeParameters.size()) {
    instantiatedBase = getTypeWithThisArgument(instantiatedBase, typeArguments.back(), false);
  }
  return cacheResult(interns_->cachedTypes_, key, instantiatedBase);
}

bool Checker::isUnknownLikeUnionType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    if (!core::hasFlag(typeObjectFlags(t), ObjectFlags::IsUnknownLikeUnionComputed)) {
      bool isUnknownLike =
          strictNullChecks_ && core::hasFlag(t->flags, TypeFlags::Union) &&
          std::ranges::any_of(t->types(),
                              [](const Type* m) { return core::hasFlag(m->flags, TypeFlags::Undefined); }) &&
          std::ranges::any_of(t->types(), [](const Type* m) { return core::hasFlag(m->flags, TypeFlags::Null); }) &&
          std::ranges::any_of(t->types(), [this](Type* m) { return isEmptyAnonymousObjectType(m); });
      addTypeObjectFlags(t, ObjectFlags::IsUnknownLikeUnionComputed |
                                (isUnknownLike ? ObjectFlags::IsUnknownLikeUnion : ObjectFlags::None));
    }
    return core::hasFlag(typeObjectFlags(t), ObjectFlags::IsUnknownLikeUnion);
  }
  return false;
}

bool Checker::isUniformUnionType(Type* t) {
  if (core::hasFlag(t->objectFlags, ObjectFlags::PrimitiveUnion)) {
    if (!core::hasFlag(typeObjectFlags(t), ObjectFlags::IsUniformEnumComputed)) {
      addTypeObjectFlags(t,
                         ObjectFlags::IsUniformEnumComputed |
                             (computeIsUniformUnionType(t->types()) ? ObjectFlags::IsUniformEnum : ObjectFlags::None));
    }
    return core::hasFlag(typeObjectFlags(t), ObjectFlags::IsUniformEnum);
  }
  return false;
}

bool Checker::computeIsUniformUnionType(std::span<Type* const> types) {
  ast::Symbol* enumSymbol = nullptr;
  bool hasStringOrNumberLiteral = false;
  for (Type* t : types) {
    if (core::hasFlag(t->flags, TypeFlags::EnumLike)) {
      if (hasStringOrNumberLiteral) {
        return false;
      }
      ast::Symbol* parent = getParentOfSymbol(t->symbol);
      if (enumSymbol == nullptr) {
        enumSymbol = parent;
      } else if (enumSymbol != parent) {
        return false;
      }
    } else if (core::hasFlag(t->flags, TypeFlags::StringOrNumberLiteral)) {
      if (enumSymbol != nullptr) {
        return false;
      }
      hasStringOrNumberLiteral = true;
    }
  }
  return true;
}

bool Checker::isEmptyAnonymousObjectType(Type* t) {
  return core::hasFlag(t->objectFlags, ObjectFlags::Anonymous) &&
         ((membersResolvedForReader(t) && isEmptyResolvedType(t->asStructuredType())) ||
          (t->symbol != nullptr && core::hasFlag(t->symbol->flags(), ast::SymbolFlags::TypeLiteral) &&
           (getMembersOfSymbol(t->symbol) == nullptr || getMembersOfSymbol(t->symbol)->size() == 0)));
}

bool Checker::isEmptyResolvedType(StructuredType* t) {
  const StructuredTypeExtra* extra = structuredExtra(t);
  return static_cast<Type*>(t) != anyFunctionType_ && !structuredHasProperties(t) &&
         (extra == nullptr || (extra->signatures.empty() && extra->indexInfos.empty()));
}

bool Checker::isEmptyObjectType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Object)) {
    return !isGenericMappedType(t) && isEmptyResolvedType(resolveStructuredTypeMembers(t));
  }
  if (core::hasFlag(t->flags, TypeFlags::NonPrimitive)) {
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    return std::ranges::any_of(t->types(), [this](Type* m) { return isEmptyObjectType(m); });
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    return std::ranges::all_of(t->types(), [this](Type* m) { return isEmptyObjectType(m); });
  }
  return false;
}

TypeFacts Checker::getTypeFacts(Type* t, TypeFacts mask) { return getTypeFactsWorker(t, mask) & mask; }

bool Checker::hasTypeFacts(Type* t, TypeFacts mask) { return getTypeFacts(t, mask) != TypeFacts::None; }

TypeFacts Checker::getTypeFactsWorker(Type* t, TypeFacts callerOnlyNeeds) {
  if (core::hasFlag(t->flags, TypeFlags::Intersection | TypeFlags::Instantiable)) {
    t = getBaseConstraintOfType(t);
    if (t == nullptr) {
      t = unknownType_;
    }
  }
  TypeFlags flags = t->flags;
  if (core::hasFlag(flags, TypeFlags::String | TypeFlags::StringMapping)) {
    return strictNullChecks_ ? TypeFacts::StringStrictFacts : TypeFacts::StringFacts;
  }
  if (core::hasFlag(flags, TypeFlags::StringLiteral | TypeFlags::TemplateLiteral)) {
    bool isEmpty = core::hasFlag(flags, TypeFlags::StringLiteral) && getStringLiteralValue(t).empty();
    if (strictNullChecks_) {
      return isEmpty ? TypeFacts::EmptyStringStrictFacts : TypeFacts::NonEmptyStringStrictFacts;
    }
    return isEmpty ? TypeFacts::EmptyStringFacts : TypeFacts::NonEmptyStringFacts;
  }
  if (core::hasFlag(flags, TypeFlags::Number | TypeFlags::Enum)) {
    return strictNullChecks_ ? TypeFacts::NumberStrictFacts : TypeFacts::NumberFacts;
  }
  if (core::hasFlag(flags, TypeFlags::NumberLiteral)) {
    bool isZero = getNumberLiteralValue(t).value == 0.0;
    if (strictNullChecks_) {
      return isZero ? TypeFacts::ZeroNumberStrictFacts : TypeFacts::NonZeroNumberStrictFacts;
    }
    return isZero ? TypeFacts::ZeroNumberFacts : TypeFacts::NonZeroNumberFacts;
  }
  if (core::hasFlag(flags, TypeFlags::BigInt)) {
    return strictNullChecks_ ? TypeFacts::BigIntStrictFacts : TypeFacts::BigIntFacts;
  }
  if (core::hasFlag(flags, TypeFlags::BigIntLiteral)) {
    bool isZero = isZeroBigInt(t);
    if (strictNullChecks_) {
      return isZero ? TypeFacts::ZeroBigIntStrictFacts : TypeFacts::NonZeroBigIntStrictFacts;
    }
    return isZero ? TypeFacts::ZeroBigIntFacts : TypeFacts::NonZeroBigIntFacts;
  }
  if (core::hasFlag(flags, TypeFlags::Boolean)) {
    return strictNullChecks_ ? TypeFacts::BooleanStrictFacts : TypeFacts::BooleanFacts;
  }
  if (core::hasFlag(flags, TypeFlags::BooleanLike)) {
    bool isFalse = t == falseType_ || t == regularFalseType_;
    if (strictNullChecks_) {
      return isFalse ? TypeFacts::FalseStrictFacts : TypeFacts::TrueStrictFacts;
    }
    return isFalse ? TypeFacts::FalseFacts : TypeFacts::TrueFacts;
  }
  if (core::hasFlag(flags, TypeFlags::Object)) {
    TypeFacts possibleFacts =
        strictNullChecks_
            ? (TypeFacts::EmptyObjectStrictFacts | TypeFacts::FunctionStrictFacts | TypeFacts::ObjectStrictFacts)
            : (TypeFacts::EmptyObjectFacts | TypeFacts::FunctionFacts | TypeFacts::ObjectFacts);
    if ((callerOnlyNeeds & possibleFacts) == TypeFacts::None) {
      return TypeFacts::None;
    }
    if (core::hasFlag(t->objectFlags, ObjectFlags::Anonymous) && isEmptyObjectType(t)) {
      return strictNullChecks_ ? TypeFacts::EmptyObjectStrictFacts : TypeFacts::EmptyObjectFacts;
    }
    if (!core::hasFlag(t->objectFlags, ObjectFlags::EvolvingArray)) {
      StructuredType* resolved = resolveStructuredTypeMembers(t);
      if (!structuredSignatures(resolved).empty() ||
          (structuredGetMember(resolved, "bind") != nullptr && isTypeSubtypeOf(t, globalFunctionType_))) {
        return strictNullChecks_ ? TypeFacts::FunctionStrictFacts : TypeFacts::FunctionFacts;
      }
    }
    return strictNullChecks_ ? TypeFacts::ObjectStrictFacts : TypeFacts::ObjectFacts;
  }
  if (core::hasFlag(flags, TypeFlags::Void)) {
    return TypeFacts::VoidFacts;
  }
  if (core::hasFlag(flags, TypeFlags::Undefined)) {
    return TypeFacts::UndefinedFacts;
  }
  if (core::hasFlag(flags, TypeFlags::Null)) {
    return TypeFacts::NullFacts;
  }
  if (core::hasFlag(flags, TypeFlags::ESSymbolLike)) {
    return strictNullChecks_ ? TypeFacts::SymbolStrictFacts : TypeFacts::SymbolFacts;
  }
  if (core::hasFlag(flags, TypeFlags::NonPrimitive)) {
    return strictNullChecks_ ? TypeFacts::ObjectStrictFacts : TypeFacts::ObjectFacts;
  }
  if (core::hasFlag(flags, TypeFlags::Never)) {
    return TypeFacts::None;
  }
  if (core::hasFlag(flags, TypeFlags::Union)) {
    TypeFacts facts = TypeFacts::None;
    for (Type* member : t->types()) {
      facts |= getTypeFactsWorker(member, callerOnlyNeeds);
    }
    return facts;
  }
  if (core::hasFlag(flags, TypeFlags::Intersection)) {
    return getIntersectionTypeFacts(t, callerOnlyNeeds);
  }
  return TypeFacts::UnknownFacts;
}

TypeFacts Checker::getIntersectionTypeFacts(Type* t, TypeFacts callerOnlyNeeds) {
  // When an intersection contains a primitive type we ignore object type constituents as they are
  // presumably type tags. For example, in string & { __kind__: "name" } we ignore the object type.
  bool ignoreObjects = maybeTypeOfKind(t, TypeFlags::Primitive);
  // When computing the type facts of an intersection type, certain type facts are computed as `and`
  // and others are computed as `or`.
  TypeFacts oredFacts = TypeFacts::None;
  TypeFacts andedFacts = TypeFacts::All;
  for (Type* member : t->types()) {
    if (!(ignoreObjects && core::hasFlag(member->flags, TypeFlags::Object))) {
      TypeFacts f = getTypeFactsWorker(member, callerOnlyNeeds);
      oredFacts = oredFacts | f;
      andedFacts = andedFacts & f;
    }
  }
  return (oredFacts & TypeFacts::OrFactsMask) | (andedFacts & TypeFacts::AndFactsMask);
}

bool Checker::isFunctionObjectType(Type* t) {
  if (core::hasFlag(t->objectFlags, ObjectFlags::EvolvingArray)) {
    return false;
  }
  // We do a quick check for a "bind" property before performing the more expensive subtype
  // check. This gives us a quicker out in the common case where an object type is not a function.
  StructuredType* resolved = resolveStructuredTypeMembers(t);
  return !structuredSignatures(resolved).empty() ||
         (structuredGetMember(resolved, "bind") != nullptr && isTypeSubtypeOf(t, globalFunctionType_));
}

Type* Checker::getTypeWithFacts(Type* t, TypeFacts include) {
  return filterType(t, [&](Type* m) { return hasTypeFacts(m, include); });
}

// This function is similar to getTypeWithFacts, except that in strictNullChecks mode it replaces type
// unknown with the union {} | null | undefined (and reduces that accordingly), and it intersects remaining
// instantiable types with {}, {} | null, or {} | undefined in order to remove null and/or undefined.
Type* Checker::getAdjustedTypeWithFacts(Type* t, TypeFacts facts) {
  Type* reduced = recombineUnknownType(getTypeWithFacts(
      strictNullChecks_ && core::hasFlag(t->flags, TypeFlags::Unknown) ? unknownUnionType_ : t, facts));
  if (strictNullChecks_) {
    switch (facts) {
      case TypeFacts::NEUndefined:
        return removeNullableByIntersection(reduced, TypeFacts::EQUndefined, TypeFacts::EQNull, TypeFacts::IsNull,
                                            nullType_);
      case TypeFacts::NENull:
        return removeNullableByIntersection(reduced, TypeFacts::EQNull, TypeFacts::EQUndefined, TypeFacts::IsUndefined,
                                            undefinedType_);
      case TypeFacts::NEUndefinedOrNull:
      case TypeFacts::Truthy:
        return mapType(reduced, [this](Type* m) -> Type* {
          if (hasTypeFacts(m, TypeFacts::EQUndefinedOrNull)) {
            return getGlobalNonNullableTypeInstantiation(m);
          }
          return m;
        });
      default:
        break;
    }
  }
  return reduced;
}

Type* Checker::removeNullableByIntersection(Type* t, TypeFacts targetFacts, TypeFacts otherFacts,
                                            TypeFacts otherIncludesFacts, Type* otherType) {
  TypeFacts facts =
      getTypeFacts(t, TypeFacts::EQUndefined | TypeFacts::EQNull | TypeFacts::IsUndefined | TypeFacts::IsNull);
  // Simply return the type if it never compares equal to the target nullable.
  if ((facts & targetFacts) == TypeFacts::None) {
    return t;
  }
  // By default we intersect with a union of {} and the opposite nullable.
  std::array<Type*, 2> unionParts = {emptyObjectType_, otherType};
  Type* emptyAndOtherUnion = getUnionType(unionParts);
  // For each constituent type that can compare equal to the target nullable, intersect with the above union
  // if the type doesn't already include the opposite nullable and the constituent can compare equal to the
  // opposite nullable; otherwise, just intersect with {}.
  return mapType(t, [&](Type* m) -> Type* {
    if (hasTypeFacts(m, targetFacts)) {
      if ((facts & otherIncludesFacts) == TypeFacts::None && hasTypeFacts(m, otherFacts)) {
        std::array<Type*, 2> parts = {m, emptyAndOtherUnion};
        return getIntersectionType(parts);
      }
      std::array<Type*, 2> parts = {m, emptyObjectType_};
      return getIntersectionType(parts);
    }
    return m;
  });
}

Type* Checker::recombineUnknownType(Type* t) {
  if (t == unknownUnionType_) {
    return unknownType_;
  }
  return t;
}

Type* Checker::getGlobalNonNullableTypeInstantiation(Type* t) {
  if (ast::Symbol* alias = getGlobalNonNullableTypeAliasOrNil(); alias != nullptr) {
    std::array<Type*, 1> typeArguments = {t};
    return getTypeAliasInstantiation(alias, typeArguments, nullptr);
  }
  std::array<Type*, 2> parts = {t, emptyObjectType_};
  return getIntersectionType(parts);
}

bool Checker::isSomeSymbolAssigned(ast::Node* rootDeclaration) {
  return isSomeSymbolAssignedWorker(rootDeclaration->name());
}

bool Checker::isSomeSymbolAssignedWorker(ast::Node* node) {
  if (node->kind == ast::Kind::Identifier) {
    return isSymbolAssigned(getSymbolOfDeclaration(node->parent));
  }
  return std::ranges::any_of(
      node->elements(), [this](ast::Node* e) { return e->name() != nullptr && isSomeSymbolAssignedWorker(e->name()); });
}

Type* Checker::getNonUndefinedType(Type* t) {
  Type* typeOrConstraint = t;
  if (someType(t, [this](Type* m) { return isGenericTypeWithUndefinedConstraint(m); })) {
    typeOrConstraint = mapType(t, [this](Type* m) -> Type* {
      if (core::hasFlag(m->flags, TypeFlags::Instantiable)) {
        return getBaseConstraintOrType(m);
      }
      return m;
    });
  }
  return getTypeWithFacts(typeOrConstraint, TypeFacts::NEUndefined);
}

Type* Checker::getActualTypeVariable(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Substitution)) {
    return getActualTypeVariable(t->asSubstitutionType()->baseType);
  }
  if (core::hasFlag(t->flags, TypeFlags::IndexedAccess)) {
    Type* objectType = getActualTypeVariable(t->asIndexedAccessType()->objectType);
    Type* indexType = getActualTypeVariable(t->asIndexedAccessType()->indexType);
    if (objectType != t->asIndexedAccessType()->objectType || indexType != t->asIndexedAccessType()->indexType) {
      return getIndexedAccessType(objectType, indexType);
    }
  }
  return getNonDistributedTypeParameter(t);
}

bool Checker::isGenericTypeWithUndefinedConstraint(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Instantiable)) {
    if (Type* constraint = getBaseConstraintOfType(t); constraint != nullptr) {
      return maybeTypeOfKind(constraint, TypeFlags::Undefined);
    }
  }
  return false;
}

bool Checker::containsType(std::span<Type* const> types, Type* t) {
  return std::binary_search(types.begin(), types.end(), t, [this](Type* a, Type* b) { return compareTypes(a, b) < 0; });
}

void Checker::insertType(std::vector<Type*>& types, Type* t) {
  auto it =
      std::lower_bound(types.begin(), types.end(), t, [this](Type* a, Type* b) { return compareTypes(a, b) < 0; });
  if (it == types.end() || *it != t) {
    types.insert(it, t);
  }
}

int32_t countTypes(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    return static_cast<int32_t>(t->types().size());
  }
  if (core::hasFlag(t->flags, TypeFlags::Never)) {
    return 0;
  }
  return 1;
}

bool Checker::isStringIndexSignatureOnlyTypeWorker(Type* t) {
  return (core::hasFlag(t->flags, TypeFlags::Object) &&
          !core::hasFlag(t->objectFlags, ObjectFlags::ClassOrInterface | ObjectFlags::Reference) &&
          !isGenericMappedType(t) && getPropertyCountOfType(t) == 0 && getIndexInfosOfType(t).size() == 1 &&
          getIndexInfoOfType(t, stringType_) != nullptr) ||
         (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection) &&
          std::ranges::all_of(t->types(), [this](Type* m) { return isStringIndexSignatureOnlyTypeWorker(m); }));
}

bool Checker::shouldDeferIndexedAccessType(Type* objectType, Type* indexType, ast::Node* accessNode) {
  if (isGenericIndexType(indexType)) {
    return true;
  }
  if (accessNode != nullptr && !ast::isIndexedAccessTypeNode(accessNode)) {
    return isGenericTupleType(objectType) &&
           !indexTypeLessThan(indexType, getTotalFixedElementCount(objectType->targetTupleType()));
  }
  return (isGenericObjectType(objectType) &&
          !(isTupleType(objectType) &&
            indexTypeLessThan(indexType, getTotalFixedElementCount(objectType->targetTupleType())))) ||
         isGenericReducibleType(objectType);
}

bool indexTypeLessThan(Type* indexType, int32_t limit) {
  return everyType(indexType, [&](Type* t) {
    if (core::hasFlag(t->flags, TypeFlags::StringOrNumberLiteral)) {
      std::string propName = getPropertyNameFromType(t);
      if (jsnum::isNumericLiteralName(propName)) {
        jsnum::Number index = jsnum::fromString(propName);
        return index.value >= 0 && index.value < static_cast<double>(limit);
      }
    }
    return false;
  });
}

ast::Node* getIndexNodeForAccessExpression(ast::Node* accessNode) {
  switch (accessNode->kind) {
    case ast::Kind::ElementAccessExpression:
      return accessNode->asElementAccessExpression()->argumentExpression;
    case ast::Kind::IndexedAccessType:
      return accessNode->asIndexedAccessTypeNode()->indexType;
    case ast::Kind::ComputedPropertyName:
      return accessNode->expression();
    default:
      return accessNode;
  }
}

void Checker::errorIfWritingToReadonlyIndex(IndexInfo* indexInfo, Type* objectType, ast::Node* accessExpression) {
  if (indexInfo != nullptr && indexInfo->isReadonly && accessExpression != nullptr &&
      (ast::isAssignmentTarget(accessExpression) || isDeleteTarget(accessExpression))) {
    error(accessExpression, diagnostics::Index_signature_in_type_0_only_permits_reading, {typeToString(objectType)});
  }
}

Type* Checker::getIndexedAccessType(Type* objectType, Type* indexType) {
  return getIndexedAccessTypeEx(objectType, indexType, AccessFlags::None, nullptr, nullptr);
}

Type* Checker::getIndexedAccessTypeEx(Type* objectType, Type* indexType, AccessFlags accessFlags, ast::Node* accessNode,
                                      TypeAlias* alias) {
  Type* result = getIndexedAccessTypeOrUndefined(objectType, indexType, accessFlags, accessNode, alias);
  if (result == nullptr) {
    result = accessNode != nullptr ? errorType_ : unknownType_;
  }
  return result;
}

Type* Checker::getIndexedAccessTypeOrUndefined(Type* objectType, Type* indexType, AccessFlags accessFlags,
                                               ast::Node* accessNode, TypeAlias* alias) {
  if (objectType == wildcardType_ || indexType == wildcardType_) {
    return wildcardType_;
  }
  objectType = getReducedType(objectType);
  // If the object type has a string index signature and no other members we know that the result will
  // always be the type of that index signature and we can simplify accordingly.
  if (isStringIndexSignatureOnlyTypeWorker(objectType) && !core::hasFlag(indexType->flags, TypeFlags::Nullable) &&
      isTypeAssignableToKind(indexType, TypeFlags::String | TypeFlags::Number)) {
    indexType = stringType_;
  }
  // In noUncheckedIndexedAccess mode, indexed access operations that occur in an expression in a read position and
  // resolve to an index signature have 'undefined' included in their type.
  if (core::isTrue(compilerOptions_.noUncheckedIndexedAccess) &&
      core::hasFlag(accessFlags, AccessFlags::ExpressionPosition)) {
    accessFlags |= AccessFlags::IncludeUndefined;
  }
  // If the index type is generic, or if the object type is generic and doesn't originate in an expression and
  // the operation isn't exclusively indexing the fixed (non-variadic) portion of a tuple type, we are performing
  // a higher-order index access where we cannot meaningfully access the properties of the object type. Note that
  // for a generic T and a non-generic K, we eagerly resolve T[K] if it originates in an expression. This is to
  // preserve backwards compatibility. For example, an element access 'this["foo"]' has always been resolved
  // eagerly using the constraint type of 'this' at the given location.
  if (shouldDeferIndexedAccessType(objectType, indexType, accessNode)) {
    if (core::hasFlag(objectType->flags, TypeFlags::AnyOrUnknown)) {
      return objectType;
    }
    // Defer the operation by creating an indexed access type.
    AccessFlags persistentAccessFlags = accessFlags & AccessFlags::Persistent;
    CacheHashKey key = getIndexedAccessKey(objectType, indexType, persistentAccessFlags, alias);
    if (Type* found = interns_->indexedAccessTypes_.find(key); found != nullptr) {
      return found;
    }
    Type* created = newIndexedAccessType(objectType, indexType, persistentAccessFlags);
    created->alias = alias;
    return interns_->indexedAccessTypes_.insert(key, created);
  }

  auto getPropTypeForIndex = [&](Type* apparentObjectType, Type* singleIndexType, Type* fullIndexType,
                                 AccessFlags flags) -> Type* {
    ast::Node* accessExpression =
        (accessNode != nullptr && ast::isElementAccessExpression(accessNode)) ? accessNode : nullptr;
    std::string propName;
    bool hasPropName = false;
    if (!(accessNode != nullptr && ast::isPrivateIdentifier(accessNode)) &&
        isTypeUsableAsPropertyName(singleIndexType)) {
      propName = getPropertyNameFromType(singleIndexType);
      hasPropName = propName != ast::internalSymbolNameMissing;
    }
    if (hasPropName) {
      if (core::hasFlag(flags, AccessFlags::Contextual)) {
        Type* t = getTypeOfPropertyOfContextualType(apparentObjectType, propName);
        return t != nullptr ? t : anyType_;
      }
      ast::Symbol* prop = getPropertyOfType(apparentObjectType, propName);
      if (prop != nullptr) {
        if (core::hasFlag(flags, AccessFlags::ReportDeprecated) && accessNode != nullptr &&
            !prop->declarations().empty() && isDeprecatedSymbol(prop) &&
            isUncalledFunctionReference(accessNode, prop)) {
          ast::Node* deprecatedNode =
              accessExpression != nullptr ? accessExpression->asElementAccessExpression()->argumentExpression
              : ast::isIndexedAccessTypeNode(accessNode) ? accessNode->asIndexedAccessTypeNode()->indexType
                                                         : accessNode;
          addDeprecatedSuggestion(deprecatedNode, prop->declarations(), propName);
        }
        if (accessExpression != nullptr) {
          markPropertyAsReferenced(prop, accessExpression,
                                   isSelfTypeAccess(accessExpression->expression(), objectType->symbol));
          if (isAssignmentToReadonlyEntity(accessExpression, prop, getAssignmentTargetKind(accessExpression))) {
            error(accessExpression->asElementAccessExpression()->argumentExpression,
                  diagnostics::Cannot_assign_to_0_because_it_is_a_read_only_property, {symbolToString(prop)});
            return nullptr;
          }
          if (core::hasFlag(flags, AccessFlags::CacheSymbol)) {
            SymbolNodeLinks* symLinks = symbolNodeLinks_.get(accessNode);
            if (loadField(symLinks->resolvedSymbol) == nullptr) {
              TSPP_CENSUS_NODE_MISS(ResolvedSymbol, accessNode);
            }
            storeField(symLinks->resolvedSymbol, prop);
          }
        }
        Type* propType =
            core::hasFlag(flags, AccessFlags::Writing) ? getWriteTypeOfSymbol(prop) : getTypeOfSymbol(prop);
        if (accessExpression != nullptr && getAssignmentTargetKind(accessExpression) != AssignmentKind::Definite) {
          return getFlowTypeOfReference(accessExpression, propType);
        }
        if (accessNode != nullptr && ast::isIndexedAccessTypeNode(accessNode) &&
            maybeTypeOfKind(propType, TypeFlags::Undefined)) {
          std::array<Type*, 2> parts = {propType, undefinedType_};
          return getUnionType(parts);
        }
        return propType;
      }
      if (everyType(apparentObjectType, [](Type* t) { return isTupleType(t); }) &&
          jsnum::isNumericLiteralName(propName)) {
        jsnum::Number index = jsnum::fromString(propName);
        if (accessNode != nullptr &&
            everyType(apparentObjectType,
                      [](Type* t) {
                        return !core::hasFlag(t->target()->asTupleType()->combinedFlags, ElementFlags::Variable);
                      }) &&
            !core::hasFlag(flags, AccessFlags::AllowMissing)) {
          ast::Node* indexNode = getIndexNodeForAccessExpression(accessNode);
          if (isTupleType(apparentObjectType)) {
            if (index.value < 0) {
              error(indexNode, diagnostics::A_tuple_type_cannot_be_indexed_with_a_negative_value);
              return undefinedType_;
            }
            error(indexNode, diagnostics::Tuple_type_0_of_length_1_has_no_element_at_index_2,
                  {typeToString(apparentObjectType), std::to_string(getTypeReferenceArity(apparentObjectType)),
                   propName});
          } else {
            error(indexNode, diagnostics::Property_0_does_not_exist_on_type_1,
                  {propName, typeToString(apparentObjectType)});
          }
        }
        if (index.value >= 0) {
          errorIfWritingToReadonlyIndex(getIndexInfoOfType(apparentObjectType, numberType_), apparentObjectType,
                                        accessExpression);
          return getTupleElementTypeOutOfStartCount(
              apparentObjectType, index, core::hasFlag(flags, AccessFlags::IncludeUndefined) ? missingType_ : nullptr);
        }
      }
    }
    if (!core::hasFlag(singleIndexType->flags, TypeFlags::Nullable) &&
        isTypeAssignableToKind(singleIndexType,
                               TypeFlags::StringLike | TypeFlags::NumberLike | TypeFlags::ESSymbolLike)) {
      if (core::hasFlag(apparentObjectType->flags, TypeFlags::Any | TypeFlags::Never)) {
        return apparentObjectType;
      }
      IndexInfo* indexInfo = getApplicableIndexInfo(apparentObjectType, singleIndexType);
      if (indexInfo == nullptr) {
        indexInfo = getIndexInfoOfType(apparentObjectType, stringType_);
      }
      if (indexInfo != nullptr) {
        if (core::hasFlag(flags, AccessFlags::NoIndexSignatures) && indexInfo->keyType != numberType_) {
          if (accessExpression != nullptr) {
            if (core::hasFlag(flags, AccessFlags::Writing)) {
              error(accessExpression, diagnostics::Type_0_is_generic_and_can_only_be_indexed_for_reading,
                    {typeToString(objectType)});
            } else {
              error(accessExpression, diagnostics::Type_0_cannot_be_used_to_index_type_1,
                    {typeToString(singleIndexType), typeToString(objectType)});
            }
          }
          return nullptr;
        }
        if (accessNode != nullptr && indexInfo->keyType == stringType_ &&
            !isTypeAssignableToKind(singleIndexType, TypeFlags::String | TypeFlags::Number)) {
          error(getIndexNodeForAccessExpression(accessNode), diagnostics::Type_0_cannot_be_used_as_an_index_type,
                {typeToString(singleIndexType)});
          if (core::hasFlag(flags, AccessFlags::IncludeUndefined)) {
            std::array<Type*, 2> parts = {indexInfo->valueType, missingType_};
            return getUnionType(parts);
          }
          return indexInfo->valueType;
        }
        errorIfWritingToReadonlyIndex(indexInfo, apparentObjectType, accessExpression);
        if (core::hasFlag(flags, AccessFlags::IncludeUndefined) &&
            !(apparentObjectType->symbol != nullptr &&
              core::hasFlag(apparentObjectType->symbol->flags(),
                            ast::SymbolFlags::RegularEnum | ast::SymbolFlags::ConstEnum) &&
              singleIndexType->symbol != nullptr && core::hasFlag(singleIndexType->flags, TypeFlags::EnumLiteral) &&
              getParentOfSymbol(singleIndexType->symbol) == apparentObjectType->symbol)) {
          std::array<Type*, 2> parts = {indexInfo->valueType, missingType_};
          return getUnionType(parts);
        }
        return indexInfo->valueType;
      }
      if (core::hasFlag(singleIndexType->flags, TypeFlags::Never)) {
        return neverType_;
      }
      if (isJSLiteralType(objectType)) {
        return anyType_;
      }
      if (accessExpression != nullptr && !isConstEnumObjectType(apparentObjectType)) {
        if (isObjectLiteralType(apparentObjectType)) {
          if (noImplicitAny_ &&
              core::hasFlag(singleIndexType->flags, TypeFlags::StringLiteral | TypeFlags::NumberLiteral)) {
            std::string litStr = core::hasFlag(singleIndexType->flags, TypeFlags::StringLiteral)
                                     ? std::string(getStringLiteralValue(singleIndexType))
                                     : getNumberLiteralValue(singleIndexType).toString();
            error(accessExpression, diagnostics::Property_0_does_not_exist_on_type_1,
                  {std::move(litStr), typeToString(apparentObjectType)});
            return undefinedType_;
          }
          if (core::hasFlag(singleIndexType->flags, TypeFlags::Number | TypeFlags::String)) {
            std::vector<Type*> propTypes;
            for (ast::Symbol* prop : structuredGetProperties(apparentObjectType->asStructuredType())) {
              propTypes.push_back(getTypeOfSymbol(prop));
            }
            propTypes.push_back(undefinedType_);
            return getUnionType(propTypes);
          }
        }
        if (apparentObjectType->symbol == globalThisSymbol_ && hasPropName && globalThisSymbol_->exports() != nullptr) {
          ast::Symbol* globalSym = globalThisSymbol_->exports()->get(propName);
          if (globalSym != nullptr && core::hasFlag(globalSym->flags(), ast::SymbolFlags::BlockScoped)) {
            error(accessExpression, diagnostics::Property_0_does_not_exist_on_type_1,
                  {propName, typeToString(apparentObjectType)});
            return nullptr;
          }
        }
        if (noImplicitAny_ && !core::hasFlag(flags, AccessFlags::SuppressNoImplicitAnyError)) {
          if (hasPropName && typeHasStaticProperty(propName, apparentObjectType)) {
            std::string typeName = typeToString(apparentObjectType);
            error(
                accessExpression,
                diagnostics::Property_0_does_not_exist_on_type_1_Did_you_mean_to_access_the_static_member_2_instead,
                {propName, typeName,
                 typeName + "[" +
                     scanner::getTextOfNode(accessExpression->asElementAccessExpression()->argumentExpression) + "]"});
          } else if (getIndexTypeOfType(apparentObjectType, numberType_) != nullptr) {
            error(accessExpression->asElementAccessExpression()->argumentExpression,
                  diagnostics::Element_implicitly_has_an_any_type_because_index_expression_is_not_of_type_number);
          } else {
            std::string suggestion =
                hasPropName ? getSuggestionForNonexistentProperty(propName, apparentObjectType) : "";
            if (!suggestion.empty()) {
              error(accessExpression->asElementAccessExpression()->argumentExpression,
                    diagnostics::Property_0_does_not_exist_on_type_1_Did_you_mean_2,
                    {propName, typeToString(apparentObjectType), std::move(suggestion)});
            } else if (suggestion = getSuggestionForNonexistentIndexSignature(apparentObjectType, accessExpression,
                                                                              singleIndexType);
                       !suggestion.empty()) {
              error(accessExpression,
                    diagnostics::
                        Element_implicitly_has_an_any_type_because_type_0_has_no_index_signature_Did_you_mean_to_call_1,
                    {typeToString(apparentObjectType), std::move(suggestion)});
            } else {
              ast::DiagnosticPtr child;
              if (core::hasFlag(singleIndexType->flags, TypeFlags::EnumLiteral)) {
                child =
                    newDiagnosticForNode(accessExpression, diagnostics::Property_0_does_not_exist_on_type_1,
                                         {"[" + typeToString(singleIndexType) + "]", typeToString(apparentObjectType)});
              } else if (core::hasFlag(singleIndexType->flags, TypeFlags::UniqueESSymbol)) {
                std::string symbolName = getFullyQualifiedName(singleIndexType->symbol, accessExpression);
                child = newDiagnosticForNode(accessExpression, diagnostics::Property_0_does_not_exist_on_type_1,
                                             {"[" + symbolName + "]", typeToString(apparentObjectType)});
              } else if (core::hasFlag(singleIndexType->flags, TypeFlags::StringLiteral)) {
                child = newDiagnosticForNode(
                    accessExpression, diagnostics::Property_0_does_not_exist_on_type_1,
                    {std::string(getStringLiteralValue(singleIndexType)), typeToString(apparentObjectType)});
              } else if (core::hasFlag(singleIndexType->flags, TypeFlags::NumberLiteral)) {
                child = newDiagnosticForNode(
                    accessExpression, diagnostics::Property_0_does_not_exist_on_type_1,
                    {getNumberLiteralValue(singleIndexType).toString(), typeToString(apparentObjectType)});
              } else if (core::hasFlag(singleIndexType->flags, TypeFlags::Number | TypeFlags::String)) {
                child = newDiagnosticForNode(
                    accessExpression, diagnostics::No_index_signature_with_a_parameter_of_type_0_was_found_on_type_1,
                    {typeToString(singleIndexType), typeToString(apparentObjectType)});
              }
              ast::DiagnosticPtr diag = newDiagnosticForNode(
                  accessExpression,
                  diagnostics::
                      Element_implicitly_has_an_any_type_because_expression_of_type_0_can_t_be_used_to_index_type_1,
                  {typeToString(fullIndexType), typeToString(apparentObjectType)});
              if (child != nullptr) {
                diag->addMessageChain(std::move(child));
              }
              addDiagnostic(std::move(diag));
            }
          }
        }
        return nullptr;
      }
    }
    if (core::hasFlag(flags, AccessFlags::AllowMissing) && isObjectLiteralType(apparentObjectType)) {
      return undefinedType_;
    }
    if (isJSLiteralType(objectType)) {
      return anyType_;
    }
    if (accessNode != nullptr) {
      ast::Node* indexNode = getIndexNodeForAccessExpression(accessNode);
      if (indexNode->kind != ast::Kind::BigIntLiteral &&
          core::hasFlag(singleIndexType->flags, TypeFlags::StringLiteral | TypeFlags::NumberLiteral)) {
        std::string litStr = core::hasFlag(singleIndexType->flags, TypeFlags::StringLiteral)
                                 ? std::string(getStringLiteralValue(singleIndexType))
                                 : getNumberLiteralValue(singleIndexType).toString();
        error(indexNode, diagnostics::Property_0_does_not_exist_on_type_1,
              {std::move(litStr), typeToString(apparentObjectType)});
      } else if (core::hasFlag(singleIndexType->flags, TypeFlags::String | TypeFlags::Number)) {
        error(indexNode, diagnostics::Type_0_has_no_matching_index_signature_for_type_1,
              {typeToString(apparentObjectType), typeToString(singleIndexType)});
      } else {
        std::string typeStr =
            indexNode->kind == ast::Kind::BigIntLiteral ? std::string("bigint") : typeToString(singleIndexType);
        error(indexNode, diagnostics::Type_0_cannot_be_used_as_an_index_type, {std::move(typeStr)});
      }
    }
    if (isTypeAny(singleIndexType)) {
      return singleIndexType;
    }
    return nullptr;
  };

  Type* apparentObjectType = getReducedApparentType(objectType);
  if (core::hasFlag(indexType->flags, TypeFlags::Union) && !core::hasFlag(indexType->flags, TypeFlags::Boolean)) {
    std::vector<Type*> propTypes;
    bool wasMissingProp = false;
    for (Type* t : indexType->types()) {
      AccessFlags itemFlags =
          accessFlags | (wasMissingProp ? AccessFlags::SuppressNoImplicitAnyError : AccessFlags::None);
      Type* propType = getPropTypeForIndex(apparentObjectType, t, indexType, itemFlags);
      if (propType != nullptr) {
        propTypes.push_back(propType);
      } else if (accessNode == nullptr) {
        return nullptr;
      } else {
        wasMissingProp = true;
      }
    }
    if (wasMissingProp) {
      return nullptr;
    }
    if (core::hasFlag(accessFlags, AccessFlags::Writing)) {
      return getIntersectionTypeEx(propTypes, IntersectionFlags::None, alias);
    }
    return getUnionTypeEx(propTypes, UnionReduction::Literal, alias, nullptr);
  }
  return getPropTypeForIndex(apparentObjectType, indexType, indexType,
                             accessFlags | AccessFlags::CacheSymbol | AccessFlags::ReportDeprecated);
}

std::string Checker::getSuggestionForNonexistentProperty(std::string_view name, Type* containingType) {
  auto props = getPropertiesOfType(containingType);
  ast::Symbol* symbol = getSpellingSuggestionForName(name, props, ast::SymbolFlags::Value);
  return symbol != nullptr ? std::string(symbol->name()) : std::string{};
}

std::string Checker::getSuggestionForNonexistentIndexSignature(Type* objectType, ast::Node* expr, Type* keyedType) {
  // check if object type has setter or getter
  auto hasProp = [&](std::string_view name) {
    ast::Symbol* prop = getPropertyOfObjectType(objectType, name);
    if (prop != nullptr) {
      Signature* s = getSingleCallSignature(getTypeOfSymbol(prop));
      return s != nullptr && getMinArgumentCount(s) >= 1 && isTypeAssignableTo(keyedType, getTypeAtPosition(s, 0));
    }
    return false;
  };
  std::string_view suggestedMethod = ast::isAssignmentTarget(expr) ? "set" : "get";
  if (!hasProp(suggestedMethod)) {
    return "";
  }
  std::string suggestion = tryGetPropertyAccessOrIdentifierToString(expr->expression());
  if (suggestion.empty()) {
    return std::string(suggestedMethod);
  }
  return suggestion + "." + std::string(suggestedMethod);
}

Ternary Checker::compareProperties(ast::Symbol* sourceProp, ast::Symbol* targetProp,
                                   const SimpleTypeComparer& compareTypes) {
  if (sourceProp == targetProp) {
    return Ternary::True;
  }
  ast::ModifierFlags sourceAcc =
      getDeclarationModifierFlagsFromSymbol(sourceProp) & ast::ModifierFlags::NonPublicAccessibilityModifier;
  ast::ModifierFlags targetAcc =
      getDeclarationModifierFlagsFromSymbol(targetProp) & ast::ModifierFlags::NonPublicAccessibilityModifier;
  if (sourceAcc != targetAcc) {
    return Ternary::False;
  }
  if (sourceAcc != ast::ModifierFlags::None) {
    ast::Symbol* sTarget = sourceProp;
    if (core::hasFlag(sourceProp->checkFlags(), ast::CheckFlags::Instantiated)) {
      const ValueSymbolLinks* links = valueSymbolLinks_.tryGet(sourceProp);
      sTarget = links != nullptr ? links->target : nullptr;
    }
    ast::Symbol* tTarget = targetProp;
    if (core::hasFlag(targetProp->checkFlags(), ast::CheckFlags::Instantiated)) {
      const ValueSymbolLinks* links = valueSymbolLinks_.tryGet(targetProp);
      tTarget = links != nullptr ? links->target : nullptr;
    }
    if (sTarget != tTarget) {
      return Ternary::False;
    }
  } else {
    if ((sourceProp->flags() & ast::SymbolFlags::Optional) != (targetProp->flags() & ast::SymbolFlags::Optional)) {
      return Ternary::False;
    }
  }
  if (isReadonlySymbol(sourceProp) != isReadonlySymbol(targetProp)) {
    return Ternary::False;
  }
  return compareTypes(getNonMissingTypeOfSymbol(sourceProp), getNonMissingTypeOfSymbol(targetProp));
}

Type* Checker::getRegularTypeOfObjectLiteral(Type* t) {
  if (!(isObjectLiteralType(t) && core::hasFlag(t->objectFlags, ObjectFlags::FreshLiteral))) {
    return t;
  }
  CachedTypeKey key{CachedTypeKind::RegularObjectLiteral, t->id};
  if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found;
  }
  StructuredType* resolved = resolveStructuredTypeMembers(t);
  ast::SymbolTable* members =
      transformTypeOfMembers(t, [this](Type* propType) { return getRegularTypeOfObjectLiteral(propType); });
  Type* regular = newAnonymousType(t->symbol, members, structuredCallSignatures(resolved),
                                   structuredConstructSignatures(resolved), structuredIndexInfos(resolved));
  regular->flags = resolved->flags;
  regular->objectFlags |= typeObjectFlags(resolved) & ~ObjectFlags::FreshLiteral;
  copySpreadOrder(t, regular);
  return cacheResult(interns_->cachedTypes_, key, regular);
}

ast::SymbolTable* Checker::transformTypeOfMembers(Type* t, core::FunctionRef<Type*(Type*)> f) {
  ast::SymbolTable* members = ast::newSymbolTable(arena_);
  for (ast::Symbol* property : getPropertiesOfObjectType(t)) {
    Type* original = getTypeOfSymbol(property);
    Type* updated = f(original);
    if (updated != original) {
      property = createSymbolWithType(property, updated);
    }
    members->set(arena_, property->name(), property);
  }
  return members;
}

int32_t Checker::findContextualNode(ast::Node* node, bool includeCaches) const {
  for (size_t i = 0; i < contextualInfos_.size(); ++i) {
    if (node == contextualInfos_[i].node && (includeCaches || !contextualInfos_[i].isCache)) {
      return static_cast<int32_t>(i);
    }
  }
  return -1;
}

void Checker::pushCachedContextualType(ast::Node* node) {
  pushContextualType(node, getContextualType(node, ContextFlags::None), true /*isCache*/);
}

void Checker::pushContextualType(ast::Node* node, Type* t, bool isCache) {
  contextualInfos_.push_back(ContextualInfo{node, t, isCache});
}

void Checker::popContextualType() { contextualInfos_.pop_back(); }

void Checker::pushInferenceContext(ast::Node* node, InferenceContext* context) {
  inferenceContextInfos_.push_back(InferenceContextInfo{node, context});
}

void Checker::popInferenceContext() { inferenceContextInfos_.pop_back(); }

InferenceContext* Checker::getInferenceContext(ast::Node* node) {
  for (auto it = inferenceContextInfos_.rbegin(); it != inferenceContextInfos_.rend(); ++it) {
    if (ast::isNodeDescendantOf(node, it->node)) {
      return it->context;
    }
  }
  return nullptr;
}

Type* Checker::getApparentTypeOfContextualType(ast::Node* node, ContextFlags contextFlags) {
  Type* contextualType = nullptr;
  if (ast::isObjectLiteralMethod(node)) {
    if (!core::hasFlag(node->flags, ast::NodeFlags::InWithStatement)) {
      contextualType = getContextualTypeForObjectLiteralElement(node, contextFlags);
    }
  } else {
    contextualType = getContextualType(node, contextFlags);
  }
  Type* instantiatedType = instantiateContextualType(contextualType, node, contextFlags);
  if (instantiatedType != nullptr && !(core::hasFlag(contextFlags, ContextFlags::NoConstraints) &&
                                       core::hasFlag(instantiatedType->flags, TypeFlags::TypeVariable))) {
    Type* apparentType = mapTypeEx(
        instantiatedType,
        [this](Type* t) -> Type* {
          if (core::hasFlag(t->objectFlags, ObjectFlags::Mapped)) {
            return t;
          }
          return getApparentType(t);
        },
        true);
    if (core::hasFlag(apparentType->flags, TypeFlags::Union) && ast::isObjectLiteralExpression(node)) {
      return discriminateContextualTypeByObjectMembers(node, apparentType);
    }
    if (core::hasFlag(apparentType->flags, TypeFlags::Union) && ast::isJsxAttributes(node)) {
      return discriminateContextualTypeByJSXAttributes(node, apparentType);
    }
    return apparentType;
  }
  return nullptr;
}

Type* Checker::discriminateContextualTypeByObjectMembers(ast::Node* node, Type* contextualType) {
  DiscriminatedContextualTypeKey key{node, contextualType->id};
  if (auto it = discriminatedContextualTypes_.find(key);
      it != discriminatedContextualTypes_.end() && it->second != nullptr) {
    return it->second;
  }
  Type* discriminated = getMatchingUnionConstituentForObjectLiteral(contextualType, node);
  if (discriminated == nullptr) {
    std::vector<ast::Node*> discriminantProperties;
    for (ast::Node* p : node->properties()) {
      ast::Symbol* symbol = ast::nodeSymbol(p);
      if (symbol == nullptr) {
        continue;
      }
      if (ast::isPropertyAssignment(p)) {
        if (isPossiblyDiscriminantValue(p->initializer()) && isDiscriminantProperty(contextualType, symbol->name())) {
          discriminantProperties.push_back(p);
        }
      } else if (ast::isShorthandPropertyAssignment(p)) {
        if (isDiscriminantProperty(contextualType, symbol->name())) {
          discriminantProperties.push_back(p);
        }
      }
    }
    ast::SymbolTable* literalMembers = ast::nodeSymbol(node)->members();
    std::vector<ast::Symbol*> discriminantMembers;
    for (ast::Symbol* s : getLayoutPropertiesOfType(contextualType)) {
      if (core::hasFlag(s->flags(), ast::SymbolFlags::Optional) &&
          (literalMembers == nullptr || literalMembers->get(s->name()) == nullptr) &&
          isDiscriminantProperty(contextualType, s->name())) {
        discriminantMembers.push_back(s);
      }
    }
    ObjectLiteralDiscriminator discriminator(this, discriminantProperties, discriminantMembers);
    discriminated = discriminateTypeByDiscriminableItems(contextualType, discriminator);
  }
  discriminatedContextualTypes_[key] = discriminated;
  return discriminated;
}

Type* Checker::getMatchingUnionConstituentForObjectLiteral(Type* unionType, ast::Node* node) {
  std::string_view keyPropertyName = getKeyPropertyName(unionType);
  if (!keyPropertyName.empty()) {
    for (ast::Node* p : node->properties()) {
      if (ast::nodeSymbol(p) != nullptr && ast::isPropertyAssignment(p) &&
          ast::nodeSymbol(p)->name() == keyPropertyName && isPossiblyDiscriminantValue(p->initializer())) {
        Type* propType = getContextFreeTypeOfExpression(p->initializer());
        return getConstituentTypeForKeyType(unionType, propType);
      }
    }
  }
  return nullptr;
}

// Return true if the given expression is possibly a discriminant value. We limit the kinds of
// expressions we check to those that don't depend on their contextual type in order not to cause
// recursive (and possibly infinite) invocations of getContextualType.
bool Checker::isPossiblyDiscriminantValue(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::StringLiteral:
    case ast::Kind::NumericLiteral:
    case ast::Kind::BigIntLiteral:
    case ast::Kind::NoSubstitutionTemplateLiteral:
    case ast::Kind::TemplateExpression:
    case ast::Kind::TrueKeyword:
    case ast::Kind::FalseKeyword:
    case ast::Kind::NullKeyword:
    case ast::Kind::Identifier:
    case ast::Kind::UndefinedKeyword:
      return true;
    case ast::Kind::PropertyAccessExpression:
    case ast::Kind::ParenthesizedExpression:
      return isPossiblyDiscriminantValue(node->expression());
    case ast::Kind::JsxExpression:
      return node->expression() == nullptr || isPossiblyDiscriminantValue(node->expression());
    default:
      return false;
  }
}

Type* Checker::instantiateContextualType(Type* contextualType, ast::Node* node, ContextFlags contextFlags) {
  if (contextualType != nullptr && maybeTypeOfKind(contextualType, TypeFlags::Instantiable)) {
    InferenceContext* inferenceContext = getInferenceContext(node);
    // If no inferences have been made, and none of the type parameters for which we are inferring
    // specify default types, nothing is gained from instantiating as type parameters would just be
    // replaced with their constraints similar to the apparent type.
    if (inferenceContext != nullptr) {
      if (core::hasFlag(contextFlags, ContextFlags::Signature) &&
          std::ranges::any_of(inferenceContext->inferences, hasInferenceCandidatesOrDefault)) {
        // For contextual signatures we incorporate all inferences made so far, e.g. from return
        // types as well as arguments to the left in a function call.
        Type* t = instantiateInstantiableTypes(contextualType, inferenceContext->nonFixingMapper);
        if (!core::hasFlag(t->flags, TypeFlags::AnyOrUnknown)) {
          return t;
        }
      }
      if (inferenceContext->returnMapper != nullptr) {
        // For other purposes (e.g. determining whether to produce literal types) we only
        // incorporate inferences made from the return type in a function call. We remove
        // the 'boolean' type from the contextual type such that contextually typed boolean
        // literals actually end up widening to 'boolean' (see #48363).
        Type* t = instantiateInstantiableTypes(contextualType, inferenceContext->returnMapper);
        if (!core::hasFlag(t->flags, TypeFlags::AnyOrUnknown | TypeFlags::Never)) {
          if (core::hasFlag(t->flags, TypeFlags::Union) && containsType(t->types(), regularFalseType_) &&
              containsType(t->types(), regularTrueType_)) {
            return filterType(t, [this](Type* u) { return u != regularFalseType_ && u != regularTrueType_; });
          }
          return t;
        }
      }
    }
  }
  return contextualType;
}

// This function is similar to instantiateType, except that (a) it only instantiates types that
// are classified as instantiable (i.e. it doesn't instantiate object types), and (b) it performs
// no reductions on instantiated union types.
Type* Checker::instantiateInstantiableTypes(Type* t, TypeMapper* mapper) {
  if (core::hasFlag(t->flags, TypeFlags::Instantiable)) {
    return instantiateType(t, mapper);
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    std::vector<Type*> types;
    for (Type* u : t->types()) {
      types.push_back(instantiateInstantiableTypes(u, mapper));
    }
    return getUnionTypeEx(types, UnionReduction::None, nullptr, nullptr);
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    std::vector<Type*> types;
    for (Type* u : t->types()) {
      types.push_back(instantiateInstantiableTypes(u, mapper));
    }
    return getIntersectionType(types);
  }
  return t;
}

Type* Checker::getContextualType(ast::Node* node, ContextFlags contextFlags) {
  if (core::hasFlag(node->flags, ast::NodeFlags::InWithStatement)) {
    return nullptr;
  }
  int32_t index = findContextualNode(node, contextFlags == ContextFlags::None /*includeCaches*/);
  if (index >= 0) {
    return contextualInfos_[static_cast<size_t>(index)].t;
  }
  ast::Node* parent = node->parent;
  if (parent == nullptr) {
    return nullptr;
  }
  switch (parent->kind) {
    case ast::Kind::VariableDeclaration:
    case ast::Kind::Parameter:
    case ast::Kind::PropertyDeclaration:
    case ast::Kind::PropertySignature:
    case ast::Kind::BindingElement:
      return getContextualTypeForInitializerExpression(node, contextFlags);
    case ast::Kind::ArrowFunction:
    case ast::Kind::ReturnStatement:
      return getContextualTypeForReturnExpression(node, contextFlags);
    case ast::Kind::YieldExpression:
      return getContextualTypeForYieldOperand(parent, contextFlags);
    case ast::Kind::AwaitExpression:
      return getContextualTypeForAwaitOperand(parent, contextFlags);
    case ast::Kind::CallExpression:
    case ast::Kind::NewExpression:
      return getContextualTypeForArgument(parent, node);
    case ast::Kind::Decorator:
      return getContextualTypeForDecorator(parent);
    case ast::Kind::TypeAssertionExpression:
    case ast::Kind::AsExpression:
      if (ast::isConstAssertion(parent)) {
        return getContextualType(parent, contextFlags);
      }
      return getTypeFromTypeNode(parent->type());
    case ast::Kind::BinaryExpression:
      return getContextualTypeForBinaryOperand(node, contextFlags);
    case ast::Kind::PropertyAssignment:
    case ast::Kind::ShorthandPropertyAssignment:
      return getContextualTypeForObjectLiteralElement(parent, contextFlags);
    case ast::Kind::SpreadAssignment:
      return getContextualType(parent->parent, contextFlags);
    case ast::Kind::ArrayLiteralExpression: {
      Type* t = getApparentTypeOfContextualType(parent, contextFlags);
      std::span<ast::Node* const> elements = parent->elements();
      int32_t elementIndex = ast::indexOfNode(elements, node);
      if (elementIndex < 0) {
        return nullptr;
      }
      auto [firstSpreadIndex, lastSpreadIndex] = getSpreadIndices(parent);
      return getContextualTypeForElementExpression(t, elementIndex, static_cast<int32_t>(elements.size()),
                                                   firstSpreadIndex, lastSpreadIndex);
    }
    case ast::Kind::ConditionalExpression: {
      auto* cond = parent->asConditionalExpression();
      if (node == cond->whenTrue || node == cond->whenFalse) {
        return getContextualType(parent, contextFlags);
      }
      return nullptr;
    }
    case ast::Kind::TemplateSpan:
      return getContextualTypeForSubstitutionExpression(parent->parent, node);
    case ast::Kind::ParenthesizedExpression:
    case ast::Kind::NonNullExpression:
      return getContextualType(parent, contextFlags);
    case ast::Kind::SatisfiesExpression:
      return getTypeFromTypeNode(parent->type());
    case ast::Kind::ExportAssignment:
      return tryGetTypeFromTypeNode(parent);
    case ast::Kind::JsxExpression:
      return getContextualTypeForJsxExpression(parent, contextFlags);
    case ast::Kind::JsxAttribute:
    case ast::Kind::JsxSpreadAttribute:
      return getContextualTypeForJsxAttribute(parent, contextFlags);
    case ast::Kind::JsxOpeningElement:
    case ast::Kind::JsxSelfClosingElement:
      return getContextualJsxElementAttributesType(parent, contextFlags);
    default:
      return nullptr;
  }
}

Type* Checker::getContextualTypeForInitializerExpression(ast::Node* node, ContextFlags contextFlags) {
  ast::Node* declaration = node->parent;
  if (node == declaration->initializer()) {
    Type* result = getContextualTypeForVariableLikeDeclaration(declaration, contextFlags);
    if (result != nullptr) {
      return result;
    }
    if (!core::hasFlag(contextFlags, ContextFlags::SkipBindingPatterns) && ast::isBindingPattern(declaration->name()) &&
        !declaration->name()->elements().empty()) {
      return getTypeFromBindingPattern(declaration->name(), true /*includePatternInType*/, false /*reportErrors*/);
    }
  }
  return nullptr;
}

Type* Checker::getContextualTypeForVariableLikeDeclaration(ast::Node* declaration, ContextFlags contextFlags) {
  ast::Node* typeNode = declaration->type();
  if (typeNode != nullptr) {
    return getTypeFromTypeNode(typeNode);
  }
  if (declaration->kind == ast::Kind::Parameter) {
    return getContextuallyTypedParameterType(declaration);
  }
  if (declaration->kind == ast::Kind::BindingElement) {
    return getContextualTypeForBindingElement(declaration, contextFlags);
  }
  if (declaration->kind == ast::Kind::PropertyDeclaration && ast::isStatic(declaration)) {
    return getContextualTypeForStaticPropertyDeclaration(declaration, contextFlags);
  }
  // By default, do nothing and return nil - only the above cases have context implied by a parent
  return nullptr;
}

Type* Checker::getContextuallyTypedParameterType(ast::Node* parameter) {
  ast::Node* fn = parameter->parent;
  if (!isContextSensitiveFunctionOrObjectLiteralMethod(fn)) {
    return nullptr;
  }
  ast::Node* iife = ast::getImmediatelyInvokedFunctionExpression(fn);
  if (iife != nullptr) {
    std::vector<ast::Node*> args = getEffectiveCallArguments(iife);
    auto params = fn->parameters();
    auto it = std::ranges::find(params, parameter);
    size_t indexOfParameter = static_cast<size_t>(std::distance(params.begin(), it));
    if (hasDotDotDotToken(parameter)) {
      return getSpreadArgumentType(args, indexOfParameter, args.size(), anyType_, nullptr /*context*/,
                                   CheckMode::Normal);
    }
    SignatureLinks* links = signatureLinks_.get(iife);
    Signature* cached = links->resolvedSignature;
    links->resolvedSignature = anySignature_;
    Type* t = nullptr;
    if (indexOfParameter < args.size()) {
      t = getWidenedLiteralType(checkExpression(args[indexOfParameter]));
    } else if (parameter->initializer() != nullptr) {
      t = nullptr;
    } else {
      t = undefinedWideningType_;
    }
    links->resolvedSignature = cached;
    return t;
  }
  Signature* contextualSignature = getContextualSignature(fn);
  if (contextualSignature != nullptr) {
    auto params = fn->parameters();
    auto it = std::ranges::find(params, parameter);
    int32_t index =
        static_cast<int32_t>(std::distance(params.begin(), it)) - (ast::getThisParameter(fn) != nullptr ? 1 : 0);
    if (hasDotDotDotToken(parameter) && !params.empty() && params.back() == parameter) {
      return getRestTypeAtPosition(contextualSignature, index, false);
    }
    return tryGetTypeAtPosition(contextualSignature, index);
  }
  return nullptr;
}

Type* Checker::getSpreadArgumentType(std::span<ast::Node* const> args, size_t index, size_t argCount, Type* restType,
                                     InferenceContext* context, CheckMode checkMode) {
  bool inConstContext = isConstTypeVariable(restType, 0);
  if (argCount > 0 && index >= argCount - 1) {
    ast::Node* arg = args[argCount - 1];
    if (isSpreadArgument(arg)) {
      // We are inferring from a spread expression in the last argument position, i.e. both the parameter
      // and the argument are ...x forms.
      Type* spreadType = ast::isSyntheticExpression(arg)
                             ? static_cast<Type*>(arg->asSyntheticExpression()->type)
                             : checkExpressionWithContextualType(arg->expression(), restType, context, checkMode);
      if (isArrayLikeType(spreadType)) {
        return getMutableArrayOrTupleType(spreadType);
      }
      if (ast::isSpreadElement(arg)) {
        arg = arg->expression();
      }
      return createArrayTypeEx(checkIteratedTypeOrElementType(IterationUse::Spread, spreadType, undefinedType_, arg),
                               inConstContext);
    }
  }
  std::vector<Type*> types;
  std::vector<TupleElementInfo> infos;
  for (size_t i = index; i < argCount; ++i) {
    ast::Node* arg = args[i];
    Type* t = nullptr;
    TupleElementInfo info;
    if (isSpreadArgument(arg)) {
      Type* spreadType = ast::isSyntheticExpression(arg) ? static_cast<Type*>(arg->asSyntheticExpression()->type)
                                                         : checkExpression(arg->expression());
      if (isArrayLikeType(spreadType)) {
        t = spreadType;
        info.flags = ElementFlags::Variadic;
      } else {
        t = checkIteratedTypeOrElementType(IterationUse::Spread, spreadType, undefinedType_,
                                           ast::isSpreadElement(arg) ? arg->expression() : arg);
        info.flags = ElementFlags::Rest;
      }
    } else {
      Type* contextualType = nullptr;
      if (isTupleType(restType)) {
        contextualType = getContextualTypeForElementExpression(restType, static_cast<int32_t>(i - index),
                                                               static_cast<int32_t>(argCount - index), -1, -1);
        if (contextualType == nullptr) {
          contextualType = unknownType_;
        }
      } else {
        contextualType =
            getIndexedAccessTypeEx(restType, getNumberLiteralType(jsnum::Number(static_cast<double>(i - index))),
                                   AccessFlags::Contextual, nullptr, nullptr);
      }
      Type* argType = checkExpressionWithContextualType(arg, contextualType, context, checkMode);
      bool hasPrimitiveContextualType =
          inConstContext || maybeTypeOfKind(contextualType, TypeFlags::Primitive | TypeFlags::Index |
                                                                TypeFlags::TemplateLiteral | TypeFlags::StringMapping);
      t = hasPrimitiveContextualType ? getRegularTypeOfLiteralType(argType) : getWidenedLiteralType(argType);
      info.flags = ElementFlags::Required;
    }
    if (ast::isSyntheticExpression(arg) && arg->asSyntheticExpression()->tupleNameSource != nullptr) {
      info.labeledDeclaration = arg->asSyntheticExpression()->tupleNameSource;
    }
    types.push_back(t);
    infos.push_back(info);
  }
  return createTupleTypeEx(
      types, infos, inConstContext && !someType(restType, [this](Type* t) { return isMutableArrayLikeType(t); }));
}

Type* Checker::getMutableArrayOrTupleType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    return mapType(t, [this](Type* m) { return getMutableArrayOrTupleType(m); });
  }
  if (core::hasFlag(t->flags, TypeFlags::Any) || isMutableArrayOrTuple(getBaseConstraintOrType(t))) {
    return t;
  }
  if (isTupleType(t)) {
    return createTupleTypeEx(getElementTypes(t), t->targetTupleType()->elementInfos, false /*readonly*/);
  }
  std::array<Type*, 1> types{t};
  std::array<TupleElementInfo, 1> infos{TupleElementInfo{ElementFlags::Variadic, nullptr}};
  return createTupleTypeEx(types, infos, false);
}

Type* Checker::getContextualTypeForBindingElement(ast::Node* declaration, ContextFlags contextFlags) {
  ast::Node* name = declaration->propertyNameOrName();
  if (ast::isBindingPattern(name) || ast::isComputedNonLiteralName(name)) {
    return nullptr;
  }
  ast::Node* parent = declaration->parent->parent;
  Type* parentType = getContextualTypeForVariableLikeDeclaration(parent, contextFlags);
  if (parentType == nullptr) {
    if (!ast::isBindingElement(parent) && parent->initializer() != nullptr) {
      parentType = checkDeclarationInitializer(
          parent, hasDotDotDotToken(declaration) ? CheckMode::RestBindingElement : CheckMode::Normal, nullptr);
    }
  }
  if (parentType == nullptr) {
    return nullptr;
  }
  if (ast::isArrayBindingPattern(parent->name())) {
    auto elements = declaration->parent->elements();
    auto it = std::ranges::find(elements, declaration);
    if (it == elements.end()) {
      return nullptr;
    }
    return getContextualTypeForElementExpression(parentType, static_cast<int32_t>(it - elements.begin()), -1, -1, -1);
  }
  Type* nameType = getLiteralTypeFromPropertyName(name);
  if (isTypeUsableAsPropertyName(nameType)) {
    return getTypeOfPropertyOfType(parentType, getPropertyNameFromType(nameType));
  }
  return nullptr;
}

Type* Checker::getContextualTypeForStaticPropertyDeclaration(ast::Node* declaration, ContextFlags contextFlags) {
  if (ast::isExpression(declaration->parent)) {
    // Don't contextually type a static property by its own class, its type might still be in-progress and that would
    // cause spurious circularities
    if (Type* parentType = getContextualType(declaration->parent, contextFlags);
        parentType != nullptr && parentType->symbol != getSymbolOfDeclaration(declaration->parent)) {
      return getTypeOfPropertyOfContextualType(parentType, getSymbolOfDeclaration(declaration)->name());
    }
  }
  return nullptr;
}

Type* Checker::getContextualTypeForReturnExpression(ast::Node* node, ContextFlags contextFlags) {
  ast::Node* fn = ast::getContainingFunction(node);
  if (fn != nullptr) {
    Type* contextualReturnType = getContextualReturnType(fn, contextFlags);
    if (contextualReturnType != nullptr) {
      ast::FunctionFlags functionFlags = ast::getFunctionFlags(fn);
      if (core::hasFlag(functionFlags, ast::FunctionFlags::Generator)) {
        bool isAsyncGenerator = core::hasFlag(functionFlags, ast::FunctionFlags::Async);
        if (core::hasFlag(contextualReturnType->flags, TypeFlags::Union)) {
          contextualReturnType = filterType(contextualReturnType, [&](Type* t) {
            return getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Return, t, isAsyncGenerator) !=
                   nullptr;
          });
        }
        Type* iterationReturnType = getIterationTypeOfGeneratorFunctionReturnType(
            IterationTypeKind::Return, contextualReturnType, isAsyncGenerator);
        if (iterationReturnType == nullptr) {
          return nullptr;
        }
        contextualReturnType = iterationReturnType;
        // falls through to unwrap Promise for AsyncGenerators
      }
      if (core::hasFlag(functionFlags, ast::FunctionFlags::Async)) {
        // Get the awaited type without the `Awaited<T>` alias
        Type* contextualAwaitedType =
            mapType(contextualReturnType, [this](Type* t) { return getAwaitedTypeNoAlias(t); });
        if (contextualAwaitedType == nullptr) {
          return nullptr;
        }
        Type* types[] = {contextualAwaitedType, createPromiseLikeType(contextualAwaitedType)};
        return getUnionType(types);
      }
      // Regular function or Generator function
      return contextualReturnType;
    }
  }
  return nullptr;
}

Type* Checker::getContextualIterationType(IterationTypeKind kind, ast::Node* functionDecl) {
  bool isAsync = core::hasFlag(ast::getFunctionFlags(functionDecl), ast::FunctionFlags::Async);
  if (Type* contextualReturnType = getContextualReturnType(functionDecl, ContextFlags::None);
      contextualReturnType != nullptr) {
    return getIterationTypeOfGeneratorFunctionReturnType(kind, contextualReturnType, isAsync);
  }
  return nullptr;
}

Type* Checker::getContextualReturnType(ast::Node* functionDecl, ContextFlags contextFlags) {
  // If the containing function has a return type annotation, is a constructor, or is a get accessor whose
  // corresponding set accessor has a type annotation, return statements in the function are contextually typed
  if (Type* returnType = getReturnTypeFromAnnotation(functionDecl); returnType != nullptr) {
    return returnType;
  }
  // Otherwise, if the containing function is contextually typed by a function type with exactly one call signature
  // and that call signature is non-generic, return statements are contextually typed by the return type of the
  // signature
  Signature* signature = getContextualSignatureForFunctionLikeDeclaration(functionDecl);
  if (signature != nullptr && !isResolvingReturnTypeOfSignature(signature)) {
    Type* returnType = getReturnTypeOfSignature(signature);
    ast::FunctionFlags functionFlags = ast::getFunctionFlags(functionDecl);
    if (core::hasFlag(functionFlags, ast::FunctionFlags::Generator)) {
      return filterType(returnType, [&](Type* t) {
        return core::hasFlag(t->flags,
                             TypeFlags::AnyOrUnknown | TypeFlags::Void | TypeFlags::InstantiableNonPrimitive) ||
               checkGeneratorInstantiationAssignabilityToReturnType(t, functionFlags, nullptr /*errorNode*/);
      });
    }
    if (core::hasFlag(functionFlags, ast::FunctionFlags::Async)) {
      return filterType(returnType, [&](Type* t) {
        return core::hasFlag(t->flags,
                             TypeFlags::AnyOrUnknown | TypeFlags::Void | TypeFlags::InstantiableNonPrimitive) ||
               getAwaitedTypeOfPromise(t) != nullptr;
      });
    }
    return returnType;
  }
  if (ast::Node* iife = ast::getImmediatelyInvokedFunctionExpression(functionDecl); iife != nullptr) {
    return getContextualType(iife, contextFlags);
  }
  return nullptr;
}

bool Checker::checkGeneratorInstantiationAssignabilityToReturnType(Type* returnType, ast::FunctionFlags functionFlags,
                                                                   ast::Node* errorNode) {
  // Naively, one could check that Generator<any, any, any> is assignable to the return type annotation.
  // However, that would not catch the error in the following case.
  //
  //    interface BadGenerator extends Iterable<number>, Iterator<string> { }
  //    function* g(): BadGenerator { } // Iterable and Iterator have different types!
  //
  bool isAsync = core::hasFlag(functionFlags, ast::FunctionFlags::Async);
  Type* generatorYieldType =
      getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Yield, returnType, isAsync);
  if (generatorYieldType == nullptr) {
    generatorYieldType = anyType_;
  }
  Type* generatorReturnType =
      getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Return, returnType, isAsync);
  if (generatorReturnType == nullptr) {
    generatorReturnType = generatorYieldType;
  }
  Type* generatorNextType = getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Next, returnType, isAsync);
  if (generatorNextType == nullptr) {
    generatorNextType = unknownType_;
  }
  Type* generatorInstantiation =
      createGeneratorType(generatorYieldType, generatorReturnType, generatorNextType, isAsync);
  return checkTypeAssignableTo(generatorInstantiation, returnType, errorNode, nullptr);
}

Signature* Checker::getContextualSignatureForFunctionLikeDeclaration(ast::Node* node) {
  if (ast::isFunctionExpressionOrArrowFunction(node) || ast::isObjectLiteralMethod(node)) {
    return getContextualSignature(node);
  }
  return nullptr;
}

Type* Checker::getContextualTypeForYieldOperand(ast::Node* node, ContextFlags contextFlags) {
  ast::Node* fn = ast::getContainingFunction(node);
  if (fn != nullptr) {
    ast::FunctionFlags functionFlags = ast::getFunctionFlags(fn);
    Type* contextualReturnType = getContextualReturnType(fn, contextFlags);
    if (contextualReturnType != nullptr) {
      bool isAsyncGenerator = core::hasFlag(functionFlags, ast::FunctionFlags::Async);
      bool isYieldStar = node->asYieldExpression()->asteriskToken != nullptr;
      if (!isYieldStar && core::hasFlag(contextualReturnType->flags, TypeFlags::Union)) {
        contextualReturnType = filterType(contextualReturnType, [&](Type* t) {
          return getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Return, t, isAsyncGenerator) !=
                 nullptr;
        });
      }
      if (isYieldStar) {
        IterationTypes iterationTypes =
            getIterationTypesOfGeneratorFunctionReturnType(contextualReturnType, isAsyncGenerator);
        Type* yieldType = iterationTypes.yieldType != nullptr ? iterationTypes.yieldType : silentNeverType_;
        Type* returnType = getContextualType(node, contextFlags);
        if (returnType == nullptr) {
          returnType = silentNeverType_;
        }
        Type* nextType = iterationTypes.nextType != nullptr ? iterationTypes.nextType : unknownType_;
        Type* generatorType = createGeneratorType(yieldType, returnType, nextType, false /*isAsyncGenerator*/);
        if (isAsyncGenerator) {
          Type* asyncGeneratorType = createGeneratorType(yieldType, returnType, nextType, true /*isAsyncGenerator*/);
          Type* types[] = {generatorType, asyncGeneratorType};
          return getUnionType(types);
        }
        return generatorType;
      }
      return getIterationTypeOfGeneratorFunctionReturnType(IterationTypeKind::Yield, contextualReturnType,
                                                           isAsyncGenerator);
    }
  }
  return nullptr;
}

Type* Checker::getContextualTypeForAwaitOperand(ast::Node* node, ContextFlags contextFlags) {
  if (Type* contextualType = getContextualType(node, contextFlags); contextualType != nullptr) {
    if (Type* contextualAwaitedType = getAwaitedTypeNoAlias(contextualType); contextualAwaitedType != nullptr) {
      Type* types[] = {contextualAwaitedType, createPromiseLikeType(contextualAwaitedType)};
      return getUnionType(types);
    }
  }
  return nullptr;
}

Type* Checker::getContextualTypeForBinaryOperand(ast::Node* node, ContextFlags contextFlags) {
  ast::BinaryExpression* binary = node->parent->asBinaryExpression();
  if (ast::Node* t = binary->type; t != nullptr) {
    return getTypeFromTypeNode(t);
  }
  switch (binary->operatorToken->kind) {
    case ast::Kind::EqualsToken:
    case ast::Kind::AmpersandAmpersandEqualsToken:
    case ast::Kind::BarBarEqualsToken:
    case ast::Kind::QuestionQuestionEqualsToken:
      // In an assignment expression, the right operand is contextually typed by the type of the left operand
      // unless it's an assignment declaration.
      if (node == binary->right) {
        ast::Node* target = ast::getLeftmostExpression(binary->left, false);
        if (!(ast::isIdentifier(target) &&
              core::hasFlag(getResolvedSymbol(target)->flags(), ast::SymbolFlags::ModuleExports))) {
          return getContextualTypeForAssignmentExpression(node->parent);
        }
      }
      break;
    case ast::Kind::BarBarToken:
    case ast::Kind::QuestionQuestionToken: {
      // When an || expression has a contextual type, the operands are contextually typed by that type, except
      // when that type originates in a binding pattern, the right operand is contextually typed by the type of
      // the left operand. When an || expression has no contextual type, the right operand is contextually typed
      // by the type of the left operand, except for the special case of Javascript declarations of the form
      // `namespace.prop = namespace.prop || {}`.
      Type* t = getContextualType(node->parent, contextFlags);
      if (node == binary->right && (t == nullptr || interns_->patternForType_.contains(t))) {
        return getTypeOfExpression(binary->left);
      }
      return t;
    }
    case ast::Kind::AmpersandAmpersandToken:
    case ast::Kind::CommaToken:
      if (node == binary->right) {
        return getContextualType(node->parent, contextFlags);
      }
      break;
    default:
      break;
  }
  return nullptr;
}

Type* Checker::getContextualTypeForAssignmentExpression(ast::Node* binaryNode) {
  ast::BinaryExpression* binary = binaryNode->asBinaryExpression();
  ast::Node* left = binary->left;
  ast::Symbol* binarySymbol = ast::nodeSymbol(binaryNode);
  if (ast::isAccessExpression(left)) {
    ast::Node* expr = left->expression();
    switch (expr->kind) {
      case ast::Kind::Identifier: {
        ast::Symbol* symbol = getExportSymbolOfValueSymbolIfExported(getResolvedSymbol(expr));
        if (core::hasFlag(symbol->flags(), ast::SymbolFlags::ModuleExports)) {
          // No contextual type for an expression of the form 'module.exports = expr'.
          return nullptr;
        }
        if (binarySymbol != nullptr) {
          // We have an assignment declaration (a binary expression with a symbol assigned by the binder) of the form
          // 'F.id = expr' or 'F[xxx] = expr'. If 'F' is declared as a variable with a type annotation, we can obtain
          // a contextual type from the annotated type without triggering a circularity. Otherwise, the assignment
          // declaration has no contextual type.
          if (symbol->valueDeclaration() != nullptr && ast::isVariableDeclaration(symbol->valueDeclaration())) {
            if (ast::Node* typeNode = symbol->valueDeclaration()->type(); typeNode != nullptr) {
              if (ast::isPropertyAccessExpression(left)) {
                return getTypeOfPropertyOfContextualType(getTypeFromTypeNode(typeNode), left->name()->text());
              }
              Type* nameType = checkExpressionCached(left->asElementAccessExpression()->argumentExpression);
              if (isTypeUsableAsPropertyName(nameType)) {
                return getTypeOfPropertyOfContextualTypeEx(getTypeFromTypeNode(typeNode),
                                                           getPropertyNameFromType(nameType), nameType);
              }
              return getTypeOfExpression(left);
            }
          }
          return nullptr;
        }
        break;
      }
      case ast::Kind::PropertyAccessExpression:
      case ast::Kind::ElementAccessExpression:
        if (binarySymbol != nullptr) {
          return nullptr;
        }
        break;
      case ast::Kind::ThisKeyword: {
        ast::Symbol* symbol = nullptr;
        Type* thisType = getTypeOfExpression(expr);
        if (ast::isPropertyAccessExpression(left)) {
          ast::Node* name = left->name();
          if (ast::isPrivateIdentifier(name)) {
            if (thisType->symbol != nullptr) {
              symbol = getPropertyOfType(thisType,
                                         binder::getSymbolNameForPrivateIdentifier(thisType->symbol, name->text()));
            }
          } else {
            symbol = getPropertyOfType(thisType, name->text());
          }
        } else {
          Type* propType = checkExpressionCached(left->asElementAccessExpression()->argumentExpression);
          if (isTypeUsableAsPropertyName(propType)) {
            symbol = getPropertyOfType(thisType, getPropertyNameFromType(propType));
          }
        }
        if (symbol != nullptr) {
          if (ast::Node* d = symbol->valueDeclaration();
              d != nullptr && (ast::isPropertyDeclaration(d) || ast::isPropertySignatureDeclaration(d)) &&
              d->type() == nullptr && d->initializer() == nullptr) {
            // No contextual type for 'this.xxx = expr', where xxx is declared as a property with no type annotation
            // or initializer.
            return nullptr;
          }
        }
        if (binarySymbol != nullptr && binarySymbol->valueDeclaration() != nullptr &&
            binarySymbol->valueDeclaration()->type() == nullptr) {
          // We have an assignment declaration 'this.xxx = expr' with no (synthetic) type annotation
          if (!ast::isObjectLiteralMethod(ast::getThisContainer(expr, false, false))) {
            return nullptr;
          }
          // and now for one single case of object literal methods
          // Go returns nil here whether or not the access has a name (contextual typing for `this` in object
          // literals is not ported in tsgo either).
          return nullptr;
        }
        break;
      }
      default:
        break;
    }
  }
  return getTypeOfExpression(left);
}

Type* Checker::getContextualTypeForArgument(ast::Node* callTarget, ast::Node* arg) {
  std::vector<ast::Node*> args = getEffectiveCallArguments(callTarget);
  auto it = std::ranges::find(args, arg);
  // -1 for e.g. the expression of a CallExpression, or the tag of a TaggedTemplateExpression
  if (it == args.end()) {
    return nullptr;
  }
  return getContextualTypeForArgumentAtIndex(callTarget, static_cast<int32_t>(std::distance(args.begin(), it)));
}

Type* Checker::getContextualTypeForArgumentAtIndex(ast::Node* callTarget, int32_t argIndex) {
  if (ast::isImportCall(callTarget)) {
    switch (argIndex) {
      case 0:
        return stringType_;
      case 1:
        return getGlobalTypeCached("ImportCallOptions", 0 /*arity*/, false /*reportErrors*/);
      default:
        return anyType_;
    }
  }
  // Only the task resolving this call can see its own recursion. Other tasks must
  // acquire the claim in getResolvedSignature before reading the shared signature.
  Signature* signature = nullptr;
  if (const SignatureLinks* sigLinks = signatureLinks_.tryGet(callTarget);
      sigLinks != nullptr && (!shareInstantiationMaps_ || holdsClaim(&sigLinks->claim)) &&
      sigLinks->resolvedSignature == resolvingSignature_) {
    signature = resolvingSignature_;
  } else {
    signature = getResolvedSignature(callTarget, nullptr, CheckMode::Normal);
  }
  if (ast::isJsxOpeningLikeElement(callTarget) && argIndex == 0) {
    return getEffectiveFirstArgumentForJsxSignature(signature, callTarget);
  }
  int32_t restIndex = static_cast<int32_t>(signature->parameters.size()) - 1;
  if (signature->hasRestParameter() && argIndex >= restIndex) {
    return getIndexedAccessTypeOrUndefined(
        getTypeOfSymbol(signature->parameters[static_cast<size_t>(restIndex)]),
        getNumberLiteralType(jsnum::Number(static_cast<double>(argIndex - restIndex))), AccessFlags::Contextual,
        nullptr, nullptr);
  }
  return getTypeAtPosition(signature, argIndex);
}

Type* Checker::getContextualTypeForDecorator(ast::Node* decorator) {
  if (Signature* signature = getDecoratorCallSignature(decorator); signature != nullptr) {
    return getOrCreateTypeFromSignature(signature);
  }
  return nullptr;
}

Type* Checker::getContextualTypeForObjectLiteralMethod(ast::Node* node, ContextFlags contextFlags) {
  if (core::hasFlag(node->flags, ast::NodeFlags::InWithStatement)) {
    // We cannot answer semantic questions within a with block, do not proceed any further
    return nullptr;
  }
  return getContextualTypeForObjectLiteralElement(node, contextFlags);
}

Type* Checker::getContextualTypeForObjectLiteralElement(ast::Node* element, ContextFlags contextFlags) {
  if (element->type() != nullptr && !ast::isObjectLiteralMethod(element)) {
    return getTypeFromTypeNode(element->type());
  }
  ast::Node* objectLiteral = element->parent;
  Type* t = getApparentTypeOfContextualType(objectLiteral, contextFlags);
  if (t != nullptr) {
    if (hasBindableName(element)) {
      // For a (non-symbol) computed property, there is no reason to look up the name
      // in the type. It will just be "__computed", which does not appear in any
      // SymbolTable.
      ast::Symbol* symbol = getSymbolOfDeclaration(element);
      const ValueSymbolLinks* symLinks = valueSymbolLinks_.tryGet(symbol);
      return getTypeOfPropertyOfContextualTypeEx(t, symbol->name(),
                                                 symLinks != nullptr ? symLinks->getNameType() : nullptr);
    }
    if (ast::hasDynamicName(element)) {
      ast::Node* name = ast::getNameOfDeclaration(element);
      if (name != nullptr && ast::isComputedPropertyName(name)) {
        Type* exprType = checkExpression(name->expression());
        if (isTypeUsableAsPropertyName(exprType)) {
          if (Type* propType = getTypeOfPropertyOfContextualType(t, getPropertyNameFromType(exprType));
              propType != nullptr) {
            return propType;
          }
        }
      }
    }
    if (element->name() != nullptr) {
      Type* nameType = getLiteralTypeFromPropertyName(element->name());
      // We avoid calling getApplicableIndexInfo here because it performs potentially expensive intersection
      // reduction.
      return mapTypeEx(
          t,
          [&](Type* m) -> Type* {
            IndexInfo* indexInfo = findApplicableIndexInfo(getIndexInfosOfStructuredType(m), nameType);
            return indexInfo != nullptr ? indexInfo->valueType : nullptr;
          },
          true /*noReductions*/);
    }
  }
  return nullptr;
}

Type* Checker::getContextualTypeForElementExpression(Type* t, int32_t index, int32_t length, int32_t firstSpreadIndex,
                                                     int32_t lastSpreadIndex) {
  if (t == nullptr) {
    return nullptr;
  }
  return mapTypeEx(
      t,
      [&](Type* m) -> Type* {
        if (isTupleType(m)) {
          TupleType* tuple = m->target()->asTupleType();
          // If index is before any spread element and within the fixed part of the contextual tuple type, return
          // the type of the contextual tuple element.
          if ((firstSpreadIndex < 0 || index < firstSpreadIndex) && index < tuple->fixedLength) {
            return removeMissingType(
                getTypeArguments(m)[static_cast<size_t>(index)],
                core::hasFlag(tuple->elementInfos[static_cast<size_t>(index)].flags, ElementFlags::Optional));
          }
          // When the length is known and the index is after all spread elements we compute the offset from the
          // element to the end and the number of ending fixed elements in the contextual tuple type.
          int32_t offset = 0;
          if (length >= 0 && (lastSpreadIndex < 0 || index > lastSpreadIndex)) {
            offset = length - index;
          }
          int32_t fixedEndLength = 0;
          if (offset > 0 && core::hasFlag(tuple->combinedFlags, ElementFlags::Variable)) {
            fixedEndLength = getEndElementCount(tuple, ElementFlags::Fixed);
          }
          // If the offset is within the ending fixed part of the contextual tuple type, return the type of the
          // contextual tuple element.
          if (offset > 0 && offset <= fixedEndLength) {
            return getTypeArguments(m)[static_cast<size_t>(getTypeReferenceArity(m) - offset)];
          }
          // Return a union of the possible contextual element types with no subtype reduction.
          int32_t tupleIndex = tuple->fixedLength;
          if (firstSpreadIndex >= 0) {
            tupleIndex = std::min(tupleIndex, firstSpreadIndex);
          }
          int32_t endSkipCount = fixedEndLength;
          if (length >= 0 && lastSpreadIndex >= 0) {
            endSkipCount = std::min(fixedEndLength, length - lastSpreadIndex);
          }
          return getElementTypeOfSliceOfTupleType(m, tupleIndex, endSkipCount, false /*writing*/,
                                                  true /*noReductions*/);
        }
        // If element index is known and a contextual property with that name exists, return it. Otherwise return
        // the iterated or element type of the contextual type.
        if (firstSpreadIndex < 0 || index < firstSpreadIndex) {
          if (Type* propType = getTypeOfPropertyOfContextualType(m, std::to_string(index)); propType != nullptr) {
            return propType;
          }
        }
        return getIteratedTypeOrElementType(IterationUse::Element, m, undefinedType_, nullptr /*errorNode*/,
                                            false /*checkAssignability*/);
      },
      true /*noReductions*/);
}

Type* Checker::getContextualTypeForSubstitutionExpression(ast::Node* templateNode, ast::Node* substitutionExpression) {
  if (ast::isTaggedTemplateExpression(templateNode->parent)) {
    return getContextualTypeForArgument(templateNode->parent, substitutionExpression);
  }
  return nullptr;
}

std::pair<int32_t, int32_t> Checker::getSpreadIndices(ast::Node* node) {
  ArrayLiteralLinks* links = arrayLiteralLinks_.get(node);
  if (!links->indicesComputed) {
    int32_t first = -1;
    int32_t last = -1;
    std::span<ast::Node* const> elements = node->elements();
    for (size_t i = 0; i < elements.size(); ++i) {
      if (ast::isSpreadElement(elements[i])) {
        if (first < 0) {
          first = static_cast<int32_t>(i);
        }
        last = static_cast<int32_t>(i);
      }
    }
    links->firstSpreadIndex = first;
    links->lastSpreadIndex = last;
    links->indicesComputed = true;
  }
  return {links->firstSpreadIndex, links->lastSpreadIndex};
}

Type* Checker::getTypeOfPropertyOfContextualType(Type* t, std::string_view name) {
  return getTypeOfPropertyOfContextualTypeEx(t, name, nullptr);
}

Type* Checker::getTypeOfPropertyOfContextualTypeEx(Type* t, std::string_view name, Type* nameType) {
  if (!core::hasFlag(t->flags, TypeFlags::Union)) {
    // Handle non-union types directly to avoid allocating a closure for mapTypeEx.
    if (core::hasFlag(t->flags, TypeFlags::Never)) {
      return t;
    }
    return getTypeOfPropertyOfContextualTypeWorker(t, name, nameType);
  }
  return mapTypeEx(
      t, [&](Type* m) { return getTypeOfPropertyOfContextualTypeWorker(m, name, nameType); }, true /*noReductions*/);
}

Type* Checker::getTypeOfPropertyOfContextualTypeWorker(Type* t, std::string_view name, Type* nameType) {
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    std::vector<Type*> types;
    std::vector<Type*> indexInfoCandidates;
    bool ignoreIndexInfos = false;
    for (Type* constituentType : t->types()) {
      if (!core::hasFlag(constituentType->flags, TypeFlags::Object)) {
        continue;
      }
      if (isGenericMappedType(constituentType) &&
          getMappedTypeNameTypeKind(constituentType) != MappedTypeNameTypeKind::Remapping) {
        Type* substitutedType = getIndexedMappedTypeSubstitutedTypeOfContextualType(constituentType, name, nameType);
        appendContextualPropertyTypeConstituent(types, substitutedType);
        continue;
      }
      Type* propertyType = getTypeOfConcretePropertyOfContextualType(constituentType, name);
      if (propertyType == nullptr) {
        if (!ignoreIndexInfos) {
          indexInfoCandidates.push_back(constituentType);
        }
        continue;
      }
      ignoreIndexInfos = true;
      indexInfoCandidates.clear();
      appendContextualPropertyTypeConstituent(types, propertyType);
    }
    for (Type* candidate : indexInfoCandidates) {
      appendContextualPropertyTypeConstituent(types, getTypeFromIndexInfosOfContextualType(candidate, name, nameType));
    }
    if (types.empty()) {
      return nullptr;
    }
    if (types.size() == 1) {
      return types[0];
    }
    return getIntersectionType(types);
  }
  if (!core::hasFlag(t->flags, TypeFlags::Object)) {
    return nullptr;
  }
  if (isGenericMappedType(t) && getMappedTypeNameTypeKind(t) != MappedTypeNameTypeKind::Remapping) {
    return getIndexedMappedTypeSubstitutedTypeOfContextualType(t, name, nameType);
  }
  if (Type* result = getTypeOfConcretePropertyOfContextualType(t, name); result != nullptr) {
    return result;
  }
  return getTypeFromIndexInfosOfContextualType(t, name, nameType);
}

Type* Checker::getTypeOfConcretePropertyOfContextualType(Type* t, std::string_view name) {
  ast::Symbol* prop = getPropertyOfType(t, name);
  if (prop == nullptr || isCircularMappedProperty(prop)) {
    return nullptr;
  }
  return removeMissingType(getTypeOfSymbol(prop), core::hasFlag(prop->flags(), ast::SymbolFlags::Optional));
}

Type* Checker::getIndexedMappedTypeSubstitutedTypeOfContextualType(Type* t, std::string_view name, Type* nameType) {
  Type* propertyNameType = nameType != nullptr ? nameType : getStringLiteralType(name);
  Type* constraint = getConstraintTypeFromMappedType(t);
  // special case for conditional types pretending to be negated types
  if (Type* mappedName = mappedNameType(t->asMappedType());
      (mappedName != nullptr && isExcludedMappedPropertyName(mappedName, propertyNameType)) ||
      isExcludedMappedPropertyName(constraint, propertyNameType)) {
    return nullptr;
  }
  Type* constraintOfConstraint = getBaseConstraintOrType(constraint);
  if (!isTypeAssignableTo(propertyNameType, constraintOfConstraint)) {
    return nullptr;
  }
  return substituteIndexedMappedType(t, propertyNameType);
}

bool Checker::isExcludedMappedPropertyName(Type* t, Type* propertyNameType) {
  if (core::hasFlag(t->flags, TypeFlags::Conditional)) {
    return core::hasFlag(getReducedType(getTrueTypeFromConditionalType(t))->flags, TypeFlags::Never) &&
           getActualTypeVariable(getFalseTypeFromConditionalType(t)) ==
               getActualTypeVariable(t->asConditionalType()->checkType) &&
           isTypeAssignableTo(propertyNameType, t->asConditionalType()->extendsType);
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    return std::ranges::any_of(t->types(), [&](Type* m) { return isExcludedMappedPropertyName(m, propertyNameType); });
  }
  return false;
}

bool Checker::isCircularMappedProperty(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Mapped)) {
    const ValueSymbolLinks* links = valueSymbolLinks_.tryGet(symbol);
    return (links == nullptr || loadField(links->resolvedType) == nullptr) &&
           findResolutionCycleStartIndex(symbol, TypeSystemPropertyName::Type) >= 0;
  }
  return false;
}

Type* Checker::getTypeFromIndexInfosOfContextualType(Type* t, std::string_view name, Type* nameType) {
  if (isTupleType(t) && jsnum::isNumericLiteralName(name) && jsnum::fromString(name).value >= 0) {
    Type* restType = getElementTypeOfSliceOfTupleType(t, t->target()->asTupleType()->fixedLength, 0 /*endSkipCount*/,
                                                      false /*writing*/, true /*noReductions*/);
    if (restType != nullptr) {
      return restType;
    }
  }
  std::span<IndexInfo* const> indexInfos = getIndexInfosOfStructuredType(t);
  if (indexInfos.empty()) {
    return nullptr;
  }
  if (nameType == nullptr) {
    nameType = getStringLiteralType(name);
  }
  IndexInfo* indexInfo = findApplicableIndexInfo(indexInfos, nameType);
  if (indexInfo == nullptr) {
    return nullptr;
  }
  return indexInfo->valueType;
}

void Checker::appendContextualPropertyTypeConstituent(std::vector<Type*>& types, Type* t) {
  // any doesn't provide any contextual information but could spoil the overall result by nullifying contextual
  // information provided by other intersection constituents so it gets replaced with `unknown` as `T & unknown` is just
  // `T` and all types computed based on the contextual information provided by other constituens are still assignable
  // to any
  if (t == nullptr) {
    return;
  }
  types.push_back(core::hasFlag(t->flags, TypeFlags::Any) ? unknownType_ : t);
}

Type* Checker::getWidenedLiteralLikeTypeForContextualType(Type* t, Type* contextualType) {
  if (!isLiteralOfContextualType(t, contextualType)) {
    t = getWidenedLiteralType(t);
    if (core::hasFlag(t->flags, TypeFlags::UniqueESSymbol)) {
      t = esSymbolType_;
    }
  }
  return getRegularTypeOfLiteralType(t);
}

Type* Checker::getWidenedLiteralLikeTypeForContextualReturnTypeIfNeeded(Type* t, Type* contextualSignatureReturnType,
                                                                        bool isAsync) {
  if (t != nullptr && isUnitType(t)) {
    Type* contextualType = nullptr;
    if (contextualSignatureReturnType != nullptr) {
      contextualType =
          isAsync ? getPromisedTypeOfPromise(contextualSignatureReturnType) : contextualSignatureReturnType;
    }
    t = getWidenedLiteralLikeTypeForContextualType(t, contextualType);
  }
  return t;
}

Type* Checker::getWidenedLiteralLikeTypeForContextualIterationTypeIfNeeded(Type* t, Type* contextualSignatureReturnType,
                                                                           IterationTypeKind kind,
                                                                           bool isAsyncGenerator) {
  if (t != nullptr && isUnitType(t)) {
    Type* contextualType = nullptr;
    if (contextualSignatureReturnType != nullptr) {
      contextualType =
          getIterationTypeOfGeneratorFunctionReturnType(kind, contextualSignatureReturnType, isAsyncGenerator);
    }
    t = getWidenedLiteralLikeTypeForContextualType(t, contextualType);
  }
  return t;
}

Type* Checker::createGeneratorType(Type* yieldType, Type* returnType, Type* nextType, bool isAsyncGenerator) {
  const IterationTypesResolver& resolver =
      isAsyncGenerator ? asyncIterationTypesResolver() : syncIterationTypesResolver();
  Type* globalGeneratorType = getGlobalTypeCached(resolver.generatorTypeName, 3, false);
  Type* resolvedYield = resolveIterationType(resolver, yieldType, nullptr /*errorNode*/);
  yieldType = resolvedYield != nullptr ? resolvedYield : unknownType_;
  Type* resolvedReturn = resolveIterationType(resolver, returnType, nullptr /*errorNode*/);
  returnType = resolvedReturn != nullptr ? resolvedReturn : unknownType_;
  Type* args[] = {yieldType, returnType, nextType};
  if (globalGeneratorType == emptyGenericType_) {
    // Fall back to the global IterableIterator type.
    Type* globalIterableIteratorType = getGlobalTypeCached(resolver.iterableIteratorTypeName, 3, false);
    if (globalIterableIteratorType != emptyGenericType_) {
      return createTypeFromGenericGlobalType(globalIterableIteratorType, args);
    }
    // The global Generator type doesn't exist, so report an error
    getGlobalTypeCached(resolver.iterableIteratorTypeName, 3, true);
    return emptyObjectType_;
  }
  return createTypeFromGenericGlobalType(globalGeneratorType, args);
}

bool Checker::isLiteralOfContextualType(Type* candidateType, Type* contextualType) {
  if (contextualType == nullptr) {
    return false;
  }
  if (core::hasFlag(contextualType->flags, TypeFlags::UnionOrIntersection)) {
    return std::ranges::any_of(contextualType->types(),
                               [&](Type* m) { return isLiteralOfContextualType(candidateType, m); });
  }
  if (core::hasFlag(contextualType->flags, TypeFlags::InstantiableNonPrimitive)) {
    // If the contextual type is a type variable constrained to a primitive type, consider
    // this a literal context for literals of that primitive type. For example, given a
    // type parameter 'T extends string', infer string literal types for T.
    Type* constraint = getBaseConstraintOfType(contextualType);
    if (constraint == nullptr) {
      constraint = unknownType_;
    }
    return (maybeTypeOfKind(constraint, TypeFlags::String) &&
            maybeTypeOfKind(candidateType, TypeFlags::StringLiteral)) ||
           (maybeTypeOfKind(constraint, TypeFlags::Number) &&
            maybeTypeOfKind(candidateType, TypeFlags::NumberLiteral)) ||
           (maybeTypeOfKind(constraint, TypeFlags::BigInt) &&
            maybeTypeOfKind(candidateType, TypeFlags::BigIntLiteral)) ||
           (maybeTypeOfKind(constraint, TypeFlags::ESSymbol) &&
            maybeTypeOfKind(candidateType, TypeFlags::UniqueESSymbol)) ||
           isLiteralOfContextualType(candidateType, constraint);
  }
  return (core::hasFlag(contextualType->flags, TypeFlags::StringLiteral | TypeFlags::Index |
                                                   TypeFlags::TemplateLiteral | TypeFlags::StringMapping) &&
          maybeTypeOfKind(candidateType, TypeFlags::StringLiteral)) ||
         (core::hasFlag(contextualType->flags, TypeFlags::NumberLiteral) &&
          maybeTypeOfKind(candidateType, TypeFlags::NumberLiteral)) ||
         (core::hasFlag(contextualType->flags, TypeFlags::BigIntLiteral) &&
          maybeTypeOfKind(candidateType, TypeFlags::BigIntLiteral)) ||
         (core::hasFlag(contextualType->flags, TypeFlags::BooleanLiteral) &&
          maybeTypeOfKind(candidateType, TypeFlags::BooleanLiteral)) ||
         (core::hasFlag(contextualType->flags, TypeFlags::UniqueESSymbol) &&
          maybeTypeOfKind(candidateType, TypeFlags::UniqueESSymbol));
}

bool Checker::isConstContext(ast::Node* node) {
  ast::Node* parent = node->parent;
  if (parent == nullptr) {
    return false;
  }
  if (ast::isConstAssertion(parent) || isInlineImportAttributes(node) ||
      (isValidConstAssertionArgument(node) && isConstTypeVariable(getContextualType(node, ContextFlags::None), 0))) {
    return true;
  }
  if (ast::isParenthesizedExpression(parent) || parent->kind == ast::Kind::ArrayLiteralExpression ||
      parent->kind == ast::Kind::SpreadElement) {
    return isConstContext(parent);
  }
  if (ast::isPropertyAssignment(parent) || ast::isShorthandPropertyAssignment(parent) ||
      parent->kind == ast::Kind::TemplateSpan) {
    return isConstContext(parent->parent);
  }
  return false;
}

bool Checker::isInlineImportAttributes(ast::Node* node) {
  if (!ast::isObjectLiteralExpression(node) || !ast::isPropertyAssignment(node->parent) ||
      node->parent->initializer() != node) {
    return false;
  }
  ast::Node* property = node->parent;
  if ((!ast::isIdentifier(property->name()) && !ast::isStringLiteralLike(property->name())) ||
      property->name()->text() != "with") {
    return false;
  }
  ast::Node* options = property->parent;
  if (!ast::isObjectLiteralExpression(options)) {
    return false;
  }
  ast::Node* importCall = ast::findAncestor(options, [](ast::Node* n) { return ast::isImportCall(n); });
  return importCall != nullptr && importCall->arguments().size() > 1 &&
         ast::skipParentheses(importCall->arguments()[1]) == options;
}

namespace {

bool isConstEnumOrConstEnumOnlyModule(ast::Symbol* s) {
  return s != nullptr && core::hasFlag(s->flags(), ast::SymbolFlags::ConstEnum | ast::SymbolFlags::ConstEnumOnlyModule);
}

bool isExportOrExportExpression(ast::Node* location) {
  return ast::findAncestor(location, [](ast::Node* n) {
           ast::Node* parent = n->parent;
           if (parent != nullptr) {
             if (ast::isExportAssignment(parent)) {
               return parent->expression() == n && ast::isEntityNameExpression(n);
             }
             if (ast::isExportSpecifier(parent)) {
               return parent->name() == n || parent->propertyName() == n;
             }
           }
           return false;
         }) != nullptr;
}

bool isPartOfImportEqualsModuleReference(ast::Node* location) {
  ast::Node* importEquals = ast::findAncestor(location, [](ast::Node* n) { return ast::isImportEqualsDeclaration(n); });
  if (importEquals == nullptr) {
    return false;
  }
  ast::Node* moduleRef = importEquals->asImportEqualsDeclaration()->moduleReference;
  for (ast::Node* node = location; node != nullptr && node != importEquals; node = node->parent) {
    if (node == moduleRef) {
      return true;
    }
  }
  return false;
}

}  // namespace

bool shouldMarkIdentifierAliasReferenced(ast::Node* node) {
  ast::Node* parent = node->parent;
  if (parent != nullptr) {
    if (ast::isPropertyAccessExpression(parent) && parent->expression() == node) {
      return false;
    }
    if (ast::isExportSpecifier(parent) && parent->asExportSpecifier()->isTypeOnly) {
      return false;
    }
    if (parent->parent != nullptr) {
      ast::Node* greatGrandparent = parent->parent->parent;
      if (greatGrandparent != nullptr && ast::isExportDeclaration(greatGrandparent) &&
          greatGrandparent->asExportDeclaration()->isTypeOnly) {
        return false;
      }
    }
  }
  return true;
}

void Checker::markLinkedReferences(ast::Node* location, ReferenceHint hint, ast::Symbol* propSymbol, Type* parentType) {
  if (!canCollectSymbolAliasAccessibilityData_) {
    return;
  }
  if (core::hasFlag(location->flags, ast::NodeFlags::Ambient) && !ast::isPropertySignatureDeclaration(location) &&
      !ast::isPropertyDeclaration(location)) {
    return;
  }
  switch (hint) {
    case ReferenceHint::Identifier:
      markIdentifierAliasReferenced(location);
      break;
    case ReferenceHint::Property:
      markPropertyAliasReferenced(location, propSymbol, parentType);
      break;
    case ReferenceHint::ExportAssignment:
      markExportAssignmentAliasReferenced(location);
      break;
    case ReferenceHint::ExportImportEquals:
      markImportEqualsAliasReferenced(location);
      break;
    case ReferenceHint::ExportSpecifier:
      markExportSpecifierAliasReferenced(location);
      break;
    case ReferenceHint::Decorator:
      markDecoratorAliasReferenced(location);
      break;
    case ReferenceHint::Jsx:
      markJsxAliasReferenced(location);
      break;
    case ReferenceHint::Unspecified: {
      if (core::hasFlag(location->flags, ast::NodeFlags::InWithStatement)) {
        // Semantic questions cannot be answered within a with block.
        return;
      }
      if (ast::isJsxTagName(location) && isJsxIntrinsicTagName(location)) {
        return;  // Built-in JSX tag names are expressions but not references.
      }
      if (ast::isIdentifier(location)) {
        // A shorthand property with an object-assignment initializer outside a destructuring assignment is checked
        // through its initializer only; resolving its name would report a spurious diagnostic.
        if (ast::Node* parent = location->parent;
            ast::isShorthandPropertyAssignment(parent) && parent->name() == location &&
            parent->asShorthandPropertyAssignment()->objectAssignmentInitializer != nullptr &&
            !ast::isAssignmentTarget(parent->parent)) {
          return;
        }
        static constexpr std::array<bool (*)(const ast::Node*), 5> ancestorKinds = {
            ast::isMetaProperty, ast::isDecorator, ast::isForInOrOfStatement, ast::isComputedPropertyName,
            ast::isHeritageClause};
        std::vector<ast::Node*> res = ast::findManyAncestors(location, ancestorKinds);
        ast::Node* metaProperty = res[0];
        ast::Node* decorator = res[1];
        ast::Node* forNode = res[2];
        ast::Node* computedName = res[3];
        ast::Node* heritageClause = res[4];
        if (metaProperty != nullptr) {
          return;  // Identifiers in meta properties are expressions but are never resolved.
        }
        if (decorator != nullptr) {
          // A decorator on a node that cannot be decorated is never resolved by checking.
          ast::Node* decorated = decorator->parent;
          if (decorated != nullptr &&
              !ast::nodeCanBeDecorated(legacyDecorators_, decorated, decorated->parent, decorated->parent->parent)) {
            return;
          }
        }
        // The right side of a for-in or for-of whose initializer is an empty variable declaration list (a grammar
        // error) is never checked.
        if (forNode != nullptr) {
          ast::Node* initializer = forNode->asForInOrOfStatement()->initializer;
          ast::Node* expression = forNode->asForInOrOfStatement()->expression;
          if (ast::isVariableDeclarationList(initializer) &&
              initializer->asVariableDeclarationList()->declarations->nodes.empty() && expression != nullptr &&
              (location == expression || ast::isNodeDescendantOf(location, expression))) {
            return;
          }
        }
        if (computedName != nullptr && isInvalidComputedPropertyName(computedName)) {
          return;
        }
        if (heritageClause != nullptr) {
          // An interface's extends clause is not an expression and is unchecked.
          if (ast::isInterfaceDeclaration(heritageClause->parent)) {
            return;
          }
          // Only a class's first extends type is resolved as a value; any other is a grammar error.
          if (ast::isClassLike(heritageClause->parent) &&
              heritageClause->asHeritageClause()->token == ast::Kind::ExtendsKeyword) {
            if (ast::Node* firstExtends = ast::getClassExtendsHeritageElement(heritageClause->parent);
                firstExtends != nullptr && location != firstExtends &&
                !ast::isNodeDescendantOf(location, firstExtends)) {
              return;
            }
          }
        }
        // Identifiers in expression contexts are emitted, so the aliases they reference are marked. Some other
        // identifiers count too, such as `a` in `b = {a}` or `q` in `import r = q`.
        if ((ast::isExpressionNode(location) || ast::isShorthandPropertyAssignment(location->parent)) &&
            shouldMarkIdentifierAliasReferenced(location)) {
          if (ast::isPropertyAccessOrQualifiedName(location->parent)) {
            ast::Node* left = ast::isPropertyAccessExpression(location->parent)
                                  ? location->parent->expression()
                                  : location->parent->asQualifiedName()->left;
            if (left != location) {
              return;  // Only the left side is marked; the right is a property lookup.
            }
          }
          markIdentifierAliasReferenced(location);
          return;
        }
      }
      if (ast::isPropertyAccessOrQualifiedName(location)) {
        ast::Node* topProp = location;
        while (ast::isPropertyAccessOrQualifiedName(topProp)) {
          // Names in an import type's qualifier are exports of the imported module, not references to imports.
          if (ast::isPartOfTypeNode(topProp) || isImportTypeQualifierPart(topProp) != nullptr) {
            return;
          }
          topProp = topProp->parent;
        }
        markPropertyAliasReferenced(location, nullptr, nullptr);
        return;
      }
      if (ast::isExportAssignment(location)) {
        markExportAssignmentAliasReferenced(location);
        return;
      }
      if (ast::isJsxOpeningLikeElement(location) || ast::isJsxOpeningFragment(location)) {
        markJsxAliasReferenced(location);
        return;
      }
      if (ast::isImportEqualsDeclaration(location)) {
        if (ast::isInternalModuleImportEqualsDeclaration(location) ||
            checkExternalImportOrExportDeclaration(location)) {
          markImportEqualsAliasReferenced(location);
        }
        return;
      }
      if (ast::isExportSpecifier(location)) {
        markExportSpecifierAliasReferenced(location);
        return;
      }
      if (!core::isTrue(compilerOptions_.emitDecoratorMetadata)) {
        return;
      }
      if (!ast::canHaveDecorators(location) || !ast::hasDecorators(location) || location->modifierNodes().empty() ||
          !ast::nodeCanBeDecorated(legacyDecorators_, location, location->parent, location->parent->parent)) {
        return;
      }
      markDecoratorAliasReferenced(location);
      return;
    }
  }
}

void Checker::markIdentifierAliasReferenced(ast::Node* location) {
  if (ast::isThisInTypeQuery(location)) {
    return;
  }
  ast::Symbol* symbol = getResolvedSymbol(location);
  if (symbol != nullptr && symbol != argumentsSymbol_ && symbol != unknownSymbol_) {
    markAliasReferenced(symbol, location);
  }
}

void Checker::markPropertyAliasReferenced(ast::Node* location, ast::Symbol* propSymbol, Type* parentType) {
  if (isPartOfImportEqualsModuleReference(location)) {
    return;
  }
  ast::Node* left =
      ast::isPropertyAccessExpression(location) ? location->expression() : location->asQualifiedName()->left;
  if (ast::isThisIdentifier(left) || !ast::isIdentifier(left)) {
    return;
  }
  ast::Symbol* parentSymbol = getResolvedSymbol(left);
  if (parentSymbol == nullptr || parentSymbol == unknownSymbol_) {
    return;
  }
  if (core::getIsolatedModules(compilerOptions_) ||
      (core::shouldPreserveConstEnums(compilerOptions_) && isExportOrExportExpression(location))) {
    markAliasReferenced(parentSymbol, location);
    return;
  }
  Type* leftType = parentType != nullptr ? parentType : checkExpressionCached(left);
  if (isTypeAny(leftType) || leftType == silentNeverType_) {
    markAliasReferenced(parentSymbol, location);
    return;
  }
  ast::Symbol* prop = propSymbol;
  if (prop == nullptr && parentType == nullptr) {
    ast::Node* right = ast::isPropertyAccessExpression(location) ? location->asPropertyAccessExpression()->name()
                                                                 : location->asQualifiedName()->right;
    AssignmentKind assignmentKind = getAssignmentTargetKind(location);
    Type* apparentType = (assignmentKind != AssignmentKind::None || isMethodAccessForCall(location))
                             ? getApparentType(getWidenedType(leftType))
                             : getApparentType(leftType);
    if (!ast::isPrivateIdentifier(right)) {
      prop = getPropertyOfType(apparentType, right->text());
    }
  }
  if (!(prop != nullptr && (isConstEnumOrConstEnumOnlyModule(prop) ||
                            (core::hasFlag(prop->flags(), ast::SymbolFlags::EnumMember) &&
                             location->parent != nullptr && location->parent->kind == ast::Kind::EnumMember)))) {
    markAliasReferenced(parentSymbol, location);
  }
}

void Checker::markExportAssignmentAliasReferenced(ast::Node* location) {
  ast::Node* id = location->expression();
  if (ast::isIdentifier(id)) {
    ast::Symbol* sym = getExportSymbolOfValueSymbolIfExported(
        resolveEntityName(id, ast::SymbolFlags::All, true /*ignoreErrors*/, true /*dontResolveAlias*/, location));
    if (sym != nullptr) {
      markAliasReferenced(sym, id);
    }
  }
}

void Checker::markJsxAliasReferenced(ast::Node* node) {
  if (getJsxNamespaceContainerForImplicitImport(node) != nullptr) {
    return;
  }
  // The reactNamespace/jsxFactory's root symbol should be marked as 'used' so we don't incorrectly elide its import.
  // And if there is no reactNamespace/jsxFactory's symbol in scope when targeting React emit, we should issue an error.
  const diagnostics::Message* jsxFactoryRefErr =
      compilerOptions_.jsx == core::JsxEmit::React
          ? &diagnostics::This_JSX_tag_requires_0_to_be_in_scope_but_it_could_not_be_found
          : nullptr;
  std::string jsxFactoryNamespace = getJsxNamespace(node);
  ast::Node* jsxFactoryLocation = node;
  if (ast::isJsxOpeningLikeElement(node)) {
    jsxFactoryLocation = node->tagName();
  }
  bool shouldFactoryRefErr =
      compilerOptions_.jsx != core::JsxEmit::Preserve && compilerOptions_.jsx != core::JsxEmit::ReactNative;
  // #38720/60122, allow null as jsxFragmentFactory
  ast::Symbol* jsxFactorySym = nullptr;
  if (!(ast::isJsxOpeningFragment(node) && jsxFactoryNamespace == "null")) {
    ast::SymbolFlags flags = ast::SymbolFlags::Value;
    if (!shouldFactoryRefErr) {
      flags &= ~ast::SymbolFlags::Enum;
    }
    jsxFactorySym =
        resolveName(jsxFactoryLocation, jsxFactoryNamespace, flags, jsxFactoryRefErr, true /*isUse*/, false);
  }
  if (jsxFactorySym != nullptr) {
    // Mark local symbol as referenced here because it might not have been marked
    // if jsx emit was not jsxFactory as there wont be error being emitted
    symbolReferenced(jsxFactorySym, ast::SymbolFlags::All);
    // If react/jsxFactory symbol is alias, mark it as referenced
    if (canCollectSymbolAliasAccessibilityData_ && core::hasFlag(jsxFactorySym->flags(), ast::SymbolFlags::Alias) &&
        getTypeOnlyAliasDeclaration(jsxFactorySym) == nullptr) {
      markAliasSymbolAsReferenced(jsxFactorySym);
    }
  }
  // if JsxFragment, additionally mark jsx pragma as referenced, since `getJsxNamespace` above would have resolved to
  // only the fragment factory if they are distinct
  if (ast::isJsxOpeningFragment(node)) {
    ast::SourceFile* file = ast::getSourceFileOfNode(node);
    ast::Node* entity = getJsxFactoryEntity(file);
    if (entity != nullptr) {
      std::string localJsxNamespace(ast::getFirstIdentifier(entity)->text());
      ast::SymbolFlags flags = ast::SymbolFlags::Value;
      if (!shouldFactoryRefErr) {
        flags &= ~ast::SymbolFlags::Enum;
      }
      resolveName(jsxFactoryLocation, localJsxNamespace, flags, jsxFactoryRefErr, true /*isUse*/, false);
    }
  }
}

void Checker::markImportEqualsAliasReferenced(ast::Node* location) {
  if (ast::hasSyntacticModifier(location, ast::ModifierFlags::Export)) {
    markExportAsReferenced(location);
  }
}

void Checker::markExportSpecifierAliasReferenced(ast::Node* location) {
  ast::Node* exportDecl = location->parent->parent;
  if (exportDecl->asExportDeclaration()->moduleSpecifier == nullptr && !location->asExportSpecifier()->isTypeOnly &&
      !exportDecl->asExportDeclaration()->isTypeOnly) {
    ast::Node* exportedName = location->propertyNameOrName();
    if (exportedName->kind == ast::Kind::StringLiteral) {
      return;
    }
    ast::Symbol* symbol = resolveName(
        exportedName, exportedName->text(),
        ast::SymbolFlags::Value | ast::SymbolFlags::Type | ast::SymbolFlags::Namespace | ast::SymbolFlags::Alias,
        nullptr, true /*isUse*/, false /*excludeGlobals*/);
    if (symbol != nullptr && (symbol == undefinedSymbol_ || symbol == globalThisSymbol_ ||
                              (!symbol->declarations().empty() &&
                               ast::isGlobalSourceFile(getDeclarationContainer(symbol->declarations()[0]))))) {
      return;
    }
    ast::Symbol* target = symbol;
    if (target != nullptr && core::hasFlag(target->flags(), ast::SymbolFlags::Alias)) {
      target = resolveAlias(target);
    }
    if (target == nullptr || core::hasFlag(getSymbolFlags(target), ast::SymbolFlags::Value)) {
      markExportAsReferenced(location);
      markIdentifierAliasReferenced(exportedName);
    }
  }
}

void Checker::checkExternalEmitHelpers(ast::Node* location, ExternalEmitHelpers helpers) {
  if (!core::isTrue(compilerOptions_.importHelpers)) {
    return;
  }
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(location);
  if (!ast::isEffectiveExternalModule(sourceFile, compilerOptions_) ||
      core::hasFlag(location->flags, ast::NodeFlags::Ambient)) {
    return;
  }
  ast::Symbol* helpersModule = resolveHelpersModule(sourceFile, location);
  if (helpersModule == unknownSymbol_) {
    return;
  }
  SourceFileLinks* links = sourceFileLinks_.get(sourceFile);
  if ((links->requestedExternalEmitHelpers & helpers) != helpers) {
    ExternalEmitHelpers uncheckedHelpers = helpers & ~links->requestedExternalEmitHelpers;
    for (auto helper = static_cast<uint32_t>(ExternalEmitHelpers::FirstEmitHelper);
         helper <= static_cast<uint32_t>(ExternalEmitHelpers::LastEmitHelper); helper <<= 1) {
      if (!core::hasFlag(uncheckedHelpers, static_cast<ExternalEmitHelpers>(helper))) {
        continue;
      }
      for (std::string_view name : getHelperNames(static_cast<ExternalEmitHelpers>(helper))) {
        ast::Symbol* symbol =
            resolveSymbol(getSymbol(getExportsOfModule(helpersModule), name, ast::SymbolFlags::Value));
        if (symbol == nullptr) {
          error(
              location,
              diagnostics::
                  This_syntax_requires_an_imported_helper_named_1_which_does_not_exist_in_0_Consider_upgrading_your_version_of_0,
              {std::string(externalHelpersModuleNameText), std::string(name)});
        } else if (core::hasFlag(static_cast<ExternalEmitHelpers>(helper), ExternalEmitHelpers::ClassPrivateFieldGet)) {
          if (!hasSignatureWithArityGreaterThan(symbol, 3)) {
            error(
                location,
                diagnostics::
                    This_syntax_requires_an_imported_helper_named_1_with_2_parameters_which_is_not_compatible_with_the_one_in_0_Consider_upgrading_your_version_of_0,
                {std::string(externalHelpersModuleNameText), std::string(name), "4"});
          }
        } else if (core::hasFlag(static_cast<ExternalEmitHelpers>(helper), ExternalEmitHelpers::ClassPrivateFieldSet)) {
          if (!hasSignatureWithArityGreaterThan(symbol, 4)) {
            error(
                location,
                diagnostics::
                    This_syntax_requires_an_imported_helper_named_1_with_2_parameters_which_is_not_compatible_with_the_one_in_0_Consider_upgrading_your_version_of_0,
                {std::string(externalHelpersModuleNameText), std::string(name), "5"});
          }
        }
        // Go checks the RewriteRelativeImportExtension helper's arity only when a content mapper rewrites runtime
        // extensions. tspp drops content mappers, as tsgo does without --runExternalCode.
      }
    }
  }
  links->requestedExternalEmitHelpers |= helpers;
}

bool Checker::hasSignatureWithArityGreaterThan(ast::Symbol* symbol, int32_t arity) {
  for (Signature* signature : getSignaturesOfSymbol(symbol)) {
    if (getParameterCount(signature) > arity) {
      return true;
    }
  }
  return false;
}

std::vector<std::string_view> Checker::getHelperNames(ExternalEmitHelpers helper) {
  switch (helper) {
    case ExternalEmitHelpers::Rest:
      return {"__rest"};
    case ExternalEmitHelpers::Decorate:
      if (legacyDecorators_) {
        return {"__decorate"};
      }
      return {"__esDecorate", "__runInitializers"};
    case ExternalEmitHelpers::Metadata:
      return {"__metadata"};
    case ExternalEmitHelpers::Param:
      return {"__param"};
    case ExternalEmitHelpers::Awaiter:
      return {"__awaiter"};
    case ExternalEmitHelpers::Await:
      return {"__await"};
    case ExternalEmitHelpers::AsyncGenerator:
      return {"__asyncGenerator"};
    case ExternalEmitHelpers::AsyncDelegator:
      return {"__asyncDelegator"};
    case ExternalEmitHelpers::AsyncValues:
      return {"__asyncValues"};
    case ExternalEmitHelpers::ExportStar:
      return {"__exportStar"};
    case ExternalEmitHelpers::ImportStar:
      return {"__importStar"};
    case ExternalEmitHelpers::ImportDefault:
      return {"__importDefault"};
    case ExternalEmitHelpers::MakeTemplateObject:
      return {"__makeTemplateObject"};
    case ExternalEmitHelpers::ClassPrivateFieldGet:
      return {"__classPrivateFieldGet"};
    case ExternalEmitHelpers::ClassPrivateFieldSet:
      return {"__classPrivateFieldSet"};
    case ExternalEmitHelpers::ClassPrivateFieldIn:
      return {"__classPrivateFieldIn"};
    case ExternalEmitHelpers::SetFunctionName:
      return {"__setFunctionName"};
    case ExternalEmitHelpers::PropKey:
      return {"__propKey"};
    case ExternalEmitHelpers::AddDisposableResourceAndDisposeResources:
      return {"__addDisposableResource", "__disposeResources"};
    case ExternalEmitHelpers::RewriteRelativeImportExtension:
      return {"__rewriteRelativeImportExtension"};
    default:
      core::fatal("Unrecognized helper");
  }
}

ast::Symbol* Checker::resolveHelpersModule(ast::SourceFile* file, ast::Node* errorNode) {
  SourceFileLinks* links = sourceFileLinks_.get(file);
  if (links->externalHelpersModule == nullptr) {
    ast::Node* location = program_.getImportHelpersImportSpecifier(file->parseOptions.pathKey);
    ast::Symbol* helpersModule =
        resolveExternalModule(location, externalHelpersModuleNameText,
                              &diagnostics::This_syntax_requires_an_imported_helper_but_module_0_cannot_be_found,
                              errorNode, false /*isForAugmentation*/, nullptr /*importAttributesType*/);
    if (helpersModule == nullptr) {
      helpersModule = unknownSymbol_;
    }
    links->externalHelpersModule = helpersModule;
  }
  return links->externalHelpersModule;
}

void Checker::markDecoratorAliasReferenced(ast::Node* node) {
  if (!core::isTrue(compilerOptions_.emitDecoratorMetadata)) {
    return;
  }
  ast::Node* firstDecorator = nullptr;
  for (ast::Node* modifier : node->modifierNodes()) {
    if (ast::isDecorator(modifier)) {
      firstDecorator = modifier;
      break;
    }
  }
  if (firstDecorator == nullptr) {
    return;
  }
  checkExternalEmitHelpers(firstDecorator, ExternalEmitHelpers::Metadata);
  // we only need to perform these checks if we are emitting serialized type metadata for the target of a decorator.
  switch (node->kind) {
    case ast::Kind::ClassDeclaration:
      if (ast::Node* ctor = ast::getFirstConstructorWithBody(node); ctor != nullptr) {
        for (ast::Node* p : ctor->parameters()) {
          markDecoratorMedataDataTypeNodeAsReferenced(getParameterTypeNodeForDecoratorCheck(p));
        }
      }
      break;
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor: {
      ast::Kind otherKind = node->kind == ast::Kind::SetAccessor ? ast::Kind::GetAccessor : ast::Kind::SetAccessor;
      ast::Node* otherAccessor = ast::getDeclarationOfKind(getSymbolOfDeclaration(node), otherKind);
      ast::Node* annotation = getAnnotatedAccessorTypeNode(node);
      if (annotation == nullptr && otherAccessor != nullptr) {
        annotation = getAnnotatedAccessorTypeNode(otherAccessor);
      }
      markDecoratorMedataDataTypeNodeAsReferenced(annotation);
      break;
    }
    case ast::Kind::MethodDeclaration:
      for (ast::Node* p : node->parameters()) {
        markDecoratorMedataDataTypeNodeAsReferenced(getParameterTypeNodeForDecoratorCheck(p));
      }
      markDecoratorMedataDataTypeNodeAsReferenced(node->type());
      break;
    case ast::Kind::PropertyDeclaration:
      markDecoratorMedataDataTypeNodeAsReferenced(node->type());
      break;
    case ast::Kind::Parameter: {
      markDecoratorMedataDataTypeNodeAsReferenced(getParameterTypeNodeForDecoratorCheck(node));
      ast::Node* containingSignature = node->parent;
      for (ast::Node* p : containingSignature->parameters()) {
        markDecoratorMedataDataTypeNodeAsReferenced(getParameterTypeNodeForDecoratorCheck(p));
      }
      markDecoratorMedataDataTypeNodeAsReferenced(containingSignature->type());
      break;
    }
    default:
      break;
  }
}

ast::Node* Checker::getParameterTypeNodeForDecoratorCheck(ast::Node* node) {
  ast::Node* typeNode = node->type();
  if (node->asParameterDeclaration()->dotDotDotToken != nullptr) {
    return ast::getRestParameterElementType(typeNode);
  }
  return typeNode;
}

void Checker::markDecoratorMedataDataTypeNodeAsReferenced(ast::Node* node) {
  ast::Node* entityName = getEntityNameForDecoratorMetadata(node);
  if (entityName != nullptr && ast::isEntityName(entityName)) {
    markEntityNameOrEntityExpressionAsReference(entityName, true);
  }
}

ast::Node* Checker::getEntityNameForDecoratorMetadata(ast::Node* node) {
  if (node == nullptr) {
    return node;
  }
  switch (node->kind) {
    case ast::Kind::IntersectionType:
      return getEntityNameForDecoratorMetadataFromTypeList(node->asIntersectionTypeNode()->types->nodes);
    case ast::Kind::UnionType:
      return getEntityNameForDecoratorMetadataFromTypeList(node->asUnionTypeNode()->types->nodes);
    case ast::Kind::ConditionalType: {
      ast::Node* types[] = {node->asConditionalTypeNode()->trueType, node->asConditionalTypeNode()->falseType};
      return getEntityNameForDecoratorMetadataFromTypeList(types);
    }
    case ast::Kind::ParenthesizedType:
      return getEntityNameForDecoratorMetadata(node->asParenthesizedTypeNode()->type);
    case ast::Kind::NamedTupleMember:
      return getEntityNameForDecoratorMetadata(node->asNamedTupleMember()->type);
    case ast::Kind::TypeReference:
      return node->asTypeReferenceNode()->typeName;
    default:
      return nullptr;
  }
}

ast::Node* Checker::getEntityNameForDecoratorMetadataFromTypeList(std::span<ast::Node* const> typeNodes) {
  ast::Node* commonEntityName = nullptr;
  for (ast::Node* typeNode : typeNodes) {
    if (typeNode->kind == ast::Kind::NeverKeyword) {
      continue;  // Always elide `never` from the union/intersection if possible
    }
    if (!strictNullChecks_ && ((typeNode->kind == ast::Kind::LiteralType &&
                                typeNode->asLiteralTypeNode()->literal->kind == ast::Kind::NullKeyword) ||
                               typeNode->kind == ast::Kind::UndefinedKeyword)) {
      continue;  // Elide null and undefined from unions for metadata, just like what we did prior to the
                 // implementation of strict null checks
    }
    ast::Node* individualEntityName = getEntityNameForDecoratorMetadata(typeNode);
    if (individualEntityName == nullptr) {
      // Individual is something like string number
      // So it would be serialized to either that type or object
      // Safe to return here
      return nullptr;
    }
    if (commonEntityName == nullptr) {
      commonEntityName = individualEntityName;
    } else {
      // Note this is in sync with the transformation that happens for type node.
      // Keep this in sync with serializeUnionOrIntersectionType
      // Verify if they refer to same entity and is identifier
      // return undefined if they dont match because we would emit object
      if (!ast::isIdentifier(commonEntityName) || !ast::isIdentifier(individualEntityName) ||
          commonEntityName->text() != individualEntityName->text()) {
        return nullptr;
      }
    }
  }
  return commonEntityName;
}

void Checker::markAliasReferenced(ast::Symbol* symbol, ast::Node* location) {
  if (!canCollectSymbolAliasAccessibilityData_) {
    return;
  }
  if (ast::isNonLocalAlias(symbol, ast::SymbolFlags::Value /*excludes*/) && !isInTypeQuery(location)) {
    ast::Symbol* target = resolveAlias(symbol);
    if (core::hasFlag(getSymbolFlagsEx(symbol, true /*excludeTypeOnlyMeanings*/, false /*excludeLocalMeanings*/),
                      ast::SymbolFlags::Value | ast::SymbolFlags::ExportValue)) {
      if (core::getIsolatedModules(compilerOptions_) ||
          (core::shouldPreserveConstEnums(compilerOptions_) && isExportOrExportExpression(location)) ||
          !isConstEnumOrConstEnumOnlyModule(getExportSymbolOfValueSymbolIfExported(target))) {
        markAliasSymbolAsReferenced(symbol);
      }
    }
  }
}

void Checker::markAliasSymbolAsReferenced(ast::Symbol* symbol) {
  AliasSymbolLinks* links = aliasSymbolLinks_.get(symbol);
  if (!loadField(links->referenced) && !std::atomic_ref(links->referenced).exchange(true, std::memory_order_relaxed)) {
    ast::Node* node = getDeclarationOfAliasSymbol(symbol);
    TSPP_ASSERT(node != nullptr, "Unexpected nil in markAliasSymbolAsReferenced");
    if (ast::isImportEqualsDeclaration(node) &&
        node->asImportEqualsDeclaration()->moduleReference->kind != ast::Kind::ExternalModuleReference) {
      if (core::hasFlag(getSymbolFlags(resolveSymbol(symbol)), ast::SymbolFlags::Value)) {
        ast::Node* left = ast::getFirstIdentifier(node->asImportEqualsDeclaration()->moduleReference);
        markIdentifierAliasReferenced(left);
      }
    }
  }
}

void Checker::markExportAsReferenced(ast::Node* node) {
  ast::Symbol* symbol = getSymbolOfDeclaration(node);
  ast::Symbol* target = resolveAlias(symbol);
  if (target != nullptr) {
    bool markAlias =
        target == unknownSymbol_ ||
        (core::hasFlag(getSymbolFlagsEx(symbol, true /*excludeTypeOnlyMeanings*/, false /*excludeLocalMeanings*/),
                       ast::SymbolFlags::Value) &&
         !isConstEnumOrConstEnumOnlyModule(target));
    if (markAlias) {
      markAliasSymbolAsReferenced(symbol);
    }
  }
}

void Checker::markEntityNameOrEntityExpressionAsReference(ast::Node* typeName, bool forDecoratorMetadata) {
  if (typeName == nullptr) {
    return;
  }
  ast::Node* rootName = ast::getFirstIdentifier(typeName);
  ast::SymbolFlags meaning =
      (typeName->kind == ast::Kind::Identifier ? ast::SymbolFlags::Type : ast::SymbolFlags::Namespace) |
      ast::SymbolFlags::Alias;
  ast::Symbol* rootSymbol = resolveName(rootName, rootName->text(), meaning, nullptr /*nameNotFoundMessage*/,
                                        true /*isUse*/, false /*excludeGlobals*/);
  if (rootSymbol != nullptr && core::hasFlag(rootSymbol->flags(), ast::SymbolFlags::Alias)) {
    if (canCollectSymbolAliasAccessibilityData_ && symbolIsValue(rootSymbol) &&
        !isConstEnumOrConstEnumOnlyModule(resolveAlias(rootSymbol)) &&
        getTypeOnlyAliasDeclaration(rootSymbol) == nullptr) {
      markAliasSymbolAsReferenced(rootSymbol);
    } else if (forDecoratorMetadata && core::getIsolatedModules(compilerOptions_) &&
               core::getEmitModuleKind(compilerOptions_) >= core::ModuleKind::ES2015 && !symbolIsValue(rootSymbol) &&
               !std::ranges::any_of(rootSymbol->declarations(),
                                    [](ast::Node* d) { return ast::isTypeOnlyImportOrExportDeclaration(d); })) {
      ast::DiagnosticPtr diag = error(
          typeName,
          diagnostics::
              A_type_referenced_in_a_decorated_signature_must_be_imported_with_import_type_or_a_namespace_import_when_isolatedModules_and_emitDecoratorMetadata_are_enabled);
      ast::Node* aliasDeclaration = nullptr;
      for (ast::Node* decl : rootSymbol->declarations()) {
        if (ast::isAliasSymbolDeclaration(decl)) {
          aliasDeclaration = decl;
          break;
        }
      }
      if (aliasDeclaration != nullptr) {
        diag->addRelatedInfo(newDiagnosticForNode(aliasDeclaration, diagnostics::X_0_was_imported_here,
                                                  {std::string(rootName->text())}));
      }
    }
  }
}

}  // namespace tspp::checker

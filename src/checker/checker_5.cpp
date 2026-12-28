// Port of tsc/internal/checker/checker.go, part 5: type instantiation (instantiateType and the functions it calls,
// checker.go ~21380..~23700) and the mapper helpers that need the checker (mapper.go).
//
// Functions appear in Go's order so subsequent slices slot in cleanly.

#include <algorithm>
#include <array>
#include <string>
#include <vector>

#include "ast/ast.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "diagnostics/messages.gen.hpp"

namespace tspp::checker {

namespace diag = diagnostics;

// mapper.go

Type* getMappedType(Checker& c, Type* t, TypeMapper* mapper) {
  return mapper->map(c, getNonDistributedTypeParameter(t));
}

TypeMapper* Checker::combineTypeMappers(TypeMapper* m1, TypeMapper* m2) {
  if (m1 != nullptr) {
    return newCompositeTypeMapper(arena_, m1, m2);
  }
  return m2;
}

Type* Checker::mapTypeWithCompositeMapper(Type* t, TypeMapper* m1, TypeMapper* m2) {
  if (m1 == nullptr) {
    return getMappedType(*this, t, m2);
  }
  Type* t1 = getMappedType(*this, t, m1);
  if (t1 != t) {
    return instantiateType(t1, m2);
  }
  return getMappedType(*this, t, m2);
}

// checker.go

TypePredicate* Checker::getTypePredicateFromBody(ast::Node* fn) {
  switch (fn->kind) {
    case ast::Kind::Constructor:
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
      return nullptr;
    default:
      break;
  }
  ast::FunctionFlags functionFlags = ast::getFunctionFlags(fn);
  if (functionFlags != ast::FunctionFlags::Normal) {
    return nullptr;
  }
  // Only attempt to infer a type predicate if there's exactly one return.
  ast::Node* singleReturn = nullptr;
  ast::Node* body = fn->body();
  if (body != nullptr && !ast::isBlock(body)) {
    // arrow function
    singleReturn = body;
  } else {
    bool bailedEarly = ast::forEachReturnStatement(body, [&](ast::Node* returnStatement) {
      if (singleReturn != nullptr || returnStatement->expression() == nullptr) {
        return true;
      }
      singleReturn = returnStatement->expression();
      return false;
    });
    if (bailedEarly || singleReturn == nullptr || functionHasImplicitReturn(fn)) {
      return nullptr;
    }
  }
  return checkIfExpressionRefinesAnyParameter(fn, singleReturn);
}

TypePredicate* Checker::checkIfExpressionRefinesAnyParameter(ast::Node* fn, ast::Node* expr) {
  expr = ast::skipParentheses(expr);
  Type* returnType = checkExpressionCached(expr);
  if (!core::hasFlag(returnType->flags, TypeFlags::Boolean)) {
    return nullptr;
  }
  auto parameters = fn->parameters();
  for (size_t i = 0; i < parameters.size(); ++i) {
    ast::Node* param = parameters[i];
    Type* initType = getTypeOfSymbol(ast::nodeSymbol(param));
    if (initType == nullptr || core::hasFlag(initType->flags, TypeFlags::Boolean) ||
        !ast::isIdentifier(param->name()) || isSymbolAssigned(ast::nodeSymbol(param)) || isRestParameter(param)) {
      // Refining "x: boolean" to "x is true" or "x is false" isn't useful.
      continue;
    }
    if (Type* trueType = checkIfExpressionRefinesParameter(fn, expr, param, initType); trueType != nullptr) {
      return newTypePredicate(TypePredicateKind::Identifier, param->name()->text(), static_cast<int32_t>(i), trueType);
    }
  }
  return nullptr;
}

Type* Checker::checkIfExpressionRefinesParameter(ast::Node* fn, ast::Node* expr, ast::Node* param, Type* initType) {
  ast::FlowNode* antecedent = getFlowNodeOfNode(expr);
  if (antecedent == nullptr && ast::isReturnStatement(expr->parent)) {
    antecedent = getFlowNodeOfNode(expr->parent);
  }
  if (antecedent == nullptr) {
    antecedent = arena_.make<ast::FlowNode>();
    antecedent->flags = ast::FlowFlags::Start;
  }
  ast::FlowNode* trueCondition = arena_.make<ast::FlowNode>();
  trueCondition->flags = ast::FlowFlags::TrueCondition;
  trueCondition->node = expr;
  trueCondition->antecedent = antecedent;
  Type* trueType = getFlowTypeOfReferenceEx(param->name(), initType, initType, fn, trueCondition);
  if (trueType == initType) {
    return nullptr;
  }
  // "x is T" means that x is T if and only if it returns true. If it returns false then x is not T.
  // This means that if the function is called with an argument of type trueType, there can't be anything left in the
  // `else` branch. It must reduce to `never`.
  ast::FlowNode* falseCondition = arena_.make<ast::FlowNode>();
  falseCondition->flags = ast::FlowFlags::FalseCondition;
  falseCondition->node = expr;
  falseCondition->antecedent = antecedent;
  Type* falseSubtype = getReducedType(getFlowTypeOfReferenceEx(param->name(), initType, trueType, fn, falseCondition));
  if (core::hasFlag(falseSubtype->flags, TypeFlags::Never)) {
    return trueType;
  }
  return nullptr;
}

Type* Checker::addOptionalTypeMarker(Type* t) {
  if (strictNullChecks_) {
    std::array<Type*, 2> types{t, optionalType_};
    return getUnionType(types);
  }
  return t;
}

Signature* Checker::instantiateSignature(Signature* sig, TypeMapper* m) {
  return instantiateSignatureEx(sig, m, false /*eraseTypeParameters*/);
}

Signature* Checker::instantiateSignatureEx(Signature* sig, TypeMapper* m, bool eraseTypeParameters) {
  std::vector<Type*> freshTypeParameters;
  std::span<Type* const> sigTypeParams = signatureTypeParameters(sig);
  if (!sigTypeParams.empty() && !eraseTypeParameters) {
    // First create a fresh set of type parameters, then include a mapping from the old to the
    // new type parameters in the mapper function. Finally store this mapper in the new type
    // parameters such that we can use it when instantiating constraints.
    for (Type* tp : sigTypeParams) {
      freshTypeParameters.push_back(cloneTypeParameter(tp));
    }
    m = combineTypeMappers(newTypeMapper(arena_, sigTypeParams, freshTypeParameters), m);
    for (Type* tp : freshTypeParameters) {
      tp->asTypeParameter()->mapper = m;
    }
  }
  // Don't compute resolvedReturnType and resolvedTypePredicate now,
  // because using `mapper` now could trigger inferences to become fixed. (See `createInferenceContext`.)
  // See GH#17600.
  Signature* result = newSignature(
      sig->flags & SignatureFlags::PropagatingFlags, sig->declaration, arena_.copyArray<Type*>(freshTypeParameters),
      instantiateSymbol(signatureThisParameter(sig), m), instantiateSymbols(sig->parameters, m),
      nullptr /*resolvedReturnType*/, nullptr /*resolvedTypePredicate*/, sig->minArgumentCount);
  result->target = sig;
  result->mapper = m;
  return result;
}

IndexInfo* Checker::instantiateIndexInfo(IndexInfo* info, TypeMapper* m) {
  Type* newValueType = instantiateType(info->valueType, m);
  if (newValueType == info->valueType) {
    return info;
  }
  return newIndexInfo(info->keyType, newValueType, info->isReadonly, info->declaration, info->components);
}

ast::SymbolTable* Checker::createInstantiatedSymbolTable(std::span<ast::Symbol* const> symbols, TypeMapper* m) {
  if (symbols.empty()) {
    return nullptr;
  }
  ast::SymbolTable* result = ast::newSymbolTable(arena_);
  for (ast::Symbol* symbol : symbols) {
    result->set(arena_, symbol->name(), instantiateSymbol(symbol, m));
  }
  return result;
}

Type* Checker::instantiateTypeWithAlias(Type* t, TypeMapper* m, TypeAlias* alias) {
  // Check for type variables in the alias, so things like `type Brand<T> = number & {}` can potentially be copied
  // with new alias type args, despite them being unreferenced. This is the behavior most people using aliases
  // expect, and prevents the cache from leaking type parameters outside their scope of validity.
  if (t == nullptr || m == nullptr) {
    return t;
  }
  if (!couldContainTypeVariables(t) &&
      !(t->alias != nullptr && !t->alias->typeArguments.empty() &&
        std::ranges::any_of(t->alias->typeArguments, [this](Type* a) { return couldContainTypeVariables(a); }))) {
    return t;
  }
  if (instantiationStack_.size() == 100 || instantiationCount_ >= 5'000'000) {
    TSPP_CENSUS_RECORD(InstantiationLimit);
    noteOrderDependence();
    // We have reached 100 recursive type instantiations, or 5M type instantiations caused by the same statement
    // or expression. There is a very high likelihood we're dealing with a combination of infinite generic types
    // that perpetually generate new type identities, so we stop the recursion here by yielding the error type.
    std::vector<std::string> circularTypeNames = getCircularTypeNames();
    if (circularTypeNames.size() == 1) {
      error(currentNode_, diag::Instantiations_of_type_0_appear_infinitely_circular, {circularTypeNames[0]});
    } else if (circularTypeNames.size() > 1) {
      std::string list;
      for (const std::string& name : circularTypeNames) {
        if (!list.empty()) {
          list += ", ";
        }
        list += "'" + name + "'";
      }
      error(currentNode_, diag::Instantiations_of_the_following_types_appear_infinitely_circular_Colon_0, {list});
    } else {
      error(currentNode_, diag::Type_instantiation_is_excessively_deep_and_possibly_infinite);
    }
    return errorType_;
  }
  int32_t index = findActiveMapper(m);
  CacheHashKey key;
  if (index == -1) {
    // A newly pushed mapper has an empty cache, and the result is not cached below.
    pushActiveMapper(m);
  } else {
    key = getActiveMapperCacheKey(t, alias);
    auto& cache = activeTypeMappersCaches_[static_cast<size_t>(index)];
    if (auto it = cache.find(key); it != cache.end()) {
      return it->second;
    }
  }
  totalInstantiationCount_++;
  instantiationCount_++;
  instantiationStack_.push_back(t);
  Type* result = instantiateTypeWorker(t, m, alias);
  if (index == -1) {
    popActiveMapper();
  } else {
    activeTypeMappersCaches_[static_cast<size_t>(index)][key] = result;
  }
  instantiationStack_.pop_back();
  return result;
}

// Without an alias the key is just the type ID, which avoids hashing. Hashed keys have
// a nonzero high half with overwhelming probability, so the two kinds do not collide.
CacheHashKey getActiveMapperCacheKey(Type* t, TypeAlias* alias) {
  if (alias == nullptr) {
    return CacheHashKey{.lo = t->id};
  }
  KeyBuilder b;
  b.writeType(t);
  b.writeAlias(alias);
  return b.hash();
}

std::vector<std::string> Checker::getCircularTypeNames() {
  ankerl::unordered_dense::map<Type*, int> typeCounts;
  std::vector<std::string> circularTypeNames;
  for (Type* t : instantiationStack_) {
    if (++typeCounts[t] == 3) {
      ast::Symbol* symbol = t->symbol;
      if (t->alias != nullptr) {
        symbol = t->alias->symbol;
      }
      if (symbol != nullptr && !symbol->name().empty() && symbol->name()[0] != '\xFE') {
        if (std::string name = symbolToString(symbol);
            std::ranges::find(circularTypeNames, name) == circularTypeNames.end()) {
          circularTypeNames.push_back(std::move(name));
        }
      }
    }
  }
  return circularTypeNames;
}

void Checker::pushActiveMapper(TypeMapper* mapper) {
  activeMappers_.push_back(mapper);
  // A cache left over from popActiveMapper is reused.
  if (activeTypeMappersCaches_.size() < activeMappers_.size()) {
    activeTypeMappersCaches_.emplace_back();
  }
}

void Checker::popActiveMapper() {
  activeMappers_.pop_back();
  // A single large tuple can leave thousands of buckets at this depth. Clearing
  // them on each subsequent small instantiation costs more than the lookups.
  auto& cache = activeTypeMappersCaches_[activeMappers_.size()];
  size_t used = cache.size();
  cache.clear();
  if (used != 0 && cache.bucket_count() > 256 && used < cache.bucket_count() / 16) {
    cache.rehash(used);
  }
}

int32_t Checker::findActiveMapper(TypeMapper* mapper) {
  for (size_t i = activeMappers_.size(); i-- > 0;) {
    if (activeMappers_[i] == mapper) {
      return static_cast<int32_t>(i);
    }
  }
  return -1;
}

void Checker::clearActiveMapperCaches() {
  activeMapperCacheClears_++;
  for (size_t i = 0; i < activeMappers_.size(); ++i) {
    activeTypeMappersCaches_[i].clear();
  }
}

// Return true if the given type could possibly reference a type parameter for which
// we perform type inference (i.e. a type parameter of a generic function). We cache
// results for union and intersection types for performance reasons.
bool Checker::couldContainTypeVariables(Type* t) {
  if (!core::hasFlag(t->flags, TypeFlags::StructuredOrInstantiable)) {
    return false;
  }
  ObjectFlags objectFlags = typeObjectFlags(t);
  if (core::hasFlag(objectFlags, ObjectFlags::CouldContainTypeVariablesComputed)) {
    return core::hasFlag(objectFlags, ObjectFlags::CouldContainTypeVariables);
  }
  bool result = false;
  if (core::hasFlag(t->flags, TypeFlags::Instantiable)) {
    result = true;
  } else if (core::hasFlag(t->flags, TypeFlags::Object) && !isNonGenericTopLevelType(t)) {
    if (core::hasFlag(objectFlags, ObjectFlags::Reference)) {
      result = t->asTypeReference()->node != nullptr ||
               std::ranges::any_of(getTypeArguments(t), [this](Type* a) { return couldContainTypeVariables(a); });
    }
    if (!result && core::hasFlag(objectFlags, ObjectFlags::Anonymous) && t->symbol != nullptr &&
        core::hasFlag(t->symbol->flags(), ast::SymbolFlags::Function | ast::SymbolFlags::Method |
                                              ast::SymbolFlags::Class | ast::SymbolFlags::TypeLiteral |
                                              ast::SymbolFlags::ObjectLiteral) &&
        !t->symbol->declarations().empty() && !isModuleWrapperSymbol(t->symbol)) {
      result = true;
    }
    if (!result &&
        core::hasFlag(objectFlags, ObjectFlags::Mapped | ObjectFlags::ReverseMapped | ObjectFlags::ObjectRestType |
                                       ObjectFlags::InstantiationExpressionType)) {
      result = true;
    }
  } else if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection) &&
             !core::hasFlag(t->flags, TypeFlags::EnumLiteral) && !isNonGenericTopLevelType(t)) {
    result = std::ranges::any_of(t->types(), [this](Type* member) { return couldContainTypeVariables(member); });
  }
  addTypeObjectFlags(t, ObjectFlags::CouldContainTypeVariablesComputed |
                            (result ? ObjectFlags::CouldContainTypeVariables : ObjectFlags::None));
  return result;
}

bool Checker::isNonGenericTopLevelType(Type* t) {
  if (t->alias != nullptr && t->alias->typeArguments.empty()) {
    ast::Node* declaration = ast::getDeclarationOfKind(t->alias->symbol, ast::Kind::TypeAliasDeclaration);
    if (declaration == nullptr) {
      declaration = ast::getDeclarationOfKind(t->alias->symbol, ast::Kind::JSTypeAliasDeclaration);
    }
    if (declaration == nullptr) {
      return false;
    }
    return ast::findAncestorOrQuit(declaration->parent, [](ast::Node* n) {
             switch (n->kind) {
               case ast::Kind::SourceFile:
                 return ast::FindAncestorResult::True;
               case ast::Kind::ModuleDeclaration:
                 return ast::FindAncestorResult::False;
               default:
                 return ast::FindAncestorResult::Quit;
             }
           }) != nullptr;
  }
  return false;
}

Type* Checker::instantiateTypeWorker(Type* t, TypeMapper* m, TypeAlias* alias) {
  TypeFlags flags = t->flags;
  if (core::hasFlag(flags, TypeFlags::TypeParameter)) {
    return getMappedType(*this, t, m);
  }
  if (core::hasFlag(flags, TypeFlags::Object)) {
    ObjectFlags objectFlags = t->objectFlags;
    if (core::hasFlag(objectFlags, ObjectFlags::Reference | ObjectFlags::Anonymous | ObjectFlags::Mapped)) {
      if (core::hasFlag(objectFlags, ObjectFlags::Reference) && t->asTypeReference()->node == nullptr) {
        std::span<Type* const> typeArguments = resolvedTypeArguments(t->asTypeReference());
        // Normalization and the reference cache copy the arguments they keep. Most references fit here,
        // so a cache hit need not leave an argument array in the checker arena.
        std::array<Type*, 8> scratch;
        std::span<Type* const> newTypeArguments = instantiateTypes(typeArguments, m, scratch);
        if (newTypeArguments.data() == typeArguments.data()) {
          return t;
        }
        return createNormalizedTypeReference(t->target(), newTypeArguments);
      }
      if (core::hasFlag(objectFlags, ObjectFlags::ReverseMapped)) {
        return instantiateReverseMappedType(t, m);
      }
      return getObjectTypeInstantiation(t, m, alias);
    }
    return t;
  }
  if (core::hasFlag(flags, TypeFlags::UnionOrIntersection)) {
    Type* source = t;
    if (core::hasFlag(t->flags, TypeFlags::Union)) {
      Type* origin = t->asUnionType()->origin;
      if (origin != nullptr && core::hasFlag(origin->flags, TypeFlags::UnionOrIntersection)) {
        source = origin;
      }
    }
    std::span<Type* const> types = source->types();
    std::span<Type* const> newTypes = instantiateTypes(types, m);
    if (newTypes.data() == types.data() && aliasSymbol(alias) == aliasSymbol(t->alias)) {
      return t;
    }
    if (alias == nullptr) {
      alias = instantiateTypeAlias(t->alias, m);
    }
    if (core::hasFlag(source->flags, TypeFlags::Intersection)) {
      return getIntersectionTypeEx(newTypes, IntersectionFlags::None, alias);
    }
    return getUnionTypeEx(newTypes, UnionReduction::Literal, alias, nullptr /*origin*/);
  }
  if (core::hasFlag(flags, TypeFlags::Index)) {
    return getIndexType(instantiateType(t->asIndexType()->target, m));
  }
  if (core::hasFlag(flags, TypeFlags::IndexedAccess)) {
    if (alias == nullptr) {
      alias = instantiateTypeAlias(t->alias, m);
    }
    IndexedAccessType* d = t->asIndexedAccessType();
    Type* result = getIndexedAccessTypeOrUndefined(instantiateType(d->objectType, m), instantiateType(d->indexType, m),
                                                   d->accessFlags, nullptr /*accessNode*/, alias);
    return result != nullptr ? result : unknownType_;
  }
  if (core::hasFlag(flags, TypeFlags::TemplateLiteral)) {
    TemplateLiteralType* d = t->asTemplateLiteralType();
    return getTemplateLiteralType(d->texts, instantiateTypes(d->types, m));
  }
  if (core::hasFlag(flags, TypeFlags::StringMapping)) {
    return getStringMappingType(t->symbol, instantiateType(t->asStringMappingType()->target, m));
  }
  if (core::hasFlag(flags, TypeFlags::Conditional)) {
    return getConditionalTypeInstantiation(t, combineTypeMappers(t->asConditionalType()->mapper, m),
                                           false /*forConstraint*/, alias);
  }
  if (core::hasFlag(flags, TypeFlags::Substitution)) {
    Type* newBaseType = instantiateType(t->asSubstitutionType()->baseType, m);
    if (isNoInferType(t)) {
      return getNoInferType(newBaseType);
    }
    Type* newConstraint = instantiateType(t->asSubstitutionType()->constraint, m);
    // A substitution type originates in the true branch of a conditional type and can be resolved
    // to just the base type in the same cases as the conditional type resolves to its true branch
    // (because the base type is then known to satisfy the constraint).
    if (core::hasFlag(newBaseType->flags, TypeFlags::TypeVariable) && isGenericType(newConstraint)) {
      return getSubstitutionType(newBaseType, newConstraint);
    }
    if (core::hasFlag(newConstraint->flags, TypeFlags::AnyOrUnknown) ||
        isTypeAssignableTo(getRestrictiveInstantiation(newBaseType), getRestrictiveInstantiation(newConstraint))) {
      return newBaseType;
    }
    if (core::hasFlag(newBaseType->flags, TypeFlags::TypeVariable)) {
      return getSubstitutionType(newBaseType, newConstraint);
    }
    Type* types[] = {newConstraint, newBaseType};
    return getIntersectionType(types);
  }
  return t;
}

// Handles instantiation of the following object types:
// AnonymousType (ObjectFlagsAnonymous|ObjectFlagsSingleSignatureType)
// TypeReference with node != nil (ObjectFlagsReference)
// InstantiationExpressionType (ObjectFlagsInstantiationExpressionType)
// MappedType (ObjectFlagsMapped)
Type* Checker::getObjectTypeInstantiation(Type* t, TypeMapper* m, TypeAlias* alias) {
  ast::Node* declaration = nullptr;
  if (core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {  // Deferred type reference
    declaration = t->asTypeReference()->node;
  } else if (core::hasFlag(t->objectFlags, ObjectFlags::InstantiationExpressionType)) {
    declaration = t->asInstantiationExpressionType()->node;
  } else {
    declaration = t->symbol->declarations()[0];
  }
  TypeNodeLinks* links = typeNodeLinks_.get(declaration);
  Type* target = nullptr;
  if (core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {  // Deferred type reference
    target = tryGetCachedTypeNode(declaration);
  } else if (core::hasFlag(t->objectFlags, ObjectFlags::Instantiated)) {
    target = t->target();
  } else {
    target = t;
  }
  // Store tasks share the node's links: one computes the outer type parameters under the node's claim and publishes
  // them before the flag, so no task reads the flag without the list.
  auto outerComputed = [&] {
    return std::atomic_ref(links->outerTypeParametersComputed).load(std::memory_order_acquire);
  };
  std::span<Type* const> outerTypeParameters;
  if (!outerComputed()) {
    // Computes the list; publish says whether to store it on the node's links.
    auto computeOuter = [&](bool publish) -> std::span<Type* const> {
      if (outerComputed()) {
        return links->outerTypeParameters;
      }
      // The first time an anonymous type is instantiated we compute and store a list of the type
      // parameters that are in scope (and therefore potentially referenced). For type literals that
      // aren't the right hand side of a generic type alias declaration we optimize by reducing the
      // set of type parameters to those that are possibly referenced in the literal.
      std::vector<Type*> typeParameters = getOuterTypeParameters(declaration, true /*includeThisTypes*/);
      if (aliasTypeArguments(target->alias).empty()) {
        if (core::hasFlag(t->objectFlags, ObjectFlags::Reference | ObjectFlags::InstantiationExpressionType)) {
          std::erase_if(typeParameters, [&](Type* tp) { return !isTypeParameterPossiblyReferenced(tp, declaration); });
        } else if (core::hasFlag(target->symbol->flags(), ast::SymbolFlags::Method | ast::SymbolFlags::TypeLiteral)) {
          std::erase_if(typeParameters, [&](Type* tp) {
            return std::ranges::none_of(t->symbol->declarations(),
                                        [&](ast::Node* d) { return isTypeParameterPossiblyReferenced(tp, d); });
          });
        }
      }
      std::span<Type* const> list = arena_.copyArray<Type*>(typeParameters);
      if (publish) {
        links->outerTypeParameters = list;
        std::atomic_ref(links->outerTypeParametersComputed).store(true, std::memory_order_release);
      }
      return list;
    };
    // If waiting for the task computing them would never end, this task uses its own list without storing it.
    outerTypeParameters = shareInstantiationMaps_ ? withClaimOr(
                                                        links->claim, [&] { return computeOuter(true); },
                                                        [&] { return computeOuter(false); })
                                                  : computeOuter(true);
  } else {
    outerTypeParameters = links->outerTypeParameters;
  }
  std::span<Type* const> typeParameters = outerTypeParameters;
  if (typeParameters.empty()) {
    return t;
  }
  // We are instantiating an anonymous type that has one or more type parameters in scope. Apply the
  // mapper to the type parameters to produce the effective list of type arguments, and compute the
  // instantiation cache key from the type IDs of the type arguments.
  std::span<Type*> typeArguments = arena_.makeArray<Type*>(typeParameters.size());
  for (size_t i = 0; i < typeParameters.size(); ++i) {
    typeArguments[i] = mapTypeWithCompositeMapper(typeParameters[i], t->mapper(), m);
  }
  TypeAlias* newAlias = alias;
  if (newAlias == nullptr) {
    newAlias = instantiateTypeAlias(t->alias, m);
  }
  ObjectType* data = target->asObjectType();
  CacheHashKey key =
      getTypeInstantiationKey(typeArguments, newAlias, core::hasFlag(t->objectFlags, ObjectFlags::SingleSignatureType));
  const InstantiationMap* instantiationMap = instantiations(data);
  if (instantiationMap == nullptr) {
    // The identity instantiation isn't the declared type itself when the type is declared in a
    // distributive context, as instantiation maps distributed type parameters back to their
    // non-distributed form. It goes in before the map is published, so no task finds the map without it.
    bool seedIdentity = !isInDistributiveContext(declaration, nullptr /*symbol*/);
    CacheHashKey identityKey = getTypeInstantiationKey(typeParameters, target->alias, false);
    instantiationMap = &ensureInstantiations(data, [&](InstantiationMap& map) {
      if (seedIdentity) {
        map.insert(identityKey, target);
      }
    });
  }
  Type* result = instantiationMap->find(key);
  if (result == nullptr) {
    TSPP_CENSUS_TYPE_MISS(ObjectInstantiation);
    TypeMapper* newMapper = newTypeMapper(arena_, typeParameters, typeArguments, MapperStorage::BorrowBoth);
    if (core::hasFlag(target->objectFlags, ObjectFlags::SingleSignatureType) && m != nullptr) {
      newMapper = combineTypeMappers(newMapper, m);
    }
    if (core::hasFlag(target->objectFlags, ObjectFlags::Reference)) {
      result = createDeferredTypeReference(t->target(), t->asTypeReference()->node, newMapper, newAlias);
    } else if (core::hasFlag(target->objectFlags, ObjectFlags::Mapped)) {
      result = instantiateMappedType(target, typeParameters, newMapper, newAlias);
    } else {
      result = instantiateAnonymousType(target, newMapper, newAlias);
    }
    result = ensureInstantiations(data).insert(key, result);
    if (core::hasFlag(result->flags, TypeFlags::ObjectFlagsType) &&
        !core::hasFlag(typeObjectFlags(result), ObjectFlags::CouldContainTypeVariablesComputed)) {
      // if `result` is one of the object types we tried to make (it may not be, due to how `instantiateMappedType`
      // works), we can carry forward the type variable containment check from the input type arguments
      bool resultCouldContainObjectFlags =
          std::ranges::any_of(typeArguments, [this](Type* a) { return couldContainTypeVariables(a); });
      if (core::hasFlag(result->objectFlags, ObjectFlags::Mapped | ObjectFlags::Anonymous | ObjectFlags::Reference)) {
        addTypeObjectFlags(
            result, ObjectFlags::CouldContainTypeVariablesComputed |
                        (resultCouldContainObjectFlags ? ObjectFlags::CouldContainTypeVariables : ObjectFlags::None));
      } else if (!resultCouldContainObjectFlags) {
        // If none of the type arguments for the outer type parameters contain type variables, it follows
        // that the instantiated type doesn't reference type variables.
        // Intrinsics have `CouldContainTypeVariablesComputed` pre-set, so this should only cover unions and
        // intersections resulting from `instantiateMappedType`
        addTypeObjectFlags(result, ObjectFlags::CouldContainTypeVariablesComputed);
      }
    }
  }
  if (shareInstantiationMaps_ && t->mapper() != nullptr) {
    // Instantiating Holder<V>["get"] again can read the method without
    // looking up its symbol. A conditional type can cache the answer
    // without the method, so an earlier file can miss that read entirely.
    recordFunctionRead(result, true /*indirect*/);
  }
  return result;
}

bool Checker::isTypeParameterPossiblyReferenced(Type* tp, ast::Node* node) {
  std::function<bool(ast::Node*)> containsReference = [&](ast::Node* n) -> bool {
    switch (n->kind) {
      case ast::Kind::ThisType:
        return tp->asTypeParameter()->isThisType;
      case ast::Kind::TypeReference:
        // use worker because we're looking for === equality
        if (!tp->asTypeParameter()->isThisType && n->typeArguments().empty() &&
            getSymbolFromTypeReference(n) == tp->symbol) {
          return true;
        }
        break;
      case ast::Kind::TypeQuery: {
        ast::Node* entityName = n->asTypeQueryNode()->exprName;
        ast::Node* firstIdentifier = ast::getFirstIdentifier(entityName);
        if (!ast::isThisIdentifier(firstIdentifier)) {
          ast::Symbol* firstIdentifierSymbol = getResolvedSymbol(firstIdentifier);
          // There is exactly one declaration, otherwise `containsReference` is not called
          ast::Node* tpDeclaration = tp->symbol->declarations()[0];
          ast::Node* tpScope = nullptr;
          if (ast::isTypeParameterDeclaration(tpDeclaration)) {
            tpScope = tpDeclaration->parent;  // Type parameter is a regular type parameter, e.g. foo<T>
          } else if (tp->asTypeParameter()->isThisType) {
            // Type parameter is the this type, and its declaration is the class declaration.
            tpScope = tpDeclaration;
          }
          if (tpScope != nullptr) {
            return std::ranges::any_of(firstIdentifierSymbol->declarations(),
                                       [&](ast::Node* d) { return ast::isNodeDescendantOf(d, tpScope); }) ||
                   std::ranges::any_of(n->typeArguments(), containsReference);
          }
        }
        return true;
      }
      case ast::Kind::MethodDeclaration:
      case ast::Kind::MethodSignature: {
        ast::Node* returnType = n->type();
        return (returnType == nullptr && n->body() != nullptr) ||
               std::ranges::any_of(n->typeParameters(), containsReference) ||
               std::ranges::any_of(n->parameters(), containsReference) ||
               (returnType != nullptr && containsReference(returnType));
      }
      default:
        break;
    }
    return n->forEachChild(containsReference);
  };
  // If the type parameter doesn't have exactly one declaration, if there are intervening statement blocks
  // between the node and the type parameter declaration, if the node contains actual references to the
  // type parameter, or if the node contains type queries that we can't prove couldn't contain references to the
  // type parameter, we consider the type parameter possibly referenced.
  if (tp->symbol != nullptr && tp->symbol->declarations().size() == 1) {
    ast::Node* container = tp->symbol->declarations()[0]->parent;
    for (ast::Node* n = node; n != container; n = n->parent) {
      if (n == nullptr || ast::isBlock(n) ||
          (ast::isConditionalTypeNode(n) && containsReference(n->asConditionalTypeNode()->extendsType))) {
        return true;
      }
    }
    return containsReference(node);
  }
  return true;
}

Type* Checker::instantiateAnonymousType(Type* t, TypeMapper* m, TypeAlias* alias) {
  Type* result = newObjectType((typeObjectFlags(t) & ~(ObjectFlags::CouldContainTypeVariablesComputed |
                                                       ObjectFlags::CouldContainTypeVariables)) |
                                   ObjectFlags::Instantiated,
                               t->symbol);
  if (core::hasFlag(t->objectFlags, ObjectFlags::Mapped)) {
    result->asMappedType()->declaration = t->asMappedType()->declaration;
    // C.f. instantiateSignature
    Type* origTypeParameter = getTypeParameterFromMappedType(t);
    Type* freshTypeParameter = cloneTypeParameter(origTypeParameter);
    result->asMappedType()->typeParameter = freshTypeParameter;
    m = combineTypeMappers(newSimpleTypeMapper(arena_, origTypeParameter, freshTypeParameter), m);
    freshTypeParameter->asTypeParameter()->mapper = m;
  } else if (core::hasFlag(t->objectFlags, ObjectFlags::InstantiationExpressionType)) {
    result->asInstantiationExpressionType()->node = t->asInstantiationExpressionType()->node;
  }
  if (alias == nullptr) {
    alias = instantiateTypeAlias(t->alias, m);
  }
  result->alias = alias;
  if (alias != nullptr && !alias->typeArguments.empty()) {
    result->objectFlags |= getPropagatingFlagsOfTypes(result->alias->typeArguments, TypeFlags::None);
  }
  ObjectType* d = result->asObjectType();
  d->target = t;
  d->mapper = m;
  return result;
}

Type* Checker::getHomomorphicTypeVariable(Type* t) {
  Type* constraintType = getActualTypeVariable(getConstraintTypeFromMappedType(t));
  if (core::hasFlag(constraintType->flags, TypeFlags::Index)) {
    Type* typeVariable = getActualTypeVariable(constraintType->asIndexType()->target);
    if (core::hasFlag(typeVariable->flags, TypeFlags::TypeParameter)) {
      return typeVariable;
    }
  }
  return nullptr;
}

Type* Checker::instantiateMappedType(Type* t, std::span<Type* const> typeParameters, TypeMapper* m, TypeAlias* alias) {
  // For a homomorphic mapped type { [P in keyof T]: X }, where T is some type variable, the mapping
  // operation depends on T as follows:
  // * If T is a primitive type no mapping is performed and the result is simply T.
  // * If T is a union type we distribute the mapped type over the union.
  // * If T is an array we map to an array where the element type has been transformed.
  // * If T is a tuple we map to a tuple where the element types have been transformed.
  // * If T is an intersection of array or tuple types we map to an intersection of transformed array or tuple types.
  // * Otherwise we map to an object type where the type of each property has been transformed.
  MappedType* d = t->asMappedType();
  Type* typeVariable = getHomomorphicTypeVariable(t);
  std::vector<Type*> typeParametersCopy(typeParameters.begin(), typeParameters.end());
  std::function<Type*(Type*)> instantiateConstituent = [&](Type* s) -> Type* {
    if (!core::hasFlag(s->flags, TypeFlags::AnyOrUnknown | TypeFlags::InstantiableNonPrimitive | TypeFlags::Object |
                                     TypeFlags::Intersection) ||
        s == wildcardType_ || isErrorType(s)) {
      return s;
    }
    if (d->declaration->asMappedTypeNode()->nameType == nullptr) {
      if (isArrayType(s) ||
          (core::hasFlag(s->flags, TypeFlags::Any) &&
           findResolutionCycleStartIndex(typeVariable, TypeSystemPropertyName::ResolvedBaseConstraint) < 0 &&
           hasArrayOrTypeTypeConstraint(typeVariable))) {
        return instantiateMappedArrayType(s, t, prependTypeMapping(arena_, typeVariable, s, m));
      }
      if (isTupleType(s)) {
        return instantiateMappedTupleType(s, t, typeVariable, m);
      }
      if (isArrayOrTupleOrIntersection(s)) {
        std::vector<Type*> types;
        for (Type* member : s->types()) {
          types.push_back(instantiateConstituent(member));
        }
        return getIntersectionType(types);
      }
    }
    return getMappedTypeConstituentInstantiation(t, typeParametersCopy, typeVariable, s, m);
  };
  if (typeVariable != nullptr) {
    Type* mappedTypeVariable = instantiateType(typeVariable, m);
    if (typeVariable != mappedTypeVariable) {
      return mapTypeWithAlias(getReducedType(mappedTypeVariable), instantiateConstituent, alias);
    }
  }
  // If the constraint type of the instantiation is the wildcard type, return the wildcard type.
  if (instantiateType(getConstraintTypeFromMappedType(t), m) == wildcardType_) {
    return wildcardType_;
  }
  return instantiateAnonymousType(t, m, alias);
}

// Returns the instantiation of the homomorphic mapped type t for a single constituent of its type variable.
// The result is cached under the key getObjectTypeInstantiation computes when the result is itself instantiated,
// such that instantiating it again yields the same type instead of a structurally identical duplicate. The key
// is independent of any alias of the enclosing instantiation, since that alias doesn't propagate to constituents.
Type* Checker::getMappedTypeConstituentInstantiation(Type* t, std::span<Type* const> typeParameters, Type* typeVariable,
                                                     Type* s, TypeMapper* m) {
  TypeMapper* mapper = prependTypeMapping(arena_, typeVariable, s, m);
  if (getMappedType(*this, typeVariable, mapper) != s) {
    // When s is itself a type parameter mapped by m, the merged mapper maps the type variable to the mapping
    // of s. The result then differs from the instantiation for its key, so it isn't cached.
    return instantiateAnonymousType(t, mapper, nullptr);
  }
  TypeAlias* alias = instantiateTypeAlias(t->alias, mapper);
  std::vector<Type*> mappedTypeParameters;
  mappedTypeParameters.reserve(typeParameters.size());
  for (Type* tp : typeParameters) {
    mappedTypeParameters.push_back(getMappedType(*this, tp, mapper));
  }
  CacheHashKey key = getTypeInstantiationKey(mappedTypeParameters, alias, false /*singleSignature*/);
  const InstantiationMap* map = instantiations(t->asObjectType());
  if (Type* found = map->find(key); found != nullptr) {
    return found;
  }
  Type* result = instantiateAnonymousType(t, mapper, alias);
  return ensureInstantiations(t->asObjectType()).insert(key, result);
}

bool Checker::hasArrayOrTypeTypeConstraint(Type* typeVariable) {
  Type* constraint = getConstraintOfTypeParameter(typeVariable);
  return constraint != nullptr && everyType(constraint, [this](Type* m) { return isArrayOrTupleType(m); });
}

Type* Checker::instantiateMappedArrayType(Type* arrayType, Type* mappedType, TypeMapper* m) {
  Type* elementType = instantiateMappedTypeTemplate(mappedType, numberType_, true /*isOptional*/, m);
  if (isErrorType(elementType)) {
    return errorType_;
  }
  return createArrayTypeEx(
      elementType, getModifiedReadonlyState(isReadonlyArrayType(arrayType), getMappedTypeModifiers(mappedType)));
}

Type* Checker::instantiateMappedTupleType(Type* tupleType, Type* mappedType, Type* typeVariable, TypeMapper* m) {
  // We apply the mapped type's template type to each of the fixed part elements. For variadic elements, we
  // apply the mapped type itself to the variadic element type. For other elements in the variable part of the
  // tuple, we surround the element type with an array type and apply the mapped type to that. This ensures
  // that we get sequential property key types for the fixed part of the tuple, and property key type number
  // for the remaining elements.
  auto elementInfos = tupleType->targetTupleType()->elementInfos;
  int32_t fixedLength = tupleType->targetTupleType()->fixedLength;
  TypeMapper* fixedMapper = m;
  if (fixedLength != 0) {
    fixedMapper = prependTypeMapping(arena_, typeVariable, tupleType, m);
  }
  MappedTypeModifiers modifiers = getMappedTypeModifiers(mappedType);
  auto elementTypes = getElementTypes(tupleType);
  std::vector<Type*> newElementTypes(elementTypes.size());
  std::vector<TupleElementInfo> newElementInfos(elementInfos.begin(), elementInfos.end());
  for (size_t i = 0; i < elementTypes.size(); ++i) {
    Type* e = elementTypes[i];
    ElementFlags flags = elementInfos[i].flags;
    Type* mapped = nullptr;
    if (static_cast<int32_t>(i) < fixedLength) {
      mapped = instantiateMappedTypeTemplate(mappedType, getStringLiteralType(std::to_string(i)),
                                             core::hasFlag(flags, ElementFlags::Optional), fixedMapper);
    } else if (core::hasFlag(flags, ElementFlags::Variadic)) {
      mapped = instantiateType(mappedType, prependTypeMapping(arena_, typeVariable, e, m));
    } else {
      mapped = getElementTypeOfArrayType(
          instantiateType(mappedType, prependTypeMapping(arena_, typeVariable, createArrayType(e), m)));
      if (mapped == nullptr) {
        mapped = unknownType_;
      }
    }
    if (core::hasFlag(modifiers, MappedTypeModifiers::IncludeOptional)) {
      if (core::hasFlag(flags, ElementFlags::Required)) {
        newElementInfos[i].flags = ElementFlags::Optional;
      }
    } else if (core::hasFlag(modifiers, MappedTypeModifiers::ExcludeOptional)) {
      if (core::hasFlag(flags, ElementFlags::Optional)) {
        newElementInfos[i].flags = ElementFlags::Required;
      }
    }
    newElementTypes[i] = mapped;
  }
  bool newReadonly =
      getModifiedReadonlyState(tupleType->targetTupleType()->readonly, getMappedTypeModifiers(mappedType));
  if (std::ranges::find(newElementTypes, errorType_) != newElementTypes.end()) {
    return errorType_;
  }
  return createTupleTypeEx(newElementTypes, newElementInfos, newReadonly);
}

Type* Checker::instantiateMappedTypeTemplate(Type* t, Type* key, bool isOptional, TypeMapper* m) {
  TypeMapper* templateMapper = appendTypeMapping(arena_, m, getTypeParameterFromMappedType(t), key);
  Type* target = t->asMappedType()->target != nullptr ? t->asMappedType()->target : t;
  Type* propType = instantiateType(getTemplateTypeFromMappedType(target), templateMapper);
  MappedTypeModifiers modifiers = getMappedTypeModifiers(t);
  if (strictNullChecks_ && core::hasFlag(modifiers, MappedTypeModifiers::IncludeOptional) &&
      !maybeTypeOfKind(propType, TypeFlags::Undefined | TypeFlags::Void)) {
    return getOptionalType(propType, true /*isProperty*/);
  }
  if (strictNullChecks_ && core::hasFlag(modifiers, MappedTypeModifiers::ExcludeOptional) && isOptional) {
    return removeMissingOrUndefinedType(propType);
  }
  return propType;
}

bool getModifiedReadonlyState(bool state, MappedTypeModifiers modifiers) {
  if (core::hasFlag(modifiers, MappedTypeModifiers::IncludeReadonly)) {
    return true;
  }
  if (core::hasFlag(modifiers, MappedTypeModifiers::ExcludeReadonly)) {
    return false;
  }
  return state;
}

Type* Checker::getTypeParameterFromMappedType(Type* t) {
  MappedType* m = t->asMappedType();
  Type* tp = mappedTypeParameter(m);
  if (tp == nullptr) {
    tp = getDeclaredTypeOfSymbol(getSymbolOfDeclaration(m->declaration->asMappedTypeNode()->typeParameter));
    setMappedTypeParameter(m, tp);
  }
  return tp;
}

Type* Checker::getConstraintTypeFromMappedType(Type* t) {
  MappedType* m = t->asMappedType();
  Type* resolved = mappedConstraintType(m);
  if (resolved == nullptr) {
    Type* constraint = getConstraintOfTypeParameter(getTypeParameterFromMappedType(t));
    resolved = constraint != nullptr ? constraint : errorType_;
    setMappedConstraintType(m, resolved);
  }
  return resolved;
}

Type* Checker::getNameTypeFromMappedType(Type* t) {
  MappedType* m = t->asMappedType();
  if (m->declaration->asMappedTypeNode()->nameType == nullptr) {
    return nullptr;
  }
  Type* nameType = mappedNameType(m);
  if (nameType == nullptr) {
    nameType = instantiateType(getTypeFromTypeNode(m->declaration->asMappedTypeNode()->nameType), m->mapper);
    setMappedNameType(m, nameType);
  }
  return nameType;
}

Type* Checker::getTemplateTypeFromMappedType(Type* t) {
  MappedType* m = t->asMappedType();
  Type* templateType = mappedTemplateType(m);
  if (templateType == nullptr) {
    templateType = errorType_;
    if (ast::Node* typeNode = m->declaration->asMappedTypeNode()->type; typeNode != nullptr) {
      templateType = instantiateType(
          addOptionalityEx(getTypeFromTypeNode(typeNode), true /*isProperty*/,
                           core::hasFlag(getMappedTypeModifiers(t), MappedTypeModifiers::IncludeOptional)),
          m->mapper);
    }
    setMappedTemplateType(m, templateType);
  }
  return templateType;
}

bool Checker::isMappedTypeWithKeyofConstraintDeclaration(Type* t) {
  ast::Node* constraintDeclaration = getConstraintDeclarationForMappedType(t);
  return constraintDeclaration != nullptr && ast::isTypeOperatorNode(constraintDeclaration) &&
         constraintDeclaration->asTypeOperatorNode()->operator_ == ast::Kind::KeyOfKeyword;
}

ast::Node* Checker::getConstraintDeclarationForMappedType(Type* t) {
  return t->asMappedType()->declaration->asMappedTypeNode()->typeParameter->asTypeParameterDeclaration()->constraint;
}

Type* Checker::getApparentMappedTypeKeys(Type* nameType, Type* targetType) {
  Type* modifiersType = getApparentType(getModifiersTypeFromMappedType(targetType));
  std::vector<Type*> mappedKeys;
  forEachMappedTypePropertyKeyTypeAndIndexSignatureKeyType(
      modifiersType, TypeFlags::StringOrNumberLiteralOrUnique, false, [&](Type* t) {
        mappedKeys.push_back(
            instantiateType(nameType, appendTypeMapping(arena_, targetType->asMappedType()->mapper,
                                                        getTypeParameterFromMappedType(targetType), t)));
      });
  return getUnionType(mappedKeys);
}

void Checker::forEachMappedTypePropertyKeyTypeAndIndexSignatureKeyType(Type* t, TypeFlags include, bool stringsOnly,
                                                                       core::FunctionRef<void(Type*)> cb) {
  for (ast::Symbol* prop : getPropertiesOfType(t)) {
    cb(getLiteralTypeFromProperty(prop, include, false));
  }
  if (core::hasFlag(t->flags, TypeFlags::Any)) {
    cb(stringType_);
  } else {
    for (IndexInfo* info : getIndexInfosOfType(t)) {
      if (!stringsOnly || core::hasFlag(info->keyType->flags, TypeFlags::String | TypeFlags::TemplateLiteral)) {
        cb(info->keyType);
      }
    }
  }
}

Type* Checker::instantiateReverseMappedType(Type* t, TypeMapper* m) {
  ReverseMappedType* r = t->asReverseMappedType();
  Type* innerMappedType = instantiateType(r->mappedType, m);
  if (!core::hasFlag(innerMappedType->objectFlags, ObjectFlags::Mapped)) {
    return t;
  }
  Type* innerIndexType = instantiateType(r->constraintType, m);
  if (!core::hasFlag(innerIndexType->flags, TypeFlags::Index)) {
    return t;
  }
  Type* instantiated =
      inferTypeForHomomorphicMappedType(instantiateType(r->source, m), innerMappedType, innerIndexType);
  if (instantiated != nullptr) {
    return instantiated;
  }
  // Nested invocation of `inferTypeForHomomorphicMappedType` or the `source` instantiated into something unmappable
  return t;
}

TypeMapper* prependTypeMapping(core::Arena& arena, Type* source, Type* target, TypeMapper* mapper) {
  if (mapper == nullptr) {
    return newSimpleTypeMapper(arena, getNonDistributedTypeParameter(source), target);
  }
  return newMergedTypeMapper(arena, newSimpleTypeMapper(arena, getNonDistributedTypeParameter(source), target), mapper);
}

TypeMapper* appendTypeMapping(core::Arena& arena, TypeMapper* mapper, Type* source, Type* target) {
  if (mapper == nullptr) {
    return newSimpleTypeMapper(arena, getNonDistributedTypeParameter(source), target);
  }
  return newMergedTypeMapper(arena, mapper, newSimpleTypeMapper(arena, getNonDistributedTypeParameter(source), target));
}

Type* Checker::getConditionalTypeInstantiation(Type* t, TypeMapper* mapper, bool forConstraint, TypeAlias* alias) {
  ConditionalRoot* root = t->asConditionalType()->root;
  if (!root->outerTypeParameters.empty()) {
    // We are instantiating a conditional type that has one or more type parameters in scope. Apply the
    // mapper to the type parameters to produce the effective list of type arguments, and compute the
    // instantiation cache key from the type IDs of the type arguments.
    std::vector<Type*> typeArguments;
    typeArguments.reserve(root->outerTypeParameters.size());
    for (Type* tp : root->outerTypeParameters) {
      typeArguments.push_back(mapper->map(*this, tp));
    }
    CacheHashKey key = getConditionalTypeKey(typeArguments, alias, forConstraint);
    InstantiationMap& inst = ensureConditionalInstantiations(root);
    Type* result = inst.find(key);
    if (result == nullptr) {
      TSPP_CENSUS_TYPE_MISS(ConditionalInstantiation);
      // The root owns the parameters, but the argument vector is local to this instantiation.
      TypeMapper* newMapper =
          newTypeMapper(arena_, root->outerTypeParameters, typeArguments, MapperStorage::BorrowSources);
      Type* checkType = root->checkType;
      Type* distributionType = nullptr;
      if (root->isDistributive) {
        distributionType = getReducedType(getMappedType(*this, checkType, newMapper));
      }
      // Distributive conditional types are distributed over union types. For example, when the
      // distributive conditional type T extends U ? X : Y is instantiated with A | B for T, the
      // result is (A extends U ? X : Y) | (B extends U ? X : Y).
      if (distributionType != nullptr && checkType != distributionType &&
          core::hasFlag(distributionType->flags, TypeFlags::Union | TypeFlags::Never)) {
        InferenceContext* reusable = nullptr;
        auto evaluate = [&](Type* d) {
          return getConditionalType(root, prependTypeMapping(arena_, checkType, d, newMapper), forConstraint, nullptr,
                                    store_ == nullptr && !isBuildingPrelude_ ? &reusable : nullptr);
        };
        // The filter reads what evaluating the first member has resolved, so that it resolves nothing itself.
        std::optional<TagFilter> filter;
        size_t evaluated = 0;
        result = mapTypeWithAlias(
            distributionType,
            [&](Type* d) {
              if (evaluated++ == 1 && !forConstraint && distributionType->types().size() >= 8) {
                filter = getTagFilter(root, newMapper);
              }
              return filter.has_value() ? filterByTag(*filter, d, evaluate) : evaluate(d);
            },
            alias);
        releaseInferenceContext(reusable);
      } else {
        auto evaluate = [&](Type*) { return getConditionalType(root, newMapper, forConstraint, alias); };
        // With a tag that was generic before, the members of a union arrive here one by one.
        std::optional<TagFilter> filter;
        if (distributionType != nullptr && !forConstraint &&
            core::hasFlag(distributionType->flags, TypeFlags::Object)) {
          filter = getTagFilter(root, newMapper);
        }
        result = filter.has_value() ? filterByTag(*filter, distributionType, evaluate) : evaluate(distributionType);
      }
      result = ensureConditionalInstantiations(root).insert(key, result);
    }
    return result;
  }
  return t;
}

Type* Checker::cloneTypeParameter(Type* tp) {
  Type* result = newTypeParameter(tp->symbol);
  result->asTypeParameter()->target = tp;
  return result;
}

TypeAlias* Checker::instantiateTypeAlias(TypeAlias* alias, TypeMapper* m) {
  if (alias == nullptr) {
    return nullptr;
  }
  TypeAlias* result = arena_.make<TypeAlias>();
  result->symbol = alias->symbol;
  result->typeArguments = instantiateTypes(alias->typeArguments, m);
  return result;
}

// The instantiate* list functions return their input when nothing changes, so callers can compare data pointers.
std::span<Type* const> Checker::instantiateTypes(std::span<Type* const> types, TypeMapper* m,
                                                 std::span<Type*> scratch) {
  for (size_t i = 0; i < types.size(); ++i) {
    Type* mapped = instantiateType(types[i], m);
    if (mapped != types[i]) {
      auto result =
          types.size() <= scratch.size() ? scratch.first(types.size()) : arena_.makeArray<Type*>(types.size());
      std::ranges::copy(types.subspan(0, i), result.begin());
      result[i] = mapped;
      for (size_t j = i + 1; j < types.size(); ++j) {
        result[j] = instantiateType(types[j], m);
      }
      return result;
    }
  }
  return types;
}

std::span<ast::Symbol* const> Checker::instantiateSymbols(std::span<ast::Symbol* const> symbols, TypeMapper* m) {
  for (size_t i = 0; i < symbols.size(); ++i) {
    ast::Symbol* mapped = instantiateSymbol(symbols[i], m);
    if (mapped != symbols[i]) {
      std::span<ast::Symbol*> result = arena_.makeArray<ast::Symbol*>(symbols.size());
      std::ranges::copy(symbols.subspan(0, i), result.begin());
      result[i] = mapped;
      for (size_t j = i + 1; j < symbols.size(); ++j) {
        result[j] = instantiateSymbol(symbols[j], m);
      }
      return result;
    }
  }
  return symbols;
}

std::span<Signature* const> Checker::instantiateSignatures(std::span<Signature* const> signatures, TypeMapper* m) {
  for (size_t i = 0; i < signatures.size(); ++i) {
    Signature* mapped = instantiateSignature(signatures[i], m);
    if (mapped != signatures[i]) {
      std::span<Signature*> result = arena_.makeArray<Signature*>(signatures.size());
      std::ranges::copy(signatures.subspan(0, i), result.begin());
      result[i] = mapped;
      for (size_t j = i + 1; j < signatures.size(); ++j) {
        result[j] = instantiateSignature(signatures[j], m);
      }
      return result;
    }
  }
  return signatures;
}

std::span<IndexInfo* const> Checker::instantiateIndexInfos(std::span<IndexInfo* const> indexInfos, TypeMapper* m) {
  for (size_t i = 0; i < indexInfos.size(); ++i) {
    IndexInfo* mapped = instantiateIndexInfo(indexInfos[i], m);
    if (mapped != indexInfos[i]) {
      std::span<IndexInfo*> result = arena_.makeArray<IndexInfo*>(indexInfos.size());
      std::ranges::copy(indexInfos.subspan(0, i), result.begin());
      result[i] = mapped;
      for (size_t j = i + 1; j < indexInfos.size(); ++j) {
        result[j] = instantiateIndexInfo(indexInfos[j], m);
      }
      return result;
    }
  }
  return indexInfos;
}

Type* Checker::getNonDistributedConditionalType(Type* t) {
  Type* checkType = t->asConditionalType()->checkType;
  Type* typeParameter = getNonDistributedTypeParameter(checkType);
  if (typeParameter == checkType) {
    return t;
  }
  CachedTypeKey key{CachedTypeKind::NonDistributedConditionalType, t->id};
  if (auto found = interns_->cachedTypes_.find(key); found != nullptr) {
    return found;
  }
  Type* result = instantiateType(t, newSimpleTypeMapper(arena_, typeParameter, typeParameter));
  TSPP_ASSERT(core::hasFlag(result->flags, TypeFlags::Conditional),
              "Identity instantiation of a conditional type should remain deferred");
  return cacheResult(interns_->cachedTypes_, key, result);
}

Type* Checker::getDistributedTypeParameter(ast::Node* node, Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::TypeParameter) && !t->asTypeParameter()->isDistributed &&
      isInDistributiveContext(node, t->symbol)) {
    // If node is contained in a distributive conditional type for the given type parameter,
    // return the distributed form of the type parameter.
    return getDistributedTypeFromTypeParameter(t);
  }
  return t;
}

bool Checker::isInDistributiveContext(ast::Node* node, ast::Symbol* symbol) {
  for (ast::Node* n = node; n != nullptr && !ast::isStatement(n); n = n->parent) {
    if (ast::isConditionalTypeNode(n)) {
      ast::Node* checkTypeNode = n->asConditionalTypeNode()->checkType;
      if (isSimpleIdentifierTypeReference(checkTypeNode)) {
        ast::Symbol* s = getSymbolFromTypeReference(checkTypeNode);
        if (s != nullptr && core::hasFlag(s->flags(), ast::SymbolFlags::TypeParameter) &&
            (symbol == nullptr || s == symbol)) {
          return true;
        }
      }
    }
  }
  return false;
}

Type* Checker::getDistributedTypeFromTypeParameter(Type* t) {
  TypeParameter* tp = t->asTypeParameter();
  Type* distributed = typeParameterDistributedType(tp);
  if (distributed == nullptr) {
    distributed = newTypeParameter(t->symbol);
    distributed->asTypeParameter()->isDistributed = true;
    distributed->asTypeParameter()->constraint = t;
    setTypeParameterDistributedType(tp, distributed);
  }
  return distributed;
}

bool isSimpleIdentifierTypeReference(ast::Node* node) {
  return ast::isTypeReferenceNode(node) && ast::isIdentifier(node->asTypeReferenceNode()->typeName) &&
         node->asTypeReferenceNode()->typeArguments == nullptr;
}

bool isHeritageTypeReference(ast::Node* node) {
  return ast::isHeritageClause(node->parent) || ast::isJSDocAugmentsTag(node->parent) ||
         ast::isJSDocImplementsTag(node->parent);
}

Type* Checker::getIntendedTypeFromJSDocTypeReference(ast::Node* node) {
  if (core::hasFlag(node->flags, ast::NodeFlags::JSDoc) && ast::isTypeReferenceNode(node) &&
      !isHeritageTypeReference(node)) {
    ast::Node* typeName = node->asTypeReferenceNode()->typeName;
    if (ast::isIdentifier(typeName)) {
      std::span<ast::Node* const> typeArgs = node->typeArguments();
      std::string_view text = typeName->text();
      if (text == "String") {
        checkNoTypeArguments(node, nullptr);
        return stringType_;
      }
      if (text == "Number") {
        checkNoTypeArguments(node, nullptr);
        return numberType_;
      }
      if (text == "BigInt") {
        checkNoTypeArguments(node, nullptr);
        return bigintType_;
      }
      if (text == "Boolean") {
        checkNoTypeArguments(node, nullptr);
        return booleanType_;
      }
      if (text == "Void") {
        checkNoTypeArguments(node, nullptr);
        return voidType_;
      }
      if (text == "Undefined") {
        checkNoTypeArguments(node, nullptr);
        return undefinedType_;
      }
      if (text == "Null") {
        checkNoTypeArguments(node, nullptr);
        return nullType_;
      }
      if (text == "Function" || text == "function") {
        checkNoTypeArguments(node, nullptr);
        return globalFunctionType_;
      }
      if (text == "array") {
        if (typeArgs.empty() && !noImplicitAny_) {
          return anyArrayType_;
        }
      } else if (text == "promise") {
        if (typeArgs.empty() && !noImplicitAny_) {
          return createPromiseType(anyType_);
        }
      } else if (text == "Object") {
        if (typeArgs.size() == 2) {
          if (ast::Symbol* recordSymbol = getGlobalRecordSymbol(); recordSymbol != nullptr) {
            if (Type* indexType = getTypeFromTypeNode(typeArgs[0]); isValidIndexKeyType(indexType)) {
              std::array<Type*, 2> args = {indexType, getTypeFromTypeNode(typeArgs[1])};
              return getTypeAliasInstantiation(recordSymbol, args, nullptr);
            }
          }
          return anyType_;
        }
        if (!noImplicitAny_) {
          checkNoTypeArguments(node, nullptr);
          return anyType_;
        }
      }
    }
  }
  return nullptr;
}

Type* Checker::createDeferredTypeReference(Type* target, ast::Node* node, TypeMapper* mapper, TypeAlias* alias) {
  if (alias == nullptr) {
    alias = getAliasForTypeNode(node);
    if (alias != nullptr && mapper != nullptr) {
      alias->typeArguments = instantiateTypes(alias->typeArguments, mapper);
    }
  }
  Type* t = newObjectType(ObjectFlags::Reference, target->symbol);
  t->alias = alias;
  TypeReference* d = t->asTypeReference();
  d->target = target;
  d->mapper = mapper;
  d->node = node;
  return t;
}

Type* Checker::cloneTypeReference(Type* source) {
  Type* t = newObjectType(ObjectFlags::Reference, source->symbol);
  t->objectFlags = typeObjectFlags(source) & ~ObjectFlags::MembersResolved;
  t->asTypeReference()->target = source->asTypeReference()->target;
  setResolvedTypeArguments(t->asTypeReference(), resolvedTypeArguments(source->asTypeReference()));
  return t;
}

CacheHashKey getConditionalTypeKey(std::span<Type* const> typeArguments, TypeAlias* alias, bool forConstraint) {
  KeyBuilder b;
  b.writeTypes(typeArguments);
  b.writeAlias(alias);
  if (forConstraint) {
    b.writeByte('!');
  }
  return b.hash();
}

CacheHashKey getTypeInstantiationKey(std::span<Type* const> typeArguments, TypeAlias* alias, bool singleSignature) {
  KeyBuilder b;
  b.writeTypes(typeArguments);
  b.writeAlias(alias);
  if (singleSignature) {
    b.writeByte('!');
  }
  return b.hash();
}

bool isModuleWrapperSymbol(ast::Symbol* symbol) {
  ast::Node* d = symbol->declarations()[0];
  return ast::isSourceFile(d) || ast::isModuleDeclaration(d);
}

}  // namespace tspp::checker

// Port of tsc/internal/checker/checker.go, part 5: type instantiation (instantiateType and the functions it calls,
// checker.go ~21380..~23700) and the mapper helpers that need the checker (mapper.go).
//
// Functions appear in Go's order so subsequent slices slot in cleanly.

#include <algorithm>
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

Signature* Checker::instantiateSignature(Signature* sig, TypeMapper* m) {
  return instantiateSignatureEx(sig, m, false /*eraseTypeParameters*/);
}

Signature* Checker::instantiateSignatureEx(Signature* sig, TypeMapper* m, bool eraseTypeParameters) {
  std::vector<Type*> freshTypeParameters;
  if (!sig->typeParameters().empty() && !eraseTypeParameters) {
    // First create a fresh set of type parameters, then include a mapping from the old to the
    // new type parameters in the mapper function. Finally store this mapper in the new type
    // parameters such that we can use it when instantiating constraints.
    for (Type* tp : sig->typeParameters()) {
      freshTypeParameters.push_back(cloneTypeParameter(tp));
    }
    m = combineTypeMappers(newTypeMapper(arena_, sig->typeParameters(), arena_.copyArray<Type*>(freshTypeParameters)),
                           m);
    for (Type* tp : freshTypeParameters) {
      tp->asTypeParameter()->mapper = m;
    }
  }
  // Don't compute resolvedReturnType and resolvedTypePredicate now,
  // because using `mapper` now could trigger inferences to become fixed. (See `createInferenceContext`.)
  // See GH#17600.
  Signature* result = newSignature(
      sig->flags & SignatureFlags::PropagatingFlags, sig->declaration, arena_.copyArray<Type*>(freshTypeParameters),
      instantiateSymbol(sig->thisParameter(), m), instantiateSymbols(sig->parameters, m),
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
  // Clear the cache, but leave it in the list for later reuse.
  activeTypeMappersCaches_[activeMappers_.size()].clear();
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
  ObjectFlags objectFlags = t->objectFlags;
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
  t->objectFlags |= ObjectFlags::CouldContainTypeVariablesComputed |
                    (result ? ObjectFlags::CouldContainTypeVariables : ObjectFlags::None);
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
        std::span<Type* const> newTypeArguments = instantiateTypes(typeArguments, m);
        if (newTypeArguments.data() == typeArguments.data()) {
          return t;
        }
        return createNormalizedTypeReference(t->target(), newTypeArguments);
      }
      if (core::hasFlag(objectFlags, ObjectFlags::ReverseMapped)) {
        recordNotPorted("instantiateReverseMappedType");
        return t;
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
    recordNotPorted("getStringMappingType");
    return errorType_;
  }
  if (core::hasFlag(flags, TypeFlags::Conditional)) {
    recordNotPorted("getConditionalTypeInstantiation");
    return errorType_;
  }
  if (core::hasFlag(flags, TypeFlags::Substitution)) {
    recordNotPorted("instantiateType:substitution");
    return errorType_;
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
    target = links->resolvedType;
  } else if (core::hasFlag(t->objectFlags, ObjectFlags::Instantiated)) {
    target = t->target();
  } else {
    target = t;
  }
  if (!links->outerTypeParametersComputed) {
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
    links->outerTypeParameters = arena_.copyArray<Type*>(typeParameters);
    links->outerTypeParametersComputed = true;
  }
  std::span<Type* const> typeParameters = links->outerTypeParameters;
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
  InstantiationMap* instantiationMap = instantiations(data);
  if (instantiationMap == nullptr) {
    instantiationMap = &ensureInstantiations(data);
    // The identity instantiation isn't the declared type itself when the type is declared in a
    // distributive context, as instantiation maps distributed type parameters back to their
    // non-distributed form.
    if (!isInDistributiveContext(declaration, nullptr /*symbol*/)) {
      (*instantiationMap)[getTypeInstantiationKey(typeParameters, target->alias, false)] = target;
    }
  }
  Type* result = nullptr;
  if (auto it = instantiationMap->find(key); it != instantiationMap->end()) {
    result = it->second;
  }
  if (result == nullptr) {
    TypeMapper* newMapper = newTypeMapper(arena_, typeParameters, typeArguments);
    if (core::hasFlag(target->objectFlags, ObjectFlags::SingleSignatureType) && m != nullptr) {
      newMapper = combineTypeMappers(newMapper, m);
    }
    if (core::hasFlag(target->objectFlags, ObjectFlags::Reference)) {
      result = createDeferredTypeReference(t->target(), t->asTypeReference()->node, newMapper, newAlias);
    } else if (core::hasFlag(target->objectFlags, ObjectFlags::Mapped)) {
      recordNotPorted("instantiateMappedType");
      result = errorType_;
    } else {
      result = instantiateAnonymousType(target, newMapper, newAlias);
    }
    (*instantiations(data))[key] = result;
    if (core::hasFlag(result->flags, TypeFlags::ObjectFlagsType) &&
        !core::hasFlag(result->objectFlags, ObjectFlags::CouldContainTypeVariablesComputed)) {
      // if `result` is one of the object types we tried to make (it may not be, due to how `instantiateMappedType`
      // works), we can carry forward the type variable containment check from the input type arguments
      bool resultCouldContainObjectFlags =
          std::ranges::any_of(typeArguments, [this](Type* a) { return couldContainTypeVariables(a); });
      if (core::hasFlag(result->objectFlags, ObjectFlags::Mapped | ObjectFlags::Anonymous | ObjectFlags::Reference)) {
        result->objectFlags |=
            ObjectFlags::CouldContainTypeVariablesComputed |
            (resultCouldContainObjectFlags ? ObjectFlags::CouldContainTypeVariables : ObjectFlags::None);
      } else if (!resultCouldContainObjectFlags) {
        // If none of the type arguments for the outer type parameters contain type variables, it follows
        // that the instantiated type doesn't reference type variables.
        // Intrinsics have `CouldContainTypeVariablesComputed` pre-set, so this should only cover unions and
        // intersections resulting from `instantiateMappedType`
        result->objectFlags |= ObjectFlags::CouldContainTypeVariablesComputed;
      }
    }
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
  Type* result = newObjectType(
      (t->objectFlags & ~(ObjectFlags::CouldContainTypeVariablesComputed | ObjectFlags::CouldContainTypeVariables)) |
          ObjectFlags::Instantiated,
      t->symbol);
  if (core::hasFlag(t->objectFlags, ObjectFlags::Mapped)) {
    recordNotPorted("instantiateAnonymousType:mapped");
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
std::span<Type* const> Checker::instantiateTypes(std::span<Type* const> types, TypeMapper* m) {
  for (size_t i = 0; i < types.size(); ++i) {
    Type* mapped = instantiateType(types[i], m);
    if (mapped != types[i]) {
      std::span<Type*> result = arena_.makeArray<Type*>(types.size());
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

bool isSimpleIdentifierTypeReference(ast::Node* node) {
  return ast::isTypeReferenceNode(node) && ast::isIdentifier(node->asTypeReferenceNode()->typeName) &&
         node->asTypeReferenceNode()->typeArguments == nullptr;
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
  t->objectFlags = source->objectFlags & ~ObjectFlags::MembersResolved;
  t->asTypeReference()->target = source->asTypeReference()->target;
  setResolvedTypeArguments(t->asTypeReference(), resolvedTypeArguments(source->asTypeReference()));
  return t;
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

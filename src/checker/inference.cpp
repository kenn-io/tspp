// Port of tsc/internal/checker/inference.go: type inference for generic calls. Mapped types, reverse-mapped types,
// template literal types, conditional types, and tuples are not ported here.

#include <sanitizer/asan_interface.h>

#include <algorithm>
#include <ranges>

#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "checker/mapper.hpp"

namespace tspp::checker {

// Go InferenceState: the state of one inferTypes call.
struct InferenceState {
  std::span<InferenceInfo* const> inferences;
  Type* originalSource = nullptr;
  Type* originalTarget = nullptr;
  InferencePriority priority = InferencePriorityNone;
  InferencePriority inferencePriority = InferencePriorityNone;
  bool contravariant = false;
  bool bivariant = false;
  Type* propagationType = nullptr;
  struct Visit {
    InferencePriority priority = InferencePriorityCircularity;
    bool partial = false;
    bool uncertain = false;
  };
  ankerl::unordered_dense::map<CacheHashKey, Visit, CacheHashKeyHash> visited;
  std::vector<Type*> sourceStack;
  std::vector<Type*> targetStack;

  // The checker stops when both sides expand. In the store the second
  // occurrence on either side can depend on which file made a type first.
  struct Nesting {
    ExpandingFlags actual = ExpandingFlags::None;
    ExpandingFlags possible = ExpandingFlags::None;
    ExpandingFlags certain = ExpandingFlags::None;
  } nesting;
  // A union with one bare type parameter needs to know whether one of its
  // own matches used a priority that could change in another file order.
  size_t uncertainPriorities = 0;
  bool checkingCandidates = false;
  bool nestedCutoff = false;
  struct Candidate {
    const std::vector<Type*>* list;
    Type* source;
    Type* target;
    InferencePriority priority;
    bool operator==(const Candidate&) const = default;
  };
  std::optional<Candidate> pendingCandidate;

  CacheHashKey key(Type* source, Type* target) const {
    return {(static_cast<uint64_t>(source->id) << 32) | static_cast<uint64_t>(target->id),
            (static_cast<uint64_t>(static_cast<uint32_t>(priority)) << 2) |
                static_cast<uint64_t>(contravariant ? 2 : 0) | static_cast<uint64_t>(bivariant ? 1 : 0)};
  }
};

namespace {

// Extract<A | B, Pattern> can produce several conditionals with a true branch like
// A & Pattern and a false branch of never. For an intersection of ordinary objects,
// inference visits each member separately. Only one can contribute here. Require
// cached answers throughout so the shortcut never resolves a type out of order.
Type* singleConditionalInferenceTarget(const Checker& checker, ConditionalType* target) {
  Type* yes = checker.conditionalResolvedTrueType(target);
  Type* no = checker.conditionalResolvedFalseType(target);
  if (no == nullptr || no->flags != TypeFlags::Never || yes == nullptr || yes->flags != TypeFlags::Intersection ||
      yes->alias != nullptr || yes->types().size() != 2 ||
      !core::hasFlag(checker.typeObjectFlags(yes), ObjectFlags::CouldContainTypeVariables)) {
    return nullptr;
  }
  Type* result = nullptr;
  for (Type* part : yes->types()) {
    if (part->flags != TypeFlags::Object || core::hasFlag(part->objectFlags, ObjectFlags::Mapped)) {
      return nullptr;
    }
    ObjectFlags flags = checker.typeObjectFlags(part);
    if (!core::hasFlag(flags, ObjectFlags::CouldContainTypeVariablesComputed)) {
      return nullptr;
    }
    if (core::hasFlag(flags, ObjectFlags::CouldContainTypeVariables)) {
      if (result != nullptr) {
        return nullptr;
      }
      result = part;
    }
  }
  return result;
}

InferenceInfo* getInferenceInfoForType(InferenceState& n, Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::TypeVariable)) {
    t = getNonDistributedTypeParameter(t);
    for (InferenceInfo* inference : n.inferences) {
      if (t == inference->typeParameter) {
        return inference;
      }
    }
  }
  return nullptr;
}

Type* getSingleTypeVariableFromIntersectionTypes(InferenceState& n, std::span<Type* const> types) {
  Type* typeVariable = nullptr;
  for (Type* t : types) {
    if (!core::hasFlag(t->flags, TypeFlags::Intersection)) {
      return nullptr;
    }
    Type* v = nullptr;
    for (Type* member : t->types()) {
      if (getInferenceInfoForType(n, member) != nullptr) {
        v = member;
        break;
      }
    }
    if (v == nullptr || (typeVariable != nullptr && v != typeVariable)) {
      return nullptr;
    }
    typeVariable = v;
  }
  return typeVariable;
}

}  // namespace

void Checker::inferTypes(std::span<InferenceInfo* const> inferences, Type* originalSource, Type* originalTarget,
                         InferencePriority priority, bool contravariant) {
  InferenceState n;
  n.inferences = inferences;
  n.originalSource = originalSource;
  n.originalTarget = originalTarget;
  n.priority = priority;
  n.inferencePriority = InferencePriorityMaxValue;
  n.contravariant = contravariant;
  inferFromTypes(n, originalSource, originalTarget);
  if (n.pendingCandidate) {
    noteOrderDependence();
  }
}

void Checker::inferFromTypes(InferenceState& n, Type* source, Type* target) {
  if (!couldContainTypeVariables(target) || isNoInferType(target)) {
    return;
  }
  if (source == wildcardType_ || source == blockedStringType_) {
    // The visited key doesn't include the propagation type.
    if (n.checkingCandidates) {
      noteOrderDependence();
    }
    // We are inferring from an 'any' type. We want to infer this type for every type parameter
    // referenced in the target type, so we record it as the propagation type and infer from the
    // target to itself. Then, as we find candidates we substitute the propagation type.
    Type* savePropagationType = n.propagationType;
    n.propagationType = source;
    inferFromTypes(n, target, target);
    n.propagationType = savePropagationType;
    return;
  }
  if (source->alias != nullptr && target->alias != nullptr && source->alias->symbol == target->alias->symbol) {
    if (!source->alias->typeArguments.empty() || !target->alias->typeArguments.empty()) {
      invokeOnce(n, source, target, &Checker::inferFromAliasTypeArguments);
    }
    // And if there weren't any type arguments, there's no reason to run inference as the types must be the same.
    return;
  }
  if (source == target && core::hasFlag(source->flags, TypeFlags::UnionOrIntersection)) {
    // When source and target are the same union or intersection type, just relate each constituent
    // type to itself.
    for (Type* t : source->types()) {
      inferFromTypes(n, t, t);
    }
    return;
  }
  if (core::hasFlag(target->flags, TypeFlags::Union)) {
    std::vector<Type*> sourceTypes;
    if (core::hasFlag(source->flags, TypeFlags::Union)) {
      sourceTypes.assign(source->types().begin(), source->types().end());
    } else {
      sourceTypes.push_back(source);
    }
    std::vector<Type*> targetTypes(target->types().begin(), target->types().end());
    // First, infer between identically matching source and target constituents and remove the
    // matching types.
    auto [tempSources, tempTargets] =
        inferFromMatchingTypes(n, sourceTypes, targetTypes, &Checker::isTypeOrBaseIdenticalTo, false /*sort*/);
    // Next, infer between closely matching source and target constituents and remove
    // the matching types. Types closely match when they are instantiations of the same
    // object type or instantiations of the same type alias.
    auto [sources, targets] =
        inferFromMatchingTypes(n, tempSources, tempTargets, &Checker::isTypeCloselyMatchedBy, true /*sort*/);
    if (targets.empty()) {
      return;
    }
    target = getUnionType(targets);
    if (sources.empty()) {
      // All source constituents have been matched and there is nothing further to infer from.
      // However, simply making no inferences is undesirable because it could ultimately mean
      // inferring a type parameter constraint. Instead, make a lower priority inference from
      // the full source to whatever remains in the target. For example, when inferring from
      // string to 'string | T', make a lower priority inference of string for T.
      inferWithPriority(n, source, target, InferencePriorityNakedTypeVariable);
      return;
    }
    source = getUnionType(sources);
  } else if (core::hasFlag(target->flags, TypeFlags::Intersection) &&
             !std::ranges::all_of(target->types(), [this](Type* t) { return isNonGenericObjectType(t); })) {
    // We reduce intersection types unless they're simple combinations of object types. For example,
    // when inferring from 'string[] & { extra: any }' to 'string[] & T' we want to remove string[] and
    // infer { extra: any } for T. But when inferring to 'string[] & Iterable<T>' we want to keep the
    // string[] on the source side and infer string for T.
    if (!core::hasFlag(source->flags, TypeFlags::Union)) {
      std::vector<Type*> sourceTypes;
      if (core::hasFlag(source->flags, TypeFlags::Intersection)) {
        sourceTypes.assign(source->types().begin(), source->types().end());
      } else {
        sourceTypes.push_back(source);
      }
      std::vector<Type*> targetTypes(target->types().begin(), target->types().end());
      // Infer between identically matching source and target constituents and remove the matching types.
      auto [sources, targets] =
          inferFromMatchingTypes(n, sourceTypes, targetTypes, &Checker::isTypeIdenticalTo, false /*sort*/);
      if (sources.empty() || targets.empty()) {
        return;
      }
      source = getIntersectionType(sources);
      target = getIntersectionType(targets);
    }
  }
  if (core::hasFlag(target->flags, TypeFlags::IndexedAccess | TypeFlags::Substitution)) {
    if (isNoInferType(target)) {
      return;
    }
    target = getActualTypeVariable(target);
  }
  if (core::hasFlag(target->flags, TypeFlags::TypeVariable)) {
    // Skip inference if the source is "blocked", which is used by the language service to
    // prevent inference on nodes currently being edited.
    if (isFromInferenceBlockedSource(source)) {
      return;
    }
    InferenceInfo* inference = getInferenceInfoForType(n, target);
    if (inference != nullptr) {
      // If target is a type parameter, make an inference, unless the source type contains
      // a "non-inferrable" type. Types with this flag set are markers used to prevent inference.
      if (core::hasFlag(source->objectFlags, ObjectFlags::NonInferrableType) || source == nonInferrableAnyType_) {
        return;
      }
      if (!inference->isFixed) {
        Type* candidate = n.propagationType != nullptr ? n.propagationType : source;
        if (candidate == blockedStringType_) {
          return;
        }
        // We make contravariant inferences only in a purely contravariant position.
        auto& list = n.contravariant && !n.bivariant ? inference->contraCandidates : inference->candidates;
        bool better = n.priority < inference->priority;
        if (better || (n.priority == inference->priority && std::ranges::find(list, candidate) == list.end())) {
          // A recursive method can supply the same candidate as a later member.
          // Leave the lists, priority and top-level flag alone until an unaffected
          // path supplies it in exactly the same position.
          InferenceState::Candidate addition{&list, candidate, target, n.priority};
          if (n.pendingCandidate && *n.pendingCandidate != addition) {
            noteOrderDependence();
          }
          if (n.checkingCandidates) {
            n.pendingCandidate = addition;
            n.inferencePriority = std::min(n.inferencePriority, n.priority);
            return;
          }
          n.pendingCandidate.reset();
          if (better) {
            inference->candidates.clear();
            inference->contraCandidates.clear();
            inference->topLevel = true;
            inference->priority = n.priority;
          }
          list.push_back(candidate);
          clearCachedInferences(n.inferences);
        }
        if ((n.priority & InferencePriorityReturnType) == 0 && core::hasFlag(target->flags, TypeFlags::TypeParameter) &&
            inference->topLevel && !isTypeParameterAtTopLevel(n.originalTarget, target, 0)) {
          if (n.checkingCandidates || n.pendingCandidate) {
            noteOrderDependence();
          }
          inference->topLevel = false;
          clearCachedInferences(n.inferences);
        }
      }
      n.inferencePriority = std::min(n.inferencePriority, n.priority);
      return;
    }
    // Infer to the simplified version of an indexed access, if possible, to (hopefully) expose more bare type
    // parameters to the inference engine
    // Infer to the simplified version of an indexed access, if possible, to (hopefully) expose more bare type
    // parameters to the inference engine
    if (Type* simplified = getSimplifiedType(target, false /*writing*/); simplified != target) {
      inferFromTypes(n, source, simplified);
    } else if (core::hasFlag(target->flags, TypeFlags::IndexedAccess)) {
      Type* indexType = getSimplifiedType(target->asIndexedAccessType()->indexType, false /*writing*/);
      // Generally simplifications of instantiable indexes are avoided to keep relationship checking correct, however
      // if our target is an access, we can consider that key of that access to be "instantiated", since we're looking
      // to find the infernce goal in any way we can.
      if (core::hasFlag(indexType->flags, TypeFlags::Instantiable)) {
        Type* distributed = distributeIndexOverObjectType(
            getSimplifiedType(target->asIndexedAccessType()->objectType, false /*writing*/), indexType,
            false /*writing*/);
        if (distributed != nullptr && distributed != target) {
          inferFromTypes(n, source, distributed);
        }
      }
    }
  }
  if (core::hasFlag(source->objectFlags, ObjectFlags::Reference) &&
      core::hasFlag(target->objectFlags, ObjectFlags::Reference) &&
      (source->asTypeReference()->target == target->asTypeReference()->target ||
       (isArrayType(source) && isArrayType(target))) &&
      !(source->asTypeReference()->node != nullptr && target->asTypeReference()->node != nullptr)) {
    // If source and target are references to the same generic type, infer from type arguments
    invokeOnce(n, source, target, &Checker::inferFromReferenceTypeArguments);
  } else if (core::hasFlag(source->flags, TypeFlags::Index) && core::hasFlag(target->flags, TypeFlags::Index)) {
    inferFromContravariantTypes(n, source->asIndexType()->target, target->asIndexType()->target);
  } else if ((isLiteralType(source) || core::hasFlag(source->flags, TypeFlags::String)) &&
             core::hasFlag(target->flags, TypeFlags::Index)) {
    Type* empty = createEmptyObjectTypeFromStringLiteral(source);
    inferFromContravariantTypesWithPriority(n, empty, target->asIndexType()->target, InferencePriorityLiteralKeyof);
  } else if (core::hasFlag(source->flags, TypeFlags::IndexedAccess) &&
             core::hasFlag(target->flags, TypeFlags::IndexedAccess)) {
    inferFromTypes(n, source->asIndexedAccessType()->objectType, target->asIndexedAccessType()->objectType);
    inferFromTypes(n, source->asIndexedAccessType()->indexType, target->asIndexedAccessType()->indexType);
  } else if (core::hasFlag(source->flags, TypeFlags::StringMapping) &&
             core::hasFlag(target->flags, TypeFlags::StringMapping)) {
    if (source->symbol == target->symbol) {
      inferFromTypes(n, source->asStringMappingType()->target, target->asStringMappingType()->target);
    }
  } else if (core::hasFlag(source->flags, TypeFlags::Substitution)) {
    inferFromTypes(n, source->asSubstitutionType()->baseType, target);
    // Make substitute inference at a lower priority
    inferWithPriority(n, getSubstitutionIntersection(source), target, InferencePrioritySubstituteSource);
  } else if (core::hasFlag(target->flags, TypeFlags::Conditional)) {
    invokeOnce(n, source, target, &Checker::inferToConditionalType);
  } else if (core::hasFlag(target->flags, TypeFlags::UnionOrIntersection)) {
    inferToMultipleTypes(n, source, target->types(), target->flags);
  } else if (core::hasFlag(source->flags, TypeFlags::Union)) {
    // Source is a union or intersection type, infer from each constituent type
    for (Type* sourceType : source->types()) {
      inferFromTypes(n, sourceType, target);
    }
  } else if (core::hasFlag(target->flags, TypeFlags::TemplateLiteral)) {
    inferToTemplateLiteralType(n, source, target->asTemplateLiteralType());
  } else {
    source = getReducedType(source);
    if (isGenericMappedType(source) && isGenericMappedType(target)) {
      invokeOnce(n, source, target, &Checker::inferFromGenericMappedTypes);
    }
    if (!((n.priority & InferencePriorityNoConstraints) != 0 &&
          core::hasFlag(source->flags, TypeFlags::Intersection | TypeFlags::Instantiable))) {
      Type* apparentSource = getApparentType(source);
      // getApparentType can return _any_ type, since an indexed access or conditional may simplify to any other
      // type. If that occurs and it doesn't simplify to an object or intersection, we'll need to restart
      // `inferFromTypes` with the simplified source.
      if (apparentSource != source &&
          !core::hasFlag(apparentSource->flags, TypeFlags::Object | TypeFlags::Intersection)) {
        inferFromTypes(n, apparentSource, target);
        return;
      }
      source = apparentSource;
    }
    if (core::hasFlag(source->flags, TypeFlags::Object | TypeFlags::Intersection)) {
      invokeOnce(n, source, target, &Checker::inferFromObjectTypes);
    }
  }
}

void Checker::inferFromAliasTypeArguments(InferenceState& n, Type* source, Type* target) {
  // Source and target are types originating in the same generic type alias declaration.
  // Simply infer from source type arguments to target type arguments, with defaults applied.
  std::span<Type* const> params = cachedTypeAliasParameters(source->alias->symbol);
  int32_t minParams = getMinTypeArgumentCount(params);
  bool nodeIsInJsFile = ast::isInJSFile(source->alias->symbol->valueDeclaration());
  std::vector<Type*> sourceTypes =
      fillMissingTypeArguments(source->alias->typeArguments, params, minParams, nodeIsInJsFile);
  std::vector<Type*> targetTypes =
      fillMissingTypeArguments(target->alias->typeArguments, params, minParams, nodeIsInJsFile);
  inferFromTypeArguments(n, sourceTypes, targetTypes,
                         getAliasVariances(source->alias->symbol, true /*forInference*/).variances);
}

void Checker::inferFromReferenceTypeArguments(InferenceState& n, Type* source, Type* target) {
  inferFromTypeArguments(n, getTypeArguments(source), getTypeArguments(target),
                         getVariances(source->asTypeReference()->target, true /*forInference*/).variances);
}

void Checker::inferFromTypeArguments(InferenceState& n, std::span<Type* const> sourceTypes,
                                     std::span<Type* const> targetTypes, std::span<VarianceFlags const> variances) {
  size_t count = std::min(sourceTypes.size(), targetTypes.size());
  for (size_t i = 0; i < count; ++i) {
    if (i < variances.size() && (variances[i] & VarianceFlags::VarianceMask) == VarianceFlags::Contravariant) {
      inferFromContravariantTypes(n, sourceTypes[i], targetTypes[i]);
    } else {
      inferFromTypes(n, sourceTypes[i], targetTypes[i]);
    }
  }
}

void Checker::inferWithPriority(InferenceState& n, Type* source, Type* target, InferencePriority newPriority) {
  InferencePriority savePriority = n.priority;
  n.priority |= newPriority;
  inferFromTypes(n, source, target);
  n.priority = savePriority;
}

void Checker::inferFromContravariantTypes(InferenceState& n, Type* source, Type* target) {
  n.contravariant = !n.contravariant;
  inferFromTypes(n, source, target);
  n.contravariant = !n.contravariant;
}

void Checker::inferFromContravariantTypesIfStrictFunctionTypes(InferenceState& n, Type* source, Type* target) {
  if (strictFunctionTypes_ || (n.priority & InferencePriorityAlwaysStrict) != 0) {
    inferFromContravariantTypes(n, source, target);
  } else {
    inferFromTypes(n, source, target);
  }
}

void Checker::inferFromContravariantTypesWithPriority(InferenceState& n, Type* source, Type* target,
                                                      InferencePriority newPriority) {
  InferencePriority savePriority = n.priority;
  n.priority |= newPriority;
  inferFromContravariantTypes(n, source, target);
  n.priority = savePriority;
}

namespace {

bool eagerReference(Type* t) {
  return t->kind == TypeKind::TypeReference && t->asTypeReference()->node == nullptr && t->alias == nullptr;
}

// A reference must already exist to be used as a type argument. Three
// steps also cover an intersection whose members carry the original
// intersection as their final (this) argument. Don't resolve any types.
bool madeFromType(const Checker& c, Type* outer, Type* inner, int depth = 3) {
  if (outer == inner) {
    return true;
  }
  if (depth == 0) {
    return false;
  }
  auto contains = [&](std::span<Type* const> parts) {
    return parts.size() <= 32 &&
           std::ranges::any_of(parts, [&](Type* p) { return madeFromType(c, p, inner, depth - 1); });
  };
  return (outer->alias != nullptr && contains(outer->alias->typeArguments)) ||
         (eagerReference(outer) && contains(c.resolvedTypeArguments(outer->asTypeReference()))) ||
         (core::hasFlag(outer->flags, TypeFlags::UnionOrIntersection) && contains(outer->types()));
}

// Can X be identical to F<T>? If so, matching X | F<X> to T | F<T> could
// remove X and F<T> first, leaving the whole F<X> as a candidate for T.
// Use only facts available without asking the relater to resolve more types.
bool distinctFromReference(const Checker& c, Type* x, Type* generic) {
  if (!core::hasFlag(x->flags, TypeFlags::StructuredOrInstantiable)) {
    return true;
  }
  if (generic->kind != TypeKind::Interface) {
    return false;
  }
  InterfaceType* d = generic->asInterfaceType();
  if (!c.interfaceBaseTypesResolved(d) || !c.interfaceResolvedBaseTypes(d).empty()) {
    return false;
  }
  // Without instantiable parts, normalization can only keep the intersection or reduce it to never.
  if (x->flags == TypeFlags::Intersection) {
    return std::ranges::none_of(x->types(), [](Type* t) { return core::hasFlag(t->flags, TypeFlags::Instantiable); });
  }
  // An interface with its own members won't normalize to a base. F has no
  // bases, so its declarations bound the number of properties on F<T>.
  if (x->kind != TypeKind::Interface || x->symbol == nullptr || ast::symbolTableSize(x->symbol->members()) == 0 ||
      !c.membersResolvedForReader(x) || d->declaredMembersState.load(std::memory_order_acquire) != 2) {
    return false;
  }
  StructuredType* obj = x->asStructuredType();
  LazyState* lazy = c.structuredLazyState(obj);
  size_t count = lazy != nullptr ? lazy->layout->properties().size() : c.structuredProperties(obj).size();
  return count > ast::symbolTableSize(c.interfaceDeclaredMembers(d));
}

}  // namespace

bool Checker::knownBefore(Type* t, Type* later) const {
  if (madeFromType(*this, later, t)) {
    return true;
  }
  if (t->alias != nullptr || !madeInCurrentFile(later)) {
    return false;
  }
  if (madeInCurrentFile(t)) {
    if (t->id >= later->id) {
      return false;
    }
  } else {
    auto it = checkedReferences_.find(t);
    if (it == checkedReferences_.end() || it->second > later->id) {
      return false;
    }
  }
  // This file saw t first. An unfinished earlier file could have read a
  // property that creates later before either use here. It cannot create a
  // reference whose argument is a literal or function local to an unreachable module.
  if (activeTask_->earlierFilesFinalAtStart()) {
    return true;
  }
  if (eagerReference(later)) {
    for (Type* arg : resolvedTypeArguments(later->asTypeReference())) {
      if (!madeInCurrentFile(arg) || arg->symbol == nullptr || arg->symbol->declarations().size() != 1) {
        continue;
      }
      ast::Node* decl = arg->symbol->declarations().front();
      if (ast::isFunctionTypeNode(decl) || ast::isObjectLiteralExpression(decl)) {
        ast::SourceFile* file = ast::getSourceFileOfNode(decl);
        if (store_->fileIdOf(file) == activeTask_->visitedFile()) {
          return program_.onlyImportedByLaterFiles(file);
        }
      }
    }
  }
  return false;
}

// An array of an inline type literal gets its own element type. It can't
// have been implicitly instantiated before the annotation was resolved.
bool Checker::arrayOfInlineType(Type* t) {
  if (t->target() != globalArrayType_ || !core::hasFlag(t->objectFlags, ObjectFlags::FromTypeNode)) {
    return false;
  }
  auto args = resolvedTypeArguments(t->asTypeReference());
  if (args.size() != 1) {
    return false;
  }
  Type* element = args.front();
  if (element->kind != TypeKind::Object || element->alias != nullptr || element->symbol == nullptr ||
      core::hasFlag(element->objectFlags, ObjectFlags::Instantiated) || element->symbol->declarations().size() != 1) {
    return false;
  }
  ast::Node* decl = element->symbol->declarations().front();
  if (!ast::isTypeLiteralNode(decl) || decl->parent == nullptr || !ast::isArrayTypeNode(decl->parent)) {
    return false;
  }
  // Only inspect a published result. Don't wait on a claim to justify a shortcut.
  const TypeNodeLinks* links = typeNodeLinks_.tryGet(decl->parent);
  return links != nullptr && loadField(links->resolvedType) == t;
}

// Follow the same wrappers as isDeeplyNestedType without resolving another member.
bool Checker::anyRecursionReference(Type* t, core::FunctionRef<bool(Type*)> matches) {
  Type* ref = getRecursionIdentityTarget(t, true /*cachedOnly*/);
  if (ref->flags == TypeFlags::Intersection) {
    return std::ranges::any_of(ref->types(), [&](Type* member) { return anyRecursionReference(member, matches); });
  }
  return eagerReference(ref) && matches(ref);
}

// An explicit annotation and an instantiation share a cache key. When
// the annotation wins, the reference has its own recursion identity.
// If an instantiation won instead, it would repeat the generic's identity.
bool Checker::hiddenReferenceRepeat(Type* t, std::span<Type* const> stack) {
  return anyRecursionReference(t, [&](Type* ref) {
    auto sameGeneric = [&](Type* earlier) {
      return earlier != ref && earlier->target() == ref->target() &&
             core::hasFlag(earlier->objectFlags | ref->objectFlags, ObjectFlags::FromTypeNode) &&
             !arrayOfInlineType(earlier) && !arrayOfInlineType(ref);
    };
    return std::ranges::any_of(
        stack, [&](Type* p) { return p != t && anyRecursionReference(p, sameGeneric) && !knownBefore(t, p); });
  });
}

// Array's Symbol.unscopables maps the keys of any[] or readonly any[] to
// boolean. Neither the keys nor a keyword value type can infer a parameter.
bool Checker::isClosedArrayMapping(Type* t) {
  if (t->kind != TypeKind::Mapped || !isMappedTypeWithKeyofConstraintDeclaration(t)) {
    return false;
  }
  auto* m = t->asMappedType();
  Type* base = mappedModifiersType(m);
  return (base == anyReadonlyArrayType_ || base == anyArrayType_) &&
         m->declaration->asMappedTypeNode()->nameType == nullptr && m->declaration->type() != nullptr &&
         ast::isKeywordTypeNode(m->declaration->type());
}

// For { new(): X } & typeof C against typeof C, the extra constructor
// adds no properties, calls or index signatures. A class with only the
// implicit new(): C matches the last constructor, so X cannot contribute.
static bool onlyExtraConstructor(Type* source, Type* target) {
  if (source->flags != TypeFlags::Intersection || source->types().size() != 2 || source->types().back() != target ||
      target->kind != TypeKind::Object || !core::hasFlag(target->objectFlags, ObjectFlags::Anonymous) ||
      core::hasFlag(target->objectFlags, ObjectFlags::Instantiated) || target->alias != nullptr ||
      target->symbol == nullptr || target->symbol->declarations().size() != 1) {
    return false;
  }
  auto* cls = target->symbol->declarations().front();
  if (!ast::isClassDeclaration(cls) || cls->parent == nullptr || !ast::isSourceFile(cls->parent) ||
      ast::isInJSFile(cls) || !cls->typeParameters().empty() || cls->asClassDeclaration()->heritageClauses != nullptr ||
      std::ranges::any_of(cls->members(), [](ast::Node* m) { return ast::isConstructorDeclaration(m); })) {
    return false;
  }
  Type* extra = source->types().front();
  if (extra->kind != TypeKind::Object || extra->symbol == nullptr || extra->symbol->declarations().size() != 1) {
    return false;
  }
  auto* literal = extra->symbol->declarations().front();
  if (!ast::isTypeLiteralNode(literal) || literal->members().size() != 1) {
    return false;
  }
  auto* ctor = literal->members().front();
  return ast::isConstructSignatureDeclaration(ctor) && ctor->parameters().empty() && ctor->typeParameters().empty();
}

// With every argument present and a bare parameter as the target, one
// more alias step can only offer the source argument. Use the variance
// already measured by this task. The candidate still needs confirmation.
bool Checker::checkAliasCandidates(InferenceState& n, Type* source, Type* target) {
  if (n.priority != InferencePriorityReturnType || n.propagationType != nullptr ||
      source->alias->typeArguments.size() != 1 || target->alias->typeArguments.size() != 1 ||
      cachedTypeAliasParameters(source->alias->symbol).size() != 1) {
    return false;
  }
  Type* s = source->alias->typeArguments.front();
  Type* t = target->alias->typeArguments.front();
  const auto* variance = varianceLinks_.tryGet(source->alias->symbol);
  if (s == wildcardType_ || s == blockedStringType_ || t->kind != TypeKind::TypeParameter || t->alias != nullptr ||
      getInferenceInfoForType(n, t) == nullptr || variance == nullptr || !variance->computed ||
      variance->variances.size() != 1) {
    return false;
  }
  bool checking = n.checkingCandidates;
  n.checkingCandidates = true;
  inferFromTypeArguments(n, source->alias->typeArguments, target->alias->typeArguments, variance->variances);
  n.checkingCandidates = checking;
  return true;
}

// Stopping at a repeated reference or following it can give the same candidates.
// Inspect its arguments and at most one more layer, as in Array<ConcatArray<T>>.
// Don't resolve a deferred argument or measure variance just to decide whether to retry.
bool Checker::repeatsReferenceInference(InferenceState& n, Type* source, Type* target, bool nested) {
  if (source == target || !eagerReference(source) || !eagerReference(target) ||
      (source->target() != target->target() && !(isArrayType(source) && isArrayType(target)))) {
    return false;
  }
  Type* generic = source->target();
  const VarianceLinks* variance = nullptr;
  if (generic != globalArrayType_ && generic != globalReadonlyArrayType_ &&
      !core::hasFlag(generic->objectFlags, ObjectFlags::Tuple)) {
    variance = varianceLinks_.tryGet(generic->symbol);
    if (variance == nullptr || !variance->computed) {
      return false;
    }
  }
  auto sources = resolvedTypeArguments(source->asTypeReference());
  auto targets = resolvedTypeArguments(target->asTypeReference());
  for (size_t i = 0; i < std::min(sources.size(), targets.size()); ++i) {
    Type* s = sources[i];
    Type* t = targets[i];
    if (t->kind == TypeKind::Substitution && t->asSubstitutionType()->baseType->kind == TypeKind::TypeParameter) {
      if (isNoInferType(t)) {
        continue;
      }
      t = t->asSubstitutionType()->baseType;
    }
    if (!core::hasFlag(t->flags, TypeFlags::StructuredOrInstantiable)) {
      continue;
    }
    bool reverse = variance != nullptr && i < variance->variances.size() &&
                   (variance->variances[i] & VarianceFlags::VarianceMask) == VarianceFlags::Contravariant;
    if (!nested && s->flags == TypeFlags::Union && t->flags == TypeFlags::Union && s->alias == nullptr &&
        t->alias == nullptr && s->types().size() == 2 && t->types().size() == 2 && n.bivariant) {
      // inferFromMatchingTypes pairs references to the same generic, then
      // inferFromTypes has just one source and one bare parameter left.
      Type* f = s->types()[1];
      Type* g = t->types()[1];
      s = s->types()[0];
      t = t->types()[0];
      if (t->kind != TypeKind::TypeParameter) {
        std::swap(t, g);
      }
      if (t->kind != TypeKind::TypeParameter || !eagerReference(g) || g->symbol == nullptr) {
        return false;
      }
      if (s->symbol == g->symbol) {
        std::swap(s, f);
      }
      if (s->symbol == g->symbol || f->symbol != g->symbol || !distinctFromReference(*this, s, g->target()) ||
          !repeatsReferenceInference(n, f, g, true)) {
        return false;
      }
    }
    if (s == wildcardType_ || s == blockedStringType_) {
      return false;
    }
    if (t->kind != TypeKind::TypeParameter) {
      if (nested || !repeatsReferenceInference(n, s, t, true)) {
        return false;
      }
      continue;
    }
    InferenceInfo* info = getInferenceInfoForType(n, t);
    if (info == nullptr) {
      if (s == anyType_ || s == unknownType_ ||
          (s == t && typeParameterConstraint(t->asTypeParameter()) == noConstraintType_)) {
        continue;
      }
      return false;
    }
    if (info->isFixed) {
      continue;
    }
    // A duplicate can still reset the priority or change a top-level inference.
    if (n.priority != info->priority || (n.priority != InferencePriorityReturnType && info->topLevel) ||
        (!n.bivariant && nested)) {
      return false;
    }
    const auto& list = !n.bivariant && n.contravariant != reverse ? info->contraCandidates : info->candidates;
    if (std::ranges::find(list, s) == list.end()) {
      return false;
    }
  }
  return true;
}

// Track both sides along the path. A source can repeat at one depth and
// the target at another. A repetition of the very same type is certain,
// but the order of two instantiations can change at a different task count.
bool Checker::trackInferenceNesting(InferenceState& n, bool reference) {
  Type* source = n.sourceStack.back();
  Type* target = n.targetStack.back();
  Type* previousSource = nullptr;
  Type* previousTarget = nullptr;
  bool sourceExpanded = isDeeplyNestedType(source, n.sourceStack, 2, &previousSource);
  bool targetExpanded = isDeeplyNestedType(target, n.targetStack, 2, &previousTarget);
  auto& depth = n.nesting;
  auto prior = depth.actual;
  if (sourceExpanded) {
    depth.actual |= ExpandingFlags::Source;
  }
  if (targetExpanded) {
    depth.actual |= ExpandingFlags::Target;
  }
  if (!shareInstantiationMaps_ || !varianceStack_.empty() || n.sourceStack.size() < 2) {
    return false;
  }

  bool bothPossible = depth.possible == ExpandingFlags::Both;
  bool repeatedPair = previousSource != nullptr && previousTarget != nullptr &&
                      (source->alias != nullptr || target->alias != nullptr || reference);
  auto track = [&](ExpandingFlags side, Type* t, Type* previous, std::span<Type* const> stack, bool expanded) {
    bool variable = previous != nullptr &&
                    (repeatedPair || eagerReference(t) || t->kind == TypeKind::Mapped ||
                     (t->kind == TypeKind::Object && t->symbol != nullptr &&
                      core::hasFlag(t->symbol->flags(), ast::SymbolFlags::TypeLiteral | ast::SymbolFlags::Method)) ||
                     t->flags == TypeFlags::Intersection || (t->alias != nullptr && t->kind != TypeKind::Conditional));
    if (expanded && !core::hasFlag(prior, side)) {
      // An intersection necessarily follows each of its own constituents.
      if (!variable ||
          (t->flags == TypeFlags::Intersection && std::ranges::find(t->types(), previous) != t->types().end())) {
        depth.certain |= side;
      }
    }
    if (!core::hasFlag(depth.possible, side) &&
        (core::hasFlag(depth.actual, side) || (variable && !knownBefore(t, previous)) ||
         (previous == nullptr && hiddenReferenceRepeat(t, stack)))) {
      depth.possible |= side;
    }
  };
  track(ExpandingFlags::Source, source, previousSource, n.sourceStack, sourceExpanded);
  track(ExpandingFlags::Target, target, previousTarget, n.targetStack, targetExpanded);

  // On a continuing path check the outermost uncertain action once. A
  // nested stop still needs its own check if another order could continue.
  if ((source == target && n.propagationType == nullptr) || depth.possible != ExpandingFlags::Both) {
    return false;
  }
  if (depth.actual == ExpandingFlags::Both ? depth.certain == ExpandingFlags::Both : bothPossible) {
    return false;
  }
  // Return-type inference cannot replace stronger inferences or change
  // whether they came from the top level.
  return std::ranges::any_of(n.inferences, [&](const InferenceInfo* info) {
    return !info->isFixed &&
           ((n.priority & InferencePriorityReturnType) == 0 || info->priority >= InferencePriorityReturnType);
  });
}

// Ensure an inference action is performed only once for the given source and target types.
// This includes two things:
// Avoiding inferring between the same pair of source and target types,
// and avoiding circularly inferring between source and target types.
void Checker::invokeOnce(InferenceState& n, Type* source, Type* target,
                         void (Checker::*action)(InferenceState&, Type*, Type*)) {
  auto [it, inserted] = n.visited.try_emplace(n.key(source, target));
  auto reuse = [&] {
    n.uncertainPriorities += it->second.uncertain;
    if (it->second.partial || (n.uncertainPriorities && n.propagationType != nullptr)) {
      noteOrderDependence();
    }
    n.inferencePriority = std::min(n.inferencePriority, it->second.priority);
  };
  if (!inserted) {
    reuse();
    return;
  }
  // At the root there is no nesting cutoff. A plain object reaches invokeOnce on
  // the one generic member with this same priority. Replay that hit and keep the
  // outer pair too, since a recursive visit can depend on its recorded priority.
  // The branches can be shared, but visited belongs to this inference call.
  if (action == &Checker::inferToConditionalType && n.sourceStack.empty() && !n.contravariant &&
      source->flags == TypeFlags::Object && source->alias == nullptr &&
      !core::hasFlag(source->objectFlags, ObjectFlags::Reference | ObjectFlags::Mapped)) {
    if (Type* part = singleConditionalInferenceTarget(*this, target->asConditionalType())) {
      if (auto hit = n.visited.find(n.key(source, part)); hit != n.visited.end()) {
        it->second = hit->second;
        reuse();
        return;
      }
    }
  }
  // Recursion can reallocate the dense map's values. We only append during inference, so the
  // index survives even when the iterator does not.
  const auto slot = it - n.visited.begin();
  InferencePriority saveInferencePriority = n.inferencePriority;
  n.inferencePriority = InferencePriorityMaxValue;
  // We stop inferring and report a circularity if we encounter duplicate recursion identities on both
  // the source side and the target side.
  size_t before = n.uncertainPriorities;
  auto saved = n.nesting;
  n.sourceStack.push_back(source);
  n.targetStack.push_back(target);
  bool reference = action == &Checker::inferFromReferenceTypeArguments;
  bool uncertain = trackInferenceNesting(n, reference);
  if (uncertain) {
    ++n.uncertainPriorities;
    if (n.propagationType != nullptr) {
      noteOrderDependence();
    }
  }
  if (n.nesting.actual == ExpandingFlags::Both) {
    if (uncertain) {
      bool safe = false;
      if (action == &Checker::inferFromObjectTypes) {
        safe = isClosedArrayMapping(target) ||
               (n.bivariant && n.priority == InferencePriorityNone && onlyExtraConstructor(source, target));
      } else if (action == &Checker::inferFromAliasTypeArguments) {
        safe = checkAliasCandidates(n, source, target);
      } else if (reference && (n.priority == InferencePriorityNone || n.priority == InferencePriorityReturnType)) {
        safe = repeatsReferenceInference(n, source, target);
      }
      if (!safe) {
        noteOrderDependence();
      }
    }
    n.nestedCutoff |= n.checkingCandidates;
    n.inferencePriority = InferencePriorityCircularity;
  } else {
    n.checkingCandidates |= uncertain;
    (this->*action)(n, source, target);
    if (uncertain) {
      n.checkingCandidates = false;
      // The pair itself is visited either way. Its descendants might be
      // reached for the first time on a different path. Only a real cutoff
      // can hide more candidates there, not a hit on a pair in progress.
      if (n.nestedCutoff) {
        for (auto entry = n.visited.begin() + slot + 1; entry != n.visited.end(); ++entry) {
          entry->second.partial = entry->second.priority == InferencePriorityCircularity;
        }
        n.nestedCutoff = false;
      }
    }
  }
  n.targetStack.pop_back();
  n.sourceStack.pop_back();
  n.nesting = saved;
  n.visited.begin()[slot].second.priority = n.inferencePriority;
  n.visited.begin()[slot].second.uncertain = before != n.uncertainPriorities;
  n.inferencePriority = std::min(n.inferencePriority, saveInferencePriority);
}

std::pair<std::vector<Type*>, std::vector<Type*>> Checker::inferFromMatchingTypes(
    InferenceState& n, std::span<Type* const> sources, std::span<Type* const> targets,
    bool (Checker::*matches)(Type*, Type*), bool sort) {
  std::vector<Type*> matchedSources;
  std::vector<Type*> matchedTargets;
  auto appendIfUnique = [](std::vector<Type*>& list, Type* t) {
    if (std::ranges::find(list, t) == list.end()) {
      list.push_back(t);
    }
  };
  for (Type* t : targets) {
    // Identity compares normalized flags. A non-reference object normalizes to itself, so it
    // cannot match a conditional that stayed conditional when normalized for writing. Consult
    // only an existing result to keep first-time resolution in source order.
    const bool staysConditional =
        t->flags == TypeFlags::Conditional && matches == &Checker::isTypeOrBaseIdenticalTo &&
        interns_->cachedTypes_.find({CachedTypeKind::SimplifiedConditionalTypeForWriting, t->id}) == t;
    for (Type* s : sources) {
      if (staysConditional && s->flags == TypeFlags::Object && !core::hasFlag(s->objectFlags, ObjectFlags::Reference)) {
        continue;
      }
      if ((this->*matches)(s, t)) {
        if (!sort) {
          inferFromTypes(n, s, t);
        }
        appendIfUnique(matchedSources, s);
        appendIfUnique(matchedTargets, t);
      }
    }
  }
  if (sort) {
    // Sort target types by decreasing depth of generic instantiations. Intuitively, a successful
    // inference from a type argument with deeper nesting is of higher quality because we've stripped
    // away more layers of type instantiations that otherwise might skew the results.
    std::ranges::stable_sort(matchedTargets, [this](Type* a, Type* b) { return compareTypesAndDepth(a, b) < 0; });
    for (Type* t : matchedTargets) {
      for (Type* s : matchedSources) {
        if ((this->*matches)(s, t)) {
          inferFromTypes(n, s, t);
        }
      }
    }
  }
  std::vector<Type*> remainingSources;
  for (Type* s : sources) {
    if (std::ranges::find(matchedSources, s) == matchedSources.end()) {
      remainingSources.push_back(s);
    }
  }
  std::vector<Type*> remainingTargets;
  for (Type* t : targets) {
    if (std::ranges::find(matchedTargets, t) == matchedTargets.end()) {
      remainingTargets.push_back(t);
    }
  }
  return {std::move(remainingSources), std::move(remainingTargets)};
}

// Compare two types first by depth and then by the regular type ordering.
int Checker::compareTypesAndDepth(Type* t1, Type* t2) {
  int d1 = getTypeDepth(t1, 3);
  int d2 = getTypeDepth(t2, 3);
  if (d1 != d2) {
    return d2 - d1;  // Largest depth sorts first
  }
  return compareTypes(t1, t2);
}

// Return the depth of the given type up to the given maximum depth. For generic aliased types
// and type references, the depth is one plus the largest type argument depth. For union and
// intersection types, the depth is the largest constituent type depth. For all other types,
// the depth is zero. The maximum depth limits infinite recursion of circular types.
int Checker::getTypeDepth(Type* t, int maxDepth) {
  if (maxDepth != 0) {
    if (t->alias != nullptr && !t->alias->typeArguments.empty()) {
      return getTypeListDepth(t->alias->typeArguments, maxDepth - 1) + 1;
    }
    if (core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {
      if (std::span<Type* const> typeArguments = getTypeArguments(t); !typeArguments.empty()) {
        return getTypeListDepth(typeArguments, maxDepth - 1) + 1;
      }
    }
    if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
      return getTypeListDepth(t->types(), maxDepth);
    }
  }
  return 0;
}

int Checker::getTypeListDepth(std::span<Type* const> types, int maxDepth) {
  int depth = 0;
  for (Type* t : types) {
    depth = std::max(depth, getTypeDepth(t, maxDepth));
  }
  return depth;
}

void Checker::inferToMultipleTypes(InferenceState& n, Type* source, std::span<Type* const> targets,
                                   TypeFlags targetFlags) {
  int typeVariableCount = 0;
  if (core::hasFlag(targetFlags, TypeFlags::Union)) {
    Type* nakedTypeVariable = nullptr;
    std::vector<Type*> sources;
    if (core::hasFlag(source->flags, TypeFlags::Union)) {
      sources.assign(source->types().begin(), source->types().end());
    } else {
      sources.push_back(source);
    }
    std::vector<bool> matched(sources.size(), false);
    size_t before = n.uncertainPriorities;
    bool inferenceCircularity = false;
    // First infer to types that are not naked type variables. For each source type we
    // track whether inferences were made from that particular type to some target with
    // equal priority (i.e. of equal quality) to what we would infer for a naked type
    // parameter.
    for (Type* t : targets) {
      if (getInferenceInfoForType(n, t) != nullptr) {
        nakedTypeVariable = t;
        ++typeVariableCount;
      } else {
        for (size_t i = 0; i < sources.size(); ++i) {
          InferencePriority saveInferencePriority = n.inferencePriority;
          n.inferencePriority = InferencePriorityMaxValue;
          inferFromTypes(n, sources[i], t);
          if (n.inferencePriority == n.priority) {
            matched[i] = true;
          }
          inferenceCircularity = inferenceCircularity || n.inferencePriority == InferencePriorityCircularity;
          n.inferencePriority = std::min(n.inferencePriority, saveInferencePriority);
        }
      }
    }
    if (typeVariableCount == 0) {
      // If every target is an intersection of types containing a single naked type variable,
      // make a lower priority inference to that type variable. This handles inferring from
      // 'A | B' to 'T & (X | Y)' where we want to infer 'A | B' for T.
      Type* intersectionTypeVariable = getSingleTypeVariableFromIntersectionTypes(n, targets);
      if (intersectionTypeVariable != nullptr) {
        inferWithPriority(n, source, intersectionTypeVariable, InferencePriorityNakedTypeVariable);
      }
      return;
    }
    // If the target has a single naked type variable and no inference circularities were
    // encountered above (meaning we explored the types fully), create a union of the source
    // types from which no inferences have been made so far and infer from that union to the
    // naked type variable.
    // A skipped duplicate can still change the priority saved in visited.
    // A union with one naked variable uses that priority to select sources.
    if (typeVariableCount == 1 && before != n.uncertainPriorities) {
      noteOrderDependence();
    }
    if (typeVariableCount == 1 && !inferenceCircularity) {
      std::vector<Type*> unmatched;
      for (size_t i = 0; i < sources.size(); ++i) {
        if (!matched[i]) {
          unmatched.push_back(sources[i]);
        }
      }
      if (!unmatched.empty()) {
        inferFromTypes(n, getUnionType(unmatched), nakedTypeVariable);
        return;
      }
    }
  } else {
    // We infer from types that are not naked type variables first so that inferences we
    // make from nested naked type variables and given slightly higher priority by virtue
    // of being first in the candidates array.
    for (Type* t : targets) {
      if (getInferenceInfoForType(n, t) != nullptr) {
        ++typeVariableCount;
      } else {
        inferFromTypes(n, source, t);
      }
    }
  }
  // Inferences directly to naked type variables are given lower priority as they are
  // less specific. For example, when inferring from Promise<string> to T | Promise<T>,
  // we want to infer string for T, not Promise<string> | string. For intersection types
  // we only infer to single naked type variables.
  if ((core::hasFlag(targetFlags, TypeFlags::Intersection) && typeVariableCount == 1) ||
      (!core::hasFlag(targetFlags, TypeFlags::Intersection) && typeVariableCount > 0)) {
    for (Type* t : targets) {
      if (getInferenceInfoForType(n, t) != nullptr) {
        inferWithPriority(n, source, t, InferencePriorityNakedTypeVariable);
      }
    }
  }
}

void Checker::inferToMultipleTypesWithPriority(InferenceState& n, Type* source, std::span<Type* const> targets,
                                               TypeFlags targetFlags, InferencePriority newPriority) {
  InferencePriority savePriority = n.priority;
  n.priority |= newPriority;
  inferToMultipleTypes(n, source, targets, targetFlags);
  n.priority = savePriority;
}

void Checker::inferToConditionalType(InferenceState& n, Type* source, Type* target) {
  if (core::hasFlag(source->flags, TypeFlags::Conditional)) {
    Type* s = getNonDistributedConditionalType(source);
    inferFromTypes(n, s->asConditionalType()->checkType, target->asConditionalType()->checkType);
    inferFromTypes(n, s->asConditionalType()->extendsType, target->asConditionalType()->extendsType);
    inferFromTypes(n, getTrueTypeFromConditionalType(s), getTrueTypeFromConditionalType(target));
    inferFromTypes(n, getFalseTypeFromConditionalType(s), getFalseTypeFromConditionalType(target));
  } else {
    Type* targetTypes[] = {getTrueTypeFromConditionalType(target), getFalseTypeFromConditionalType(target)};
    inferToMultipleTypesWithPriority(n, source, targetTypes, target->flags,
                                     n.contravariant ? InferencePriorityContravariantConditional : 0);
  }
}

void Checker::inferToTemplateLiteralType(InferenceState& n, Type* source, TemplateLiteralType* target) {
  std::optional<std::vector<Type*>> matches = inferTypesFromTemplateLiteralType(
      source, target, [this](Type* s, Type* t, bool report) { return compareTypesAssignable(s, t, report); });
  std::span<Type* const> types = target->types;
  // When the target template literal contains only placeholders (meaning that inference is intended to extract
  // single characters and remainder strings) and inference fails to produce matches, we want to infer 'never' for
  // each placeholder such that instantiation with the inferred value(s) produces 'never', a type for which an
  // assignment check will fail. If we make no inferences, we'll likely end up with the constraint 'string' which,
  // upon instantiation, would collapse all the placeholders to just 'string', and an assignment check might
  // succeed. That would be a pointless and confusing outcome.
  bool hasMatches = matches.has_value() && !matches->empty();
  if (hasMatches || std::ranges::all_of(target->texts, [](std::string_view s) { return s.empty(); })) {
    for (size_t i = 0; i < types.size(); ++i) {
      Type* targetType = types[i];
      Type* sourceType = hasMatches ? (*matches)[i] : neverType_;
      // If we are inferring from a string literal type to a type variable whose constraint includes one of the
      // allowed template literal placeholder types, infer from a literal type corresponding to the constraint.
      if (core::hasFlag(sourceType->flags, TypeFlags::StringLiteral) &&
          core::hasFlag(targetType->flags, TypeFlags::TypeVariable)) {
        if (InferenceInfo* inferenceContext = getInferenceInfoForType(n, targetType); inferenceContext != nullptr) {
          Type* constraint = getBaseConstraintOfType(inferenceContext->typeParameter);
          if (constraint != nullptr && !isTypeAny(constraint)) {
            TypeFlags allTypeFlags = TypeFlags::None;
            Type* singleSlot = nullptr;
            for (Type* t : constraint->distributed(singleSlot)) {
              allTypeFlags |= t->flags;
            }
            // If the constraint contains `string`, we don't need to look for a more preferred type
            if (!core::hasFlag(allTypeFlags, TypeFlags::String)) {
              std::string_view str = getStringLiteralValue(sourceType);
              // If the type contains `number` or a number literal and the string isn't a valid number, exclude
              // numbers
              if (core::hasFlag(allTypeFlags, TypeFlags::NumberLike) && !isValidNumberString(str, true)) {
                allTypeFlags = allTypeFlags & ~TypeFlags::NumberLike;
              }
              // If the type contains `bigint` or a bigint literal and the string isn't a valid bigint, exclude
              // bigints
              if (core::hasFlag(allTypeFlags, TypeFlags::BigIntLike) && !isValidBigIntString(str, true)) {
                allTypeFlags = allTypeFlags & ~TypeFlags::BigIntLike;
              }
              auto choose = [&](Type* left, Type* right) -> Type* {
                if (!core::hasFlag(right->flags, allTypeFlags)) {
                  return left;
                }
                if (core::hasFlag(left->flags, TypeFlags::String)) {
                  return left;
                }
                if (core::hasFlag(right->flags, TypeFlags::String)) {
                  return sourceType;
                }
                if (core::hasFlag(left->flags, TypeFlags::TemplateLiteral)) {
                  return left;
                }
                if (core::hasFlag(right->flags, TypeFlags::TemplateLiteral) &&
                    isTypeMatchedByTemplateLiteralType(
                        sourceType, right->asTemplateLiteralType(),
                        [this](Type* s, Type* t, bool report) { return compareTypesAssignable(s, t, report); })) {
                  return sourceType;
                }
                if (core::hasFlag(left->flags, TypeFlags::StringMapping)) {
                  return left;
                }
                if (core::hasFlag(right->flags, TypeFlags::StringMapping) &&
                    str == applyStringMapping(right->symbol, str)) {
                  return sourceType;
                }
                if (core::hasFlag(left->flags, TypeFlags::StringLiteral)) {
                  return left;
                }
                if (core::hasFlag(right->flags, TypeFlags::StringLiteral) && getStringLiteralValue(right) == str) {
                  return right;
                }
                if (core::hasFlag(left->flags, TypeFlags::Number)) {
                  return left;
                }
                if (core::hasFlag(right->flags, TypeFlags::Number)) {
                  return getNumberLiteralType(jsnum::fromString(str));
                }
                if (core::hasFlag(left->flags, TypeFlags::Enum)) {
                  return left;
                }
                if (core::hasFlag(right->flags, TypeFlags::Enum)) {
                  return getNumberLiteralType(jsnum::fromString(str));
                }
                if (core::hasFlag(left->flags, TypeFlags::NumberLiteral)) {
                  return left;
                }
                if (core::hasFlag(right->flags, TypeFlags::NumberLiteral) &&
                    getNumberLiteralValue(right) == jsnum::fromString(str)) {
                  return right;
                }
                if (core::hasFlag(left->flags, TypeFlags::BigInt)) {
                  return left;
                }
                if (core::hasFlag(right->flags, TypeFlags::BigInt)) {
                  jsnum::PseudoBigInt bi = jsnum::parseValidBigInt(str);
                  return getBigIntLiteralType(BigIntValue{bi.negative, bi.base10Value});
                }
                if (core::hasFlag(left->flags, TypeFlags::BigIntLiteral)) {
                  return left;
                }
                if (core::hasFlag(right->flags, TypeFlags::BigIntLiteral) &&
                    getBigIntLiteralValue(right).toPseudoBigInt().toString() == str) {
                  return right;
                }
                if (core::hasFlag(left->flags, TypeFlags::Boolean)) {
                  return left;
                }
                if (core::hasFlag(right->flags, TypeFlags::Boolean)) {
                  if (str == "true") {
                    return trueType_;
                  }
                  if (str == "false") {
                    return falseType_;
                  }
                  return booleanType_;
                }
                if (core::hasFlag(left->flags, TypeFlags::BooleanLiteral)) {
                  return left;
                }
                if (core::hasFlag(right->flags, TypeFlags::BooleanLiteral) &&
                    (getBooleanLiteralValue(right) ? "true" : "false") == str) {
                  return right;
                }
                if (core::hasFlag(left->flags, TypeFlags::Undefined)) {
                  return left;
                }
                if (core::hasFlag(right->flags, TypeFlags::Undefined) &&
                    right->asIntrinsicType()->intrinsicName == str) {
                  return right;
                }
                if (core::hasFlag(left->flags, TypeFlags::Null)) {
                  return left;
                }
                if (core::hasFlag(right->flags, TypeFlags::Null) && right->asIntrinsicType()->intrinsicName == str) {
                  return right;
                }
                return left;
              };
              Type* matchingType = neverType_;
              Type* slot = nullptr;
              for (Type* t : constraint->distributed(slot)) {
                matchingType = choose(matchingType, t);
              }
              if (!core::hasFlag(matchingType->flags, TypeFlags::Never)) {
                inferFromTypes(n, matchingType, targetType);
                continue;
              }
            }
          }
        }
      }
      inferFromTypes(n, sourceType, targetType);
    }
  }
}

void Checker::inferFromGenericMappedTypes(InferenceState& n, Type* source, Type* target) {
  // The source and target types are generic types { [P in S]: X } and { [P in T]: Y }, so we infer
  // from S to T and from X to Y.
  inferFromTypes(n, getConstraintTypeFromMappedType(source), getConstraintTypeFromMappedType(target));
  inferFromTypes(n, getTemplateTypeFromMappedType(source), getTemplateTypeFromMappedType(target));
  Type* sourceNameType = getNameTypeFromMappedType(source);
  Type* targetNameType = getNameTypeFromMappedType(target);
  if (sourceNameType != nullptr && targetNameType != nullptr) {
    inferFromTypes(n, sourceNameType, targetNameType);
  }
}

void Checker::inferFromObjectTypes(InferenceState& n, Type* source, Type* target) {
  if (core::hasFlag(source->objectFlags, ObjectFlags::Reference) &&
      core::hasFlag(target->objectFlags, ObjectFlags::Reference) &&
      (source->target() == target->target() || (isArrayType(source) && isArrayType(target)))) {
    // If source and target are references to the same generic type, infer from type arguments
    inferFromReferenceTypeArguments(n, source, target);
    return;
  }
  if (isGenericMappedType(source) && isGenericMappedType(target)) {
    inferFromGenericMappedTypes(n, source, target);
  }
  if (core::hasFlag(target->objectFlags, ObjectFlags::Mapped) &&
      target->asMappedType()->declaration->asMappedTypeNode()->nameType == nullptr) {
    Type* constraintType = getConstraintTypeFromMappedType(target);
    if (inferToMappedType(n, source, target, constraintType)) {
      return;
    }
  }
  // Infer from the members of source and target only if the two types are possibly related
  if (typesDefinitelyUnrelated(source, target)) {
    return;
  }
  if (isArrayOrTupleType(source)) {
    if (isTupleType(target)) {
      int32_t sourceArity = getTypeReferenceArity(source);
      int32_t targetArity = getTypeReferenceArity(target);
      std::span<Type* const> elementTypes = getTypeArguments(target);
      TupleType* targetTuple = target->target()->asTupleType();
      std::span<TupleElementInfo const> elementInfos = targetTuple->elementInfos;
      auto at = [](int32_t i) { return static_cast<size_t>(i); };
      // When source and target are tuple types with the same structure (fixed, variadic, and rest are matched
      // to the same kind in each position), simply infer between the element types.
      if (isTupleType(source) && isTupleTypeStructureMatching(source, target)) {
        for (int32_t i = 0; i < targetArity; ++i) {
          inferFromTypes(n, getTypeArguments(source)[at(i)], elementTypes[at(i)]);
        }
        return;
      }
      int32_t startLength = 0;
      int32_t endLength = 0;
      if (isTupleType(source)) {
        TupleType* sourceTuple = source->target()->asTupleType();
        startLength = std::min(sourceTuple->fixedLength, targetTuple->fixedLength);
        if (core::hasFlag(targetTuple->combinedFlags, ElementFlags::Variable)) {
          endLength = std::min(getEndElementCount(sourceTuple, ElementFlags::Fixed),
                               getEndElementCount(targetTuple, ElementFlags::Fixed));
        }
      }
      // Infer between starting fixed elements.
      for (int32_t i = 0; i < startLength; ++i) {
        inferFromTypes(n, getTypeArguments(source)[at(i)], elementTypes[at(i)]);
      }
      if (!isTupleType(source) ||
          (sourceArity - startLength - endLength == 1 &&
           core::hasFlag(source->target()->asTupleType()->elementInfos[at(startLength)].flags, ElementFlags::Rest))) {
        // Single rest element remains in source, infer from that to every element in target
        Type* restType = getTypeArguments(source)[at(startLength)];
        for (int32_t i = startLength; i < targetArity - endLength; ++i) {
          Type* t = restType;
          if (core::hasFlag(elementInfos[at(i)].flags, ElementFlags::Variadic)) {
            t = createArrayType(t);
          }
          inferFromTypes(n, t, elementTypes[at(i)]);
        }
      } else {
        int32_t middleLength = targetArity - startLength - endLength;
        if (middleLength == 2) {
          ElementFlags first = elementInfos[at(startLength)].flags;
          ElementFlags second = elementInfos[at(startLength + 1)].flags;
          if (core::hasFlag(first & second, ElementFlags::Variadic)) {
            // Middle of target is [...T, ...U] and source is tuple type
            InferenceInfo* targetInfo = getInferenceInfoForType(n, elementTypes[at(startLength)]);
            if (targetInfo != nullptr && targetInfo->impliedArity >= 0) {
              // Infer slices from source based on implied arity of T.
              inferFromTypes(n, sliceTupleType(source, startLength, endLength + sourceArity - targetInfo->impliedArity),
                             elementTypes[at(startLength)]);
              inferFromTypes(n, sliceTupleType(source, startLength + targetInfo->impliedArity, endLength),
                             elementTypes[at(startLength + 1)]);
            }
          } else if (core::hasFlag(first, ElementFlags::Variadic) && core::hasFlag(second, ElementFlags::Rest)) {
            // Middle of target is [...T, ...rest] and source is tuple type
            // if T is constrained by a fixed-size tuple we might be able to use its arity to infer T
            if (InferenceInfo* info = getInferenceInfoForType(n, elementTypes[at(startLength)]); info != nullptr) {
              Type* constraint = getBaseConstraintOfType(info->typeParameter);
              if (constraint != nullptr && isTupleType(constraint) &&
                  !core::hasFlag(constraint->target()->asTupleType()->combinedFlags, ElementFlags::Variable)) {
                int32_t impliedArity = constraint->target()->asTupleType()->fixedLength;
                inferFromTypes(n, sliceTupleType(source, startLength, sourceArity - (startLength + impliedArity)),
                               elementTypes[at(startLength)]);
                if (Type* restType =
                        getElementTypeOfSliceOfTupleType(source, startLength + impliedArity, endLength, false, false);
                    restType != nullptr) {
                  inferFromTypes(n, restType, elementTypes[at(startLength + 1)]);
                }
              }
            }
          } else if (core::hasFlag(first, ElementFlags::Rest) && core::hasFlag(second, ElementFlags::Variadic)) {
            // Middle of target is [...rest, ...T] and source is tuple type
            // if T is constrained by a fixed-size tuple we might be able to use its arity to infer T
            if (InferenceInfo* info = getInferenceInfoForType(n, elementTypes[at(startLength + 1)]); info != nullptr) {
              Type* constraint = getBaseConstraintOfType(info->typeParameter);
              if (constraint != nullptr && isTupleType(constraint) &&
                  !core::hasFlag(constraint->target()->asTupleType()->combinedFlags, ElementFlags::Variable)) {
                int32_t impliedArity = constraint->target()->asTupleType()->fixedLength;
                int32_t endIndex = sourceArity - getEndElementCount(targetTuple, ElementFlags::Fixed);
                int32_t startIndex = endIndex - impliedArity;
                if (startIndex >= startLength) {
                  auto count = static_cast<size_t>(endIndex - startIndex);
                  Type* trailingSlice = createTupleTypeEx(
                      getTypeArguments(source).subspan(at(startIndex), count),
                      source->target()->asTupleType()->elementInfos.subspan(at(startIndex), count), false /*readonly*/);
                  if (Type* restType =
                          getElementTypeOfSliceOfTupleType(source, startLength, endLength + impliedArity, false, false);
                      restType != nullptr) {
                    inferFromTypes(n, restType, elementTypes[at(startLength)]);
                  }
                  inferFromTypes(n, trailingSlice, elementTypes[at(startLength + 1)]);
                }
              }
            }
          }
        } else if (middleLength == 1 && core::hasFlag(elementInfos[at(startLength)].flags, ElementFlags::Variadic)) {
          // Middle of target is exactly one variadic element. Infer the slice between the fixed parts in the source.
          // If target ends in optional element(s), make a lower priority a speculative inference.
          InferencePriority priority = core::hasFlag(elementInfos[at(targetArity - 1)].flags, ElementFlags::Optional)
                                           ? InferencePrioritySpeculativeTuple
                                           : InferencePriorityNone;
          Type* sourceSlice = sliceTupleType(source, startLength, endLength);
          inferWithPriority(n, sourceSlice, elementTypes[at(startLength)], priority);
        } else if (middleLength == 1 && core::hasFlag(elementInfos[at(startLength)].flags, ElementFlags::Rest)) {
          // Middle of target is exactly one rest element. If middle of source is not empty, infer union of middle
          // element types.
          if (Type* restType = getElementTypeOfSliceOfTupleType(source, startLength, endLength, false, false);
              restType != nullptr) {
            inferFromTypes(n, restType, elementTypes[at(startLength)]);
          }
        }
      }
      // Infer between ending fixed elements
      for (int32_t i = 0; i < endLength; ++i) {
        inferFromTypes(n, getTypeArguments(source)[at(sourceArity - i - 1)], elementTypes[at(targetArity - i - 1)]);
      }
      return;
    }
    if (isArrayType(target)) {
      inferFromIndexTypes(n, source, target);
      return;
    }
  }
  inferFromProperties(n, source, target);
  inferFromSignatures(n, source, target, SignatureKind::Call);
  inferFromSignatures(n, source, target, SignatureKind::Construct);
  inferFromIndexTypes(n, source, target);
}

void Checker::inferFromProperties(InferenceState& n, Type* source, Type* target) {
  for (ast::Symbol* targetProp : getPropertiesOfObjectType(target)) {
    ast::Symbol* sourceProp = getPropertyOfType(source, targetProp->name());
    if (sourceProp != nullptr) {
      inferFromTypes(n,
                     removeMissingType(getTypeOfSymbol(sourceProp),
                                       core::hasFlag(sourceProp->flags(), ast::SymbolFlags::Optional)),
                     removeMissingType(getTypeOfSymbol(targetProp),
                                       core::hasFlag(targetProp->flags(), ast::SymbolFlags::Optional)));
    }
  }
}

void Checker::inferFromSignatures(InferenceState& n, Type* source, Type* target, SignatureKind kind) {
  std::span<Signature* const> sourceSignatures = getSignaturesOfType(source, kind);
  size_t sourceLen = sourceSignatures.size();
  if (sourceLen > 0) {
    // We match source and target signatures from the bottom up, and if the source has fewer signatures
    // than the target, we infer from the first source signature to the excess target signatures.
    std::span<Signature* const> targetSignatures = getSignaturesOfType(target, kind);
    size_t targetLen = targetSignatures.size();
    for (size_t i = 0; i < targetLen; ++i) {
      int64_t sourceIndex = std::max<int64_t>(
          static_cast<int64_t>(sourceLen) - static_cast<int64_t>(targetLen) + static_cast<int64_t>(i), 0);
      inferFromSignature(n, getBaseSignature(sourceSignatures[static_cast<size_t>(sourceIndex)]),
                         getErasedSignature(targetSignatures[i]));
    }
  }
}

void Checker::inferFromSignature(InferenceState& n, Signature* source, Signature* target) {
  if (!core::hasFlag(source->flags, SignatureFlags::IsNonInferrable)) {
    bool saveBivariant = n.bivariant;
    ast::Kind kind = target->declaration != nullptr ? target->declaration->kind : ast::Kind::Unknown;
    // Once we descend into a bivariant signature we remain bivariant for all nested inferences
    n.bivariant = n.bivariant || kind == ast::Kind::MethodDeclaration || kind == ast::Kind::MethodSignature ||
                  kind == ast::Kind::Constructor;
    applyToParameterTypes(source, target,
                          [&](Type* s, Type* t) { inferFromContravariantTypesIfStrictFunctionTypes(n, s, t); });
    n.bivariant = saveBivariant;
  }
  applyToReturnTypes(source, target, [&](Type* s, Type* t) { inferFromTypes(n, s, t); });
}

void Checker::applyToParameterTypes(Signature* source, Signature* target,
                                    core::FunctionRef<void(Type*, Type*)> callback) {
  int32_t sourceCount = getParameterCount(source);
  int32_t targetCount = getParameterCount(target);
  Type* sourceRestType = getEffectiveRestType(source);
  Type* targetRestType = getEffectiveRestType(target);
  int32_t targetNonRestCount = targetCount;
  if (targetRestType != nullptr) {
    --targetNonRestCount;
  }
  int32_t paramCount = targetNonRestCount;
  if (sourceRestType == nullptr) {
    paramCount = std::min(sourceCount, targetNonRestCount);
  }
  if (Type* sourceThisType = getThisTypeOfSignature(source); sourceThisType != nullptr) {
    if (Type* targetThisType = getThisTypeOfSignature(target); targetThisType != nullptr) {
      callback(sourceThisType, targetThisType);
    }
  }
  for (int32_t i = 0; i < paramCount; ++i) {
    callback(getTypeAtPosition(source, i), getTypeAtPosition(target, i));
  }
  if (targetRestType != nullptr) {
    bool readonly = isConstTypeVariable(targetRestType, 0) &&
                    !someType(targetRestType, [this](Type* t) { return isMutableArrayLikeType(t); });
    callback(getRestTypeAtPosition(source, paramCount, readonly), targetRestType);
  }
}

void Checker::applyToReturnTypes(Signature* source, Signature* target, core::FunctionRef<void(Type*, Type*)> callback) {
  if (TypePredicate* targetTypePredicate = getTypePredicateOfSignature(target); targetTypePredicate != nullptr) {
    TypePredicate* sourceTypePredicate = getTypePredicateOfSignature(source);
    if (sourceTypePredicate != nullptr && typePredicateKindsMatch(sourceTypePredicate, targetTypePredicate) &&
        sourceTypePredicate->t != nullptr && targetTypePredicate->t != nullptr) {
      callback(sourceTypePredicate->t, targetTypePredicate->t);
      return;
    }
  }
  Type* targetReturnType = getReturnTypeOfSignature(target);
  if (couldContainTypeVariables(targetReturnType)) {
    callback(getReturnTypeOfSignature(source), targetReturnType);
  }
}

void Checker::inferFromIndexTypes(InferenceState& n, Type* source, Type* target) {
  // Inferences across mapped type index signatures are pretty much the same a inferences to homomorphic variables
  InferencePriority priority = InferencePriorityNone;
  if (core::hasFlag(source->objectFlags & target->objectFlags, ObjectFlags::Mapped)) {
    priority = InferencePriorityHomomorphicMappedType;
  }
  std::span<IndexInfo* const> indexInfos = getIndexInfosOfType(target);
  if (isObjectTypeWithInferableIndex(source)) {
    for (IndexInfo* targetInfo : indexInfos) {
      std::vector<Type*> propTypes;
      for (ast::Symbol* prop : getPropertiesOfType(source)) {
        if (isApplicableIndexType(getLiteralTypeFromProperty(prop, TypeFlags::StringOrNumberLiteralOrUnique, false),
                                  targetInfo->keyType)) {
          Type* propType = getTypeOfSymbol(prop);
          if (core::hasFlag(prop->flags(), ast::SymbolFlags::Optional)) {
            propType = removeMissingOrUndefinedType(propType);
          }
          propTypes.push_back(propType);
        }
      }
      for (IndexInfo* info : getIndexInfosOfType(source)) {
        if (isApplicableIndexType(info->keyType, targetInfo->keyType)) {
          propTypes.push_back(info->valueType);
        }
      }
      if (!propTypes.empty()) {
        inferWithPriority(n, getUnionType(propTypes), targetInfo->valueType, priority);
      }
    }
  }
  for (IndexInfo* targetInfo : indexInfos) {
    IndexInfo* sourceInfo = getApplicableIndexInfo(source, targetInfo->keyType);
    if (sourceInfo != nullptr) {
      inferWithPriority(n, sourceInfo->valueType, targetInfo->valueType, priority);
    }
  }
}

bool Checker::inferToMappedType(InferenceState& n, Type* source, Type* target, Type* constraintType) {
  if (core::hasFlag(constraintType->flags, TypeFlags::Union) ||
      core::hasFlag(constraintType->flags, TypeFlags::Intersection)) {
    bool result = false;
    for (Type* t : constraintType->types()) {
      result = inferToMappedType(n, source, target, t) || result;
    }
    return result;
  }
  if (core::hasFlag(constraintType->flags, TypeFlags::Index)) {
    // We're inferring from some source type S to a homomorphic mapped type { [P in keyof T]: X },
    // where T is a type variable. Use inferTypeForHomomorphicMappedType to infer a suitable source
    // type and then make a secondary inference from that type to T. We make a secondary inference
    // such that direct inferences to T get priority over inferences to Partial<T>, for example.
    InferenceInfo* inference = getInferenceInfoForType(n, constraintType->asIndexType()->target);
    if (inference != nullptr && !inference->isFixed && !isFromInferenceBlockedSource(source)) {
      if (Type* inferredType = inferTypeForHomomorphicMappedType(source, target, constraintType);
          inferredType != nullptr) {
        // We assign a lower priority to inferences made from types containing non-inferrable
        // types because we may only have a partial result (i.e. we may have failed to make
        // reverse inferences for some properties).
        inferWithPriority(n, inferredType, inference->typeParameter,
                          core::hasFlag(source->objectFlags, ObjectFlags::NonInferrableType)
                              ? InferencePriorityPartialHomomorphicMappedType
                              : InferencePriorityHomomorphicMappedType);
      }
    }
    return true;
  }
  if (core::hasFlag(constraintType->flags, TypeFlags::TypeParameter)) {
    // We're inferring from some source type S to a mapped type { [P in K]: X }, where K is a type
    // parameter. First infer from 'keyof S' to K.
    inferWithPriority(n,
                      getIndexTypeEx(source, interns_->patternForType_.contains(source) ? IndexFlags::NoIndexSignatures
                                                                                        : IndexFlags::None),
                      constraintType, InferencePriorityMappedTypeConstraint);
    // If K is constrained to a type C, also infer to C. Thus, for a mapped type { [P in K]: X },
    // where K extends keyof T, we make the same inferences as for a homomorphic mapped type
    // { [P in keyof T]: X }. This enables us to make meaningful inferences when the target is a
    // Pick<T, K>.
    Type* extendedConstraint = getConstraintOfType(constraintType);
    if (extendedConstraint != nullptr && inferToMappedType(n, source, target, extendedConstraint)) {
      return true;
    }
    // If no inferences can be made to K's constraint, infer from a union of the property types
    // in the source to the template type X.
    std::vector<Type*> types;
    for (ast::Symbol* prop : getPropertiesOfType(source)) {
      types.push_back(getTypeOfSymbol(prop));
    }
    for (IndexInfo* info : getIndexInfosOfType(source)) {
      types.push_back(info != enumNumberIndexInfo_ ? info->valueType : neverType_);
    }
    inferFromTypes(n, getUnionType(types), getTemplateTypeFromMappedType(target));
    return true;
  }
  return false;
}

// Infer a suitable input type for a homomorphic mapped type { [P in keyof T]: X }. We construct
// an object type with the same set of properties as the source type, where the type of each
// property is computed by inferring from the source property type to X for the type
// variable T[P] (i.e. we treat the type T[P] as the type variable we're inferring for).
Type* Checker::inferTypeForHomomorphicMappedType(Type* source, Type* target, Type* constraint) {
  ReverseMappedTypeKey key{source->id, target->id, constraint->id};
  if (auto found = interns_->reverseHomomorphicMappedCache_.find(key); found != nullptr) {
    return found;
  }
  Type* t = createReverseMappedType(source, target, constraint);
  // A failed inference is not cached, as before: the lookup above always treated a cached nullptr as a miss.
  if (t != nullptr) {
    t = cacheResult(interns_->reverseHomomorphicMappedCache_, key, t);
  }
  return t;
}

Type* Checker::createReverseMappedType(Type* source, Type* target, Type* constraint) {
  // We consider a source type reverse mappable if it has a string index signature or if
  // it has one or more properties and is of a partially inferable type.
  if (!(getIndexInfoOfType(source, stringType_) != nullptr ||
        (!getPropertiesOfType(source).empty() && isPartiallyInferableType(source)))) {
    return nullptr;
  }
  // For arrays and tuples we infer new arrays and tuples where the reverse mapping has been
  // applied to the element type(s).
  if (isArrayType(source)) {
    Type* elementType = inferReverseMappedType(getTypeArguments(source)[0], target, constraint);
    if (elementType == nullptr) {
      return nullptr;
    }
    return createArrayTypeEx(elementType, isReadonlyArrayType(source));
  }
  if (isTupleType(source)) {
    std::vector<Type*> elementTypes;
    for (Type* t : getElementTypes(source)) {
      Type* reversed = inferReverseMappedType(t, target, constraint);
      if (reversed == nullptr) {
        return nullptr;
      }
      elementTypes.push_back(reversed);
    }
    std::span<TupleElementInfo const> elementInfos = source->target()->asTupleType()->elementInfos;
    std::vector<TupleElementInfo> requiredInfos;
    if (core::hasFlag(getMappedTypeModifiers(target), MappedTypeModifiers::IncludeOptional)) {
      requiredInfos.assign(elementInfos.begin(), elementInfos.end());
      for (TupleElementInfo& info : requiredInfos) {
        if (core::hasFlag(info.flags, ElementFlags::Optional)) {
          info = TupleElementInfo{ElementFlags::Required, info.labeledDeclaration};
        }
      }
      elementInfos = requiredInfos;
    }
    return createTupleTypeEx(elementTypes, elementInfos, source->target()->asTupleType()->readonly);
  }
  // For all other object types we infer a new object type where the reverse mapping has been
  // applied to the type of each property.
  Type* reversed = newObjectType(ObjectFlags::ReverseMapped | ObjectFlags::Anonymous, nullptr /*symbol*/);
  reversed->asReverseMappedType()->source = source;
  reversed->asReverseMappedType()->mappedType = target;
  reversed->asReverseMappedType()->constraintType = constraint;
  return reversed;
}

// We consider a type to be partially inferable if it isn't marked non-inferable or if it is
// an object literal type with at least one property of an inferable type. For example, an object
// literal { a: 123, b: x => true } is marked non-inferable because it contains a context sensitive
// arrow function, but is considered partially inferable because property 'a' has an inferable type.
bool Checker::isPartiallyInferableType(Type* t) {
  return !core::hasFlag(t->objectFlags, ObjectFlags::NonInferrableType) ||
         (isObjectLiteralType(t) &&
          std::ranges::any_of(getPropertiesOfType(t),
                              [this](ast::Symbol* prop) { return isPartiallyInferableType(getTypeOfSymbol(prop)); })) ||
         (isTupleType(t) &&
          std::ranges::any_of(getElementTypes(t), [this](Type* e) { return isPartiallyInferableType(e); }));
}

Type* Checker::inferReverseMappedType(Type* source, Type* target, Type* constraint) {
  ReverseMappedTypeKey key{source->id, target->id, constraint->id};
  if (Type* found = interns_->reverseMappedCache_.find(key); found != nullptr) {
    return found;
  }
  reverseMappedSourceStack_.push_back(source);
  reverseMappedTargetStack_.push_back(target);
  ExpandingFlags saveExpandingFlags = reverseExpandingFlags_;
  // Finding a type's recursion identity can infer another reverse mapped type, which pushes onto these stacks. Go's
  // slices keep the old elements when that reallocates, so test copies.
  if (isDeeplyNestedType(source, std::vector<Type*>(reverseMappedSourceStack_), 2)) {
    reverseExpandingFlags_ |= ExpandingFlags::Source;
  }
  if (isDeeplyNestedType(target, std::vector<Type*>(reverseMappedTargetStack_), 2)) {
    reverseExpandingFlags_ |= ExpandingFlags::Target;
  }
  Type* t = nullptr;
  if (reverseExpandingFlags_ != ExpandingFlags::Both) {
    t = inferReverseMappedTypeWorker(source, target, constraint);
  }
  reverseMappedSourceStack_.pop_back();
  reverseMappedTargetStack_.pop_back();
  reverseExpandingFlags_ = saveExpandingFlags;
  // An InternMap entry cannot hold nullptr, so a cutoff is cached as the unknown type a later visit returns; this
  // visit still returns nullptr.
  Type* cached = cacheResult(interns_->reverseMappedCache_, key, t != nullptr ? t : unknownType_);
  // Another task's result, if one got there first; a cutoff still returns nullptr.
  return t != nullptr ? cached : nullptr;
}

Type* Checker::inferReverseMappedTypeWorker(Type* source, Type* target, Type* constraint) {
  Type* typeParameter = getIndexedAccessType(constraint->asIndexType()->target, getTypeParameterFromMappedType(target));
  Type* templateType = getTemplateTypeFromMappedType(target);
  InferenceInfo* inference = newInferenceInfo(typeParameter);
  InferenceInfo* inferences[] = {inference};
  inferTypes(inferences, source, templateType, InferencePriorityNone, false);
  Type* inferred = getTypeFromInference(inference);
  return getWidenedType(inferred != nullptr ? inferred : unknownType_);
}

void Checker::resolveReverseMappedTypeMembers(Type* t) {
  ReverseMappedType* r = t->asReverseMappedType();
  IndexInfo* indexInfo = getIndexInfoOfType(r->source, stringType_);
  MappedTypeModifiers modifiers = getMappedTypeModifiers(r->mappedType);
  bool readonlyMask = !core::hasFlag(modifiers, MappedTypeModifiers::IncludeReadonly);
  ast::SymbolFlags optionalMask = core::hasFlag(modifiers, MappedTypeModifiers::IncludeOptional)
                                      ? ast::SymbolFlags::None
                                      : ast::SymbolFlags::Optional;
  std::span<IndexInfo*> indexInfos;
  if (indexInfo != nullptr) {
    Type* valueType = inferReverseMappedType(indexInfo->valueType, r->mappedType, r->constraintType);
    indexInfos = arena_.makeArray<IndexInfo*>(1);
    indexInfos[0] = newIndexInfo(stringType_, valueType != nullptr ? valueType : unknownType_,
                                 readonlyMask && indexInfo->isReadonly, nullptr, {});
  }
  ast::SymbolTable* members = ast::newSymbolTable(arena_);
  Type* limitedConstraint = getLimitedConstraint(t);
  for (ast::Symbol* prop : getPropertiesOfType(r->source)) {
    // Private and protected properties are never produced by keyof, so they have no counterpart in a
    // reverse mapped type. Copying them would surface them as public properties of the inferred type.
    if (core::hasFlag(getDeclarationModifierFlagsFromSymbol(prop),
                      ast::ModifierFlags::NonPublicAccessibilityModifier)) {
      continue;
    }
    // In case of a reverse mapped type with an intersection constraint, if we were able to
    // extract the filtering type literals we skip those properties that are not assignable to them,
    // because the extra properties wouldn't get through the application of the mapped type anyway
    if (limitedConstraint != nullptr) {
      Type* propertyNameType = getLiteralTypeFromProperty(prop, TypeFlags::StringOrNumberLiteralOrUnique, false);
      if (!isTypeAssignableTo(propertyNameType, limitedConstraint)) {
        continue;
      }
    }
    ast::CheckFlags checkFlags =
        ast::CheckFlags::ReverseMapped |
        (readonlyMask && isReadonlySymbol(prop) ? ast::CheckFlags::Readonly : ast::CheckFlags::None);
    ast::Symbol* inferredProp =
        newSymbolEx(ast::SymbolFlags::Property | (prop->flags() & optionalMask), prop->name(), checkFlags);
    inferredProp->setDeclarations(arena_, prop->declarations());
    const ValueSymbolLinks* propLinks = valueSymbolLinks_.tryGet(prop);
    setValueSymbolNameType(arena_, valueSymbolLinks_.get(inferredProp),
                           propLinks != nullptr ? propLinks->getNameType() : nullptr);
    ReverseMappedSymbolLinks* links = reverseMappedSymbolLinks_.get(inferredProp);
    links->propertyType = getTypeOfSymbol(prop);
    Type* constraintTarget = r->constraintType->asIndexType()->target;
    if (core::hasFlag(constraintTarget->flags, TypeFlags::IndexedAccess) &&
        core::hasFlag(constraintTarget->asIndexedAccessType()->objectType->flags, TypeFlags::TypeParameter) &&
        core::hasFlag(constraintTarget->asIndexedAccessType()->indexType->flags, TypeFlags::TypeParameter)) {
      // A reverse mapping of `{[K in keyof T[K_1]]: T[K_1]}` is the same as that of `{[K in keyof T]: T}`, since all
      // we care about is inferring to the "type parameter" (or indexed access) shared by the constraint and template.
      // So, to reduce the number of type identities produced, we simplify such indexed access occurrences
      Type* newTypeParam = constraintTarget->asIndexedAccessType()->objectType;
      Type* newMappedType = replaceIndexedAccess(r->mappedType, constraintTarget, newTypeParam);
      links->mappedType = newMappedType;
      links->constraintType = getIndexType(newTypeParam);
    } else {
      links->mappedType = r->mappedType;
      links->constraintType = r->constraintType;
    }
    members->set(arena_, prop->name(), inferredProp);
  }
  setStructuredTypeMembers(t, members, {}, {}, indexInfos);
}

Type* Checker::getTypeOfReverseMappedSymbol(ast::Symbol* symbol) {
  ValueSymbolLinks* links = valueSymbolLinks_.get(symbol);
  if (links->resolvedType == nullptr) {
    const ReverseMappedSymbolLinks* reverseLinks = reverseMappedSymbolLinks_.tryGet(symbol);
    Type* t = reverseLinks != nullptr ? inferReverseMappedType(reverseLinks->propertyType, reverseLinks->mappedType,
                                                               reverseLinks->constraintType)
                                      : nullptr;
    links->resolvedType = t != nullptr ? t : unknownType_;
  }
  return links->resolvedType;
}

// If the original mapped type had an intersection constraint we extract its components,
// and we make an attempt to do so even if the intersection has been reduced to a union.
// This entire process allows us to possibly retrieve the filtering type literals.
// e.g. { [K in keyof U & ("a" | "b") ] } -> "a" | "b"
Type* Checker::getLimitedConstraint(Type* t) {
  Type* constraint = getConstraintTypeFromMappedType(t->asReverseMappedType()->mappedType);
  if (!(core::hasFlag(constraint->flags, TypeFlags::Union) ||
        core::hasFlag(constraint->flags, TypeFlags::Intersection))) {
    return nullptr;
  }
  Type* origin = constraint;
  if (core::hasFlag(constraint->flags, TypeFlags::Union)) {
    origin = constraint->asUnionType()->origin;
  }
  if (origin == nullptr || !core::hasFlag(origin->flags, TypeFlags::Intersection)) {
    return nullptr;
  }
  Type* constraintType = t->asReverseMappedType()->constraintType;
  std::vector<Type*> types;
  for (Type* m : origin->types()) {
    if (m != constraintType) {
      types.push_back(m);
    }
  }
  Type* limitedConstraint = getIntersectionType(types);
  if (limitedConstraint != neverType_) {
    return limitedConstraint;
  }
  return nullptr;
}

Type* Checker::replaceIndexedAccess(Type* instantiable, Type* t, Type* replacement) {
  // map type.indexType to 0
  // map type.objectType to `[TReplacement]`
  // thus making the indexed access `[TReplacement][0]` or `TReplacement`
  Type* replacements[] = {replacement};
  Type* sources[] = {t->asIndexedAccessType()->indexType, t->asIndexedAccessType()->objectType};
  Type* targets[] = {getNumberLiteralType(jsnum::Number(0)), createTupleType(replacements)};
  return instantiateType(instantiable, newTypeMapper(arena_, sources, targets));
}

bool Checker::typesDefinitelyUnrelated(Type* source, Type* target) {
  // Two tuple types with incompatible arities are definitely unrelated.
  // Two object types that each have a property that is unmatched in the other are definitely unrelated.
  if (isTupleType(source) && isTupleType(target)) {
    return tupleTypesDefinitelyUnrelated(source, target);
  }
  return getUnmatchedProperty(source, target, false /*requireOptionalProperties*/,
                              true /*matchDiscriminantProperties*/) != nullptr &&
         getUnmatchedProperty(target, source, false /*requireOptionalProperties*/,
                              false /*matchDiscriminantProperties*/) != nullptr;
}

bool tupleTypesDefinitelyUnrelated(Type* source, Type* target) {
  TupleType* s = source->target()->asTupleType();
  TupleType* t = target->target()->asTupleType();
  return (!core::hasFlag(t->combinedFlags, ElementFlags::Variadic) && t->minLength > s->minLength) ||
         (!core::hasFlag(t->combinedFlags, ElementFlags::Variable) &&
          (core::hasFlag(s->combinedFlags, ElementFlags::Variable) || t->fixedLength < s->fixedLength));
}

bool Checker::isTupleTypeStructureMatching(Type* t1, Type* t2) {
  if (getTypeReferenceArity(t1) != getTypeReferenceArity(t2)) {
    return false;
  }
  std::span<TupleElementInfo const> infos1 = t1->target()->asTupleType()->elementInfos;
  std::span<TupleElementInfo const> infos2 = t2->target()->asTupleType()->elementInfos;
  for (size_t i = 0; i < infos1.size(); ++i) {
    if ((infos1[i].flags & ElementFlags::Variable) != (infos2[i].flags & ElementFlags::Variable)) {
      return false;
    }
  }
  return true;
}

bool Checker::isTypeOrBaseIdenticalTo(Type* s, Type* t) {
  if (t == missingType_) {
    return s == t;
  }
  return isTypeIdenticalTo(s, t) ||
         (core::hasFlag(t->flags, TypeFlags::String) && core::hasFlag(s->flags, TypeFlags::StringLiteral)) ||
         (core::hasFlag(t->flags, TypeFlags::Number) && core::hasFlag(s->flags, TypeFlags::NumberLiteral));
}

bool Checker::isTypeCloselyMatchedBy(Type* s, Type* t) {
  return (core::hasFlag(s->flags, TypeFlags::Object) && core::hasFlag(t->flags, TypeFlags::Object) &&
          s->symbol != nullptr && s->symbol == t->symbol) ||
         (s->alias != nullptr && t->alias != nullptr && !s->alias->typeArguments.empty() &&
          s->alias->symbol == t->alias->symbol);
}

InferenceContext* Checker::newInferenceContext(std::span<Type* const> typeParameters, Signature* signature,
                                               InferenceFlags flags, TypeComparer compareTypes) {
  if (!compareTypes) {
    compareTypes = [this](Type* s, Type* t, bool reportErrors) { return compareTypesAssignable(s, t, reportErrors); };
  }
  InferenceContext* n = inferenceStorage_.takeContext();
  for (Type* tp : typeParameters) {
    n->inferences.push_back(newInferenceInfo(tp));
  }
  return newInferenceContextWorker(n, signature, flags, std::move(compareTypes));
}

InferenceContext* Checker::cloneInferenceContext(InferenceContext* n, InferenceFlags extraFlags) {
  if (n == nullptr) {
    return nullptr;
  }
  InferenceContext* clone = inferenceStorage_.takeContext();
  for (InferenceInfo* info : n->inferences) {
    clone->inferences.push_back(cloneInferenceInfo(info));
  }
  return newInferenceContextWorker(clone, n->signature, n->flags | extraFlags, n->compareTypes);
}

InferenceContext* Checker::cloneInferredPartOfContext(InferenceContext* n) {
  if (std::ranges::none_of(n->inferences, hasInferenceCandidates)) {
    return nullptr;
  }
  InferenceContext* clone = inferenceStorage_.takeContext();
  for (InferenceInfo* info : n->inferences) {
    if (hasInferenceCandidates(info)) {
      clone->inferences.push_back(cloneInferenceInfo(info));
    }
  }
  return newInferenceContextWorker(clone, n->signature, n->flags, n->compareTypes);
}

InferenceContext* Checker::newInferenceContextWorker(InferenceContext* n, Signature* signature, InferenceFlags flags,
                                                     TypeComparer compareTypes) {
  n->signature = signature;
  n->flags = flags;
  n->compareTypes = std::move(compareTypes);
  n->mapper = newInferenceTypeMapper(arena_, n, true /*fixing*/);
  n->nonFixingMapper = newInferenceTypeMapper(arena_, n, false /*fixing*/);
  return n;
}

namespace {

// Under AddressSanitizer released storage is poisoned instead of used again, so that any later use is reported.
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define TSPP_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(TSPP_ASAN)
constexpr bool kPoisonReleased = true;
#else
constexpr bool kPoisonReleased = false;
#endif

template <class T>
void poison([[maybe_unused]] T* released) {
  if constexpr (kPoisonReleased) {
    // The leak checker does not look inside poisoned memory, so nothing may be owned from there.
    *released = T{};
    ASAN_POISON_MEMORY_REGION(released, sizeof(T));
  }
}

}  // namespace

InferenceContext* InferenceStorage::takeContext() {
  if (kPoisonReleased || freeContexts_.empty()) {
    return &contexts_.emplace_back();
  }
  InferenceContext* n = freeContexts_.back();
  freeContexts_.pop_back();
  return n;
}

InferenceInfo* InferenceStorage::takeInfo() {
  if (kPoisonReleased || freeInfos_.empty()) {
    return &infos_.emplace_back();
  }
  InferenceInfo* info = freeInfos_.back();
  freeInfos_.pop_back();
  return info;
}

// Resets n and its infos to how they are made, except that the vectors keep their capacity.
void InferenceStorage::release(InferenceContext* n) {
  for (InferenceInfo* info : n->inferences) {
    resetInferenceInfo(info);
    info->typeParameter = nullptr;
    freeInfos_.push_back(info);
    poison(info);
  }
  n->inferences.clear();
  n->signature = nullptr;
  n->flags = InferenceFlags::None;
  n->compareTypes = nullptr;
  n->mapper = nullptr;
  n->nonFixingMapper = nullptr;
  n->returnMapper = nullptr;
  n->outerReturnMapper = nullptr;
  n->inferredTypeParameters.clear();
  n->intraExpressionInferenceSites.clear();
  freeContexts_.push_back(n);
  poison(n);
}

InferenceStorage::~InferenceStorage() {
  if constexpr (kPoisonReleased) {
    for (InferenceContext* n : freeContexts_) {
      ASAN_UNPOISON_MEMORY_REGION(n, sizeof *n);
    }
    for (InferenceInfo* info : freeInfos_) {
      ASAN_UNPOISON_MEMORY_REGION(info, sizeof *info);
    }
  }
}

ScopedInferenceContext::~ScopedInferenceContext() { checker_.releaseInferenceContext(n_); }

void ScopedInferenceContext::reset(InferenceContext* n) {
  checker_.releaseInferenceContext(n_);
  n_ = n;
}

void Checker::releaseInferenceContext(InferenceContext* n) {
  if (n == nullptr) {
    return;
  }
  auto* mapper = castTypeMapper<InferenceTypeMapper>(n->mapper, TypeMapperKind::Inference);
  // Once saveFixedInferences has saved the answers, the mappers no longer read the context.
  if (mapper->n != nullptr) {
    if (mapper->kept.load(std::memory_order_relaxed)) {
      return;
    }
    // A mapper that something still used in spite of kept would now fail at once.
    mapper->n = nullptr;
    TypeMapper* nonFixing = n->nonFixingMapper;
    if (nonFixing->kind == TypeMapperKind::Merged) {
      nonFixing = castTypeMapper<MergedTypeMapper>(nonFixing, TypeMapperKind::Merged)->m1;
    } else if (nonFixing->kind == TypeMapperKind::Composite) {
      nonFixing = castTypeMapper<CompositeTypeMapper>(nonFixing, TypeMapperKind::Composite)->m1;
    }
    castTypeMapper<InferenceTypeMapper>(nonFixing, TypeMapperKind::Inference)->n = nullptr;
    // The clones that inferTypeArguments and createOuterReturnMapper made for n are only reachable through it.
    TypeMapper* outer = n->outerReturnMapper;
    if (outer != nullptr && outer->kind == TypeMapperKind::Merged) {
      outer = castTypeMapper<MergedTypeMapper>(outer, TypeMapperKind::Merged)->m2;
    }
    for (TypeMapper* m : {outer, n->returnMapper}) {
      if (m != nullptr) {
        releaseInferenceContext(castTypeMapper<InferenceTypeMapper>(m, TypeMapperKind::Inference)->n);
      }
    }
  }
  inferenceStorage_.release(n);
}

void Checker::addIntraExpressionInferenceSite(InferenceContext* n, ast::Node* node, Type* t) {
  n->intraExpressionInferenceSites.push_back(IntraExpressionInferenceSite{node, t});
}

// We collect intra-expression inference sites within object and array literals to handle cases where
// inferred types flow between context sensitive element expressions.
void Checker::inferFromIntraExpressionSites(InferenceContext* n) {
  // Go ranges over the slice as it was when the loop started, then drops every site, including any added while
  // inferring.
  std::vector<IntraExpressionInferenceSite> sites = n->intraExpressionInferenceSites;
  for (const IntraExpressionInferenceSite& site : sites) {
    Type* contextualType = ast::isMethodDeclaration(site.node)
                               ? getContextualTypeForObjectLiteralMethod(site.node, ContextFlags::NoConstraints)
                               : getContextualType(site.node, ContextFlags::NoConstraints);
    if (contextualType != nullptr) {
      inferTypes(n->inferences, site.t, contextualType, InferencePriorityNone, false);
    }
  }
  n->intraExpressionInferenceSites.clear();
}

Type* Checker::getInferredType(InferenceContext* n, size_t index) {
  InferenceInfo* inference = n->inferences[index];
  if (inference->inferredType == nullptr) {
    if (inference->typeParameter == errorType_) {
      return inference->typeParameter;
    }
    Type* inferredType = nullptr;
    Type* fallbackType = nullptr;
    if (n->signature != nullptr) {
      Type* inferredCovariantType = nullptr;
      if (!inference->candidates.empty()) {
        inferredCovariantType = getCovariantInference(inference, n->signature);
      }
      Type* inferredContravariantType = nullptr;
      if (!inference->contraCandidates.empty()) {
        inferredContravariantType = getContravariantInference(inference);
      }
      if (inferredCovariantType != nullptr || inferredContravariantType != nullptr) {
        // If we have both co- and contra-variant inferences, we prefer the co-variant inference if it is not 'never',
        // all co-variant inferences are assignable to it (i.e. it isn't one of a conflicting set of candidates), it
        // is assignable to some contra-variant inference, and no other type parameter is constrained to this type
        // parameter and has inferences that would conflict. Otherwise, we prefer the contra-variant inference.
        // Similarly ignore co-variant `any` inference when both are available as almost everything is assignable to
        // it and it would spoil the overall inference.
        // Comparing types can add candidates to these inferences, so each loop runs over a copy, as Go's range over a
        // slice does.
        bool preferCovariantType =
            inferredCovariantType != nullptr &&
            (inferredContravariantType == nullptr ||
             (!core::hasFlag(inferredCovariantType->flags, TypeFlags::Never | TypeFlags::Any) &&
              std::ranges::any_of(std::vector<Type*>(inference->contraCandidates),
                                  [&](Type* t) { return isTypeAssignableTo(inferredCovariantType, t); }) &&
              std::ranges::all_of(n->inferences, [&](InferenceInfo* other) {
                return (other != inference &&
                        getConstraintOfTypeParameter(other->typeParameter) != inference->typeParameter) ||
                       std::ranges::all_of(std::vector<Type*>(other->candidates),
                                           [&](Type* t) { return isTypeAssignableTo(t, inferredCovariantType); });
              })));
        if (preferCovariantType) {
          inferredType = inferredCovariantType;
          fallbackType = inferredContravariantType;
        } else {
          inferredType = inferredContravariantType;
          fallbackType = inferredCovariantType;
        }
      } else if (core::hasFlag(n->flags, InferenceFlags::NoDefault)) {
        // We use silentNeverType as the wildcard that signals no inferences.
        inferredType = silentNeverType_;
      } else {
        // Infer either the default or the empty object type when no inferences were
        // made. It is important to remember that in this case, inference still
        // succeeds, meaning there is no error for not having inference candidates. An
        // inference error only occurs when there are *conflicting* candidates, i.e.
        // candidates with no common supertype.
        Type* defaultType = getDefaultFromTypeParameter(inference->typeParameter);
        if (defaultType != nullptr) {
          // Instantiate the default type. Any forward reference to a type
          // parameter should be instantiated to the empty object type.
          inferredType = instantiateType(
              defaultType, mergeTypeMappers(arena_, newBackreferenceMapper(n, index), n->nonFixingMapper));
        }
      }
    } else {
      inferredType = getTypeFromInference(inference);
    }
    inference->inferredType = inferredType;
    if (inference->inferredType == nullptr) {
      inference->inferredType = core::hasFlag(n->flags, InferenceFlags::AnyDefault) ? anyType_ : unknownType_;
    }
    Type* constraint = getConstraintOfTypeParameter(inference->typeParameter);
    if (constraint != nullptr) {
      Type* instantiatedConstraint = instantiateType(constraint, n->nonFixingMapper);
      // A pure return type inference is still filtered in a recursive call resolution, whose result can become the
      // type of the enclosing declaration.
      if (inferredType != nullptr && (!core::hasFlag(n->flags, InferenceFlags::NoConstraintChecks) ||
                                      inference->priority == InferencePriorityReturnType)) {
        Type* constraintWithThis = getTypeWithThisArgument(instantiatedConstraint, inferredType, false);
        if (n->compareTypes(inferredType, constraintWithThis, false) == Ternary::False) {
          Type* filteredByConstraint = nullptr;
          if (inference->priority == InferencePriorityReturnType) {
            // If we have a pure return type inference, we may succeed by removing constituents of the inferred type
            // that aren't assignable to the constraint type (pure return type inferences are speculation anyway).
            filteredByConstraint = mapType(inferredType, [&](Type* t) -> Type* {
              return n->compareTypes(t, constraintWithThis, false) != Ternary::False ? t : neverType_;
            });
          }
          inferredType =
              filteredByConstraint != nullptr && !core::hasFlag(filteredByConstraint->flags, TypeFlags::Never)
                  ? filteredByConstraint
                  : nullptr;
        }
      }
      if (inferredType == nullptr) {
        // If the fallback type satisfies the constraint, we pick it. Otherwise, we pick the constraint.
        inferredType =
            fallbackType != nullptr &&
                    n->compareTypes(fallbackType, getTypeWithThisArgument(instantiatedConstraint, fallbackType, false),
                                    false) != Ternary::False
                ? fallbackType
                : instantiatedConstraint;
      }
      inference->inferredType = inferredType;
    }
    clearActiveMapperCaches();
  }
  return inference->inferredType;
}

std::vector<Type*> Checker::getInferredTypes(InferenceContext* n) {
  std::vector<Type*> result(n->inferences.size(), nullptr);
  for (size_t i = 0; i < n->inferences.size(); ++i) {
    result[i] = getInferredType(n, i);
  }
  return result;
}

TypeMapper* Checker::getMapperFromContext(InferenceContext* n) {
  if (n == nullptr) {
    return nullptr;
  }
  return n->mapper;
}

// Return a type mapper that combines the context's return mapper with a mapper that erases any additional type
// parameters to their inferences at the time of creation.
TypeMapper* Checker::createOuterReturnMapper(InferenceContext* context) {
  if (context->outerReturnMapper == nullptr) {
    TypeMapper* mapper = cloneInferenceContext(context, InferenceFlags::None)->mapper;
    if (context->returnMapper != nullptr) {
      mapper = newMergedTypeMapper(arena_, context->returnMapper, mapper);
    }
    setContextMapper(context, &InferenceContext::outerReturnMapper, mapper);
  }
  return context->outerReturnMapper;
}

Type* Checker::getCovariantInference(InferenceInfo* inference, Signature* signature) {
  // Extract all object and array literal types and replace them with a single widened and normalized type.
  std::vector<Type*> candidates = unionObjectAndArrayLiteralCandidates(inference->candidates);
  // We widen inferred literal types if
  // all inferences were made to top-level occurrences of the type parameter, and
  // the type parameter has no constraint or its constraint includes no primitive or literal types, and
  // the type parameter was fixed during inference or does not occur at top-level in the return type.
  bool primitiveConstraint =
      hasPrimitiveConstraint(inference->typeParameter) || isConstTypeVariable(inference->typeParameter, 0);
  bool widenLiteralTypes =
      !primitiveConstraint && inference->topLevel &&
      (inference->isFixed || !isTypeParameterAtTopLevelInReturnType(signature, inference->typeParameter));
  std::vector<Type*> baseCandidates;
  if (primitiveConstraint) {
    for (Type* t : candidates) {
      baseCandidates.push_back(getRegularTypeOfLiteralType(t));
    }
  } else if (widenLiteralTypes) {
    for (Type* t : candidates) {
      baseCandidates.push_back(getWidenedLiteralType(t));
    }
  } else {
    baseCandidates = candidates;
  }
  // If all inferences were made from a position that implies a combined result, infer a union type.
  // Otherwise, infer a common supertype.
  Type* unwidenedType = nullptr;
  if ((inference->priority & InferencePriorityPriorityImpliesCombination) != 0) {
    unwidenedType = getUnionTypeEx(baseCandidates, UnionReduction::Subtype, nullptr, nullptr);
  } else {
    unwidenedType = getCommonSupertype(baseCandidates);
  }
  return getWidenedType(unwidenedType);
}

Type* Checker::getContravariantInference(InferenceInfo* inference) {
  // Comparing or combining the candidates can add more to this inference.
  std::vector<Type*> contraCandidates = inference->contraCandidates;
  if ((inference->priority & InferencePriorityPriorityImpliesCombination) != 0) {
    return getIntersectionType(contraCandidates);
  }
  return getCommonSubtype(contraCandidates);
}

std::vector<Type*> Checker::unionObjectAndArrayLiteralCandidates(std::span<Type* const> candidates) {
  if (candidates.size() > 1) {
    std::vector<Type*> objectLiterals;
    std::vector<Type*> nonLiteralTypes;
    for (Type* t : candidates) {
      if (isObjectOrArrayLiteralType(t)) {
        objectLiterals.push_back(t);
      } else {
        nonLiteralTypes.push_back(t);
      }
    }
    if (!objectLiterals.empty()) {
      Type* literalsType = getUnionTypeEx(objectLiterals, UnionReduction::Subtype, nullptr, nullptr);
      nonLiteralTypes.push_back(literalsType);
      return nonLiteralTypes;
    }
  }
  return {candidates.begin(), candidates.end()};
}

bool Checker::hasPrimitiveConstraint(Type* t) {
  Type* constraint = getConstraintOfTypeParameter(t);
  if (constraint != nullptr) {
    if (core::hasFlag(constraint->flags, TypeFlags::Conditional)) {
      constraint = getDefaultConstraintOfConditionalType(constraint);
    }
    return maybeTypeOfKind(
        constraint, TypeFlags::Primitive | TypeFlags::Index | TypeFlags::TemplateLiteral | TypeFlags::StringMapping);
  }
  return false;
}

bool Checker::isTypeParameterAtTopLevel(Type* t, Type* tp, int depth) {
  if (t == tp) {
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
    return std::ranges::any_of(t->types(), [&](Type* u) { return isTypeParameterAtTopLevel(u, tp, depth); });
  }
  return depth < 3 && core::hasFlag(t->flags, TypeFlags::Conditional) &&
         (isTypeParameterAtTopLevel(getTrueTypeFromConditionalType(t), tp, depth + 1) ||
          isTypeParameterAtTopLevel(getFalseTypeFromConditionalType(t), tp, depth + 1));
}

bool Checker::isTypeParameterAtTopLevelInReturnType(Signature* signature, Type* typeParameter) {
  if (TypePredicate* typePredicate = getTypePredicateOfSignature(signature); typePredicate != nullptr) {
    return typePredicate->t != nullptr && isTypeParameterAtTopLevel(typePredicate->t, typeParameter, 0);
  }
  return isTypeParameterAtTopLevel(getReturnTypeOfSignature(signature), typeParameter, 0);
}

Type* Checker::getTypeFromInference(InferenceInfo* inference) {
  // As in getContravariantInference, combine a copy.
  if (!inference->candidates.empty()) {
    return getUnionTypeEx(std::vector<Type*>(inference->candidates), UnionReduction::Subtype, nullptr, nullptr);
  }
  if (!inference->contraCandidates.empty()) {
    return getIntersectionType(std::vector<Type*>(inference->contraCandidates));
  }
  return nullptr;
}

Type* Checker::getCommonSupertype(std::span<Type* const> types) {
  if (types.size() == 1) {
    return types[0];
  }
  // Remove nullable types from each of the candidates.
  std::vector<Type*> primaryTypes(types.begin(), types.end());
  bool changed = false;
  if (strictNullChecks_) {
    for (Type*& t : primaryTypes) {
      Type* filtered = filterType(t, [](Type* u) { return !core::hasFlag(u->flags, TypeFlags::Nullable); });
      changed = changed || filtered != t;
      t = filtered;
    }
  }
  // When the candidate types are all literal types with the same base type, return a union
  // of those literal types. Otherwise, return the leftmost type for which no type to the
  // right is a supertype.
  Type* supertype =
      literalTypesWithSameBaseType(primaryTypes) ? getUnionType(primaryTypes) : getSingleCommonSupertype(primaryTypes);
  // Add any nullable types that occurred in the candidates back to the result.
  if (!changed) {
    return supertype;
  }
  return getNullableType(supertype, getCombinedTypeFlags(types) & TypeFlags::Nullable);
}

Type* Checker::getSingleCommonSupertype(std::span<Type* const> types) {
  // First, find the leftmost type for which no type to the right is a strict supertype, and if that
  // type is a strict supertype of all other candidates, return it. Otherwise, return the leftmost type
  // for which no type to the right is a (regular) supertype.
  Type* candidate = findLeftmostType(types, &Checker::isTypeStrictSubtypeOf);
  if (std::ranges::all_of(types, [&](Type* t) { return t == candidate || isTypeStrictSubtypeOf(t, candidate); })) {
    return candidate;
  }
  return findLeftmostType(types, &Checker::isTypeSubtypeOf);
}

Type* Checker::findLeftmostType(std::span<Type* const> types, bool (Checker::*f)(Type*, Type*)) {
  Type* candidate = nullptr;
  for (Type* t : types) {
    if (candidate == nullptr || (this->*f)(candidate, t)) {
      candidate = t;
    }
  }
  return candidate;
}

// Return the leftmost type for which no type to the right is a subtype.
Type* Checker::getCommonSubtype(std::span<Type* const> types) {
  Type* subtype = nullptr;
  for (Type* t : types) {
    if (subtype == nullptr || isTypeSubtypeOf(t, subtype)) {
      subtype = t;
    }
  }
  return subtype;
}

TypeFlags Checker::getCombinedTypeFlags(std::span<Type* const> types) {
  TypeFlags flags = TypeFlags::None;
  for (Type* t : types) {
    if (core::hasFlag(t->flags, TypeFlags::Union)) {
      flags |= getCombinedTypeFlags(t->types());
    } else {
      flags |= t->flags;
    }
  }
  return flags;
}

bool Checker::literalTypesWithSameBaseType(std::span<Type* const> types) {
  Type* commonBaseType = nullptr;
  for (Type* t : types) {
    if (!core::hasFlag(t->flags, TypeFlags::Never)) {
      Type* baseType = getBaseTypeOfLiteralType(t);
      if (commonBaseType == nullptr) {
        commonBaseType = baseType;
      }
      if (baseType == t || baseType != commonBaseType) {
        return false;
      }
    }
  }
  return true;
}

bool Checker::isFromInferenceBlockedSource(Type* t) {
  return t->symbol != nullptr && std::ranges::any_of(t->symbol->declarations(),
                                                     [&](ast::Node* node) { return isSkipDirectInferenceNode(node); });
}

bool Checker::isSkipDirectInferenceNode(ast::Node* node) { return skipDirectInferenceNodes_.contains(node); }

InferenceInfo* Checker::newInferenceInfo(Type* typeParameter) {
  InferenceInfo* info = inferenceStorage_.takeInfo();
  info->typeParameter = typeParameter;
  return info;
}

InferenceInfo* Checker::cloneInferenceInfo(InferenceInfo* info) {
  InferenceInfo* clone = inferenceStorage_.takeInfo();
  *clone = *info;
  return clone;
}

void resetInferenceInfo(InferenceInfo* info) {
  info->candidates.clear();
  info->contraCandidates.clear();
  info->inferredType = nullptr;
  info->priority = InferencePriorityMaxValue;
  info->topLevel = true;
  info->isFixed = false;
  info->impliedArity = -1;
}

void clearCachedInferences(std::span<InferenceInfo* const> inferences) {
  for (InferenceInfo* inference : inferences) {
    if (!inference->isFixed) {
      inference->inferredType = nullptr;
    }
  }
}

bool hasInferenceCandidates(const InferenceInfo* info) {
  return !info->candidates.empty() || !info->contraCandidates.empty();
}

bool hasInferenceCandidatesOrDefault(const InferenceInfo* info) {
  return hasInferenceCandidates(info) || hasTypeParameterDefaultDeclaration(info->typeParameter);
}

bool hasTypeParameterDefaultDeclaration(Type* tp) {
  if (tp->symbol != nullptr) {
    for (ast::Node* d : tp->symbol->declarations()) {
      if (ast::isTypeParameterDeclaration(d) && d->asTypeParameterDeclaration()->defaultType != nullptr) {
        return true;
      }
    }
  }
  return false;
}

bool hasOverlappingInferences(std::span<InferenceInfo* const> a, std::span<InferenceInfo* const> b) {
  for (size_t i = 0; i < a.size(); ++i) {
    if (hasInferenceCandidates(a[i]) && hasInferenceCandidates(b[i])) {
      return true;
    }
  }
  return false;
}

void mergeInferences(std::span<InferenceInfo*> target, std::span<InferenceInfo* const> source) {
  for (size_t i = 0; i < target.size(); ++i) {
    if (!hasInferenceCandidates(target[i]) && hasInferenceCandidates(source[i])) {
      target[i] = source[i];
    }
  }
}

Type* Checker::createEmptyObjectTypeFromStringLiteral(Type* t) {
  ast::SymbolTable* members = ast::newSymbolTable(arena_);
  Type* slot = nullptr;
  for (Type* m : t->distributed(slot)) {
    if (!core::hasFlag(m->flags, TypeFlags::StringLiteral)) {
      continue;
    }
    std::string_view name = getStringLiteralValue(m);
    ast::Symbol* literalProp = newSymbol(ast::SymbolFlags::Property, name);
    valueSymbolLinks_.get(literalProp)->resolvedType = anyType_;
    if (m->symbol != nullptr) {
      literalProp->setDeclarations(arena_, m->symbol->declarations());
      literalProp->setValueDeclaration(m->symbol->valueDeclaration());
    }
    members->set(arena_, literalProp->name(), literalProp);
  }
  std::vector<IndexInfo*> indexInfos;
  if (core::hasFlag(t->flags, TypeFlags::String)) {
    indexInfos.push_back(newIndexInfo(stringType_, emptyObjectType_, false /*isReadonly*/, nullptr, {}));
  }
  return newAnonymousType(nullptr, members, {}, {}, arena_.copyArray<IndexInfo*>(indexInfos));
}

}  // namespace tspp::checker

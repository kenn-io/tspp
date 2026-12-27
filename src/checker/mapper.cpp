// Port of tsc/internal/checker/mapper.go.

#include "checker/mapper.hpp"

#include <algorithm>

#include "checker/checker.hpp"

namespace tspp::checker {

Type* TypeMapper::map(Checker& c, Type* t) {
  switch (kind) {
    case TypeMapperKind::Simple:
      return castTypeMapper<SimpleTypeMapper>(this, TypeMapperKind::Simple)->map(t);
    case TypeMapperKind::Array:
      return castTypeMapper<ArrayTypeMapper>(this, TypeMapperKind::Array)->map(t);
    case TypeMapperKind::ArrayToSingle:
      return castTypeMapper<ArrayToSingleTypeMapper>(this, TypeMapperKind::ArrayToSingle)->map(t);
    case TypeMapperKind::Function:
      return castTypeMapper<FunctionTypeMapper>(this, TypeMapperKind::Function)->map(c, t);
    case TypeMapperKind::Merged:
      return castTypeMapper<MergedTypeMapper>(this, TypeMapperKind::Merged)->map(c, t);
    case TypeMapperKind::Composite:
      return castTypeMapper<CompositeTypeMapper>(this, TypeMapperKind::Composite)->map(c, t);
    case TypeMapperKind::Inference:
      return castTypeMapper<InferenceTypeMapper>(this, TypeMapperKind::Inference)->map(c, t);
    case TypeMapperKind::Deferred:
      return castTypeMapper<DeferredTypeMapper>(this, TypeMapperKind::Deferred)->map(c, t);
    default:
      core::fatal("Invalid type mapper kind");
  }
}

bool TypeMapper::mapsThisOnly() const {
  switch (kind) {
    case TypeMapperKind::Simple:
      return castTypeMapper<SimpleTypeMapper>(this, TypeMapperKind::Simple)->mapsThisOnly();
    case TypeMapperKind::Array:
      return castTypeMapper<ArrayTypeMapper>(this, TypeMapperKind::Array)->mapsThisOnly();
    case TypeMapperKind::ArrayToSingle:
      return castTypeMapper<ArrayToSingleTypeMapper>(this, TypeMapperKind::ArrayToSingle)->mapsThisOnly();
    case TypeMapperKind::Deferred:
      return castTypeMapper<DeferredTypeMapper>(this, TypeMapperKind::Deferred)->mapsThisOnly();
    default:
      return false;
  }
}

bool SimpleTypeMapper::mapsThisOnly() const { return isThisTypeParameter(source); }

Type* ArrayTypeMapper::map(Type* t) const {
  if (consecutiveSources != 0 && t != nullptr) {
    TypeId index = t->id - sources.front()->id;
    if (index < consecutiveSources && sources[index] == t) {
      return targets[index];
    }
  }
  for (size_t i = 0; i < sources.size(); ++i) {
    if (t == sources[i]) {
      return targets[i];
    }
  }
  return t;
}

bool ArrayTypeMapper::mapsThisOnly() const { return sources.size() == 1 && isThisTypeParameter(sources[0]); }

Type* ArrayToSingleTypeMapper::map(Type* t) const {
  if (std::ranges::find(sources, t) != sources.end()) {
    return target;
  }
  return t;
}

bool ArrayToSingleTypeMapper::mapsThisOnly() const { return sources.size() == 1 && isThisTypeParameter(sources[0]); }

Type* CompositeTypeMapper::map(Checker& c, Type* t) const {
  Type* t1 = m1->map(c, t);
  if (t1 != t) {
    return c.instantiateType(t1, m2);
  }
  return m2->map(c, t);
}

TypeMapper* newTypeMapper(core::Arena& arena, std::span<Type* const> sources, std::span<Type* const> targets,
                          MapperStorage storage) {
  if (sources.size() == 1) {
    return newSimpleTypeMapper(arena, sources[0], targets[0]);
  }
  return newArrayTypeMapper(arena, sources, targets, storage);
}

TypeMapper* newSimpleTypeMapper(core::Arena& arena, Type* source, Type* target) {
  auto* m = arena.make<SimpleTypeMapper>();
  m->kind = TypeMapperKind::Simple;
  m->source = source;
  m->target = target;
  return m;
}

TypeMapper* newArrayTypeMapper(core::Arena& arena, std::span<Type* const> sources, std::span<Type* const> targets,
                               MapperStorage storage) {
  auto* m = arena.make<ArrayTypeMapper>();
  m->kind = TypeMapperKind::Array;
  m->sources = storage == MapperStorage::CopyBoth ? arena.copyArray(sources) : sources;
  m->targets = storage == MapperStorage::BorrowBoth ? targets : arena.copyArray(targets);
  // A long tuple can map thousands of parameters, one lookup per element. Index
  // the prefix with consecutive type ids. The extra this parameter or a worker
  // switching id blocks can end that run. A repeated source must still map to
  // its first target, so never guess an offset beyond the verified prefix.
  if (sources.size() >= 64 && sources.front() != nullptr) {
    TypeId first = sources.front()->id;
    for (Type* source : sources) {
      if (source == nullptr || source->id != first + m->consecutiveSources) {
        break;
      }
      ++m->consecutiveSources;
    }
  }
  return m;
}

TypeMapper* newArrayToSingleTypeMapper(core::Arena& arena, std::span<Type* const> sources, Type* target) {
  auto* m = arena.make<ArrayToSingleTypeMapper>();
  m->kind = TypeMapperKind::ArrayToSingle;
  m->sources = arena.copyArray(sources);
  m->target = target;
  return m;
}

TypeMapper* newFunctionTypeMapper(core::Arena& arena, CheckerMapperFn fn) {
  auto* m = arena.make<FunctionTypeMapper>();
  m->kind = TypeMapperKind::Function;
  m->fn = fn;
  return m;
}

TypeMapper* newMergedTypeMapper(core::Arena& arena, TypeMapper* m1, TypeMapper* m2) {
  auto* m = arena.make<MergedTypeMapper>();
  m->kind = TypeMapperKind::Merged;
  m->m1 = m1;
  m->m2 = m2;
  return m;
}

TypeMapper* newCompositeTypeMapper(core::Arena& arena, TypeMapper* m1, TypeMapper* m2) {
  auto* m = arena.make<CompositeTypeMapper>();
  m->kind = TypeMapperKind::Composite;
  m->m1 = m1;
  m->m2 = m2;
  return m;
}

TypeMapper* mergeTypeMappers(core::Arena& arena, TypeMapper* m1, TypeMapper* m2) {
  if (m1 != nullptr) {
    return newMergedTypeMapper(arena, m1, m2);
  }
  return m2;
}

void keepTypeMapper(TypeMapper* m) {
  if (m == nullptr || m->kept.load(std::memory_order_relaxed)) {
    return;
  }
  m->kept.store(true, std::memory_order_relaxed);
  switch (m->kind) {
    case TypeMapperKind::Merged:
      keepTypeMapper(castTypeMapper<MergedTypeMapper>(m, TypeMapperKind::Merged)->m1);
      keepTypeMapper(castTypeMapper<MergedTypeMapper>(m, TypeMapperKind::Merged)->m2);
      break;
    case TypeMapperKind::Composite:
      keepTypeMapper(castTypeMapper<CompositeTypeMapper>(m, TypeMapperKind::Composite)->m1);
      keepTypeMapper(castTypeMapper<CompositeTypeMapper>(m, TypeMapperKind::Composite)->m2);
      break;
    case TypeMapperKind::Inference:
      if (InferenceContext* n = castTypeMapper<InferenceTypeMapper>(m, TypeMapperKind::Inference)->n; n != nullptr) {
        keepTypeMapper(n->mapper);
        keepTypeMapper(n->nonFixingMapper);
        keepTypeMapper(n->returnMapper);
        keepTypeMapper(n->outerReturnMapper);
      }
      break;
    default:
      break;
  }
}

void setContextMapper(InferenceContext* n, TypeMapper* InferenceContext::* field, TypeMapper* m) {
  if (n->mapper->kept.load(std::memory_order_relaxed)) {
    keepTypeMapper(m);
  }
  n->*field = m;
}

TypeMapper* newInferenceTypeMapper(core::Arena& arena, InferenceContext* n, bool fixing) {
  auto* m = arena.make<InferenceTypeMapper>();
  m->kind = TypeMapperKind::Inference;
  m->n = n;
  m->fixing = fixing;
  return m;
}

Type* InferenceTypeMapper::map(Checker& c, Type* t) const {
  if (fixed != nullptr) {
    return fixed->map(t);
  }
  for (size_t i = 0; i < n->inferences.size(); ++i) {
    InferenceInfo* inference = n->inferences[i];
    if (t == inference->typeParameter) {
      if (fixing && !inference->isFixed) {
        // Before we commit to a particular inference (and thus lock out any further inferences),
        // we infer from any intra-expression inference sites we have collected.
        c.inferFromIntraExpressionSites(n);
        clearCachedInferences(n->inferences);
        inference->isFixed = true;
      }
      return c.getInferredType(n, i);
    }
  }
  return t;
}

// Maps forward-references to later types parameters to the empty object type.
// This is used during inference when instantiating type parameter defaults.
TypeMapper* Checker::newBackreferenceMapper(InferenceContext* context, size_t index) {
  std::vector<Type*> typeParameters;
  for (size_t i = index; i < context->inferences.size(); ++i) {
    typeParameters.push_back(context->inferences[i]->typeParameter);
  }
  return newArrayToSingleTypeMapper(arena_, typeParameters, unknownType_);
}

Type* DeferredTypeMapper::map(Checker& c, Type* t) const {
  for (size_t i = 0; i < sources.size(); ++i) {
    if (t == sources[i]) {
      return c.getEffectiveTypeArgumentAtIndex(reference, sources, static_cast<int32_t>(i));
    }
  }
  return t;
}

bool DeferredTypeMapper::mapsThisOnly() const { return sources.size() == 1 && isThisTypeParameter(sources[0]); }

TypeMapper* newDeferredTypeMapper(core::Arena& arena, std::span<Type* const> sources, ast::Node* reference) {
  auto* m = arena.make<DeferredTypeMapper>();
  m->kind = TypeMapperKind::Deferred;
  m->sources = sources;
  m->reference = reference;
  return m;
}

}  // namespace tspp::checker

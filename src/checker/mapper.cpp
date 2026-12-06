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
    default:
      return false;
  }
}

bool SimpleTypeMapper::mapsThisOnly() const { return isThisTypeParameter(source); }

Type* ArrayTypeMapper::map(Type* t) const {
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

TypeMapper* newTypeMapper(core::Arena& arena, std::span<Type* const> sources, std::span<Type* const> targets) {
  if (sources.size() == 1) {
    return newSimpleTypeMapper(arena, sources[0], targets[0]);
  }
  return newArrayTypeMapper(arena, arena.copyArray(sources), arena.copyArray(targets));
}

TypeMapper* newSimpleTypeMapper(core::Arena& arena, Type* source, Type* target) {
  auto* m = arena.make<SimpleTypeMapper>();
  m->kind = TypeMapperKind::Simple;
  m->source = source;
  m->target = target;
  return m;
}

TypeMapper* newArrayTypeMapper(core::Arena& arena, std::span<Type* const> sources, std::span<Type* const> targets) {
  auto* m = arena.make<ArrayTypeMapper>();
  m->kind = TypeMapperKind::Array;
  m->sources = arena.copyArray(sources);
  m->targets = arena.copyArray(targets);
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

}  // namespace tspp::checker

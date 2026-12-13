#pragma once

// Port of tsc/internal/checker/mapper.go: TypeMapper and concrete mappers, arena-allocated and non-virtual.

#include <cstdint>
#include <span>
#include <type_traits>

#include "checker/types.hpp"
#include "core/arena.hpp"
#include "core/assert.hpp"

namespace tspp::checker {

class Checker;

enum class TypeMapperKind : uint8_t {
  Unknown = 0,
  Simple,
  Array,
  ArrayToSingle,
  Function,
  Merged,
  Composite,
  Inference,
  Deferred,
};

struct TypeMapper {
  TypeMapperKind kind = TypeMapperKind::Unknown;

  Type* map(Checker& c, Type* t);
  bool mapsThisOnly() const;
};

struct TypeMapperBase : TypeMapper {};

struct SimpleTypeMapper : TypeMapperBase {
  Type* source = nullptr;
  Type* target = nullptr;

  Type* map(Type* t) const { return t == source ? target : t; }
  bool mapsThisOnly() const;
};

struct ArrayTypeMapper : TypeMapperBase {
  std::span<Type* const> sources;
  std::span<Type* const> targets;

  Type* map(Type* t) const;
  bool mapsThisOnly() const;
};

struct ArrayToSingleTypeMapper : TypeMapperBase {
  std::span<Type* const> sources;
  Type* target = nullptr;

  Type* map(Type* t) const;
  bool mapsThisOnly() const;
};

// For built-in checker mappers (uniqueLiteralMapper, restrictiveMapper, etc.) without std::function heap overhead.
using CheckerMapperFn = Type* (Checker::*)(Type*);

struct FunctionTypeMapper : TypeMapperBase {
  CheckerMapperFn fn = nullptr;

  Type* map(Checker& c, Type* t) const { return (c.*fn)(t); }
};

struct MergedTypeMapper : TypeMapperBase {
  TypeMapper* m1 = nullptr;
  TypeMapper* m2 = nullptr;

  Type* map(Checker& c, Type* t) const { return m2->map(c, m1->map(c, t)); }
};

struct CompositeTypeMapper : TypeMapperBase {
  TypeMapper* m1 = nullptr;
  TypeMapper* m2 = nullptr;

  Type* map(Checker& c, Type* t) const;
};

// Go InferenceTypeMapper: maps the context's type parameters to their current inferences, fixing them first when
// the mapper is the context's fixing mapper.
struct InferenceTypeMapper : TypeMapperBase {
  bool fixing = false;
  InferenceContext* n = nullptr;
  const ArrayTypeMapper* fixed = nullptr;

  Type* map(Checker& c, Type* t) const;
};

// Go DeferredTypeMapper. Its only checker use maps the type parameters of a type reference to that reference's
// effective type arguments, computed on demand (getEffectiveTypeArgumentAtIndex), so the lazy targets are
// represented by the reference node rather than by closures.
struct DeferredTypeMapper : TypeMapperBase {
  std::span<Type* const> sources;
  ast::Node* reference = nullptr;

  Type* map(Checker& c, Type* t) const;
  bool mapsThisOnly() const;
};

static_assert(std::is_trivially_destructible_v<DeferredTypeMapper>);
static_assert(std::is_trivially_destructible_v<InferenceTypeMapper>);
static_assert(std::is_trivially_destructible_v<SimpleTypeMapper>);
static_assert(std::is_trivially_destructible_v<ArrayTypeMapper>);
static_assert(std::is_trivially_destructible_v<ArrayToSingleTypeMapper>);
static_assert(std::is_trivially_destructible_v<FunctionTypeMapper>);
static_assert(std::is_trivially_destructible_v<MergedTypeMapper>);
static_assert(std::is_trivially_destructible_v<CompositeTypeMapper>);

template <class T>
inline T* castTypeMapper(TypeMapper* m, TypeMapperKind kind) {
  TSPP_ASSERT(m != nullptr && m->kind == kind, "Incorrect type mapper kind");
  return static_cast<T*>(m);
}

template <class T>
inline const T* castTypeMapper(const TypeMapper* m, TypeMapperKind kind) {
  TSPP_ASSERT(m != nullptr && m->kind == kind, "Incorrect type mapper kind");
  return static_cast<const T*>(m);
}

// A mapper can outlive the call that creates it. Only borrow immutable arrays that live as long as the mapper.
enum class MapperStorage : uint8_t { CopyBoth, BorrowSources, BorrowBoth };

// Go newTypeMapper: a simple mapper for one source, an array mapper otherwise.
TypeMapper* newTypeMapper(core::Arena& arena, std::span<Type* const> sources, std::span<Type* const> targets,
                          MapperStorage storage = MapperStorage::CopyBoth);
TypeMapper* newSimpleTypeMapper(core::Arena& arena, Type* source, Type* target);
TypeMapper* newArrayTypeMapper(core::Arena& arena, std::span<Type* const> sources, std::span<Type* const> targets,
                               MapperStorage storage = MapperStorage::CopyBoth);
TypeMapper* newArrayToSingleTypeMapper(core::Arena& arena, std::span<Type* const> sources, Type* target);
TypeMapper* newFunctionTypeMapper(core::Arena& arena, CheckerMapperFn fn);
TypeMapper* newMergedTypeMapper(core::Arena& arena, TypeMapper* m1, TypeMapper* m2);
TypeMapper* newCompositeTypeMapper(core::Arena& arena, TypeMapper* m1, TypeMapper* m2);
TypeMapper* mergeTypeMappers(core::Arena& arena, TypeMapper* m1, TypeMapper* m2);
TypeMapper* newInferenceTypeMapper(core::Arena& arena, InferenceContext* n, bool fixing);
TypeMapper* newDeferredTypeMapper(core::Arena& arena, std::span<Type* const> sources, ast::Node* reference);

}  // namespace tspp::checker

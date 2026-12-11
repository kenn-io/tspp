#pragma once

// Per-program frozen checker prelude and per-checker lazy-field overlays (M4 step 2).
//
// CheckerPrelude runs startup initialization once per Program (built-in types, signatures, mappers, global symbol
// table and merges, and initial global types) and freezes every arena-allocated object it created. Pool checkers
// share the prelude read-only and redirect any lazy writes to prelude Types (id <= preludeTypeCount) and Signatures
// (id <= preludeSignatureCount) into tiny per-checker flat overlay arrays indexed by id.

#include <ankerl/unordered_dense.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

#include "checker/types.hpp"

namespace tspp::checker {

class Checker;
class CheckerHost;

// Per-checker copy-on-write overlay for lazy fields on a frozen prelude Type (id <= preludeTypeCount_).
// Seeded once from the frozen Type on first write so every read simply returns the overlay field when present.
struct PreludeTypeOverlay {
  // A private overlay's object flags (Checker::privatizeTypeMembers); the prelude keeps its flags in their own table.
  ObjectFlags privateFlags = ObjectFlags::None;
  // LiteralType
  Type* freshType = nullptr;
  // ConstrainedType
  Type* resolvedBaseConstraint = nullptr;
  // StructuredType
  ast::SymbolTable* members = nullptr;
  std::span<ast::Symbol*> properties;
  StructuredTypeExtra* extra = nullptr;
  // ObjectType (owned by Checker::instantiationMaps_)
  InstantiationMap* instantiations = nullptr;
  // TypeReference
  std::span<Type* const> resolvedTypeArguments;
  LazyState* lazy = nullptr;
  // InterfaceType
  Type* thisType = nullptr;
  bool baseTypesResolved = false;
  bool declaredMembersResolved = false;
  Type* resolvedBaseConstructorType = nullptr;
  std::span<Type* const> resolvedBaseTypes;
  ast::SymbolTable* declaredMembers = nullptr;
  std::span<Signature* const> declaredCallSignatures;
  std::span<Signature* const> declaredConstructSignatures;
  std::span<IndexInfo* const> declaredIndexInfos;
  // MappedType
  Type* mappedTypeParameter = nullptr;
  Type* mappedConstraintType = nullptr;
  Type* mappedNameType = nullptr;
  Type* mappedTemplateType = nullptr;
  Type* mappedModifiersType = nullptr;
  Type* resolvedApparentType = nullptr;  // MappedType or IntersectionType
  bool containsError = false;
  // EvolvingArrayType
  Type* finalArrayType = nullptr;
  // UnionOrIntersectionType
  ast::SymbolTable* propertyCache = nullptr;
  ast::SymbolTable* propertyCacheWithoutFunctionPropertyAugment = nullptr;
  std::span<ast::Symbol* const> resolvedProperties;
  // UnionType (constituentMap owned by Checker::constituentMaps_)
  Type* resolvedReducedType = nullptr;
  Type* unionRegularType = nullptr;
  std::string_view keyPropertyName;
  ConstituentMap* constituentMap = nullptr;
  // IntersectionType
  Type* uniqueLiteralFilledInstantiation = nullptr;
  // TypeParameter
  Type* tpConstraint = nullptr;
  Type* resolvedDefaultType = nullptr;
  Type* distributedType = nullptr;
  // IndexedAccessType
  Type* resolvedConstraint = nullptr;
  // ConditionalType
  Type* resolvedTrueType = nullptr;
  Type* resolvedFalseType = nullptr;
  Type* resolvedInferredTrueType = nullptr;
  Type* resolvedDefaultConstraint = nullptr;
  Type* resolvedConstraintOfDistributive = nullptr;
  TypeMapper* combinedMapper = nullptr;
};
static_assert(std::is_trivially_destructible_v<PreludeTypeOverlay>);

// Per-checker copy-on-write overlay for lazy fields on a frozen prelude Signature (id <= preludeSignatureCount_).
struct PreludeSignatureOverlay {
  SignatureFlags flags = SignatureFlags::None;
  int32_t resolvedMinArgumentCount = -1;
  Type* resolvedReturnType = nullptr;
  SignatureExtra* extra = nullptr;
};
static_assert(std::is_trivially_destructible_v<PreludeSignatureOverlay>);

class CheckerPrelude {
 public:
  // Returns nullptr if startup type checking created live InferenceContexts (mutable inference state bound to the
  // prelude checker), causing pool checkers to fall back to standalone initialization.
  static std::unique_ptr<CheckerPrelude> build(CheckerHost& host);
  ~CheckerPrelude();
  CheckerPrelude(const CheckerPrelude&) = delete;
  CheckerPrelude& operator=(const CheckerPrelude&) = delete;

  uint32_t preludeUid() const;
  uint32_t typeCount() const;
  uint32_t signatureCount() const;
  // The frozen types and signatures, in id order from 1.
  std::span<Type* const> types() const { return types_; }
  std::span<Signature* const> signatures() const { return signatures_; }
  std::span<const ObjectFlags> objectFlags() const { return objectFlags_; }
  bool hasConditionalRoots() const { return !conditionalRoots_.empty(); }
  // Whether store-mode tasks write the prelude's lazy fields and instantiation maps in place instead of into
  // per-checker overlays.
  bool shared() const { return shared_; }
  bool ownsConditionalRoot(const ConditionalRoot* root) const { return conditionalRoots_.contains(root); }
  bool ownsIndexInfo(const IndexInfo* info) const { return indexInfos_.contains(info); }
  const Checker& checker() const { return *checker_; }

  // Deterministic hash over all frozen prelude Types, Signatures, IndexInfos, and global Symbols, for immutability
  // tests.
  uint64_t snapshotHash() const;

 private:
  CheckerPrelude() = default;
  void freeze();

  std::unique_ptr<Checker> checker_;
  std::vector<Type*> types_;
  std::vector<Signature*> signatures_;
  std::vector<ObjectFlags> objectFlags_;
  ankerl::unordered_dense::set<const ConditionalRoot*> conditionalRoots_;
  bool shared_ = false;
  ankerl::unordered_dense::set<const IndexInfo*> indexInfos_;
};

}  // namespace tspp::checker

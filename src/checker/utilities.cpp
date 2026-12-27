// Port of tsc/internal/checker/utilities.go (functions used so far, in Go order).

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "binder/binder.hpp"
#include "checker/checker.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"

namespace tspp::checker {

namespace {

int compareStrings(std::string_view a, std::string_view b) {
  int c = a.compare(b);
  return c < 0 ? -1 : (c > 0 ? 1 : 0);
}

int compareNumbers(jsnum::Number a, jsnum::Number b) {
  // Match Go's cmp.Compare for float64 (NaN orders before non-NaN).
  if (a.isNaN()) {
    return b.isNaN() ? 0 : -1;
  }
  if (b.isNaN()) {
    return 1;
  }
  if (a.value < b.value) {
    return -1;
  }
  if (a.value > b.value) {
    return 1;
  }
  return 0;
}

int64_t getSortOrderFlags(const Type* t) {
  // Return TypeFlags::Enum for all enum-like unit types (they'll be sorted by their symbols).
  if (core::hasFlag(t->flags, TypeFlags::EnumLiteral | TypeFlags::Enum) && !core::hasFlag(t->flags, TypeFlags::Union)) {
    return static_cast<int64_t>(TypeFlags::Enum);
  }
  return static_cast<int64_t>(t->flags);
}

ast::Symbol* getTypeNameSymbol(const Type* t) {
  if (t->alias != nullptr) {
    return t->alias->symbol;
  }
  if (core::hasFlag(t->flags, TypeFlags::TypeParameter | TypeFlags::StringMapping) ||
      core::hasFlag(t->objectFlags, ObjectFlags::ClassOrInterface | ObjectFlags::Reference)) {
    return t->symbol;
  }
  return nullptr;
}

int compareElementLabels(ast::Node* n1, ast::Node* n2) {
  if (n1 == n2) {
    return 0;
  }
  if (n1 == nullptr) {
    return -1;
  }
  if (n2 == nullptr) {
    return 1;
  }
  return compareStrings(n1->name()->text(), n2->name()->text());
}

int compareTupleTypes(const TupleType* t1, const TupleType* t2) {
  if (t1 == t2) {
    return 0;
  }
  if (t1->readonly != t2->readonly) {
    return t1->readonly ? 1 : -1;
  }
  if (t1->elementInfos.size() != t2->elementInfos.size()) {
    return t1->elementInfos.size() < t2->elementInfos.size() ? -1 : 1;
  }
  for (size_t i = 0; i < t1->elementInfos.size(); ++i) {
    auto f1 = static_cast<uint32_t>(t1->elementInfos[i].flags);
    auto f2 = static_cast<uint32_t>(t2->elementInfos[i].flags);
    if (f1 != f2) {
      return f1 < f2 ? -1 : 1;
    }
  }
  for (size_t i = 0; i < t1->elementInfos.size(); ++i) {
    if (int c = compareElementLabels(t1->elementInfos[i].labeledDeclaration, t2->elementInfos[i].labeledDeclaration);
        c != 0) {
      return c;
    }
  }
  return 0;
}

TypeMapperKind comparableMapperKind(TypeMapperKind kind) {
  switch (kind) {
    case TypeMapperKind::Simple:
    case TypeMapperKind::Array:
    case TypeMapperKind::Merged:
      return kind;
    default:
      return TypeMapperKind::Unknown;
  }
}

}  // namespace

ast::DiagnosticPtr newDiagnosticForNode(ast::Node* node, const diagnostics::Message& message,
                                        std::vector<std::string> args) {
  ast::SourceFile* file = nullptr;
  core::TextRange loc;
  if (node != nullptr) {
    file = ast::getSourceFileOfNode(node);
    loc = scanner::getErrorRangeForNode(file, node);
  }
  return ast::newDiagnostic(file, loc, message, std::move(args));
}

ast::DiagnosticPtr newDiagnosticChainForNode(ast::DiagnosticPtr chain, ast::Node* node,
                                             const diagnostics::Message& message, std::vector<std::string> args) {
  if (chain != nullptr) {
    return ast::newDiagnosticChain(chain, message, std::move(args));
  }
  return newDiagnosticForNode(node, message, std::move(args));
}

bool isTypeAlias(const ast::Node* node) { return ast::isTypeOrJSTypeAliasDeclaration(node); }

int Checker::compareSymbols(ast::Symbol* s1, ast::Symbol* s2) {
  if (s1 == s2) {
    return 0;
  }
  if (s1 == nullptr) {
    return 1;
  }
  if (s2 == nullptr) {
    return -1;
  }
  if (!s1->declarations().empty() && !s2->declarations().empty()) {
    if (int r = compareNodes(s1->declarations()[0], s2->declarations()[0]); r != 0) {
      return r;
    }
  } else if (!s1->declarations().empty()) {
    return -1;
  } else if (!s2->declarations().empty()) {
    return 1;
  }
  if (int r = compareStrings(s1->name(), s2->name()); r != 0) {
    return r;
  }
  if (orderLayout_ != nullptr) {
    StoreKey k1 = orderLayout_->symbolKey(s1);
    StoreKey k2 = orderLayout_->symbolKey(s2);
    if (k1.valid() && k2.valid()) {
      return k1.key < k2.key ? -1 : (k1.key > k2.key ? 1 : 0);
    }
    if (k1.valid() != k2.valid()) {
      return k1.valid() ? -1 : 1;
    }
    bool p1 = isPreludeSymbol(s1);
    bool p2 = isPreludeSymbol(s2);
    if (p1 && p2) {
      uint32_t i1 = ast::denseKeyLocalIndex(s1->id.load(std::memory_order_relaxed));
      uint32_t i2 = ast::denseKeyLocalIndex(s2->id.load(std::memory_order_relaxed));
      if (i1 != i2) {
        return i1 < i2 ? -1 : 1;
      }
    } else if (p1 != p2) {
      return p1 ? -1 : 1;
    }
  }
  uint64_t id1 = ast::getSymbolId(s1);
  uint64_t id2 = ast::getSymbolId(s2);
#ifdef TSPP_CENSUS
  TSPP_CENSUS_RECORD(SymbolIdTieBreak);
  if (census::idTieSeed() != 0) {
    id1 = census::seededTieKey(id1);
    id2 = census::seededTieKey(id2);
  }
#endif
  return id1 < id2 ? -1 : (id1 > id2 ? 1 : 0);
}

int Checker::compareNodes(ast::Node* n1, ast::Node* n2) {
  if (n1 == n2) {
    return 0;
  }
  if (n1 == nullptr) {
    return 1;
  }
  if (n2 == nullptr) {
    return -1;
  }
  if (n1->parent != nullptr && n1->parent == n2->parent) {
    return n1->pos() < n2->pos() ? -1 : (n1->pos() > n2->pos() ? 1 : 0);
  }
  ast::SourceFile* s1 = ast::getSourceFileOfNode(n1);
  ast::SourceFile* s2 = ast::getSourceFileOfNode(n2);
  if (s1 != s2) {
    auto it1 = fileIndexMap().find(s1);
    auto it2 = fileIndexMap().find(s2);
    int32_t f1 = it1 == fileIndexMap().end() ? 0 : it1->second;
    int32_t f2 = it2 == fileIndexMap().end() ? 0 : it2->second;
    return f1 < f2 ? -1 : (f1 > f2 ? 1 : 0);
  }
  return n1->pos() < n2->pos() ? -1 : (n1->pos() > n2->pos() ? 1 : 0);
}

int Checker::compareTypes(Type* t1, Type* t2) {
  if (t1 == t2) {
    return 0;
  }
  if (t1 == nullptr) {
    return -1;
  }
  if (t2 == nullptr) {
    return 1;
  }
  if (int64_t f1 = getSortOrderFlags(t1), f2 = getSortOrderFlags(t2); f1 != f2) {
    return f1 < f2 ? -1 : 1;
  }
  if (int c = compareTypeNames(t1, t2); c != 0) {
    return c;
  }
  if (core::hasFlag(t1->flags, TypeFlags::Any | TypeFlags::Unknown | TypeFlags::String | TypeFlags::Number |
                                   TypeFlags::Boolean | TypeFlags::BigInt | TypeFlags::ESSymbol | TypeFlags::Void |
                                   TypeFlags::Undefined | TypeFlags::Null | TypeFlags::Never |
                                   TypeFlags::NonPrimitive)) {
    // Only distinguished by type IDs, handled below.
  } else if (core::hasFlag(t1->flags, TypeFlags::Object)) {
    if (core::hasFlag(t1->objectFlags, ObjectFlags::InstantiationExpressionType) &&
        core::hasFlag(t2->objectFlags, ObjectFlags::InstantiationExpressionType)) {
      ast::Node* declaration1 =
          (t1->symbol != nullptr && !t1->symbol->declarations().empty()) ? t1->symbol->declarations()[0] : nullptr;
      ast::Node* declaration2 =
          (t2->symbol != nullptr && !t2->symbol->declarations().empty()) ? t2->symbol->declarations()[0] : nullptr;
      if (int c = compareNodes(declaration1, declaration2); c != 0) {
        return c;
      }
      if (int c = compareNodes(t1->asInstantiationExpressionType()->node, t2->asInstantiationExpressionType()->node);
          c != 0) {
        return c;
      }
    } else if (int c = compareSymbols(t1->symbol, t2->symbol); c != 0) {
      return c;
    }
    if (core::hasFlag(t1->objectFlags, ObjectFlags::Reference) &&
        core::hasFlag(t2->objectFlags, ObjectFlags::Reference)) {
      TypeReference* r1 = t1->asTypeReference();
      TypeReference* r2 = t2->asTypeReference();
      if (core::hasFlag(r1->target->objectFlags, ObjectFlags::Tuple) &&
          core::hasFlag(r2->target->objectFlags, ObjectFlags::Tuple)) {
        if (int c = compareTupleTypes(r1->target->asTupleType(), r2->target->asTupleType()); c != 0) {
          return c;
        }
      }
      if (r1->node == nullptr && r2->node == nullptr) {
        if (int c = compareTypeLists(resolvedTypeArguments(r1), resolvedTypeArguments(r2)); c != 0) {
          return c;
        }
      } else {
        if (int c = compareNodes(r1->node, r2->node); c != 0) {
          return c;
        }
        if (int c = compareTypeMappers(t1->asObjectType()->mapper, t2->asObjectType()->mapper); c != 0) {
          return c;
        }
      }
    } else if (core::hasFlag(t1->objectFlags, ObjectFlags::Reference)) {
      return -1;
    } else if (core::hasFlag(t2->objectFlags, ObjectFlags::Reference)) {
      return 1;
    } else {
      auto k1 = static_cast<uint32_t>(t1->objectFlags & ObjectFlags::ObjectTypeKindMask);
      auto k2 = static_cast<uint32_t>(t2->objectFlags & ObjectFlags::ObjectTypeKindMask);
      if (k1 != k2) {
        return k1 < k2 ? -1 : 1;
      }
      if (core::hasFlag(t1->objectFlags, ObjectFlags::ReverseMapped)) {
        ReverseMappedType* r1 = t1->asReverseMappedType();
        ReverseMappedType* r2 = t2->asReverseMappedType();
        if (int c = compareTypes(r1->source, r2->source); c != 0) {
          return c;
        }
        if (int c = compareTypes(r1->mappedType, r2->mappedType); c != 0) {
          return c;
        }
        if (int c = compareTypes(r1->constraintType, r2->constraintType); c != 0) {
          return c;
        }
      }
      const TypeMapper* m1 = t1->asObjectType()->mapper;
      const TypeMapper* m2 = t2->asObjectType()->mapper;
      if (core::hasFlag(t1->objectFlags, ObjectFlags::Mapped)) {
        if (m1 != nullptr) {
          m1 = castTypeMapper<CompositeTypeMapper>(m1, TypeMapperKind::Composite)->m2;
        }
        if (m2 != nullptr) {
          m2 = castTypeMapper<CompositeTypeMapper>(m2, TypeMapperKind::Composite)->m2;
        }
      }
      if (int c = compareTypeMappers(m1, m2); c != 0) {
        return c;
      }
    }
  } else if (core::hasFlag(t1->flags, TypeFlags::Union)) {
    Type* o1 = t1->asUnionType()->origin;
    Type* o2 = t2->asUnionType()->origin;
    if (o1 == nullptr && o2 == nullptr) {
      if (int c = compareTypeLists(t1->types(), t2->types()); c != 0) {
        return c;
      }
    } else if (o1 == nullptr) {
      return 1;
    } else if (o2 == nullptr) {
      return -1;
    } else {
      if (int c = compareTypes(o1, o2); c != 0) {
        return c;
      }
    }
  } else if (core::hasFlag(t1->flags, TypeFlags::Intersection)) {
    if (int c = compareTypeLists(t1->types(), t2->types()); c != 0) {
      return c;
    }
  } else if (core::hasFlag(t1->flags, TypeFlags::Enum | TypeFlags::EnumLiteral | TypeFlags::UniqueESSymbol)) {
    if (int c = compareSymbols(t1->symbol, t2->symbol); c != 0) {
      return c;
    }
  } else if (core::hasFlag(t1->flags, TypeFlags::StringLiteral)) {
    if (int c = compareStrings(getStringLiteralValue(t1), getStringLiteralValue(t2)); c != 0) {
      return c;
    }
  } else if (core::hasFlag(t1->flags, TypeFlags::NumberLiteral)) {
    if (int c = compareNumbers(getNumberLiteralValue(t1), getNumberLiteralValue(t2)); c != 0) {
      return c;
    }
  } else if (core::hasFlag(t1->flags, TypeFlags::BigIntLiteral)) {
    if (int c = getBigIntLiteralValue(t1).compare(getBigIntLiteralValue(t2)); c != 0) {
      return c;
    }
  } else if (core::hasFlag(t1->flags, TypeFlags::BooleanLiteral)) {
    bool b1 = std::get<bool>(t1->asLiteralType()->value);
    bool b2 = std::get<bool>(t2->asLiteralType()->value);
    if (b1 != b2) {
      return b1 ? 1 : -1;
    }
  } else if (core::hasFlag(t1->flags, TypeFlags::TypeParameter)) {
    if (int c = compareSymbols(t1->symbol, t2->symbol); c != 0) {
      return c;
    }
  } else if (core::hasFlag(t1->flags, TypeFlags::Index)) {
    if (int c = compareTypes(t1->asIndexType()->target, t2->asIndexType()->target); c != 0) {
      return c;
    }
    auto f1 = static_cast<uint32_t>(t1->asIndexType()->indexFlags);
    auto f2 = static_cast<uint32_t>(t2->asIndexType()->indexFlags);
    if (f1 != f2) {
      return f1 < f2 ? -1 : 1;
    }
  } else if (core::hasFlag(t1->flags, TypeFlags::IndexedAccess)) {
    if (int c = compareTypes(t1->asIndexedAccessType()->objectType, t2->asIndexedAccessType()->objectType); c != 0) {
      return c;
    }
    if (int c = compareTypes(t1->asIndexedAccessType()->indexType, t2->asIndexedAccessType()->indexType); c != 0) {
      return c;
    }
  } else if (core::hasFlag(t1->flags, TypeFlags::Conditional)) {
    if (int c = compareNodes(t1->asConditionalType()->root->node, t2->asConditionalType()->root->node); c != 0) {
      return c;
    }
    if (int c = compareTypeMappers(t1->asConditionalType()->mapper, t2->asConditionalType()->mapper); c != 0) {
      return c;
    }
  } else if (core::hasFlag(t1->flags, TypeFlags::Substitution)) {
    if (int c = compareTypes(t1->asSubstitutionType()->baseType, t2->asSubstitutionType()->baseType); c != 0) {
      return c;
    }
    if (int c = compareTypes(t1->asSubstitutionType()->constraint, t2->asSubstitutionType()->constraint); c != 0) {
      return c;
    }
  } else if (core::hasFlag(t1->flags, TypeFlags::TemplateLiteral)) {
    auto texts1 = t1->asTemplateLiteralType()->texts;
    auto texts2 = t2->asTemplateLiteralType()->texts;
    size_t minLen = std::min(texts1.size(), texts2.size());
    for (size_t i = 0; i < minLen; ++i) {
      if (int c = compareStrings(texts1[i], texts2[i]); c != 0) {
        return c;
      }
    }
    if (texts1.size() != texts2.size()) {
      return texts1.size() < texts2.size() ? -1 : 1;
    }
    if (int c = compareTypeLists(t1->asTemplateLiteralType()->types, t2->asTemplateLiteralType()->types); c != 0) {
      return c;
    }
  } else if (core::hasFlag(t1->flags, TypeFlags::StringMapping)) {
    if (int c = compareTypes(t1->asStringMappingType()->target, t2->asStringMappingType()->target); c != 0) {
      return c;
    }
  }
  // A lone store task owns every type id block, so its ids follow creation order as in tsgo.
  if (shareInstantiationMaps_) {
    // Union reduction expects undefined immediately before the missing-property
    // marker. Both are startup intrinsics with a fixed order in every checker.
    if (t1->flags == TypeFlags::Undefined) {
      return t1->id < t2->id ? -1 : 1;
    }
    return compareTypesByContent(t1, t2);
  }
#ifdef TSPP_CENSUS
  if (t1->id <= censusStartupTypeCount_ && t2->id <= censusStartupTypeCount_) {
    TSPP_CENSUS_RECORD(StartupTypeIdTieBreak);
  } else {
    TSPP_CENSUS_RECORD(TypeIdTieBreak);
  }
  if (census::idTieSeed() != 0) {
    uint64_t k1 = census::seededTieKey(t1->id);
    uint64_t k2 = census::seededTieKey(t2->id);
    return k1 < k2 ? -1 : (k1 > k2 ? 1 : 0);
  }
#endif
  return t1->id < t2->id ? -1 : (t1->id > t2->id ? 1 : 0);
}

namespace {

// Deterministic SplitMix64 mixer for structural TypeRank::contentHash (never hashes pointers or creation IDs).
struct RankHasher {
  uint64_t h = 0x9e3779b97f4a7c15ULL;

  void mix(uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ULL;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebULL;
    h ^= (h >> 31);
  }

  void mixString(std::string_view s) {
    mix(static_cast<uint64_t>(s.size()));
    size_t i = 0;
    for (; i + 8 <= s.size(); i += 8) {
      uint64_t chunk = 0;
      std::memcpy(&chunk, s.data() + i, 8);
      mix(chunk);
    }
    if (i < s.size()) {
      uint64_t tail = 0;
      std::memcpy(&tail, s.data() + i, s.size() - i);
      mix(tail);
    }
  }
};

// Creation-time ObjectFlags bits that are never mutated lazily after creation. Bits 19..29 are overloaded across
// Object vs Union/Intersection types, so mask strictly by TypeFlags::Object.
uint32_t immutableRankObjectFlags(const Type* t) {
  constexpr uint32_t kLowImmutableMask = 0x0000FFFFu;  // bits 0..15 (excludes widening/propagating/lazy bits 16..21)
  uint32_t raw = static_cast<uint32_t>(t->objectFlags);
  uint32_t mask = kLowImmutableMask;
  if (core::hasFlag(t->flags, TypeFlags::Object)) {
    // Bits 22..26 on ObjectType: ContainsSpread, ObjectRestType, InstantiationExpressionType, SingleSignatureType,
    // IsClassInstanceClone. Excludes lazy IdenticalBaseType bits 27..28 and first-creator FromTypeNode bit 29 (since
    // createTypeReferenceEx interns solely by type arguments regardless of which caller created the reference first).
    mask |= static_cast<uint32_t>(ObjectFlags::ContainsSpread | ObjectFlags::ObjectRestType |
                                  ObjectFlags::InstantiationExpressionType | ObjectFlags::SingleSignatureType |
                                  ObjectFlags::IsClassInstanceClone);
    if (t->kind == TypeKind::Interface) {
      // InterfaceType sets ObjectFlags::Reference after provisional creation if it has type parameters.
      mask &= ~static_cast<uint32_t>(ObjectFlags::Reference);
    }
  }
  return raw & mask;
}

uint64_t immutableRankCheckFlags(ast::CheckFlags flags) {
  constexpr ast::CheckFlags kLazy = ast::CheckFlags::IsDiscriminantComputed | ast::CheckFlags::IsDiscriminant;
  return static_cast<uint64_t>(flags & ~kLazy);
}

uint32_t immutableRankSignatureFlags(const Signature* sig) {
  return static_cast<uint32_t>(sig->getFlags() & ~SignatureFlags::NoTypePredicate);
}

bool isEagerSyntheticParameter(ast::Symbol* param) {
  if (param == nullptr || !core::hasFlag(param->flags(), ast::SymbolFlags::Transient) ||
      !param->declarations().empty()) {
    return false;
  }
  constexpr ast::CheckFlags kLazy = ast::CheckFlags::Instantiated | ast::CheckFlags::Synthetic |
                                    ast::CheckFlags::Mapped | ast::CheckFlags::ReverseMapped |
                                    ast::CheckFlags::DeferredType;
  return !core::hasFlag(param->checkFlags(), kLazy);
}

// Fresh type parameters created by instantiateSignatureEx, instantiateAnonymousType (MappedType), and
// getInferredTypeParameters point their `mapper` back to the leaf Simple/Array mapper (or a CompositeTypeMapper whose
// `m1` is that leaf) that maps the original type parameters to the fresh ones. Treat those targets as canonical
// binders of the leaf mapper rather than recursing back through `mapper`, eliminating the cyclic SCC cleanly and
// making ranks independent of which fresh parameter is queried first.
bool isSelfBoundMapperTarget(const TypeMapper* leafMapper, Type* tgt) {
  if (tgt == nullptr || tgt->kind != TypeKind::TypeParameter) {
    return false;
  }
  const TypeMapper* tm = tgt->asTypeParameter()->mapper;
  if (tm == nullptr) {
    return false;
  }
  if (tm == leafMapper) {
    return true;
  }
  if (tm->kind == TypeMapperKind::Composite) {
    return castTypeMapper<CompositeTypeMapper>(tm, TypeMapperKind::Composite)->m1 == leafMapper;
  }
  return false;
}

}  // namespace

uint64_t Checker::storeNodeOrderKey(ast::Node* node) const {
  if (node == nullptr) {
    return 0;
  }
  if (StoreKey sk = orderLayout_->nodeKey(node); sk.valid()) {
    return (uint64_t{sk.file + 1} << 32) | uint64_t{sk.key};
  }
  const ast::SourceFile* sf = ast::getSourceFileOfNode(node);
  store::FileId fid = orderLayout_->fileIdOf(sf);
  uint32_t fileRank = fid == kInvalidStoreFile ? 0u : (fid + 1);
  uint32_t pos = node->pos() >= 0 ? static_cast<uint32_t>(node->pos()) : 0u;
  return (uint64_t{fileRank} << 32) | uint64_t{pos};
}

uint64_t Checker::storeSymbolOrderKey(const ast::Symbol* symbol) const {
  if (symbol == nullptr) {
    return 0;
  }
  if (StoreKey sk = orderLayout_->symbolKey(symbol); sk.valid()) {
    return (uint64_t{sk.file + 1} << 32) | uint64_t{sk.key};
  }
  if (!symbol->declarations().empty()) {
    return storeNodeOrderKey(symbol->declarations()[0]);
  }
  return 0;
}

bool Checker::isEagerPropertySymbol(ast::Symbol* prop) {
  if (prop == nullptr || isPreludeSymbol(prop)) {
    return false;
  }
  if (!core::hasFlag(prop->flags(), ast::SymbolFlags::Transient) ||
      !core::hasFlag(prop->flags(), ast::SymbolFlags::Property)) {
    return false;
  }
  if (core::hasFlag(prop->flags(), ast::SymbolFlags::Type | ast::SymbolFlags::Namespace | ast::SymbolFlags::Alias)) {
    return false;
  }
  constexpr ast::CheckFlags kLazyCheckFlags = ast::CheckFlags::Instantiated | ast::CheckFlags::Synthetic |
                                              ast::CheckFlags::Mapped | ast::CheckFlags::ReverseMapped |
                                              ast::CheckFlags::DeferredType;
  if (core::hasFlag(prop->checkFlags(), kLazyCheckFlags)) {
    return false;
  }
  if (!prop->declarations().empty()) {
    if (ast::Symbol* rawSym = ast::nodeSymbol(prop->declarations()[0]); rawSym != nullptr) {
      if (getMergedSymbol(rawSym) == prop) {
        return false;
      }
      if (core::hasFlag(prop->checkFlags(), ast::CheckFlags::Late)) {
        const LateBoundLinks* ll = lateBoundLinks_.tryGet(rawSym);
        if (ll != nullptr && ll->lateSymbol == prop) {
          return false;
        }
      }
    }
  }
  return true;
}

Checker::TypeRank Checker::typeRank(Type* t) {
  if (t == nullptr) {
    return TypeRank{.height = 0, .lastSyntax = 0, .contentHash = 0};
  }
  if (const uint32_t* slot = storeTypeRankSlots_.tryGet(t->id); slot != nullptr && *slot != 0) {
    if (const TypeRank& rank = storeTypeRanks_[*slot - 1]; rank.height < TypeRank::kInProgress) {
      return rank;
    }
  }
  uint32_t minCycleDepth = ~uint32_t{0};
  return computeTypeRank(t, minCycleDepth);
}

Checker::TypeRank Checker::computeTypeRank(Type* t, uint32_t& outMinCycleDepth) {
  uint32_t id = t->id;
  uint32_t& slot = storeTypeRankSlots_.get(id, arena_);
  if (slot == 0) {
    storeTypeRanks_.emplace_back();
    slot = static_cast<uint32_t>(storeTypeRanks_.size());
  }
  // Ranking a child can move the entries, so keep the position.
  const size_t position = slot - 1;
  if (storeTypeRanks_[position].height < TypeRank::kInProgress) {
    return storeTypeRanks_[position];
  }
  if (storeTypeRanks_[position].height == TypeRank::kInProgress) {
    for (uint32_t i = 0; i < static_cast<uint32_t>(activeRankStack_.size()); ++i) {
      if (activeRankStack_[i] == id) {
        outMinCycleDepth = std::min(outMinCycleDepth, i);
        break;
      }
    }
    return TypeRank{.height = 0, .lastSyntax = 0, .contentHash = 0x517cc1b727220a95ULL};
  }
  uint32_t myDepth = static_cast<uint32_t>(activeRankStack_.size());
  activeRankStack_.push_back(id);
  storeTypeRanks_[position].height = TypeRank::kInProgress;
  uint32_t localMinCycleDepth = ~uint32_t{0};

  RankHasher hasher;
  uint32_t height = 0;
  uint64_t lastSyntax = 0;

  auto mixNode = [&](ast::Node* n) {
    if (n == nullptr) {
      hasher.mix(0);
      return;
    }
    uint64_t ok = storeNodeOrderKey(n);
    lastSyntax = std::max(lastSyntax, ok);
    hasher.mix(ok);
    hasher.mix(static_cast<uint64_t>(n->kind));
    hasher.mix((uint64_t{static_cast<uint32_t>(n->pos())} << 32) | static_cast<uint32_t>(n->end()));
  };

  auto mixSymbol = [&](const ast::Symbol* s) {
    if (s == nullptr) {
      hasher.mix(0);
      return;
    }
    if (StoreKey sk = orderLayout_->symbolKey(s); sk.valid()) {
      uint64_t ok = (uint64_t{sk.file + 1} << 32) | uint64_t{sk.key};
      lastSyntax = std::max(lastSyntax, ok);
      hasher.mix(1);
      hasher.mix(ok);
      return;
    }
    if (isPreludeSymbol(s)) {
      hasher.mix(2);
      hasher.mix(ast::denseKeyLocalIndex(s->id.load(std::memory_order_relaxed)));
      return;
    }
    hasher.mix(3);
    hasher.mixString(s->name());
    hasher.mix(static_cast<uint64_t>(s->flags()));
    hasher.mix(immutableRankCheckFlags(s->checkFlags()));
    auto decls = s->declarations();
    if (decls.size() == 1) {
      mixNode(decls[0]);
    } else if (decls.size() > 1) {
      std::vector<uint64_t> declKeys;
      declKeys.reserve(decls.size());
      for (ast::Node* d : decls) {
        if (d != nullptr) {
          uint64_t ok = storeNodeOrderKey(d);
          lastSyntax = std::max(lastSyntax, ok);
          declKeys.push_back(ok);
        }
      }
      std::ranges::sort(declKeys);
      hasher.mix(declKeys.size());
      for (uint64_t ok : declKeys) {
        hasher.mix(ok);
      }
    }
  };

  auto incorporateType = [&](Type* child, bool contributesHeight, uint32_t& maxChildHeight) {
    if (child == nullptr || child == t) {
      hasher.mix(0);
      return;
    }
    TypeRank cr = computeTypeRank(child, localMinCycleDepth);
    lastSyntax = std::max(lastSyntax, cr.lastSyntax);
    hasher.mix(cr.contentHash);
    hasher.mix(cr.height);
    if (contributesHeight) {
      maxChildHeight = std::max(maxChildHeight, cr.height);
    }
  };

  auto incorporateSelfBoundTypeParameter = [&](const TypeParameter* btp) {
    hasher.mix(0xB1D3B1D3ULL);
    mixSymbol(btp->symbol);
    hasher.mix(static_cast<uint64_t>(btp->flags));
    hasher.mix((btp->isThisType ? 1u : 0u) | (btp->isDistributed ? 2u : 0u));
    uint32_t unusedH = 0;
    if (btp->target != nullptr && btp->target != btp) {
      incorporateType(btp->target, false, unusedH);
    }
    if (btp->isDistributed && btp->constraint != nullptr) {
      incorporateType(btp->constraint, false, unusedH);
    }
  };

  auto incorporateMapperTarget = [&](const TypeMapper* leafMapper, Type* tgt, uint32_t& childH) {
    if (isSelfBoundMapperTarget(leafMapper, tgt)) {
      incorporateSelfBoundTypeParameter(tgt->asTypeParameter());
    } else {
      hasher.mix(0x77777777ULL);
      incorporateType(tgt, true, childH);
    }
  };

  auto incorporateMapper = [&](auto& self, const TypeMapper* m, uint32_t& outHeight) -> void {
    if (m == nullptr) {
      hasher.mix(0);
      return;
    }
    hasher.mix(static_cast<uint64_t>(m->kind));
    switch (m->kind) {
      case TypeMapperKind::Simple: {
        const auto* s = castTypeMapper<SimpleTypeMapper>(m, TypeMapperKind::Simple);
        uint32_t childH = 0;
        incorporateType(s->source, false, childH);
        incorporateMapperTarget(m, s->target, childH);
        outHeight = std::max(outHeight, childH);
        break;
      }
      case TypeMapperKind::Array: {
        const auto* a = castTypeMapper<ArrayTypeMapper>(m, TypeMapperKind::Array);
        hasher.mix(a->sources.size());
        uint32_t childH = 0;
        for (Type* src : a->sources) {
          incorporateType(src, false, childH);
        }
        hasher.mix(a->targets.size());
        for (Type* tgt : a->targets) {
          incorporateMapperTarget(m, tgt, childH);
        }
        outHeight = std::max(outHeight, childH);
        break;
      }
      case TypeMapperKind::ArrayToSingle: {
        const auto* a = castTypeMapper<ArrayToSingleTypeMapper>(m, TypeMapperKind::ArrayToSingle);
        hasher.mix(a->sources.size());
        uint32_t childH = 0;
        for (Type* src : a->sources) {
          incorporateType(src, false, childH);
        }
        incorporateType(a->target, true, childH);
        outHeight = std::max(outHeight, childH);
        break;
      }
      case TypeMapperKind::Function: {
        uint64_t tag = 0;
        if (m == uniqueLiteralMapper_) {
          tag = 1;
        } else if (m == permissiveMapper_) {
          tag = 2;
        } else if (m == restrictiveMapper_) {
          tag = 3;
        } else if (m == reportUnreliableMapper_) {
          tag = 4;
        } else if (m == reportUnmeasurableMapper_) {
          tag = 5;
        }
        hasher.mix(tag);
        break;
      }
      case TypeMapperKind::Merged: {
        const auto* g = castTypeMapper<MergedTypeMapper>(m, TypeMapperKind::Merged);
        uint32_t h1 = 0;
        uint32_t h2 = 0;
        self(self, g->m1, h1);
        self(self, g->m2, h2);
        outHeight = std::max(outHeight, std::max(h1, h2) + 1);
        break;
      }
      case TypeMapperKind::Composite: {
        const auto* g = castTypeMapper<CompositeTypeMapper>(m, TypeMapperKind::Composite);
        uint32_t h1 = 0;
        uint32_t h2 = 0;
        self(self, g->m1, h1);
        self(self, g->m2, h2);
        outHeight = std::max(outHeight, std::max(h1, h2) + 1);
        break;
      }
      case TypeMapperKind::Inference: {
        const auto* inf = castTypeMapper<InferenceTypeMapper>(m, TypeMapperKind::Inference);
        hasher.mix(inf->fixing ? 1u : 0u);
        break;
      }
      case TypeMapperKind::Deferred: {
        const auto* d = castTypeMapper<DeferredTypeMapper>(m, TypeMapperKind::Deferred);
        hasher.mix(d->sources.size());
        uint32_t childH = 0;
        for (Type* src : d->sources) {
          incorporateType(src, false, childH);
        }
        mixNode(d->reference);
        break;
      }
      case TypeMapperKind::Unknown:
        break;
    }
  };

  hasher.mix(static_cast<uint64_t>(t->kind));
  hasher.mix(static_cast<uint64_t>(t->flags));
  hasher.mix(immutableRankObjectFlags(t));
  mixSymbol(t->symbol);
  if (t->alias != nullptr) {
    hasher.mix(1);
    mixSymbol(t->alias->symbol);
    hasher.mix(t->alias->typeArguments.size());
    uint32_t unusedH = 0;
    for (Type* arg : t->alias->typeArguments) {
      incorporateType(arg, false, unusedH);
    }
  } else {
    hasher.mix(0);
  }

  switch (t->kind) {
    case TypeKind::Intrinsic: {
      hasher.mixString(t->asIntrinsicType()->intrinsicName);
      // Startup intrinsics (alias == nullptr) are created in fixed constructor/prelude order; aliased error types are
      // distinguished by their alias without creation IDs.
      if (t->alias == nullptr) {
        hasher.mix(t->id);
      }
      break;
    }
    case TypeKind::Literal: {
      const LiteralType* lit = t->asLiteralType();
      hasher.mix((lit->regularType != nullptr && lit->regularType != t) ? 1u : 0u);
      hasher.mix(static_cast<uint64_t>(lit->value.index()));
      if (const auto* s = std::get_if<std::string_view>(&lit->value)) {
        hasher.mixString(*s);
      } else if (const auto* n = std::get_if<jsnum::Number>(&lit->value)) {
        hasher.mix(std::bit_cast<uint64_t>(n->value));
      } else if (const auto* b = std::get_if<bool>(&lit->value)) {
        hasher.mix(*b ? 1u : 0u);
      } else if (const auto* bi = std::get_if<BigIntValue>(&lit->value)) {
        hasher.mix(bi->negative ? 1u : 0u);
        hasher.mixString(bi->base10Value);
      }
      break;
    }
    case TypeKind::UniqueESSymbol:
      hasher.mixString(t->asUniqueESSymbolType()->name);
      break;
    case TypeKind::TypeParameter: {
      const TypeParameter* tp = t->asTypeParameter();
      hasher.mix((tp->isThisType ? 1u : 0u) | (tp->isDistributed ? 2u : 0u));
      uint32_t maxH = 0;
      bool hasChild = false;
      if (tp->target != nullptr && tp->target != t) {
        incorporateType(tp->target, true, maxH);
        hasChild = true;
      }
      if (tp->mapper != nullptr) {
        incorporateMapper(incorporateMapper, tp->mapper, maxH);
        hasChild = true;
      }
      if (tp->isDistributed && tp->constraint != nullptr) {
        incorporateType(tp->constraint, true, maxH);
        hasChild = true;
      }
      if (hasChild) {
        height = maxH + 1;
      }
      break;
    }
    case TypeKind::Index: {
      const IndexType* idx = t->asIndexType();
      hasher.mix(static_cast<uint64_t>(idx->indexFlags));
      uint32_t maxH = 0;
      incorporateType(idx->target, true, maxH);
      height = maxH + 1;
      break;
    }
    case TypeKind::IndexedAccess: {
      const IndexedAccessType* ia = t->asIndexedAccessType();
      hasher.mix(static_cast<uint64_t>(ia->accessFlags));
      uint32_t maxH = 0;
      incorporateType(ia->objectType, true, maxH);
      incorporateType(ia->indexType, true, maxH);
      height = maxH + 1;
      break;
    }
    case TypeKind::TemplateLiteral: {
      const TemplateLiteralType* tl = t->asTemplateLiteralType();
      hasher.mix(tl->texts.size());
      for (std::string_view text : tl->texts) {
        hasher.mixString(text);
      }
      hasher.mix(tl->types.size());
      uint32_t maxH = 0;
      for (Type* m : tl->types) {
        incorporateType(m, true, maxH);
      }
      height = tl->types.empty() ? 0u : (maxH + 1);
      break;
    }
    case TypeKind::StringMapping: {
      uint32_t maxH = 0;
      incorporateType(t->asStringMappingType()->target, true, maxH);
      height = maxH + 1;
      break;
    }
    case TypeKind::Substitution: {
      const SubstitutionType* sub = t->asSubstitutionType();
      uint32_t maxH = 0;
      incorporateType(sub->baseType, true, maxH);
      incorporateType(sub->constraint, true, maxH);
      height = maxH + 1;
      break;
    }
    case TypeKind::Conditional: {
      const ConditionalType* cond = t->asConditionalType();
      if (cond->root != nullptr) {
        mixNode(cond->root->node);
        hasher.mix(cond->root->isDistributive ? 1u : 0u);
      }
      uint32_t maxH = 0;
      incorporateType(cond->checkType, true, maxH);
      incorporateType(cond->extendsType, true, maxH);
      if (cond->mapper != nullptr) {
        incorporateMapper(incorporateMapper, cond->mapper, maxH);
      }
      height = maxH + 1;
      break;
    }
    case TypeKind::Interface:
      break;
    case TypeKind::Tuple: {
      const TupleType* tup = t->asTupleType();
      hasher.mix(static_cast<uint64_t>(tup->minLength));
      hasher.mix(static_cast<uint64_t>(tup->fixedLength));
      hasher.mix(static_cast<uint64_t>(tup->combinedFlags));
      hasher.mix(tup->readonly ? 1u : 0u);
      hasher.mix(tup->elementInfos.size());
      for (const TupleElementInfo& info : tup->elementInfos) {
        hasher.mix(static_cast<uint64_t>(info.flags));
        mixNode(info.labeledDeclaration);
      }
      break;
    }
    case TypeKind::TypeReference: {
      const TypeReference* ref = t->asTypeReference();
      uint32_t maxH = 0;
      if (ref->target != nullptr && ref->target != t) {
        incorporateType(ref->target, true, maxH);
      }
      if (ref->node != nullptr) {
        // Deferred TypeReference: resolvedTypeArguments is lazy, so use only immutable node and mapper.
        mixNode(ref->node);
        if (ref->mapper != nullptr) {
          incorporateMapper(incorporateMapper, ref->mapper, maxH);
        }
      } else {
        std::span<Type* const> args = resolvedTypeArguments(ref);
        hasher.mix(args.size());
        for (Type* arg : args) {
          incorporateType(arg, true, maxH);
        }
      }
      height = maxH + 1;
      break;
    }
    case TypeKind::InstantiationExpression: {
      const InstantiationExpressionType* ie = t->asInstantiationExpressionType();
      mixNode(ie->node);
      if (ie->mapper != nullptr) {
        uint32_t maxH = 0;
        incorporateMapper(incorporateMapper, ie->mapper, maxH);
        height = maxH + 1;
      }
      break;
    }
    case TypeKind::Mapped: {
      const MappedType* mt = t->asMappedType();
      mixNode(mt->declaration);
      uint32_t maxH = 0;
      bool hasChild = false;
      if (mt->target != nullptr && mt->target != t) {
        incorporateType(mt->target, true, maxH);
        hasChild = true;
      }
      if (mt->mapper != nullptr) {
        incorporateMapper(incorporateMapper, mt->mapper, maxH);
        hasChild = true;
      }
      if (hasChild) {
        height = maxH + 1;
      }
      break;
    }
    case TypeKind::ReverseMapped: {
      const ReverseMappedType* rm = t->asReverseMappedType();
      uint32_t maxH = 0;
      incorporateType(rm->source, true, maxH);
      incorporateType(rm->mappedType, true, maxH);
      incorporateType(rm->constraintType, true, maxH);
      height = maxH + 1;
      break;
    }
    case TypeKind::EvolvingArray: {
      uint32_t maxH = 0;
      incorporateType(t->asEvolvingArrayType()->elementType, true, maxH);
      height = maxH + 1;
      break;
    }
    case TypeKind::Object: {
      const ObjectType* obj = t->asObjectType();
      uint32_t maxH = 0;
      bool hasChild = false;
      if (obj->target != nullptr && obj->target != t) {
        incorporateType(obj->target, true, maxH);
        hasChild = true;
      }
      if (obj->mapper != nullptr) {
        incorporateMapper(incorporateMapper, obj->mapper, maxH);
        hasChild = true;
      }
      bool isEagerObjectLiteral =
          core::hasFlag(obj->objectFlags, ObjectFlags::ObjectLiteral) ||
          (obj->symbol != nullptr && core::hasFlag(obj->symbol->flags(), ast::SymbolFlags::ObjectLiteral));
      bool hasEagerStructure = isEagerObjectLiteral || obj->symbol == nullptr ||
                               core::hasFlag(obj->objectFlags, ObjectFlags::SingleSignatureType);
      if (hasChild) {
        height = maxH + 1;
      } else if (hasEagerStructure) {
        // Derive member rank strictly from creation-time provenance without reading lazy caches on borrowed
        // interface, class, merged, late-bound, instantiated, mapped, or deferred properties.
        if (obj->members != nullptr) {
          hasher.mix(obj->members->size());
          bool hasMemberHeight = false;
          for (size_t i = 0; i < obj->members->size(); ++i) {
            ast::Symbol* prop = obj->members->symbolAt(i);
            hasher.mixString(prop->name());
            hasher.mix(static_cast<uint64_t>(prop->flags()));
            hasher.mix(immutableRankCheckFlags(prop->checkFlags()));
            if (!core::hasFlag(prop->flags(), ast::SymbolFlags::Transient)) {
              hasher.mix(10);
              mixSymbol(prop);
            } else if (core::hasFlag(prop->checkFlags(), ast::CheckFlags::Instantiated)) {
              hasher.mix(11);
              if (const ValueSymbolLinks* vlinks = valueSymbolLinks_.tryGet(prop); vlinks != nullptr) {
                mixSymbol(vlinks->target);
                uint32_t mapH = 0;
                incorporateMapper(incorporateMapper, vlinks->mapper, mapH);
                maxH = std::max(maxH, mapH);
                hasMemberHeight = true;
              }
            } else if (core::hasFlag(prop->checkFlags(), ast::CheckFlags::Mapped)) {
              hasher.mix(12);
              if (const MappedSymbolLinks* mlinks = mappedSymbolLinks_.tryGet(prop); mlinks != nullptr) {
                incorporateType(mlinks->keyType, true, maxH);
                mixSymbol(mlinks->syntheticOrigin);
                hasMemberHeight = true;
              }
              if (const ValueSymbolLinks* vlinks = valueSymbolLinks_.tryGet(prop); vlinks != nullptr) {
                if (Type* ct = vlinks->getContainingType(); ct != nullptr && ct != t) {
                  uint32_t unusedH = 0;
                  incorporateType(ct, false, unusedH);
                }
              }
            } else if (core::hasFlag(prop->checkFlags(), ast::CheckFlags::ReverseMapped)) {
              hasher.mix(13);
              if (const ReverseMappedSymbolLinks* rlinks = reverseMappedSymbolLinks_.tryGet(prop); rlinks != nullptr) {
                incorporateType(rlinks->propertyType, true, maxH);
                uint32_t unusedH = 0;
                incorporateType(rlinks->mappedType, false, unusedH);
                incorporateType(rlinks->constraintType, false, unusedH);
                hasMemberHeight = true;
              }
            } else if (core::hasFlag(prop->checkFlags(), ast::CheckFlags::DeferredType)) {
              hasher.mix(14);
              if (const DeferredSymbolLinks* dlinks = deferredSymbolLinks_.tryGet(prop); dlinks != nullptr) {
                hasher.mix(dlinks->constituents.size());
                for (Type* c : dlinks->constituents) {
                  incorporateType(c, true, maxH);
                  hasMemberHeight = true;
                }
              }
            } else if (core::hasFlag(prop->checkFlags(), ast::CheckFlags::Synthetic)) {
              // Non-deferred synthetic union/intersection properties populate resolvedType eagerly at creation.
              hasher.mix(15);
              if (const ValueSymbolLinks* vlinks = valueSymbolLinks_.tryGet(prop);
                  vlinks != nullptr && vlinks->resolvedType != nullptr) {
                incorporateType(vlinks->resolvedType, true, maxH);
                hasMemberHeight = true;
              }
            } else if (isEagerPropertySymbol(prop)) {
              hasher.mix(16);
              if (!prop->declarations().empty()) {
                mixNode(prop->declarations()[0]);
              }
              if (const ValueSymbolLinks* vlinks = valueSymbolLinks_.tryGet(prop);
                  vlinks != nullptr && vlinks->resolvedType != nullptr) {
                incorporateType(vlinks->resolvedType, true, maxH);
                hasMemberHeight = true;
              }
            } else {
              hasher.mix(17);
              mixSymbol(prop);
              if (const ValueSymbolLinks* vlinks = valueSymbolLinks_.tryGet(prop);
                  vlinks != nullptr && vlinks->getNameType() != nullptr) {
                uint32_t unusedH = 0;
                incorporateType(vlinks->getNameType(), false, unusedH);
              }
            }
          }
          if (hasMemberHeight) {
            height = maxH + 1;
          }
        }
        if (obj->extra != nullptr) {
          bool hasSigHeight = false;
          auto incorporateSigParam = [&](ast::Symbol* param) {
            if (param == nullptr) {
              hasher.mix(0);
              return;
            }
            hasher.mix(1);
            hasher.mixString(param->name());
            hasher.mix(static_cast<uint64_t>(param->flags()));
            hasher.mix(immutableRankCheckFlags(param->checkFlags()));
            if (isEagerSyntheticParameter(param) && !isPreludeSymbol(param)) {
              if (const ValueSymbolLinks* vlinks = valueSymbolLinks_.tryGet(param);
                  vlinks != nullptr && vlinks->resolvedType != nullptr) {
                hasher.mix(2);
                incorporateType(vlinks->resolvedType, true, maxH);
                hasSigHeight = true;
                return;
              }
            }
            hasher.mix(3);
            mixSymbol(param);
          };
          auto incorporateSignature = [&](auto& self, const Signature* sig, int sigDepth) -> void {
            if (sig == nullptr || sigDepth >= 8) {
              hasher.mix(0);
              return;
            }
            hasher.mix(immutableRankSignatureFlags(sig));
            hasher.mix(static_cast<uint64_t>(sig->minArgumentCount));
            if (sig->target != nullptr || sig->mapper != nullptr) {
              hasher.mix(1);
              if (sig->target != nullptr && sig->target != sig) {
                self(self, sig->target, sigDepth + 1);
              }
              if (sig->mapper != nullptr) {
                uint32_t mapH = 0;
                incorporateMapper(incorporateMapper, sig->mapper, mapH);
                maxH = std::max(maxH, mapH);
                hasSigHeight = true;
              }
              return;
            }
            if (const CompositeSignature* comp = signatureComposite(sig); comp != nullptr) {
              hasher.mix(2);
              hasher.mix(comp->isUnion ? 1u : 0u);
              hasher.mix(comp->signatures.size());
              for (const Signature* sub : comp->signatures) {
                self(self, sub, sigDepth + 1);
              }
              return;
            }
            bool isSyntheticEager =
                !core::hasFlag(sig->flags, SignatureFlags::CallChainFlags) &&
                (sig->declaration == nullptr || ast::getSourceFileOfNode(sig->declaration) == nullptr);
            if (isSyntheticEager) {
              hasher.mix(3);
              auto tps = signatureTypeParameters(sig);
              hasher.mix(tps.size());
              for (Type* tp : tps) {
                incorporateType(tp, true, maxH);
                hasSigHeight = true;
              }
              incorporateSigParam(signatureThisParameter(sig));
              hasher.mix(sig->parameters.size());
              for (ast::Symbol* p : sig->parameters) {
                incorporateSigParam(p);
              }
              if (Type* ret = signatureResolvedReturnType(sig); ret != nullptr) {
                hasher.mix(1);
                incorporateType(ret, true, maxH);
                hasSigHeight = true;
              } else {
                hasher.mix(0);
              }
              return;
            }
            hasher.mix(4);
            mixNode(sig->declaration);
          };
          hasher.mix(obj->extra->signatures.size());
          hasher.mix(static_cast<uint64_t>(obj->extra->callSignatureCount));
          for (const Signature* sig : obj->extra->signatures) {
            incorporateSignature(incorporateSignature, sig, 0);
          }
          hasher.mix(obj->extra->indexInfos.size());
          for (const IndexInfo* info : obj->extra->indexInfos) {
            if (info == nullptr) {
              hasher.mix(0);
              continue;
            }
            hasher.mix(info->isReadonly ? 2u : 1u);
            incorporateType(info->keyType, true, maxH);
            incorporateType(info->valueType, true, maxH);
            mixNode(info->declaration);
            hasSigHeight = true;
          }
          if (hasSigHeight) {
            height = std::max(height, maxH + 1);
          }
        }
      }
      break;
    }
    case TypeKind::Union: {
      const UnionType* u = t->asUnionType();
      hasher.mix(u->types.size());
      uint32_t maxH = 0;
      for (Type* m : u->types) {
        incorporateType(m, true, maxH);
      }
      if (u->origin != nullptr && u->origin != t) {
        uint32_t unusedH = 0;
        incorporateType(u->origin, false, unusedH);
      }
      height = u->types.empty() ? 0u : (maxH + 1);
      break;
    }
    case TypeKind::Intersection: {
      const IntersectionType* inter = t->asIntersectionType();
      hasher.mix(inter->types.size());
      uint32_t maxH = 0;
      for (Type* m : inter->types) {
        incorporateType(m, true, maxH);
      }
      height = inter->types.empty() ? 0u : (maxH + 1);
      break;
    }
  }

  activeRankStack_.pop_back();
  TypeRank rank{.height = height, .lastSyntax = lastSyntax, .contentHash = hasher.h};
  if (localMinCycleDepth < myDepth) {
    // Rank depended on an active ancestor's kInProgress sentinel; do not poison the cache.
    storeTypeRanks_[position].height = TypeRank::kUncomputed;
    outMinCycleDepth = std::min(outMinCycleDepth, localMinCycleDepth);
  } else {
    storeTypeRanks_[position] = rank;
  }
  return rank;
}

int Checker::compareTypesInContext(Type* t1, Type* t2, StructuralCompareContext& ctx) {
  if (t1 == t2) {
    return 0;
  }
  if (t1 == nullptr) {
    return -1;
  }
  if (t2 == nullptr) {
    return 1;
  }
  TypeRank r1 = typeRank(t1);
  TypeRank r2 = typeRank(t2);
  if (r1.height != r2.height) {
    return r1.height < r2.height ? -1 : 1;
  }
  if (r1.lastSyntax != r2.lastSyntax) {
    return r1.lastSyntax < r2.lastSyntax ? -1 : 1;
  }
  if (r1.contentHash != r2.contentHash) {
    return r1.contentHash < r2.contentHash ? -1 : 1;
  }
  return compareTypesStructural(t1, t2, ctx);
}

int Checker::compareTypeListsInContext(std::span<Type* const> s1, std::span<Type* const> s2,
                                       StructuralCompareContext& ctx) {
  if (s1.size() != s2.size()) {
    return s1.size() < s2.size() ? -1 : 1;
  }
  for (size_t i = 0; i < s1.size(); ++i) {
    if (int c = compareTypesInContext(s1[i], s2[i], ctx); c != 0) {
      return c;
    }
  }
  return 0;
}

int Checker::compareTypeMappersStructural(const TypeMapper* m1, const TypeMapper* m2, StructuralCompareContext& ctx) {
  if (m1 == m2) {
    return 0;
  }
  if (m1 == nullptr) {
    return 1;
  }
  if (m2 == nullptr) {
    return -1;
  }
  if (m1->kind != m2->kind) {
    return static_cast<int>(m1->kind) < static_cast<int>(m2->kind) ? -1 : 1;
  }
  if (ctx.depth >= StructuralCompareContext::kMaxDepth) {
    return 0;
  }
  struct DepthGuard {
    int& depth;
    explicit DepthGuard(int& d) : depth(d) { ++depth; }
    ~DepthGuard() { --depth; }
  } guard(ctx.depth);

  auto compareMapperTarget = [&](Type* tgt1, Type* tgt2) -> int {
    bool sb1 = isSelfBoundMapperTarget(m1, tgt1);
    bool sb2 = isSelfBoundMapperTarget(m2, tgt2);
    if (sb1 != sb2) {
      return sb1 ? -1 : 1;
    }
    if (sb1) {
      const TypeParameter* p1 = tgt1->asTypeParameter();
      const TypeParameter* p2 = tgt2->asTypeParameter();
      if (int c = compareSymbols(p1->symbol, p2->symbol); c != 0) {
        return c;
      }
      if (p1->flags != p2->flags) {
        return static_cast<uint32_t>(p1->flags) < static_cast<uint32_t>(p2->flags) ? -1 : 1;
      }
      if (p1->isThisType != p2->isThisType) {
        return p1->isThisType ? 1 : -1;
      }
      if (p1->isDistributed != p2->isDistributed) {
        return p1->isDistributed ? 1 : -1;
      }
      Type* orig1 = p1->target == tgt1 ? nullptr : p1->target;
      Type* orig2 = p2->target == tgt2 ? nullptr : p2->target;
      if (int c = compareTypesInContext(orig1, orig2, ctx); c != 0) {
        return c;
      }
      if (p1->isDistributed) {
        return compareTypesInContext(p1->constraint, p2->constraint, ctx);
      }
      return 0;
    }
    return compareTypesInContext(tgt1, tgt2, ctx);
  };

  switch (m1->kind) {
    case TypeMapperKind::Simple: {
      const auto* s1 = castTypeMapper<SimpleTypeMapper>(m1, TypeMapperKind::Simple);
      const auto* s2 = castTypeMapper<SimpleTypeMapper>(m2, TypeMapperKind::Simple);
      if (int c = compareTypesInContext(s1->source, s2->source, ctx); c != 0) {
        return c;
      }
      return compareMapperTarget(s1->target, s2->target);
    }
    case TypeMapperKind::Array: {
      const auto* a1 = castTypeMapper<ArrayTypeMapper>(m1, TypeMapperKind::Array);
      const auto* a2 = castTypeMapper<ArrayTypeMapper>(m2, TypeMapperKind::Array);
      if (int c = compareTypeListsInContext(a1->sources, a2->sources, ctx); c != 0) {
        return c;
      }
      if (a1->targets.size() != a2->targets.size()) {
        return a1->targets.size() < a2->targets.size() ? -1 : 1;
      }
      for (size_t i = 0; i < a1->targets.size(); ++i) {
        if (int c = compareMapperTarget(a1->targets[i], a2->targets[i]); c != 0) {
          return c;
        }
      }
      return 0;
    }
    case TypeMapperKind::ArrayToSingle: {
      const auto* a1 = castTypeMapper<ArrayToSingleTypeMapper>(m1, TypeMapperKind::ArrayToSingle);
      const auto* a2 = castTypeMapper<ArrayToSingleTypeMapper>(m2, TypeMapperKind::ArrayToSingle);
      if (int c = compareTypeListsInContext(a1->sources, a2->sources, ctx); c != 0) {
        return c;
      }
      return compareTypesInContext(a1->target, a2->target, ctx);
    }
    case TypeMapperKind::Function: {
      auto fnTag = [&](const TypeMapper* m) -> int {
        if (m == uniqueLiteralMapper_) return 1;
        if (m == permissiveMapper_) return 2;
        if (m == restrictiveMapper_) return 3;
        if (m == reportUnreliableMapper_) return 4;
        if (m == reportUnmeasurableMapper_) return 5;
        return 0;
      };
      int t1 = fnTag(m1);
      int t2 = fnTag(m2);
      return t1 < t2 ? -1 : (t1 > t2 ? 1 : 0);
    }
    case TypeMapperKind::Merged: {
      const auto* g1 = castTypeMapper<MergedTypeMapper>(m1, TypeMapperKind::Merged);
      const auto* g2 = castTypeMapper<MergedTypeMapper>(m2, TypeMapperKind::Merged);
      if (int c = compareTypeMappersStructural(g1->m1, g2->m1, ctx); c != 0) {
        return c;
      }
      return compareTypeMappersStructural(g1->m2, g2->m2, ctx);
    }
    case TypeMapperKind::Composite: {
      const auto* g1 = castTypeMapper<CompositeTypeMapper>(m1, TypeMapperKind::Composite);
      const auto* g2 = castTypeMapper<CompositeTypeMapper>(m2, TypeMapperKind::Composite);
      if (int c = compareTypeMappersStructural(g1->m1, g2->m1, ctx); c != 0) {
        return c;
      }
      return compareTypeMappersStructural(g1->m2, g2->m2, ctx);
    }
    case TypeMapperKind::Inference: {
      const auto* i1 = castTypeMapper<InferenceTypeMapper>(m1, TypeMapperKind::Inference);
      const auto* i2 = castTypeMapper<InferenceTypeMapper>(m2, TypeMapperKind::Inference);
      return i1->fixing == i2->fixing ? 0 : (i1->fixing ? 1 : -1);
    }
    case TypeMapperKind::Deferred: {
      const auto* d1 = castTypeMapper<DeferredTypeMapper>(m1, TypeMapperKind::Deferred);
      const auto* d2 = castTypeMapper<DeferredTypeMapper>(m2, TypeMapperKind::Deferred);
      if (int c = compareNodes(d1->reference, d2->reference); c != 0) {
        return c;
      }
      return compareTypeListsInContext(d1->sources, d2->sources, ctx);
    }
    case TypeMapperKind::Unknown:
      return 0;
  }
  return 0;
}

int Checker::compareSignaturesStructural(const Signature* s1, const Signature* s2, StructuralCompareContext& ctx) {
  if (s1 == s2) {
    return 0;
  }
  if (s1 == nullptr) {
    return 1;
  }
  if (s2 == nullptr) {
    return -1;
  }
  if (ctx.depth >= StructuralCompareContext::kMaxDepth) {
    return 0;
  }
  struct DepthGuard {
    int& depth;
    explicit DepthGuard(int& d) : depth(d) { ++depth; }
    ~DepthGuard() { --depth; }
  } guard(ctx.depth);

  uint32_t f1 = immutableRankSignatureFlags(s1);
  uint32_t f2 = immutableRankSignatureFlags(s2);
  if (f1 != f2) {
    return f1 < f2 ? -1 : 1;
  }
  if (s1->minArgumentCount != s2->minArgumentCount) {
    return s1->minArgumentCount < s2->minArgumentCount ? -1 : 1;
  }
  auto sigKind = [&](const Signature* s) -> int {
    if (s->target != nullptr || s->mapper != nullptr) return 1;
    if (signatureComposite(s) != nullptr) return 2;
    if (!core::hasFlag(s->flags, SignatureFlags::CallChainFlags) &&
        (s->declaration == nullptr || ast::getSourceFileOfNode(s->declaration) == nullptr)) {
      return 3;
    }
    return 4;
  };
  int k1 = sigKind(s1);
  int k2 = sigKind(s2);
  if (k1 != k2) {
    return k1 < k2 ? -1 : 1;
  }
  if (k1 == 1) {
    const Signature* t1 = s1->target == s1 ? nullptr : s1->target;
    const Signature* t2 = s2->target == s2 ? nullptr : s2->target;
    if (int c = compareSignaturesStructural(t1, t2, ctx); c != 0) {
      return c;
    }
    return compareTypeMappersStructural(s1->mapper, s2->mapper, ctx);
  }
  if (k1 == 2) {
    const CompositeSignature* c1 = signatureComposite(s1);
    const CompositeSignature* c2 = signatureComposite(s2);
    if (c1->isUnion != c2->isUnion) {
      return c1->isUnion ? 1 : -1;
    }
    if (c1->signatures.size() != c2->signatures.size()) {
      return c1->signatures.size() < c2->signatures.size() ? -1 : 1;
    }
    for (size_t i = 0; i < c1->signatures.size(); ++i) {
      if (int c = compareSignaturesStructural(c1->signatures[i], c2->signatures[i], ctx); c != 0) {
        return c;
      }
    }
    return 0;
  }
  if (k1 == 3) {
    if (int c = compareTypeListsInContext(signatureTypeParameters(s1), signatureTypeParameters(s2), ctx); c != 0) {
      return c;
    }
    auto compareParam = [&](ast::Symbol* p1, ast::Symbol* p2) -> int {
      if (p1 == p2) return 0;
      if (p1 == nullptr) return 1;
      if (p2 == nullptr) return -1;
      if (int c = compareStrings(p1->name(), p2->name()); c != 0) return c;
      if (p1->flags() != p2->flags()) {
        return static_cast<uint32_t>(p1->flags()) < static_cast<uint32_t>(p2->flags()) ? -1 : 1;
      }
      uint64_t cf1 = immutableRankCheckFlags(p1->checkFlags());
      uint64_t cf2 = immutableRankCheckFlags(p2->checkFlags());
      if (cf1 != cf2) return cf1 < cf2 ? -1 : 1;
      Type* pt1 = nullptr;
      if (isEagerSyntheticParameter(p1) && !isPreludeSymbol(p1)) {
        if (const ValueSymbolLinks* vl = valueSymbolLinks_.tryGet(p1); vl != nullptr) pt1 = vl->resolvedType;
      }
      Type* pt2 = nullptr;
      if (isEagerSyntheticParameter(p2) && !isPreludeSymbol(p2)) {
        if (const ValueSymbolLinks* vl = valueSymbolLinks_.tryGet(p2); vl != nullptr) pt2 = vl->resolvedType;
      }
      if (pt1 != nullptr && pt2 != nullptr) {
        return compareTypesInContext(pt1, pt2, ctx);
      }
      if ((pt1 != nullptr) != (pt2 != nullptr)) {
        return pt1 != nullptr ? -1 : 1;
      }
      return compareSymbols(p1, p2);
    };
    if (int c = compareParam(signatureThisParameter(s1), signatureThisParameter(s2)); c != 0) {
      return c;
    }
    if (s1->parameters.size() != s2->parameters.size()) {
      return s1->parameters.size() < s2->parameters.size() ? -1 : 1;
    }
    for (size_t i = 0; i < s1->parameters.size(); ++i) {
      if (int c = compareParam(s1->parameters[i], s2->parameters[i]); c != 0) {
        return c;
      }
    }
    return compareTypesInContext(signatureResolvedReturnType(s1), signatureResolvedReturnType(s2), ctx);
  }
  return compareNodes(s1->declaration, s2->declaration);
}

int Checker::compareTypesStructural(Type* t1, Type* t2, StructuralCompareContext& ctx) {
  if (t1 == t2) {
    return 0;
  }
  if (ctx.depth >= StructuralCompareContext::kMaxDepth) {
    return 0;
  }
  for (int i = 0; i < ctx.activeCount; ++i) {
    const auto& [a, b] = ctx.activePairs[static_cast<size_t>(i)];
    if ((a == t1 && b == t2) || (a == t2 && b == t1)) {
      return 0;
    }
  }
  struct PairGuard {
    StructuralCompareContext& ctx;
    PairGuard(StructuralCompareContext& c, Type* a, Type* b) : ctx(c) {
      ctx.activePairs[static_cast<size_t>(ctx.activeCount++)] = {a, b};
      ++ctx.depth;
    }
    ~PairGuard() {
      --ctx.depth;
      --ctx.activeCount;
    }
  } guard(ctx, t1, t2);

  if (t1->kind != t2->kind) {
    return static_cast<int>(t1->kind) < static_cast<int>(t2->kind) ? -1 : 1;
  }
  if (t1->flags != t2->flags) {
    return static_cast<uint32_t>(t1->flags) < static_cast<uint32_t>(t2->flags) ? -1 : 1;
  }
  uint32_t of1 = immutableRankObjectFlags(t1);
  uint32_t of2 = immutableRankObjectFlags(t2);
  if (of1 != of2) {
    return of1 < of2 ? -1 : 1;
  }
  if (int c = compareSymbols(t1->symbol, t2->symbol); c != 0) {
    return c;
  }
  if ((t1->alias != nullptr) != (t2->alias != nullptr)) {
    return t1->alias != nullptr ? -1 : 1;
  }
  if (t1->alias != nullptr) {
    if (int c = compareSymbols(t1->alias->symbol, t2->alias->symbol); c != 0) {
      return c;
    }
    if (int c = compareTypeListsInContext(t1->alias->typeArguments, t2->alias->typeArguments, ctx); c != 0) {
      return c;
    }
  }
  switch (t1->kind) {
    case TypeKind::Intrinsic: {
      if (int c = compareStrings(t1->asIntrinsicType()->intrinsicName, t2->asIntrinsicType()->intrinsicName); c != 0) {
        return c;
      }
      if (t1->alias == nullptr && t2->alias == nullptr) {
        if (t1->id != t2->id) {
          return t1->id < t2->id ? -1 : 1;
        }
      }
      break;
    }
    case TypeKind::Literal: {
      const LiteralType* l1 = t1->asLiteralType();
      const LiteralType* l2 = t2->asLiteralType();
      bool f1 = l1->regularType != nullptr && l1->regularType != t1;
      bool f2 = l2->regularType != nullptr && l2->regularType != t2;
      if (f1 != f2) {
        return f1 ? 1 : -1;
      }
      if (l1->value.index() != l2->value.index()) {
        return l1->value.index() < l2->value.index() ? -1 : 1;
      }
      if (const auto* s1 = std::get_if<std::string_view>(&l1->value)) {
        return compareStrings(*s1, std::get<std::string_view>(l2->value));
      }
      if (const auto* n1 = std::get_if<jsnum::Number>(&l1->value)) {
        return compareNumbers(*n1, std::get<jsnum::Number>(l2->value));
      }
      if (const auto* b1 = std::get_if<bool>(&l1->value)) {
        bool b2 = std::get<bool>(l2->value);
        return *b1 == b2 ? 0 : (*b1 ? 1 : -1);
      }
      if (const auto* bi1 = std::get_if<BigIntValue>(&l1->value)) {
        return bi1->compare(std::get<BigIntValue>(l2->value));
      }
      break;
    }
    case TypeKind::UniqueESSymbol:
      return compareStrings(t1->asUniqueESSymbolType()->name, t2->asUniqueESSymbolType()->name);
    case TypeKind::TypeParameter: {
      const TypeParameter* p1 = t1->asTypeParameter();
      const TypeParameter* p2 = t2->asTypeParameter();
      if (p1->isThisType != p2->isThisType) {
        return p1->isThisType ? 1 : -1;
      }
      if (p1->isDistributed != p2->isDistributed) {
        return p1->isDistributed ? 1 : -1;
      }
      Type* tgt1 = p1->target == t1 ? nullptr : p1->target;
      Type* tgt2 = p2->target == t2 ? nullptr : p2->target;
      if (int c = compareTypesInContext(tgt1, tgt2, ctx); c != 0) {
        return c;
      }
      if (int c = compareTypeMappersStructural(p1->mapper, p2->mapper, ctx); c != 0) {
        return c;
      }
      if (p1->isDistributed) {
        if (int c = compareTypesInContext(p1->constraint, p2->constraint, ctx); c != 0) {
          return c;
        }
      }
      break;
    }
    case TypeKind::Index: {
      const IndexType* i1 = t1->asIndexType();
      const IndexType* i2 = t2->asIndexType();
      if (i1->indexFlags != i2->indexFlags) {
        return static_cast<uint32_t>(i1->indexFlags) < static_cast<uint32_t>(i2->indexFlags) ? -1 : 1;
      }
      return compareTypesInContext(i1->target, i2->target, ctx);
    }
    case TypeKind::IndexedAccess: {
      const IndexedAccessType* a1 = t1->asIndexedAccessType();
      const IndexedAccessType* a2 = t2->asIndexedAccessType();
      if (a1->accessFlags != a2->accessFlags) {
        return static_cast<uint32_t>(a1->accessFlags) < static_cast<uint32_t>(a2->accessFlags) ? -1 : 1;
      }
      if (int c = compareTypesInContext(a1->objectType, a2->objectType, ctx); c != 0) {
        return c;
      }
      return compareTypesInContext(a1->indexType, a2->indexType, ctx);
    }
    case TypeKind::TemplateLiteral: {
      const TemplateLiteralType* tl1 = t1->asTemplateLiteralType();
      const TemplateLiteralType* tl2 = t2->asTemplateLiteralType();
      if (tl1->texts.size() != tl2->texts.size()) {
        return tl1->texts.size() < tl2->texts.size() ? -1 : 1;
      }
      for (size_t i = 0; i < tl1->texts.size(); ++i) {
        if (int c = compareStrings(tl1->texts[i], tl2->texts[i]); c != 0) {
          return c;
        }
      }
      return compareTypeListsInContext(tl1->types, tl2->types, ctx);
    }
    case TypeKind::StringMapping:
      return compareTypesInContext(t1->asStringMappingType()->target, t2->asStringMappingType()->target, ctx);
    case TypeKind::Substitution: {
      const SubstitutionType* s1 = t1->asSubstitutionType();
      const SubstitutionType* s2 = t2->asSubstitutionType();
      if (int c = compareTypesInContext(s1->baseType, s2->baseType, ctx); c != 0) {
        return c;
      }
      return compareTypesInContext(s1->constraint, s2->constraint, ctx);
    }
    case TypeKind::Conditional: {
      const ConditionalType* c1 = t1->asConditionalType();
      const ConditionalType* c2 = t2->asConditionalType();
      if ((c1->root != nullptr) != (c2->root != nullptr)) {
        return c1->root != nullptr ? -1 : 1;
      }
      if (c1->root != nullptr) {
        if (int c = compareNodes(c1->root->node, c2->root->node); c != 0) {
          return c;
        }
        if (c1->root->isDistributive != c2->root->isDistributive) {
          return c1->root->isDistributive ? 1 : -1;
        }
      }
      if (int c = compareTypesInContext(c1->checkType, c2->checkType, ctx); c != 0) {
        return c;
      }
      if (int c = compareTypesInContext(c1->extendsType, c2->extendsType, ctx); c != 0) {
        return c;
      }
      if (int c = compareTypeMappersStructural(c1->mapper, c2->mapper, ctx); c != 0) {
        return c;
      }
      break;
    }
    case TypeKind::Interface:
      break;
    case TypeKind::Tuple:
      return compareTupleTypes(t1->asTupleType(), t2->asTupleType());
    case TypeKind::TypeReference: {
      const TypeReference* r1 = t1->asTypeReference();
      const TypeReference* r2 = t2->asTypeReference();
      Type* tgt1 = r1->target == t1 ? nullptr : r1->target;
      Type* tgt2 = r2->target == t2 ? nullptr : r2->target;
      if (int c = compareTypesInContext(tgt1, tgt2, ctx); c != 0) {
        return c;
      }
      if ((r1->node != nullptr) != (r2->node != nullptr)) {
        return r1->node != nullptr ? -1 : 1;
      }
      if (r1->node != nullptr) {
        if (int c = compareNodes(r1->node, r2->node); c != 0) {
          return c;
        }
        return compareTypeMappersStructural(r1->mapper, r2->mapper, ctx);
      }
      return compareTypeListsInContext(resolvedTypeArguments(r1), resolvedTypeArguments(r2), ctx);
    }
    case TypeKind::InstantiationExpression: {
      const InstantiationExpressionType* ie1 = t1->asInstantiationExpressionType();
      const InstantiationExpressionType* ie2 = t2->asInstantiationExpressionType();
      if (int c = compareNodes(ie1->node, ie2->node); c != 0) {
        return c;
      }
      return compareTypeMappersStructural(ie1->mapper, ie2->mapper, ctx);
    }
    case TypeKind::Mapped: {
      const MappedType* m1 = t1->asMappedType();
      const MappedType* m2 = t2->asMappedType();
      if (int c = compareNodes(m1->declaration, m2->declaration); c != 0) {
        return c;
      }
      Type* tgt1 = m1->target == t1 ? nullptr : m1->target;
      Type* tgt2 = m2->target == t2 ? nullptr : m2->target;
      if (int c = compareTypesInContext(tgt1, tgt2, ctx); c != 0) {
        return c;
      }
      return compareTypeMappersStructural(m1->mapper, m2->mapper, ctx);
    }
    case TypeKind::ReverseMapped: {
      const ReverseMappedType* rm1 = t1->asReverseMappedType();
      const ReverseMappedType* rm2 = t2->asReverseMappedType();
      if (int c = compareTypesInContext(rm1->source, rm2->source, ctx); c != 0) {
        return c;
      }
      if (int c = compareTypesInContext(rm1->mappedType, rm2->mappedType, ctx); c != 0) {
        return c;
      }
      return compareTypesInContext(rm1->constraintType, rm2->constraintType, ctx);
    }
    case TypeKind::EvolvingArray:
      return compareTypesInContext(t1->asEvolvingArrayType()->elementType, t2->asEvolvingArrayType()->elementType, ctx);
    case TypeKind::Object: {
      const ObjectType* o1 = t1->asObjectType();
      const ObjectType* o2 = t2->asObjectType();
      Type* tgt1 = o1->target == t1 ? nullptr : o1->target;
      Type* tgt2 = o2->target == t2 ? nullptr : o2->target;
      if (int c = compareTypesInContext(tgt1, tgt2, ctx); c != 0) {
        return c;
      }
      if (int c = compareTypeMappersStructural(o1->mapper, o2->mapper, ctx); c != 0) {
        return c;
      }
      bool eager1 = core::hasFlag(o1->objectFlags, ObjectFlags::ObjectLiteral | ObjectFlags::SingleSignatureType) ||
                    o1->symbol == nullptr || core::hasFlag(o1->symbol->flags(), ast::SymbolFlags::ObjectLiteral);
      bool eager2 = core::hasFlag(o2->objectFlags, ObjectFlags::ObjectLiteral | ObjectFlags::SingleSignatureType) ||
                    o2->symbol == nullptr || core::hasFlag(o2->symbol->flags(), ast::SymbolFlags::ObjectLiteral);
      if (tgt1 == nullptr && tgt2 == nullptr && o1->mapper == nullptr && o2->mapper == nullptr && eager1 && eager2) {
        std::span<Signature* const> sigs1 =
            o1->extra != nullptr ? o1->extra->signatures : std::span<Signature* const>{};
        std::span<Signature* const> sigs2 =
            o2->extra != nullptr ? o2->extra->signatures : std::span<Signature* const>{};
        uint32_t call1 = o1->extra != nullptr ? o1->extra->callSignatureCount : 0u;
        uint32_t call2 = o2->extra != nullptr ? o2->extra->callSignatureCount : 0u;
        if (call1 != call2) {
          return call1 < call2 ? -1 : 1;
        }
        if (sigs1.size() != sigs2.size()) {
          return sigs1.size() < sigs2.size() ? -1 : 1;
        }
        for (size_t i = 0; i < sigs1.size(); ++i) {
          if (int c = compareSignaturesStructural(sigs1[i], sigs2[i], ctx); c != 0) {
            return c;
          }
        }
        std::span<IndexInfo* const> idx1 = o1->extra != nullptr ? o1->extra->indexInfos : std::span<IndexInfo* const>{};
        std::span<IndexInfo* const> idx2 = o2->extra != nullptr ? o2->extra->indexInfos : std::span<IndexInfo* const>{};
        if (idx1.size() != idx2.size()) {
          return idx1.size() < idx2.size() ? -1 : 1;
        }
        for (size_t i = 0; i < idx1.size(); ++i) {
          const IndexInfo* ii1 = idx1[i];
          const IndexInfo* ii2 = idx2[i];
          if (ii1 == ii2) {
            continue;
          }
          if (ii1 == nullptr) {
            return 1;
          }
          if (ii2 == nullptr) {
            return -1;
          }
          if (ii1->isReadonly != ii2->isReadonly) {
            return ii1->isReadonly ? 1 : -1;
          }
          if (int c = compareTypesInContext(ii1->keyType, ii2->keyType, ctx); c != 0) {
            return c;
          }
          if (int c = compareTypesInContext(ii1->valueType, ii2->valueType, ctx); c != 0) {
            return c;
          }
          if (int c = compareNodes(ii1->declaration, ii2->declaration); c != 0) {
            return c;
          }
        }
      }
      break;
    }
    case TypeKind::Union: {
      const UnionType* u1 = t1->asUnionType();
      const UnionType* u2 = t2->asUnionType();
      if (int c = compareTypeListsInContext(u1->types, u2->types, ctx); c != 0) {
        return c;
      }
      Type* o1 = u1->origin == t1 ? nullptr : u1->origin;
      Type* o2 = u2->origin == t2 ? nullptr : u2->origin;
      return compareTypesInContext(o1, o2, ctx);
    }
    case TypeKind::Intersection:
      return compareTypeListsInContext(t1->types(), t2->types(), ctx);
  }
  return 0;
}

int Checker::compareTypesByContent(Type* t1, Type* t2) {
  if (store_ != nullptr) {
    store_->stats().contentOrderTieBreaks.fetch_add(1, std::memory_order_relaxed);
  }
  // tsgo makes a literal's regular type before its fresh one, so its ids put the regular one first.
  if (t1->kind == TypeKind::Literal && t2->kind == TypeKind::Literal) {
    if (bool f1 = isFreshLiteralType(t1), f2 = isFreshLiteralType(t2); f1 != f2) {
      return f1 ? 1 : -1;
    }
  }
  if (uint32_t o1 = spreadOrderOf(t1), o2 = spreadOrderOf(t2); o1 != o2) {
    return o1 < o2 ? -1 : 1;
  }
  TypeRank r1 = typeRank(t1);
  TypeRank r2 = typeRank(t2);
  if (r1.height != r2.height) {
    return r1.height < r2.height ? -1 : 1;
  }
  if (r1.lastSyntax != r2.lastSyntax) {
    return r1.lastSyntax < r2.lastSyntax ? -1 : 1;
  }
  if (r1.contentHash != r2.contentHash) {
    return r1.contentHash < r2.contentHash ? -1 : 1;
  }
  StructuralCompareContext ctx;
  if (int c = compareTypesStructural(t1, t2, ctx); c != 0) {
    return c;
  }
  if (store_ != nullptr) {
    store_->stats().creationIdTieBreaks.fetch_add(1, std::memory_order_relaxed);
  }
  return t1->id < t2->id ? -1 : (t1->id > t2->id ? 1 : 0);
}

int Checker::compareTypeNames(Type* t1, Type* t2) {
  ast::Symbol* s1 = getTypeNameSymbol(t1);
  ast::Symbol* s2 = getTypeNameSymbol(t2);
  if (s1 == s2) {
    return compareTypeLists(aliasTypeArguments(t1->alias), aliasTypeArguments(t2->alias));
  }
  if (s1 == nullptr) {
    return 1;
  }
  if (s2 == nullptr) {
    return -1;
  }
  if (int c = compareStrings(s1->name(), s2->name()); c != 0) {
    return c;
  }
  return compareSymbols(s1, s2);
}

int Checker::compareTypeLists(std::span<Type* const> s1, std::span<Type* const> s2) {
  if (s1.size() != s2.size()) {
    return s1.size() < s2.size() ? -1 : 1;
  }
  for (size_t i = 0; i < s1.size(); ++i) {
    if (int c = compareTypes(s1[i], s2[i]); c != 0) {
      return c;
    }
  }
  return 0;
}

int Checker::compareTypeMappers(const TypeMapper* m1, const TypeMapper* m2) {
  if (m1 == m2) {
    return 0;
  }
  if (m1 == nullptr) {
    return 1;
  }
  if (m2 == nullptr) {
    return -1;
  }
  TypeMapperKind kind1 = comparableMapperKind(m1->kind);
  TypeMapperKind kind2 = comparableMapperKind(m2->kind);
  if (kind1 != kind2) {
    return static_cast<int>(kind1) - static_cast<int>(kind2);
  }
  switch (kind1) {
    case TypeMapperKind::Simple: {
      const auto* s1 = castTypeMapper<SimpleTypeMapper>(m1, TypeMapperKind::Simple);
      const auto* s2 = castTypeMapper<SimpleTypeMapper>(m2, TypeMapperKind::Simple);
      if (int c = compareTypes(s1->source, s2->source); c != 0) {
        return c;
      }
      return compareTypes(s1->target, s2->target);
    }
    case TypeMapperKind::Array: {
      const auto* a1 = castTypeMapper<ArrayTypeMapper>(m1, TypeMapperKind::Array);
      const auto* a2 = castTypeMapper<ArrayTypeMapper>(m2, TypeMapperKind::Array);
      if (int c = compareTypeLists(a1->sources, a2->sources); c != 0) {
        return c;
      }
      return compareTypeLists(a1->targets, a2->targets);
    }
    case TypeMapperKind::Merged: {
      const auto* g1 = castTypeMapper<MergedTypeMapper>(m1, TypeMapperKind::Merged);
      const auto* g2 = castTypeMapper<MergedTypeMapper>(m2, TypeMapperKind::Merged);
      if (int c = compareTypeMappers(g1->m1, g2->m1); c != 0) {
        return c;
      }
      return compareTypeMappers(g1->m2, g2->m2);
    }
    default:
      return 0;
  }
}

bool isReservedMemberName(std::string_view name) {
  return name.size() >= 2 && name[0] == '\xFE' && name[1] != '@' && name[1] != '#';
}

ast::Node* getContainingClassExcludingClassDecorators(ast::Node* node) {
  ast::Node* decorator = ast::findAncestorOrQuit(node->parent, [](ast::Node* n) {
    if (ast::isClassLike(n)) {
      return ast::FindAncestorResult::Quit;
    }
    if (ast::isDecorator(n)) {
      return ast::FindAncestorResult::True;
    }
    return ast::FindAncestorResult::False;
  });
  if (decorator != nullptr && ast::isClassLike(decorator->parent)) {
    return ast::getContainingClass(decorator->parent);
  }
  if (decorator != nullptr) {
    return ast::getContainingClass(decorator);
  }
  return ast::getContainingClass(node);
}

bool isThisTypeParameter(const Type* t) {
  return core::hasFlag(t->flags, TypeFlags::TypeParameter) && static_cast<const TypeParameter*>(t)->isThisType;
}

Type* getNonDistributedTypeParameter(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
    TypeParameter* tp = t->asTypeParameter();
    if (tp->isDistributed) {
      return tp->constraint;
    }
  }
  return t;
}

bool isFreshLiteralType(Type* t) {
  return core::hasFlag(t->flags, TypeFlags::Freshable) && t->asLiteralType()->regularType != t;
}

bool isLiteralType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Boolean)) {
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    if (core::hasFlag(t->flags, TypeFlags::EnumLiteral)) {
      return true;
    }
    for (Type* member : t->types()) {
      if (!isUnitType(member)) {
        return false;
      }
    }
    return true;
  }
  return isUnitType(t);
}

bool isUnitType(const Type* t) { return core::hasFlag(t->flags, TypeFlags::Unit); }

bool isTypeAny(const Type* t) { return t != nullptr && core::hasFlag(t->flags, TypeFlags::Any); }

bool isObjectLiteralType(const Type* t) { return core::hasFlag(t->objectFlags, ObjectFlags::ObjectLiteral); }

std::string_view getStringLiteralValue(Type* t) { return std::get<std::string_view>(t->asLiteralType()->value); }

jsnum::Number getNumberLiteralValue(Type* t) { return std::get<jsnum::Number>(t->asLiteralType()->value); }

BigIntValue getBigIntLiteralValue(Type* t) { return std::get<BigIntValue>(t->asLiteralType()->value); }

bool getBooleanLiteralValue(Type* t) { return std::get<bool>(t->asLiteralType()->value); }

AssignmentKind getAssignmentTargetKind(ast::Node* node) {
  ast::Node* target = ast::getAssignmentTarget(node);
  if (target == nullptr) {
    return AssignmentKind::None;
  }
  switch (target->kind) {
    case ast::Kind::BinaryExpression: {
      ast::Kind binaryOperator = target->asBinaryExpression()->operatorToken->kind;
      if (binaryOperator == ast::Kind::EqualsToken || ast::isLogicalOrCoalescingAssignmentOperator(binaryOperator)) {
        return AssignmentKind::Definite;
      }
      return AssignmentKind::Compound;
    }
    case ast::Kind::PrefixUnaryExpression:
    case ast::Kind::PostfixUnaryExpression:
      return AssignmentKind::Compound;
    case ast::Kind::ForInStatement:
    case ast::Kind::ForOfStatement:
      return AssignmentKind::Definite;
    default:
      core::fatal("Unhandled case in getAssignmentTargetKind");
  }
}

bool isDeleteTarget(ast::Node* node) {
  if (!ast::isAccessExpression(node)) {
    return false;
  }
  ast::Node* parent = ast::walkUpParenthesizedExpressions(node->parent);
  return parent != nullptr && parent->kind == ast::Kind::DeleteExpression;
}

bool isInCompoundLikeAssignment(ast::Node* node) {
  ast::Node* target = ast::getAssignmentTarget(node);
  if (target == nullptr || !ast::isAssignmentExpression(target, true /*excludeCompoundAssignment*/)) {
    return false;
  }
  ast::Node* right = ast::skipParentheses(target->asBinaryExpression()->right);
  return right->kind == ast::Kind::BinaryExpression &&
         ast::isShiftOperatorOrHigher(right->asBinaryExpression()->operatorToken->kind);
}

bool isConstTypeReferenceName(ast::Node* node) {
  return node != nullptr && ast::isIdentifier(node) && node->parent != nullptr &&
         ast::isConstTypeReference(node->parent) && node->parent->parent != nullptr &&
         ast::isAssertionExpression(node->parent->parent);
}

bool isExportAssignmentExpressionName(ast::Node* node) {
  if (node == nullptr) {
    return false;
  }
  ast::Node* current = node;
  while (current->parent != nullptr && ast::isPropertyAccessOrQualifiedName(current->parent)) {
    current = current->parent;
  }
  return current->parent != nullptr && ast::isExportAssignment(current->parent) &&
         current->parent->expression() == current;
}

bool isTypeReferenceIdentifier(ast::Node* node) {
  while (node->parent != nullptr && node->parent->kind == ast::Kind::QualifiedName) {
    node = node->parent;
  }
  return node->parent != nullptr && ast::isTypeReferenceNode(node->parent);
}

bool isInTypeQuery(ast::Node* node) {
  return ast::findAncestorOrQuit(node, [](ast::Node* n) {
           switch (n->kind) {
             case ast::Kind::TypeQuery:
               return ast::FindAncestorResult::True;
             case ast::Kind::Identifier:
             case ast::Kind::QualifiedName:
               return ast::FindAncestorResult::False;
             default:
               return ast::FindAncestorResult::Quit;
           }
         }) != nullptr;
}

bool isOptionalDeclaration(ast::Node* declaration) {
  return declaration != nullptr && ast::isQuestionToken(declaration->questionToken());
}

bool isDeclarationReadonly(ast::Node* declaration) {
  return core::hasFlag(ast::getCombinedModifierFlags(declaration), ast::ModifierFlags::Readonly) &&
         !ast::isParameterPropertyDeclaration(declaration, declaration->parent);
}

bool isEmptyArrayLiteral(ast::Node* node) {
  return node != nullptr && ast::isArrayLiteralExpression(node) && node->elements().empty();
}

core::TextRange rangeOfTypeParameters(ast::SourceFile* sourceFile, ast::NodeList* typeParameters) {
  return core::TextRange(typeParameters->pos() - 1,
                         std::min(static_cast<int32_t>(sourceFile->text.size()),
                                  scanner::skipTrivia(sourceFile->text, typeParameters->end()) + 1));
}

std::string tryGetPropertyAccessOrIdentifierToString(ast::Node* expr) {
  if (ast::isPropertyAccessExpression(expr)) {
    std::string baseStr = tryGetPropertyAccessOrIdentifierToString(expr->expression());
    if (!baseStr.empty()) {
      return baseStr + "." + entityNameToString(expr->name());
    }
  } else if (ast::isElementAccessExpression(expr)) {
    std::string baseStr = tryGetPropertyAccessOrIdentifierToString(expr->expression());
    ast::Node* argument = expr->asElementAccessExpression()->argumentExpression;
    if (!baseStr.empty() && ast::isPropertyName(argument)) {
      return baseStr + "." + ast::getPropertyNameForPropertyNameNode(argument);
    }
  } else if (ast::isIdentifier(expr)) {
    return std::string(expr->text());
  } else if (ast::isJsxNamespacedName(expr)) {
    return entityNameToString(expr);
  }
  return "";
}

bool allDeclarationsInSameSourceFile(ast::Symbol* symbol) {
  if (symbol->declarations().size() > 1) {
    ast::SourceFile* sourceFile = nullptr;
    for (size_t i = 0; i < symbol->declarations().size(); ++i) {
      ast::Node* d = symbol->declarations()[i];
      if (i == 0) {
        sourceFile = ast::getSourceFileOfNode(d);
      } else if (ast::getSourceFileOfNode(d) != sourceFile) {
        return false;
      }
    }
  }
  return true;
}

std::string entityNameToString(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::ThisKeyword:
      return "this";
    case ast::Kind::Identifier:
    case ast::Kind::PrivateIdentifier:
      if (ast::positionIsSynthesized(node->pos()) || ast::positionIsSynthesized(node->end())) {
        return std::string(node->text());
      }
      return scanner::getTextOfNode(node);
    case ast::Kind::QualifiedName:
      return entityNameToString(node->asQualifiedName()->left) + "." +
             entityNameToString(node->asQualifiedName()->right);
    case ast::Kind::PropertyAccessExpression:
      return entityNameToString(node->expression()) + "." +
             entityNameToString(node->asPropertyAccessExpression()->name());
    case ast::Kind::JsxNamespacedName:
      return entityNameToString(node->asJsxNamespacedName()->namespace_) + ":" +
             entityNameToString(node->asJsxNamespacedName()->name());
    default:
      core::fatal("Unhandled case in entityNameToString");
  }
}

ast::Node* getTypeReferenceName(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::TypeReference:
      return node->asTypeReferenceNode()->typeName;
    case ast::Kind::ExpressionWithTypeArguments: {
      ast::Node* expr = node->expression();
      if (ast::isEntityNameExpression(expr)) {
        return expr;
      }
      return nullptr;
    }
    default:
      return nullptr;
  }
}

std::string_view visibilityToString(ast::ModifierFlags flags) {
  if (flags == ast::ModifierFlags::Private) {
    return "private";
  }
  if (flags == ast::ModifierFlags::Protected) {
    return "protected";
  }
  return "public";
}

std::string_view getSuggestedLibForFeature(std::string_view name) {
  // First-entry lib from getFeatureMap in tsc/internal/checker/utilities.go.
  struct Entry {
    std::string_view name;
    std::string_view lib;
  };
  static constexpr std::array<Entry, 57> kFeatureLibs = {{
      {"Array", "es2015"},
      {"Iterator", "es2015"},
      {"IteratorConstructor", "es2026"},
      {"RawJSON", "es2026"},
      {"JSON", "es2026"},
      {"AsyncIterator", "es2015"},
      {"ArrayBuffer", "es2024"},
      {"Atomics", "es2017"},
      {"SharedArrayBuffer", "es2017"},
      {"AsyncIterable", "es2018"},
      {"AsyncIterableIterator", "es2018"},
      {"AsyncGenerator", "es2018"},
      {"AsyncGeneratorFunction", "es2018"},
      {"RegExp", "es2015"},
      {"RegExpConstructor", "es2025"},
      {"Reflect", "es2015"},
      {"ArrayConstructor", "es2015"},
      {"ObjectConstructor", "es2015"},
      {"NumberConstructor", "es2015"},
      {"Math", "es2015"},
      {"Map", "es2015"},
      {"MapConstructor", "es2024"},
      {"Set", "es2015"},
      {"PromiseConstructor", "es2015"},
      {"Symbol", "es2015"},
      {"WeakMap", "es2015"},
      {"WeakSet", "es2015"},
      {"String", "es2015"},
      {"StringConstructor", "es2015"},
      {"DateTimeFormat", "es2017"},
      {"Promise", "es2015"},
      {"RegExpMatchArray", "es2018"},
      {"RegExpExecArray", "es2018"},
      {"Intl", "es2018"},
      {"NumberFormat", "es2018"},
      {"SymbolConstructor", "es2020"},
      {"DataView", "es2020"},
      {"BigInt", "es2020"},
      {"RelativeTimeFormat", "es2020"},
      {"Int8Array", "es2022"},
      {"Uint8Array", "es2022"},
      {"Uint8ClampedArray", "es2022"},
      {"Int16Array", "es2022"},
      {"Uint16Array", "es2022"},
      {"Int32Array", "es2022"},
      {"Uint32Array", "es2022"},
      {"Float16Array", "es2025"},
      {"Float32Array", "es2022"},
      {"Float64Array", "es2022"},
      {"BigInt64Array", "es2020"},
      {"BigUint64Array", "es2020"},
      {"Error", "es2022"},
      {"ErrorConstructor", "es2026"},
      {"Uint8ArrayConstructor", "es2026"},
      {"DisposableStack", "esnext"},
      {"AsyncDisposableStack", "esnext"},
      {"Date", "esnext"},
  }};

  for (const auto& entry : kFeatureLibs) {
    if (entry.name == name) {
      return entry.lib;
    }
  }
  return {};
}

ast::FlowNode* getFlowNodeOfNode(ast::Node* node) {
  if (node == nullptr) {
    return nullptr;
  }
  ast::FlowNodeBase* data = node->flowNodeData();
  return data != nullptr ? data->flowNode : nullptr;
}

ast::ModifierFlags getDeclarationModifierFlagsFromSymbol(ast::Symbol* s) {
  return getDeclarationModifierFlagsFromSymbolEx(s, false /*isWrite*/);
}

ast::ModifierFlags getDeclarationModifierFlagsFromSymbolEx(ast::Symbol* s, bool isWrite) {
  if (core::hasFlag(s->checkFlags(), ast::CheckFlags::Synthetic)) {
    ast::ModifierFlags accessModifier = ast::ModifierFlags::None;
    ast::CheckFlags checkFlags = s->checkFlags();
    if ((!isWrite && core::hasFlag(checkFlags, ast::CheckFlags::ContainsPublic)) ||
        (isWrite && core::hasFlag(checkFlags, ast::CheckFlags::ContainsWritePublic))) {
      accessModifier = ast::ModifierFlags::Public;
    } else if ((!isWrite && core::hasFlag(checkFlags, ast::CheckFlags::ContainsProtected)) ||
               (isWrite && core::hasFlag(checkFlags, ast::CheckFlags::ContainsWriteProtected))) {
      accessModifier = ast::ModifierFlags::Protected;
    } else if ((!isWrite && core::hasFlag(checkFlags, ast::CheckFlags::ContainsPrivate)) ||
               (isWrite && core::hasFlag(checkFlags, ast::CheckFlags::ContainsWritePrivate))) {
      accessModifier = ast::ModifierFlags::Private;
    }
    if (core::hasFlag(checkFlags, ast::CheckFlags::ContainsStatic)) {
      return accessModifier | ast::ModifierFlags::Static;
    }
    return accessModifier;
  }
  if (s->valueDeclaration() != nullptr) {
    ast::Node* declaration = nullptr;
    if (isWrite) {
      for (ast::Node* d : s->declarations()) {
        if (ast::isSetAccessorDeclaration(d)) {
          declaration = d;
          break;
        }
      }
    }
    if (declaration == nullptr && core::hasFlag(s->flags(), ast::SymbolFlags::GetAccessor)) {
      for (ast::Node* d : s->declarations()) {
        if (ast::isGetAccessorDeclaration(d)) {
          declaration = d;
          break;
        }
      }
    }
    if (declaration == nullptr) {
      declaration = s->valueDeclaration();
    }
    ast::ModifierFlags flags = ast::getCombinedModifierFlags(declaration);
    if (s->parent() != nullptr && core::hasFlag(s->parent()->flags(), ast::SymbolFlags::Class)) {
      return flags;
    }
    return flags & ~ast::ModifierFlags::AccessibilityModifier;
  }
  if (core::hasFlag(s->flags(), ast::SymbolFlags::Prototype)) {
    return ast::ModifierFlags::Public | ast::ModifierFlags::Static;
  }
  return ast::ModifierFlags::None;
}

bool hasOnlyExpressionInitializer(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::VariableDeclaration:
    case ast::Kind::Parameter:
    case ast::Kind::BindingElement:
    case ast::Kind::PropertyDeclaration:
    case ast::Kind::PropertyAssignment:
    case ast::Kind::EnumMember:
      return true;
    default:
      return false;
  }
}

bool hasDotDotDotToken(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::Parameter:
      return node->asParameterDeclaration()->dotDotDotToken != nullptr;
    case ast::Kind::BindingElement:
      return node->asBindingElement()->dotDotDotToken != nullptr;
    case ast::Kind::NamedTupleMember:
      return node->asNamedTupleMember()->dotDotDotToken != nullptr;
    case ast::Kind::JsxExpression:
      return node->asJsxExpression()->dotDotDotToken != nullptr;
    default:
      return false;
  }
}

bool isRestParameter(ast::Node* param) { return param->asParameterDeclaration()->dotDotDotToken != nullptr; }

bool hasRestParameter(ast::Node* signature) {
  auto params = signature->parameters();
  return !params.empty() && isRestParameter(params.back());
}

bool isPrivateWithinAmbient(ast::Node* node) {
  return (ast::hasModifier(node, ast::ModifierFlags::Private) ||
          ast::isPrivateIdentifierClassElementDeclaration(node)) &&
         core::hasFlag(node->flags, ast::NodeFlags::Ambient);
}

bool isTypeAssertion(ast::Node* node) { return ast::isAssertionExpression(ast::skipParentheses(node)); }

ast::Node* getContainingFunctionOrClassStaticBlock(ast::Node* node) {
  return ast::findAncestor(node->parent,
                           [](ast::Node* n) { return ast::isFunctionLikeOrClassStaticBlockDeclaration(n); });
}

bool isTypeUsableAsPropertyName(const Type* t) {
  return core::hasFlag(t->flags, TypeFlags::StringOrNumberLiteralOrUnique);
}

std::string getPropertyNameFromType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral)) {
    return std::string(getStringLiteralValue(t));
  }
  if (core::hasFlag(t->flags, TypeFlags::NumberLiteral)) {
    return getNumberLiteralValue(t).toString();
  }
  if (core::hasFlag(t->flags, TypeFlags::UniqueESSymbol)) {
    return std::string(t->asUniqueESSymbolType()->name);
  }
  core::fatal("Unhandled case in getPropertyNameFromType");
}

bool isLateBoundName(std::string_view name) { return name.size() >= 2 && name[0] == '\xfe' && name[1] == '@'; }

bool isNonNullAccess(ast::Node* node) {
  return ast::isAccessExpression(node) && ast::isNonNullExpression(node->expression());
}

ast::Node* getBindingElementPropertyName(ast::Node* node) { return node->propertyNameOrName(); }

bool isCallChain(const ast::Node* node) {
  return ast::isCallExpression(node) && core::hasFlag(node->flags, ast::NodeFlags::OptionalChain);
}

bool isSuperCall(ast::Node* n) { return ast::isCallExpression(n) && n->expression()->kind == ast::Kind::SuperKeyword; }

ast::Node* getEnclosingContainer(ast::Node* node) {
  return ast::findAncestor(node->parent, [](ast::Node* n) {
    return core::hasFlag(binder::getContainerFlags(n), binder::ContainerFlags::IsContainer);
  });
}

bool isConstEnumObjectType(const Type* t) {
  return core::hasFlag(t->objectFlags, ObjectFlags::Anonymous) && t->symbol != nullptr &&
         core::hasFlag(t->symbol->flags(), ast::SymbolFlags::ConstEnum);
}

bool isVariableDeclarationInVariableStatement(ast::Node* node) {
  return ast::isVariableDeclarationList(node->parent) && ast::isVariableStatement(node->parent->parent);
}

bool hasReadonlyModifier(ast::Node* node) { return ast::hasModifier(node, ast::ModifierFlags::Readonly); }

bool isStaticPrivateIdentifierProperty(const ast::Symbol* s) {
  return s->valueDeclaration() != nullptr && ast::isPrivateIdentifierClassElementDeclaration(s->valueDeclaration()) &&
         ast::isStatic(s->valueDeclaration());
}

std::string getNameFromIndexInfo(const IndexInfo* info) {
  if (info->declaration != nullptr) {
    auto params = info->declaration->parameters();
    if (!params.empty()) {
      return scanner::declarationNameToString(params[0]->name());
    }
  }
  return "x";
}

Type* getTargetType(Type* t) {
  if (core::hasFlag(t->objectFlags, ObjectFlags::Reference)) {
    return t->target();
  }
  return t;
}

bool isExcessPropertyCheckTarget(const Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Object) &&
      !core::hasFlag(t->objectFlags, ObjectFlags::ObjectLiteralPatternWithComputedProperties)) {
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::NonPrimitive)) {
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::Substitution)) {
    return isExcessPropertyCheckTarget(const_cast<Type*>(t)->asSubstitutionType()->baseType);
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    for (Type* sub : const_cast<Type*>(t)->types()) {
      if (isExcessPropertyCheckTarget(sub)) {
        return true;
      }
    }
    return false;
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    auto subs = const_cast<Type*>(t)->types();
    if (subs.empty()) {
      return false;
    }
    for (Type* sub : subs) {
      if (!isExcessPropertyCheckTarget(sub)) {
        return false;
      }
    }
    return true;
  }
  return false;
}

bool isHyphenatedJsxName(std::string_view name) { return name.find('-') != std::string_view::npos; }

bool isNotOverload(ast::Node* node) {
  return (!ast::isFunctionDeclaration(node) && !ast::isMethodDeclaration(node)) || node->body() != nullptr;
}

bool mayReturnNever(const ast::Node* fn) {
  switch (fn->kind) {
    case ast::Kind::FunctionExpression:
    case ast::Kind::ArrowFunction:
      return true;
    case ast::Kind::MethodDeclaration:
      return fn->parent != nullptr && ast::isObjectLiteralExpression(fn->parent);
    default:
      return false;
  }
}

IndexInfo* findIndexInfo(std::span<IndexInfo* const> indexInfos, Type* keyType) {
  for (IndexInfo* info : indexInfos) {
    if (info->keyType == keyType) {
      return info;
    }
  }
  return nullptr;
}

bool Checker::isJSLiteralType(Type* t) {
  if (noImplicitAny_) {
    return false;
    // Flag is meaningless under `noImplicitAny` mode
  }
  if (core::hasFlag(t->objectFlags, ObjectFlags::JSLiteral)) {
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    return std::ranges::all_of(t->types(), [this](Type* u) { return isJSLiteralType(u); });
  }
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    return std::ranges::any_of(t->types(), [this](Type* u) { return isJSLiteralType(u); });
  }
  if (core::hasFlag(t->flags, TypeFlags::Instantiable)) {
    std::vector<BaseConstraintFrame> stack;
    Type* constraint = getResolvedBaseConstraint(t, stack);
    return constraint != t && isJSLiteralType(constraint);
  }
  return false;
}

bool Checker::isUncheckedJSSuggestion(ast::Node* node, ast::Symbol* suggestion, bool excludeClasses) {
  ast::SourceFile* file = node != nullptr ? ast::getSourceFileOfNode(node) : nullptr;
  if (file != nullptr) {
    if (compilerOptions_.checkJs == core::Tristate::Unknown && !file->checkJsDirective.has_value() &&
        (file->scriptKind == core::ScriptKind::JS || file->scriptKind == core::ScriptKind::JSX)) {
      ast::SourceFile* declarationFile = nullptr;
      if (suggestion != nullptr && !suggestion->declarations().empty()) {
        declarationFile = ast::getSourceFileOfNode(suggestion->declarations()[0]);
      }
      bool suggestionHasNoExtendsOrDecorators =
          suggestion == nullptr || suggestion->valueDeclaration() == nullptr ||
          !ast::isClassLike(suggestion->valueDeclaration()) ||
          !ast::getExtendsHeritageClauseElements(suggestion->valueDeclaration()).empty() ||
          ast::classOrConstructorParameterIsDecorated(false, suggestion->valueDeclaration());
      return !(file != declarationFile && declarationFile != nullptr && ast::isGlobalSourceFile(declarationFile)) &&
             !(excludeClasses && suggestion != nullptr && core::hasFlag(suggestion->flags(), ast::SymbolFlags::Class) &&
               suggestionHasNoExtendsOrDecorators) &&
             !(node != nullptr && excludeClasses && ast::isPropertyAccessExpression(node) &&
               node->expression()->kind == ast::Kind::ThisKeyword && suggestionHasNoExtendsOrDecorators);
    }
  }
  return false;
}

ast::NodeFlags Checker::getCombinedNodeFlagsCached(ast::Node* node) {
  if (lastGetCombinedNodeFlagsNode_ == node) {
    return lastGetCombinedNodeFlagsResult_;
  }
  lastGetCombinedNodeFlagsNode_ = node;
  lastGetCombinedNodeFlagsResult_ = ast::getCombinedNodeFlags(node);
  return lastGetCombinedNodeFlagsResult_;
}

ast::ModifierFlags Checker::getCombinedModifierFlagsCached(ast::Node* node) {
  if (lastGetCombinedModifierFlagsNode_ == node) {
    return lastGetCombinedModifierFlagsResult_;
  }
  lastGetCombinedModifierFlagsNode_ = node;
  lastGetCombinedModifierFlagsResult_ = ast::getCombinedModifierFlags(node);
  return lastGetCombinedModifierFlagsResult_;
}

bool Checker::isInAmbientOrTypeNode(ast::Node* node) {
  return core::hasFlag(node->flags, ast::NodeFlags::Ambient) ||
         ast::findAncestor(node, [](ast::Node* n) {
           return ast::isInterfaceDeclaration(n) || ast::isTypeAliasDeclaration(n) ||
                  ast::isJSTypeAliasDeclaration(n) || ast::isTypeLiteralNode(n);
         }) != nullptr;
}

bool Checker::isVarConstLike(ast::Node* node) {
  ast::NodeFlags blockScopeKind = getCombinedNodeFlagsCached(node) & ast::NodeFlags::BlockScoped;
  return blockScopeKind == ast::NodeFlags::Const || blockScopeKind == ast::NodeFlags::Using ||
         blockScopeKind == ast::NodeFlags::AwaitUsing;
}

bool Checker::isConstantVariable(ast::Symbol* symbol) {
  ast::NodeFlags declFlags = symbol->valueDeclaration() != nullptr
                                 ? getCombinedNodeFlagsCached(symbol->valueDeclaration())
                                 : ast::NodeFlags::None;
  return core::hasFlag(symbol->flags(), ast::SymbolFlags::Variable) &&
         core::hasFlag(declFlags, ast::NodeFlags::Constant);
}

// An Object.defineProperty declaration is readonly when its descriptor has a value and no `writable: true`, or
// neither a value nor a setter.
bool Checker::isReadonlyAssignmentDeclaration(ast::Node* node) {
  if (!ast::isCallExpression(node)) {
    return false;
  }
  Type* propertyDescriptorType = checkExpressionCached(node->arguments()[2]);
  if (Type* valueType = getTypeOfPropertyOfType(propertyDescriptorType, "value"); valueType != nullptr) {
    if (ast::Symbol* writableProp = getPropertyOfType(propertyDescriptorType, "writable"); writableProp != nullptr) {
      Type* writableType = nullptr;
      if (writableProp->valueDeclaration() != nullptr && ast::isPropertyAssignment(writableProp->valueDeclaration())) {
        writableType = checkExpression(writableProp->valueDeclaration()->initializer());
      } else {
        writableType = getTypeOfSymbol(writableProp);
      }
      return core::hasFlag(writableType->flags, TypeFlags::BooleanLiteral) && !getBooleanLiteralValue(writableType);
    }
    return true;
  }
  return getTypeOfPropertyOfType(propertyDescriptorType, "set") == nullptr;
}

bool Checker::isReadonlySymbol(ast::Symbol* symbol) {
  if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Readonly)) {
    return true;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Property) &&
      core::hasFlag(getDeclarationModifierFlagsFromSymbol(symbol), ast::ModifierFlags::Readonly)) {
    return true;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Variable)) {
    ast::NodeFlags declFlags = symbol->valueDeclaration() != nullptr
                                   ? getCombinedNodeFlagsCached(symbol->valueDeclaration())
                                   : ast::NodeFlags::None;
    if (core::hasFlag(declFlags, ast::NodeFlags::Constant)) {
      return true;
    }
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Accessor) &&
      !core::hasFlag(symbol->flags(), ast::SymbolFlags::SetAccessor)) {
    return true;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::EnumMember)) {
    return true;
  }
  return std::ranges::any_of(symbol->declarations(),
                             [this](ast::Node* decl) { return isReadonlyAssignmentDeclaration(decl); });
}

bool Checker::isAssignmentToReadonlyEntity(ast::Node* expr, ast::Symbol* symbol, AssignmentKind assignmentKind) {
  if (assignmentKind == AssignmentKind::None) {
    return false;
  }
  if (ast::isAccessExpression(expr)) {
    ast::Node* node = ast::skipParentheses(expr->expression());
    if (ast::isIdentifier(node)) {
      ast::Symbol* expressionSymbol = getResolvedSymbol(node);
      if (expressionSymbol != nullptr && core::hasFlag(expressionSymbol->flags(), ast::SymbolFlags::ModuleExports)) {
        return false;
      }
    }
  }
  if (isReadonlySymbol(symbol)) {
    if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Property) && ast::isAccessExpression(expr) &&
        expr->expression()->kind == ast::Kind::ThisKeyword) {
      ast::Node* ctor = getControlFlowContainer(expr);
      if (ctor == nullptr || !ast::isConstructorDeclaration(ctor)) {
        return true;
      }
      if (symbol->valueDeclaration() != nullptr) {
        bool isAssignmentDeclaration = ast::isBinaryExpression(symbol->valueDeclaration());
        bool isLocalPropertyDeclaration = ctor->parent == symbol->valueDeclaration()->parent;
        bool isLocalParameterProperty = ctor == symbol->valueDeclaration()->parent;
        bool isLocalThisPropertyAssignment = isAssignmentDeclaration && symbol->parent() != nullptr &&
                                             symbol->parent()->valueDeclaration() == ctor->parent;
        bool isLocalThisPropertyAssignmentConstructorFunction =
            isAssignmentDeclaration && symbol->parent() != nullptr && symbol->parent()->valueDeclaration() == ctor;
        bool isWriteableSymbol = isLocalPropertyDeclaration || isLocalParameterProperty ||
                                 isLocalThisPropertyAssignment || isLocalThisPropertyAssignmentConstructorFunction;
        return !isWriteableSymbol;
      }
    }
    return true;
  }
  if (ast::isAccessExpression(expr)) {
    ast::Node* node = ast::skipParentheses(expr->expression());
    if (ast::isIdentifier(node)) {
      ast::Symbol* expressionSymbol = getResolvedSymbol(node);
      if (expressionSymbol != nullptr && core::hasFlag(expressionSymbol->flags(), ast::SymbolFlags::Alias)) {
        ast::Node* declaration = getDeclarationOfAliasSymbol(expressionSymbol);
        return declaration != nullptr && ast::isNamespaceImport(declaration);
      }
    }
  }
  return false;
}

bool Checker::isNullOrUndefined(ast::Node* node) {
  ast::Node* expr = ast::skipParentheses(node);
  switch (expr->kind) {
    case ast::Kind::NullKeyword:
      return true;
    case ast::Kind::Identifier:
      return getResolvedSymbol(expr) == undefinedSymbol_;
    default:
      return false;
  }
}

bool Checker::isMutableLocalVariableDeclaration(ast::Node* declaration) {
  return core::hasFlag(declaration->parent->flags, ast::NodeFlags::Let) &&
         !(core::hasFlag(ast::getCombinedModifierFlags(declaration), ast::ModifierFlags::Export) ||
           (declaration->parent->parent != nullptr &&
            declaration->parent->parent->kind == ast::Kind::VariableStatement &&
            ast::isGlobalSourceFile(declaration->parent->parent->parent)));
}

bool Checker::isParameterOrMutableLocalVariable(ast::Symbol* symbol) {
  if (symbol->valueDeclaration() != nullptr) {
    ast::Node* declaration = ast::getRootDeclaration(symbol->valueDeclaration());
    return declaration != nullptr &&
           (ast::isParameterDeclaration(declaration) ||
            (ast::isVariableDeclaration(declaration) &&
             (ast::isCatchClause(declaration->parent) || isMutableLocalVariableDeclaration(declaration))));
  }
  return false;
}

ast::Node* Checker::getControlFlowContainer(ast::Node* node) {
  return ast::findAncestor(node->parent, [](ast::Node* n) {
    return (ast::isFunctionLike(n) && ast::getImmediatelyInvokedFunctionExpression(n) == nullptr) ||
           ast::isModuleBlock(n) || ast::isSourceFile(n) || ast::isPropertyDeclaration(n);
  });
}

bool Checker::isSideEffectFree(ast::Node* node) {
  node = ast::skipParentheses(node);
  switch (node->kind) {
    case ast::Kind::Identifier:
    case ast::Kind::StringLiteral:
    case ast::Kind::RegularExpressionLiteral:
    case ast::Kind::TaggedTemplateExpression:
    case ast::Kind::TemplateExpression:
    case ast::Kind::NoSubstitutionTemplateLiteral:
    case ast::Kind::NumericLiteral:
    case ast::Kind::BigIntLiteral:
    case ast::Kind::TrueKeyword:
    case ast::Kind::FalseKeyword:
    case ast::Kind::NullKeyword:
    case ast::Kind::UndefinedKeyword:
    case ast::Kind::FunctionExpression:
    case ast::Kind::ClassExpression:
    case ast::Kind::ArrowFunction:
    case ast::Kind::ArrayLiteralExpression:
    case ast::Kind::ObjectLiteralExpression:
    case ast::Kind::TypeOfExpression:
    case ast::Kind::NonNullExpression:
    case ast::Kind::JsxSelfClosingElement:
    case ast::Kind::JsxElement:
      return true;
    case ast::Kind::ConditionalExpression:
      return isSideEffectFree(node->asConditionalExpression()->whenTrue) &&
             isSideEffectFree(node->asConditionalExpression()->whenFalse);
    case ast::Kind::BinaryExpression:
      if (ast::isAssignmentOperator(node->asBinaryExpression()->operatorToken->kind)) {
        return false;
      }
      return isSideEffectFree(node->asBinaryExpression()->left) && isSideEffectFree(node->asBinaryExpression()->right);
    case ast::Kind::PrefixUnaryExpression:
      switch (node->asPrefixUnaryExpression()->operator_) {
        case ast::Kind::ExclamationToken:
        case ast::Kind::PlusToken:
        case ast::Kind::MinusToken:
        case ast::Kind::TildeToken:
          return true;
        default:
          return false;
      }
    default:
      return false;
  }
}

bool Checker::isIndirectCall(ast::Node* node) {
  ast::Node* left = node->asBinaryExpression()->left;
  ast::Node* right = node->asBinaryExpression()->right;
  return node->parent != nullptr && ast::isParenthesizedExpression(node->parent) && ast::isNumericLiteral(left) &&
         left->text() == "0" && node->parent->parent != nullptr &&
         ((ast::isCallExpression(node->parent->parent) && node->parent->parent->expression() == node->parent) ||
          ast::isTaggedTemplateExpression(node->parent->parent)) &&
         (ast::isAccessExpression(right) || (ast::isIdentifier(right) && right->text() == "eval"));
}

bool Checker::isOptionalParameter(ast::Node* node) {
  if (ast::isParameterDeclaration(node) && node->questionToken() != nullptr) {
    return true;
  }
  if (!ast::isParameterDeclaration(node)) {
    return false;
  }
  if (node->initializer() != nullptr) {
    Signature* signature = getSignatureFromDeclaration(node->parent);
    auto params = node->parent->parameters();
    int32_t parameterIndex = -1;
    for (size_t i = 0; i < params.size(); ++i) {
      if (params[i] == node) {
        parameterIndex = static_cast<int32_t>(i);
        break;
      }
    }
    TSPP_ASSERT(parameterIndex >= 0, "Parameter not found in parent parameter list");
    return parameterIndex >= getMinArgumentCountEx(signature, MinArgumentCountFlags::StrongArityForUntypedJS |
                                                                  MinArgumentCountFlags::VoidIsNonOptional);
  }
  return false;
}

bool isInRightSideOfImportOrExportAssignment(ast::Node* node) {
  while (node != nullptr && node->parent != nullptr && node->parent->kind == ast::Kind::QualifiedName) {
    node = node->parent;
  }
  if (node == nullptr || node->parent == nullptr) {
    return false;
  }
  return (node->parent->kind == ast::Kind::ImportEqualsDeclaration &&
          node->parent->asImportEqualsDeclaration()->moduleReference == node) ||
         (node->parent->kind == ast::Kind::ExportAssignment && node->parent->expression() == node);
}

ast::Node* isImportTypeQualifierPart(ast::Node* node) {
  ast::Node* parent = node->parent;
  while (ast::isQualifiedName(parent)) {
    node = parent;
    parent = parent->parent;
  }
  if (parent != nullptr && parent->kind == ast::Kind::ImportType && parent->asImportTypeNode()->qualifier == node) {
    return parent;
  }
  return nullptr;
}

bool isInNameOfExpressionWithTypeArgumentsOrHeritageTypeReference(ast::Node* node) {
  while (node->parent->kind == ast::Kind::PropertyAccessExpression || node->parent->kind == ast::Kind::QualifiedName) {
    node = node->parent;
  }
  return node->parent->kind == ast::Kind::ExpressionWithTypeArguments || ast::isNameOfHeritageClauseTypeReference(node);
}

bool isJsxIntrinsicTagName(ast::Node* tagName) {
  return (ast::isIdentifier(tagName) && scanner::isIntrinsicJsxName(tagName->text())) ||
         ast::isJsxNamespacedName(tagName);
}

bool containsNonMissingUndefinedType(Checker* c, Type* t) {
  Type* candidate = core::hasFlag(t->flags, TypeFlags::Union) ? t->types()[0] : t;
  return core::hasFlag(candidate->flags, TypeFlags::Undefined) && candidate != c->missingType_;
}

ast::Node* getAnyImportSyntax(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::ImportEqualsDeclaration:
      return node;
    case ast::Kind::ImportClause:
      return node->parent;
    case ast::Kind::NamespaceImport:
      return node->parent->parent;
    case ast::Kind::ImportSpecifier:
      return node->parent->parent->parent;
    default:
      return nullptr;
  }
}

// Go ast.IsLateVisibilityPaintedStatement.
bool isLateVisibilityPaintedStatement(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::ImportDeclaration:
    case ast::Kind::JSImportDeclaration:
    case ast::Kind::ImportEqualsDeclaration:
    case ast::Kind::VariableStatement:
    case ast::Kind::ClassDeclaration:
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::ModuleDeclaration:
    case ast::Kind::TypeAliasDeclaration:
    case ast::Kind::JSTypeAliasDeclaration:
    case ast::Kind::InterfaceDeclaration:
    case ast::Kind::EnumDeclaration:
      return true;
    default:
      return false;
  }
}

bool nodeStartsNewLexicalEnvironment(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::Constructor:
    case ast::Kind::FunctionExpression:
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::ArrowFunction:
    case ast::Kind::MethodDeclaration:
    case ast::Kind::GetAccessor:
    case ast::Kind::SetAccessor:
    case ast::Kind::ModuleDeclaration:
    case ast::Kind::SourceFile:
      return true;
    default:
      return false;
  }
}

ast::Node* getContainingObjectLiteral(ast::Node* f) {
  if ((f->kind == ast::Kind::MethodDeclaration || f->kind == ast::Kind::GetAccessor ||
       f->kind == ast::Kind::SetAccessor) &&
      f->parent->kind == ast::Kind::ObjectLiteralExpression) {
    return f->parent;
  }
  if (f->kind == ast::Kind::FunctionExpression && f->parent->kind == ast::Kind::PropertyAssignment) {
    return f->parent->parent;
  }
  return nullptr;
}

ast::Node* getSuperContainer(ast::Node* node, bool stopOnFunctions) {
  for (;;) {
    node = node->parent;
    if (node == nullptr) {
      return nullptr;
    }
    switch (node->kind) {
      case ast::Kind::ComputedPropertyName:
        node = node->parent;
        break;
      case ast::Kind::FunctionDeclaration:
      case ast::Kind::FunctionExpression:
      case ast::Kind::ArrowFunction:
        if (!stopOnFunctions) {
          continue;
        }
        return node;
      case ast::Kind::PropertyDeclaration:
      case ast::Kind::PropertySignature:
      case ast::Kind::MethodDeclaration:
      case ast::Kind::MethodSignature:
      case ast::Kind::Constructor:
      case ast::Kind::GetAccessor:
      case ast::Kind::SetAccessor:
      case ast::Kind::ClassStaticBlockDeclaration:
        return node;
      case ast::Kind::Decorator:
        // Decorators are always applied outside of the body of a class or method.
        if (ast::isParameterDeclaration(node->parent) && ast::isClassElement(node->parent->parent)) {
          // If the decorator's parent is a Parameter, we resolve the this container from
          // the grandparent class declaration.
          node = node->parent->parent;
        } else if (ast::isClassElement(node->parent)) {
          // If the decorator's parent is a class element, we resolve the 'this' container
          // from the parent class declaration.
          node = node->parent;
        }
        break;
      default:
        break;
    }
  }
}

ast::Node* getDeclarationContainer(ast::Node* node) {
  ast::Node* found = ast::findAncestor(ast::getRootDeclaration(node), [](ast::Node* n) {
    switch (n->kind) {
      case ast::Kind::VariableDeclaration:
      case ast::Kind::VariableDeclarationList:
      case ast::Kind::ImportSpecifier:
      case ast::Kind::NamedImports:
      case ast::Kind::NamespaceImport:
      case ast::Kind::ImportClause:
        return false;
      default:
        return true;
    }
  });
  return found != nullptr ? found->parent : nullptr;
}

ast::Node* getAliasDeclarationFromName(ast::Node* node) {
  if (node == nullptr || node->parent == nullptr) {
    return nullptr;
  }
  switch (node->parent->kind) {
    case ast::Kind::ImportClause:
    case ast::Kind::ImportSpecifier:
    case ast::Kind::NamespaceImport:
    case ast::Kind::ExportSpecifier:
    case ast::Kind::ExportAssignment:
    case ast::Kind::ImportEqualsDeclaration:
    case ast::Kind::NamespaceExport:
      return node->parent;
    case ast::Kind::QualifiedName:
      return getAliasDeclarationFromName(node->parent);
    default:
      return nullptr;
  }
}

ast::Node* getContainingQualifiedNameNode(ast::Node* node) {
  while (node->parent != nullptr && ast::isQualifiedName(node->parent)) {
    node = node->parent;
  }
  return node;
}

bool isSideEffectImport(ast::Node* node) {
  ast::Node* ancestor = ast::findAncestor(node, [](ast::Node* n) { return ast::isImportDeclaration(n); });
  return ancestor != nullptr && ancestor->asImportDeclaration()->importClause == nullptr;
}

ast::Node* getExternalModuleRequireArgument(ast::Node* node) {
  if (ast::isVariableDeclarationInitializedToRequire(node)) {
    return node->initializer()->asCallExpression()->arguments->nodes[0];
  }
  return nullptr;
}

bool isRightSideOfAccessExpression(ast::Node* node) {
  return node->parent != nullptr && ((ast::isPropertyAccessExpression(node->parent) && node->parent->name() == node) ||
                                     (ast::isElementAccessExpression(node->parent) &&
                                      node->parent->asElementAccessExpression()->argumentExpression == node));
}

bool isTopLevelInExternalModuleAugmentation(ast::Node* node) {
  return node != nullptr && node->parent != nullptr && ast::isModuleBlock(node->parent) &&
         ast::isExternalModuleAugmentation(node->parent->parent);
}

bool isSyntacticDefault(ast::Node* node) {
  return (ast::isExportAssignment(node) && !node->asExportAssignment()->isExportEquals) ||
         ast::hasSyntacticModifier(node, ast::ModifierFlags::Default) || ast::isExportSpecifier(node) ||
         ast::isNamespaceExport(node);
}

bool hasExportAssignmentSymbol(ast::Symbol* moduleSymbol) {
  return moduleSymbol != nullptr &&
         ast::symbolTableGet(moduleSymbol->exports(), ast::internalSymbolNameExportEquals) != nullptr;
}

ast::Node* getModuleSpecifierFromNode(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::ImportDeclaration:
    case ast::Kind::JSImportDeclaration:
      return node->asImportDeclaration()->moduleSpecifier;
    case ast::Kind::ExportDeclaration:
      return node->asExportDeclaration()->moduleSpecifier;
    default:
      core::fatal("Unhandled case in getModuleSpecifierFromNode");
  }
}

bool isContainedByNamespace(ast::Node* node) {
  ast::Node* container = node->parent;
  if (container != nullptr && !ast::isSourceFile(container)) {
    container = container->parent;
  }
  return container != nullptr && ast::isModuleDeclaration(container) && !ast::isAmbientModule(container);
}

const diagnostics::Message& getVerbatimModuleSyntaxErrorMessage(ast::Node* node) {
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
  const auto& fileName = sourceFile->fileName();
  if (fileName.extensionIs(tspath::extensionCts) || fileName.extensionIs(tspath::extensionCjs)) {
    return diagnostics::ECMAScript_imports_and_exports_cannot_be_written_in_a_CommonJS_file_under_verbatimModuleSyntax;
  }
  return diagnostics::
      ECMAScript_imports_and_exports_cannot_be_written_in_a_CommonJS_file_under_verbatimModuleSyntax_Adjust_the_type_field_in_the_nearest_package_json_to_make_this_file_an_ECMAScript_module_or_adjust_your_verbatimModuleSyntax_module_and_moduleResolution_settings_in_TypeScript;
}

bool isThisProperty(ast::Node* node) {
  return (ast::isPropertyAccessExpression(node) || ast::isElementAccessExpression(node)) &&
         node->expression()->kind == ast::Kind::ThisKeyword;
}

bool isValidNumberString(std::string_view s, bool roundTripOnly) {
  if (s.empty()) {
    return false;
  }
  jsnum::Number n = jsnum::fromString(s);
  return !n.isNaN() && !n.isInf() && (!roundTripOnly || n.toString() == s);
}

bool isValidBigIntString(std::string_view s, bool roundTripOnly) {
  if (s.empty()) {
    return false;
  }
  scanner::Scanner scan;
  scan.setSkipTrivia(false);
  bool success = true;
  scan.setOnError(
      [&](const diagnostics::Message&, int32_t, int32_t, std::span<const std::string>) { success = false; });
  std::string text = std::string(s) + "n";
  scan.setText(text);
  ast::Kind result = scan.scan();
  bool negative = result == ast::Kind::MinusToken;
  if (negative) {
    result = scan.scan();
  }
  ast::TokenFlags flags = scan.tokenFlags();
  // validate that
  // * scanning proceeded without error
  // * a bigint can be scanned, and that when it is scanned, it is
  // * the full length of the input string (so the scanner is one character beyond the augmented input length)
  // * it does not contain a numeric separator (the `BigInt` constructor does not accept a numeric separator in its
  //   input)
  return success && result == ast::Kind::BigIntLiteral && scan.tokenEnd() == static_cast<int32_t>(s.size()) + 1 &&
         !core::hasFlag(flags, ast::TokenFlags::ContainsSeparator) &&
         (!roundTripOnly ||
          s == jsnum::newPseudoBigInt(jsnum::parsePseudoBigInt(scan.tokenValue()), negative).toString());
}

bool isClassInstanceProperty(ast::Node* node) {
  if (ast::isInJSFile(node) && ast::isExpandoPropertyDeclaration(node)) {
    ast::Node* left = node->asBinaryExpression()->left;
    return (!ast::isBindableStaticAccessExpression(left, false /*excludeThisKeyword*/) ||
            !ast::isPrototypeAccess(left->expression())) &&
           !ast::isBindableStaticNameExpression(left, true /*excludeThisKeyword*/);
  }
  return node->parent != nullptr && ast::isClassLike(node->parent) && ast::isPropertyDeclaration(node) &&
         !ast::hasAccessorModifier(node);
}

bool isThisInitializedObjectBindingExpression(ast::Node* node) {
  return node != nullptr && (ast::isShorthandPropertyAssignment(node) || ast::isPropertyAssignment(node)) &&
         ast::isBinaryExpression(node->parent->parent) &&
         node->parent->parent->asBinaryExpression()->operatorToken->kind == ast::Kind::EqualsToken &&
         node->parent->parent->asBinaryExpression()->right->kind == ast::Kind::ThisKeyword;
}

bool isThisInitializedDeclaration(ast::Node* node) {
  return node != nullptr && ast::isVariableDeclaration(node) && node->initializer() != nullptr &&
         node->initializer()->kind == ast::Kind::ThisKeyword;
}

bool expressionResultIsUnused(ast::Node* node) {
  while (true) {
    ast::Node* parent = node->parent;
    // walk up parenthesized expressions, but keep a pointer to the top-most parenthesized expression
    if (ast::isParenthesizedExpression(parent)) {
      node = parent;
      continue;
    }
    // result is unused in an expression statement, `void` expression, or the initializer or incrementer of a `for`
    // loop
    if (ast::isExpressionStatement(parent) || ast::isVoidExpression(parent) ||
        (ast::isForStatement(parent) &&
         (parent->initializer() == node || parent->asForStatement()->incrementor == node))) {
      return true;
    }
    if (ast::isBinaryExpression(parent) && parent->asBinaryExpression()->operatorToken->kind == ast::Kind::CommaToken) {
      // left side of comma is always unused
      if (node == parent->asBinaryExpression()->left) {
        return true;
      }
      // right side of comma is unused if parent is unused
      node = parent;
      continue;
    }
    return false;
  }
}

bool forEachYieldExpression(ast::Node* body, core::FunctionRef<bool(ast::Node*)> visitor) {
  std::function<bool(ast::Node*)> traverse = [&](ast::Node* node) -> bool {
    switch (node->kind) {
      case ast::Kind::YieldExpression: {
        if (visitor(node)) {
          return true;
        }
        ast::Node* operand = node->expression();
        if (operand == nullptr) {
          return false;
        }
        return traverse(operand);
      }
      case ast::Kind::EnumDeclaration:
      case ast::Kind::InterfaceDeclaration:
      case ast::Kind::ModuleDeclaration:
      case ast::Kind::TypeAliasDeclaration:
        // These are not allowed inside a generator now, but eventually they may be allowed
        // as local types. Regardless, skip them to avoid the work.
        return false;
      default:
        if (ast::isFunctionLike(node)) {
          if (node->name() != nullptr && ast::isComputedPropertyName(node->name())) {
            // Note that we will not include methods/accessors of a class because they would require
            // first descending into the class. This is by design.
            return traverse(node->name()->expression());
          }
        } else if (!ast::isPartOfTypeNode(node)) {
          // This is the general case, which should include mostly expressions and statements.
          return node->forEachChild([&](ast::Node* child) { return traverse(child); });
        }
        return false;
    }
  };
  return traverse(body);
}

}  // namespace tspp::checker

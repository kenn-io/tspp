// Port of tsc/internal/checker/types.go (methods, string formatting, and KeyBuilder).

#include "checker/types.hpp"

#include <ankerl/unordered_dense.h>

#include <bit>
#include <cstring>

#include "ast/utilities.hpp"
#include "core/assert.hpp"

namespace tspp::checker {

namespace {

uint64_t wyMix(uint64_t a, uint64_t b) noexcept {
  __uint128_t r = static_cast<__uint128_t>(a) * static_cast<__uint128_t>(b);
  return static_cast<uint64_t>(r) ^ static_cast<uint64_t>(r >> 64);
}

// Two independent 64-bit wyhash lanes over the same byte slice for 128-bit collision resistance.
CacheHashKey hashBytes128(const uint8_t* data, size_t len) {
  static constexpr uint64_t secret1[4] = {0xa0761d6478bd642fULL, 0xe7037ed1a0b428dbULL, 0x8ebc6af09c88c6e3ULL,
                                          0x589965cc75374cc3ULL};
  static constexpr uint64_t secret2[4] = {0x1d8e4e27c47d124fULL, 0xeb44accab455d165ULL, 0x8bf26093a845d721ULL,
                                          0xc2b2ae3d27d4eb4fULL};
  auto hashWithSecret = [&](const uint64_t s[4]) -> uint64_t {
    uint64_t seed = s[0];
    uint64_t a = 0;
    uint64_t b = 0;
    const uint8_t* p = data;
    size_t remaining = len;
    if (remaining <= 16) {
      if (remaining >= 4) {
        uint32_t v0 = 0;
        uint32_t v1 = 0;
        uint32_t v2 = 0;
        uint32_t v3 = 0;
        std::memcpy(&v0, p, 4);
        std::memcpy(&v1, p + ((remaining >> 3) << 2), 4);
        std::memcpy(&v2, p + remaining - 4, 4);
        std::memcpy(&v3, p + remaining - 4 - ((remaining >> 3) << 2), 4);
        a = (uint64_t{v0} << 32) | v1;
        b = (uint64_t{v2} << 32) | v3;
      } else if (remaining > 0) {
        a = (uint64_t{p[0]} << 16) | (uint64_t{p[remaining >> 1]} << 8) | p[remaining - 1];
      }
    } else {
      if (remaining > 48) {
        uint64_t see1 = seed;
        uint64_t see2 = seed;
        do {
          uint64_t r0 = 0, r1 = 0, r2 = 0, r3 = 0, r4 = 0, r5 = 0;
          std::memcpy(&r0, p, 8);
          std::memcpy(&r1, p + 8, 8);
          std::memcpy(&r2, p + 16, 8);
          std::memcpy(&r3, p + 24, 8);
          std::memcpy(&r4, p + 32, 8);
          std::memcpy(&r5, p + 40, 8);
          seed = wyMix(r0 ^ s[1], r1 ^ seed);
          see1 = wyMix(r2 ^ s[2], r3 ^ see1);
          see2 = wyMix(r4 ^ s[3], r5 ^ see2);
          p += 48;
          remaining -= 48;
        } while (remaining > 48);
        seed ^= see1 ^ see2;
      }
      while (remaining > 16) {
        uint64_t r0 = 0, r1 = 0;
        std::memcpy(&r0, p, 8);
        std::memcpy(&r1, p + 8, 8);
        seed = wyMix(r0 ^ s[1], r1 ^ seed);
        p += 16;
        remaining -= 16;
      }
      std::memcpy(&a, p + remaining - 16, 8);
      std::memcpy(&b, p + remaining - 8, 8);
    }
    return wyMix(s[1] ^ len, wyMix(a ^ s[1], b ^ seed));
  };
  return CacheHashKey{hashWithSecret(secret1), hashWithSecret(secret2)};
}

struct TypeFlagName {
  TypeFlags flag;
  std::string_view name;
};

constexpr TypeFlagName typeFlagNames[] = {
    {TypeFlags::Any, "Any"},
    {TypeFlags::Unknown, "Unknown"},
    {TypeFlags::Undefined, "Undefined"},
    {TypeFlags::Null, "Null"},
    {TypeFlags::Void, "Void"},
    {TypeFlags::String, "String"},
    {TypeFlags::Number, "Number"},
    {TypeFlags::BigInt, "BigInt"},
    {TypeFlags::Boolean, "Boolean"},
    {TypeFlags::ESSymbol, "ESSymbol"},
    {TypeFlags::StringLiteral, "StringLiteral"},
    {TypeFlags::NumberLiteral, "NumberLiteral"},
    {TypeFlags::BigIntLiteral, "BigIntLiteral"},
    {TypeFlags::BooleanLiteral, "BooleanLiteral"},
    {TypeFlags::UniqueESSymbol, "UniqueESSymbol"},
    {TypeFlags::EnumLiteral, "EnumLiteral"},
    {TypeFlags::Enum, "Enum"},
    {TypeFlags::NonPrimitive, "NonPrimitive"},
    {TypeFlags::Never, "Never"},
    {TypeFlags::TypeParameter, "TypeParameter"},
    {TypeFlags::Object, "Object"},
    {TypeFlags::Index, "Index"},
    {TypeFlags::TemplateLiteral, "TemplateLiteral"},
    {TypeFlags::StringMapping, "StringMapping"},
    {TypeFlags::Substitution, "Substitution"},
    {TypeFlags::IndexedAccess, "IndexedAccess"},
    {TypeFlags::Conditional, "Conditional"},
    {TypeFlags::Union, "Union"},
    {TypeFlags::Intersection, "Intersection"},
};

}  // namespace

int BigIntValue::compare(const BigIntValue& other) const {
  if (negative != other.negative) {
    return negative ? -1 : 1;
  }
  int cmp = 0;
  if (base10Value.size() != other.base10Value.size()) {
    cmp = base10Value.size() < other.base10Value.size() ? -1 : 1;
  } else {
    cmp = base10Value.compare(other.base10Value);
    if (cmp != 0) {
      cmp = cmp < 0 ? -1 : 1;
    }
  }
  return negative ? -cmp : cmp;
}

std::vector<std::string_view> formatTypeFlags(TypeFlags flags) {
  std::vector<std::string_view> result;
  result.reserve(static_cast<size_t>(std::popcount(static_cast<uint32_t>(flags))));
  for (const TypeFlagName& fn : typeFlagNames) {
    if (core::hasFlag(flags, fn.flag)) {
      result.push_back(fn.name);
    }
  }
  if (result.empty()) {
    result.push_back("None");
  }
  return result;
}

std::string typeFlagsToString(TypeFlags flags) {
  std::vector<std::string_view> names = formatTypeFlags(flags);
  std::string out;
  for (size_t i = 0; i < names.size(); ++i) {
    if (i > 0) {
      out += '|';
    }
    out += names[i];
  }
  return out;
}

std::string varianceFlagsToString(VarianceFlags v) {
  std::string result;
  switch (v & VarianceFlags::VarianceMask) {
    case VarianceFlags::Invariant:
      result = "in out";
      break;
    case VarianceFlags::Bivariant:
      result = "[bivariant]";
      break;
    case VarianceFlags::Contravariant:
      result = "in";
      break;
    case VarianceFlags::Covariant:
      result = "out";
      break;
    case VarianceFlags::Independent:
      result = "[independent]";
      break;
    default:
      break;
  }
  if (core::hasFlag(v, VarianceFlags::Unmeasurable)) {
    result += " (unmeasurable)";
  } else if (core::hasFlag(v, VarianceFlags::Unreliable)) {
    result += " (unreliable)";
  }
  return result;
}

Type* Type::target() {
  if (core::hasFlag(flags, TypeFlags::Object)) {
    return asObjectType()->target;
  }
  if (core::hasFlag(flags, TypeFlags::TypeParameter)) {
    return asTypeParameter()->target;
  }
  if (core::hasFlag(flags, TypeFlags::Index)) {
    return asIndexType()->target;
  }
  if (core::hasFlag(flags, TypeFlags::StringMapping)) {
    return asStringMappingType()->target;
  }
  core::fatal("Unhandled case in Type::target");
}

TypeMapper* Type::mapper() {
  if (core::hasFlag(flags, TypeFlags::Object)) {
    return asObjectType()->mapper;
  }
  if (core::hasFlag(flags, TypeFlags::TypeParameter)) {
    return asTypeParameter()->mapper;
  }
  if (core::hasFlag(flags, TypeFlags::Conditional)) {
    return asConditionalType()->mapper;
  }
  core::fatal("Unhandled case in Type::mapper");
}

std::span<Type* const> Type::types() {
  if (core::hasFlag(flags, TypeFlags::UnionOrIntersection)) {
    return asUnionOrIntersectionType()->types;
  }
  if (core::hasFlag(flags, TypeFlags::TemplateLiteral)) {
    return asTemplateLiteralType()->types;
  }
  core::fatal("Unhandled case in Type::types");
}

InterfaceType* Type::targetInterfaceType() { return asTypeReference()->target->asInterfaceType(); }

TupleType* Type::targetTupleType() { return asTypeReference()->target->asTupleType(); }

std::span<Signature* const> StructuredType::callSignatures() const {
  if (extra == nullptr) {
    return {};
  }
  return extra->signatures.subspan(0, static_cast<size_t>(extra->callSignatureCount));
}

std::span<Signature* const> StructuredType::constructSignatures() const {
  if (extra == nullptr) {
    return {};
  }
  return extra->signatures.subspan(static_cast<size_t>(extra->callSignatureCount));
}

std::span<Signature* const> StructuredType::getSignatures() const {
  if (extra == nullptr) {
    return {};
  }
  return extra->signatures;
}

std::span<IndexInfo* const> StructuredType::getIndexInfos() const {
  if (extra == nullptr) {
    return {};
  }
  return extra->indexInfos;
}

LazyState* StructuredType::getLazyState() {
  if (core::hasFlag(objectFlags, ObjectFlags::ClassOrInterface | ObjectFlags::Reference)) {
    return asType()->asTypeReference()->lazy;
  }
  return nullptr;
}

bool StructuredType::hasProperties() {
  if (!properties.empty()) {
    return true;
  }
  LazyState* lazy = getLazyState();
  if (lazy == nullptr) {
    return false;
  }
  return ast::symbolTableSize(lazy->layout->members) != 0;
}

// KeyBuilder

void KeyBuilder::spill() {
  overflowBuffer_.insert(overflowBuffer_.end(), inlineBuffer_.begin(),
                         inlineBuffer_.begin() + static_cast<ptrdiff_t>(inlineLength_));
  inlineLength_ = 0;
}

void KeyBuilder::writeByte(uint8_t c) {
  if (inlineLength_ == inlineBuffer_.size()) {
    spill();
  }
  inlineBuffer_[inlineLength_++] = c;
}

void KeyBuilder::writeString(std::string_view s) {
  if (inlineLength_ + s.size() > inlineBuffer_.size()) {
    spill();
    if (s.size() > inlineBuffer_.size()) {
      const auto* bytes = reinterpret_cast<const uint8_t*>(s.data());
      overflowBuffer_.insert(overflowBuffer_.end(), bytes, bytes + s.size());
      return;
    }
  }
  std::memcpy(inlineBuffer_.data() + inlineLength_, s.data(), s.size());
  inlineLength_ += s.size();
}

void KeyBuilder::writeUint32(uint32_t v) {
  if (inlineLength_ + 4 > inlineBuffer_.size()) {
    spill();
  }
  std::memcpy(inlineBuffer_.data() + inlineLength_, &v, 4);
  inlineLength_ += 4;
}

void KeyBuilder::writeUint64(uint64_t v) {
  if (inlineLength_ + 8 > inlineBuffer_.size()) {
    spill();
  }
  std::memcpy(inlineBuffer_.data() + inlineLength_, &v, 8);
  inlineLength_ += 8;
}

void KeyBuilder::writeSymbol(ast::Symbol* s) {
  uint64_t raw = s->id.load(std::memory_order_relaxed);
  writeUint64(ast::isDenseKey(raw) ? raw : ast::getSymbolId(s));
}

void KeyBuilder::writeNode(ast::Node* node) {
  if (node != nullptr) {
    uint64_t raw = node->id.load(std::memory_order_relaxed);
    writeUint64(ast::isDenseKey(raw) ? raw : ast::getNodeId(node));
  }
}

void KeyBuilder::writeTypes(std::span<Type* const> types) {
  writeInt(static_cast<int64_t>(types.size()));
  for (const Type* t : types) {
    writeType(t);
  }
}

void KeyBuilder::writeAlias(const TypeAlias* alias) {
  if (alias != nullptr) {
    writeByte(1);
    writeSymbol(alias->symbol);
    writeTypes(alias->typeArguments);
  } else {
    writeByte(0);
  }
}

CacheHashKey KeyBuilder::hash() const {
  if (overflowBuffer_.empty()) {
    return hashBytes128(inlineBuffer_.data(), inlineLength_);
  }
  std::vector<uint8_t> combined;
  combined.reserve(overflowBuffer_.size() + inlineLength_);
  combined.insert(combined.end(), overflowBuffer_.begin(), overflowBuffer_.end());
  combined.insert(combined.end(), inlineBuffer_.begin(), inlineBuffer_.begin() + static_cast<ptrdiff_t>(inlineLength_));
  return hashBytes128(combined.data(), combined.size());
}

CacheHashKey getTypeListKey(std::span<Type* const> types) {
  KeyBuilder b;
  b.writeTypes(types);
  return b.hash();
}

CacheHashKey getAliasKey(const TypeAlias* alias) {
  KeyBuilder b;
  b.writeAlias(alias);
  return b.hash();
}

CacheHashKey getUnionKey(std::span<Type* const> types, Type* origin, const TypeAlias* alias) {
  KeyBuilder b;
  if (origin == nullptr) {
    b.writeTypes(types);
  } else if (core::hasFlag(origin->flags, TypeFlags::Union)) {
    b.writeByte('|');
    b.writeTypes(origin->types());
  } else if (core::hasFlag(origin->flags, TypeFlags::Intersection)) {
    b.writeByte('&');
    b.writeTypes(origin->types());
  } else if (core::hasFlag(origin->flags, TypeFlags::Index)) {
    b.writeByte('#');
    b.writeType(origin);
    b.writeByte('|');
    b.writeTypes(types);
  } else {
    core::fatal("Unhandled case in getUnionKey");
  }
  b.writeAlias(alias);
  return b.hash();
}

CacheHashKey getIntersectionKey(std::span<Type* const> types, IntersectionFlags flags, const TypeAlias* alias) {
  KeyBuilder b;
  b.writeTypes(types);
  if (!core::hasFlag(flags, IntersectionFlags::NoConstraintReduction)) {
    b.writeAlias(alias);
  } else {
    b.writeByte('*');
  }
  return b.hash();
}

CacheHashKey getTupleKey(std::span<TupleElementInfo const> elementInfos, bool readonly) {
  KeyBuilder b;
  for (const TupleElementInfo& e : elementInfos) {
    if (core::hasFlag(e.flags, ElementFlags::Required)) {
      b.writeByte('#');
    } else if (core::hasFlag(e.flags, ElementFlags::Optional)) {
      b.writeByte('?');
    } else if (core::hasFlag(e.flags, ElementFlags::Rest)) {
      b.writeByte('.');
    } else {
      b.writeByte('*');
    }
    if (e.labeledDeclaration != nullptr) {
      b.writeNode(e.labeledDeclaration);
    }
  }
  if (readonly) {
    b.writeByte('!');
  }
  return b.hash();
}

CacheHashKey getIndexedAccessKey(Type* objectType, Type* indexType, AccessFlags accessFlags, const TypeAlias* alias) {
  KeyBuilder b;
  b.writeType(objectType);
  b.writeType(indexType);
  b.writeUint32(static_cast<uint32_t>(accessFlags));
  b.writeAlias(alias);
  return b.hash();
}

CacheHashKey getTemplateTypeKey(std::span<std::string_view const> texts, std::span<Type* const> types) {
  KeyBuilder b;
  b.writeTypes(types);
  b.writeByte('|');
  for (std::string_view s : texts) {
    b.writeInt(static_cast<int64_t>(s.size()));
  }
  b.writeByte('|');
  for (std::string_view s : texts) {
    b.writeString(s);
  }
  return b.hash();
}

}  // namespace tspp::checker

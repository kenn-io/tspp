// Port of tsc/internal/checker/utilities.go (functions used so far, in Go order).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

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
    auto it1 = fileIndexMap_.find(s1);
    auto it2 = fileIndexMap_.find(s2);
    int32_t f1 = it1 == fileIndexMap_.end() ? 0 : it1->second;
    int32_t f2 = it2 == fileIndexMap_.end() ? 0 : it2->second;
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
#ifdef TSPP_CENSUS
  if (t1->id <= censusStartupTypeCount_ && t2->id <= censusStartupTypeCount_) {
    TSPP_CENSUS_RECORD(StartupTypeIdTieBreak);
  } else {
    TSPP_CENSUS_RECORD(TypeIdTieBreak);
  }
  if (census::useContentOrder()) {
    CensusTypeRank r1 = getCensusTypeRank(t1);
    CensusTypeRank r2 = getCensusTypeRank(t2);
    if (r1.height != r2.height) {
      return r1.height < r2.height ? -1 : 1;
    }
    if (r1.lastSyntax != r2.lastSyntax) {
      return r1.lastSyntax < r2.lastSyntax ? -1 : 1;
    }
    if (r1.contentHash != r2.contentHash) {
      return r1.contentHash < r2.contentHash ? -1 : 1;
    }
    if (int c = compareCensusTypeContent(t1, t2); c != 0) {
      return c;
    }
    TSPP_CENSUS_RECORD(ContentOrderIdFallback);
  }
  if (census::idTieSeed() != 0) {
    uint64_t k1 = census::seededTieKey(t1->id);
    uint64_t k2 = census::seededTieKey(t2->id);
    return k1 < k2 ? -1 : (k1 > k2 ? 1 : 0);
  }
#endif
  return t1->id < t2->id ? -1 : (t1->id > t2->id ? 1 : 0);
}

#ifdef TSPP_CENSUS
namespace {

uint64_t mixRankHash(uint64_t h, uint64_t v) {
  h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  return h;
}

uint64_t splitmix64(uint64_t x) {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

uint64_t hashStringRank(uint64_t h, std::string_view s) {
  return mixRankHash(h, ankerl::unordered_dense::hash<std::string_view>{}(s));
}

struct CensusKeyItem {
  enum class Kind : uint8_t { Word, String, Type };
  Kind kind = Kind::Word;
  uint64_t word = 0;
  std::string_view text;
  Type* type = nullptr;
};

constexpr TypeFlags kCensusDefiningTypeFlags =
    TypeFlags::Any | TypeFlags::Unknown | TypeFlags::String | TypeFlags::Number | TypeFlags::Boolean | TypeFlags::Enum |
    TypeFlags::BigInt | TypeFlags::StringLiteral | TypeFlags::NumberLiteral | TypeFlags::BooleanLiteral |
    TypeFlags::EnumLiteral | TypeFlags::BigIntLiteral | TypeFlags::ESSymbol | TypeFlags::UniqueESSymbol |
    TypeFlags::Void | TypeFlags::Undefined | TypeFlags::Null | TypeFlags::Never | TypeFlags::TypeParameter |
    TypeFlags::Object | TypeFlags::Union | TypeFlags::Intersection | TypeFlags::Index | TypeFlags::IndexedAccess |
    TypeFlags::Conditional | TypeFlags::Substitution | TypeFlags::NonPrimitive | TypeFlags::TemplateLiteral |
    TypeFlags::StringMapping;

constexpr ObjectFlags kCensusObjectDefiningFlags =
    ObjectFlags::Class | ObjectFlags::Interface | ObjectFlags::Reference | ObjectFlags::Tuple | ObjectFlags::Anonymous |
    ObjectFlags::Mapped | ObjectFlags::Instantiated | ObjectFlags::ObjectLiteral | ObjectFlags::EvolvingArray |
    ObjectFlags::ObjectLiteralPatternWithComputedProperties | ObjectFlags::ReverseMapped | ObjectFlags::JsxAttributes |
    ObjectFlags::JSLiteral | ObjectFlags::FreshLiteral | ObjectFlags::ArrayLiteral | ObjectFlags::ContainsWideningType |
    ObjectFlags::ContainsObjectOrArrayLiteral | ObjectFlags::NonInferrableType | ObjectFlags::ContainsSpread |
    ObjectFlags::ObjectRestType | ObjectFlags::InstantiationExpressionType | ObjectFlags::SingleSignatureType |
    ObjectFlags::IsClassInstanceClone | ObjectFlags::FromTypeNode;

constexpr ObjectFlags kCensusNonObjectDefiningFlags = ObjectFlags::PrimitiveUnion | ObjectFlags::ContainsWideningType |
                                                      ObjectFlags::ContainsObjectOrArrayLiteral |
                                                      ObjectFlags::NonInferrableType;

uint64_t censusDefiningObjectFlags(const Type* t) {
  ObjectFlags mask =
      core::hasFlag(t->flags, TypeFlags::Object) ? kCensusObjectDefiningFlags : kCensusNonObjectDefiningFlags;
  return static_cast<uint64_t>(t->objectFlags & mask);
}

}  // namespace

Checker::CensusTypeRank Checker::getCensusTypeRank(Type* t) {
  if (t == nullptr) {
    return {};
  }
  if (auto it = censusTypeRanks_.find(t->id); it != censusTypeRanks_.end()) {
    return it->second;
  }
  if (std::ranges::find(censusRankVisiting_, t->id) != censusRankVisiting_.end()) {
    return {};
  }
  censusRankVisiting_.push_back(t->id);

  uint32_t maxChildHeight = 0;
  uint64_t lastSyntax = 0;
  uint64_t h = splitmix64(static_cast<uint64_t>(t->kind));
  h = mixRankHash(h, static_cast<uint64_t>(t->flags & kCensusDefiningTypeFlags));
  h = mixRankHash(h, censusDefiningObjectFlags(t));
  if (censusStartupTypeCount_ > 0 && t->id <= censusStartupTypeCount_) {
    h = mixRankHash(h, 0x53544152545550ULL);
    h = mixRankHash(h, t->id);
  }

  auto noteNode = [&](ast::Node* n) {
    if (n == nullptr || core::hasFlag(n->flags, ast::NodeFlags::Synthesized) || n->pos() < 0) {
      return;
    }
    ast::SourceFile* sf = ast::getSourceFileOfNode(n);
    uint64_t fileIdx = 0;
    if (sf != nullptr) {
      if (auto it = fileIndexMap_.find(sf); it != fileIndexMap_.end()) {
        fileIdx = static_cast<uint64_t>(it->second) + 1;
      }
    }
    uint64_t syn = (fileIdx << 32) | static_cast<uint32_t>(n->pos());
    lastSyntax = std::max(lastSyntax, syn);
    h = mixRankHash(h, syn);
    h = mixRankHash(h, static_cast<uint64_t>(n->kind));
  };

  auto noteSymbol = [&](ast::Symbol* sym) {
    if (sym == nullptr) {
      return;
    }
    h = hashStringRank(h, sym->name());
    h = mixRankHash(h, static_cast<uint64_t>(sym->flags()));
    h = mixRankHash(h, static_cast<uint64_t>(sym->checkFlags()));
    if (sym->valueDeclaration() != nullptr) {
      noteNode(sym->valueDeclaration());
    } else if (!sym->declarations().empty()) {
      noteNode(sym->declarations()[0]);
    }
  };

  auto noteChild = [&](Type* child) {
    if (child == nullptr || child == t) {
      return;
    }
    CensusTypeRank cr = getCensusTypeRank(child);
    maxChildHeight = std::max(maxChildHeight, cr.height);
    lastSyntax = std::max(lastSyntax, cr.lastSyntax);
    h = mixRankHash(h, cr.contentHash);
  };

  auto noteUnorderedChildren = [&](std::span<Type* const> children) {
    uint64_t acc = 0;
    for (Type* child : children) {
      if (child == nullptr || child == t) {
        continue;
      }
      CensusTypeRank cr = getCensusTypeRank(child);
      maxChildHeight = std::max(maxChildHeight, cr.height);
      lastSyntax = std::max(lastSyntax, cr.lastSyntax);
      acc ^= splitmix64(cr.contentHash);
    }
    h = mixRankHash(h, acc);
  };

  std::function<void(TypeMapper*)> noteMapper = [&](TypeMapper* m) {
    if (m == nullptr) {
      return;
    }
    h = mixRankHash(h, static_cast<uint64_t>(m->kind));
    switch (m->kind) {
      case TypeMapperKind::Simple: {
        auto* sm = static_cast<SimpleTypeMapper*>(m);
        noteChild(sm->source);
        noteChild(sm->target);
        break;
      }
      case TypeMapperKind::Array: {
        auto* am = static_cast<ArrayTypeMapper*>(m);
        for (Type* s : am->sources) {
          noteChild(s);
        }
        for (Type* tgt : am->targets) {
          noteChild(tgt);
        }
        break;
      }
      case TypeMapperKind::ArrayToSingle: {
        auto* asm_ = static_cast<ArrayToSingleTypeMapper*>(m);
        for (Type* s : asm_->sources) {
          noteChild(s);
        }
        noteChild(asm_->target);
        break;
      }
      case TypeMapperKind::Merged: {
        auto* mm = static_cast<MergedTypeMapper*>(m);
        noteMapper(mm->m1);
        noteMapper(mm->m2);
        break;
      }
      case TypeMapperKind::Composite: {
        auto* cm = static_cast<CompositeTypeMapper*>(m);
        noteMapper(cm->m1);
        noteMapper(cm->m2);
        break;
      }
      case TypeMapperKind::Deferred: {
        auto* dm = static_cast<DeferredTypeMapper*>(m);
        for (Type* s : dm->sources) {
          noteChild(s);
        }
        noteNode(dm->reference);
        break;
      }
      case TypeMapperKind::Function:
      case TypeMapperKind::Inference:
      case TypeMapperKind::Unknown:
        break;
    }
  };

  std::function<void(ast::Symbol*, int)> noteEagerSymbol = [&](ast::Symbol* sym, int depth) {
    if (sym == nullptr || depth > 4) {
      return;
    }
    noteSymbol(sym);
    for (ast::Node* decl : sym->declarations()) {
      noteNode(decl);
    }
    if (auto* sl = spreadLinks_.tryGet(sym); sl != nullptr) {
      h = mixRankHash(h, 0x535052454144ULL);
      noteEagerSymbol(sl->leftSpread, depth + 1);
      noteEagerSymbol(sl->rightSpread, depth + 1);
    }
    if (core::hasFlag(sym->flags(), ast::SymbolFlags::Transient)) {
      bool isLazyTransient =
          core::hasFlag(sym->checkFlags(), ast::CheckFlags::Instantiated | ast::CheckFlags::Mapped |
                                               ast::CheckFlags::ReverseMapped | ast::CheckFlags::DeferredType);
      if (auto* vl = valueSymbolLinks_.tryGet(sym); vl != nullptr) {
        if (!isLazyTransient && vl->resolvedType != nullptr) {
          noteChild(vl->resolvedType);
        }
        if (vl->target != nullptr && vl->target != sym) {
          noteEagerSymbol(vl->target, depth + 1);
        }
        if (vl->mapper != nullptr) {
          noteMapper(vl->mapper);
        }
      }
      if (core::hasFlag(sym->checkFlags(), ast::CheckFlags::Mapped)) {
        if (auto* ml = mappedSymbolLinks_.tryGet(sym); ml != nullptr) {
          noteChild(ml->keyType);
          noteEagerSymbol(ml->syntheticOrigin, depth + 1);
        }
      }
      if (core::hasFlag(sym->checkFlags(), ast::CheckFlags::ReverseMapped)) {
        if (auto* rml = reverseMappedSymbolLinks_.tryGet(sym); rml != nullptr) {
          noteChild(rml->propertyType);
          noteChild(rml->mappedType);
          noteChild(rml->constraintType);
        }
      }
      if (core::hasFlag(sym->checkFlags(), ast::CheckFlags::DeferredType)) {
        if (auto* dl = deferredSymbolLinks_.tryGet(sym); dl != nullptr) {
          noteChild(dl->parent);
          for (Type* c : dl->constituents) {
            noteChild(c);
          }
        }
      }
    }
  };

  std::function<void(Signature*, int)> noteSignature = [&](Signature* sig, int depth) {
    if (sig == nullptr || depth > 4) {
      return;
    }
    h = mixRankHash(h, static_cast<uint64_t>(sig->getFlags()));
    h = mixRankHash(h, static_cast<uint64_t>(sig->minArgumentCount));
    noteNode(sig->declaration);
    for (Type* tp : sig->typeParameters()) {
      noteChild(tp);
    }
    noteEagerSymbol(sig->thisParameter(), depth + 1);
    h = mixRankHash(h, static_cast<uint64_t>(sig->parameters.size()));
    for (ast::Symbol* p : sig->parameters) {
      noteEagerSymbol(p, depth + 1);
    }
    if (sig->target != nullptr && sig->target != sig) {
      noteSignature(sig->target, depth + 1);
    }
    noteMapper(sig->mapper);
    if (sig->declaration == nullptr && sig->resolvedReturnType != nullptr) {
      noteChild(sig->resolvedReturnType);
    }
  };

  noteSymbol(t->symbol);
  if (t->alias != nullptr) {
    noteSymbol(t->alias->symbol);
    for (Type* arg : t->alias->typeArguments) {
      noteChild(arg);
    }
  }

  switch (t->kind) {
    case TypeKind::Intrinsic:
      h = hashStringRank(h, t->asIntrinsicType()->intrinsicName);
      break;
    case TypeKind::Literal: {
      const LiteralType* lit = t->asLiteralType();
      const LiteralValue& val = lit->value;
      bool isFresh = lit->regularType != nullptr && lit->regularType != t;
      h = mixRankHash(h, isFresh ? 1ULL : 0ULL);
      h = mixRankHash(h, static_cast<uint64_t>(val.index()));
      if (const auto* s = std::get_if<std::string_view>(&val)) {
        h = hashStringRank(h, *s);
      } else if (const auto* n = std::get_if<jsnum::Number>(&val)) {
        uint64_t bits = 0;
        std::memcpy(&bits, &n->value, sizeof(bits));
        h = mixRankHash(h, bits);
      } else if (const auto* b = std::get_if<bool>(&val)) {
        h = mixRankHash(h, *b ? 1ULL : 0ULL);
      } else if (const auto* bi = std::get_if<BigIntValue>(&val)) {
        h = mixRankHash(h, bi->negative ? 1ULL : 0ULL);
        h = hashStringRank(h, bi->base10Value);
      }
      break;
    }
    case TypeKind::UniqueESSymbol:
      h = hashStringRank(h, t->asUniqueESSymbolType()->name);
      break;
    case TypeKind::TypeParameter: {
      auto* tp = t->asTypeParameter();
      h = mixRankHash(h, (tp->isThisType ? 1ULL : 0ULL) | (tp->isDistributed ? 2ULL : 0ULL));
      if (auto it = censusTupleTypeParamOrigin_.find(t->id); it != censusTupleTypeParamOrigin_.end()) {
        h = mixRankHash(h, 0x5455504c455450ULL);
        h = mixRankHash(h, it->second.second);
        // Hash the tuple target's immutable shape (readonly, combinedFlags, elementInfos) without recursing back
        // through resolvedTypeArguments -> this TypeParameter.
        const TupleType* tup = it->second.first->asTupleType();
        h = mixRankHash(h, tup->readonly ? 1ULL : 0ULL);
        h = mixRankHash(h, static_cast<uint64_t>(tup->combinedFlags));
        h = mixRankHash(h, static_cast<uint64_t>(tup->elementInfos.size()));
        for (const TupleElementInfo& info : tup->elementInfos) {
          h = mixRankHash(h, static_cast<uint64_t>(info.flags));
          noteNode(info.labeledDeclaration);
        }
      }
      noteChild(tp->target);
      if (auto it = censusClonedTypeParamOuterMapper_.find(t->id); it != censusClonedTypeParamOuterMapper_.end()) {
        h = mixRankHash(h, 0x434c4f4e455450ULL);
        h = mixRankHash(h, it->second.second);
        noteMapper(it->second.first);
      } else {
        noteMapper(tp->mapper);
      }
      break;
    }
    case TypeKind::Index: {
      auto* idx = t->asIndexType();
      h = mixRankHash(h, static_cast<uint64_t>(idx->indexFlags));
      noteChild(idx->target);
      break;
    }
    case TypeKind::IndexedAccess: {
      auto* ia = t->asIndexedAccessType();
      h = mixRankHash(h, static_cast<uint64_t>(ia->accessFlags));
      noteChild(ia->objectType);
      noteChild(ia->indexType);
      break;
    }
    case TypeKind::TemplateLiteral: {
      auto* tl = t->asTemplateLiteralType();
      for (std::string_view txt : tl->texts) {
        h = hashStringRank(h, txt);
      }
      for (Type* child : tl->types) {
        noteChild(child);
      }
      break;
    }
    case TypeKind::StringMapping:
      noteChild(t->asStringMappingType()->target);
      break;
    case TypeKind::Substitution:
      noteChild(t->asSubstitutionType()->baseType);
      noteChild(t->asSubstitutionType()->constraint);
      break;
    case TypeKind::Conditional: {
      auto* c = t->asConditionalType();
      if (c->root != nullptr) {
        noteNode(c->root->node);
      }
      noteChild(c->checkType);
      noteChild(c->extendsType);
      noteMapper(c->mapper);
      break;
    }
    case TypeKind::Object:
    case TypeKind::Interface:
    case TypeKind::Tuple:
    case TypeKind::TypeReference:
    case TypeKind::InstantiationExpression: {
      auto* obj = t->asObjectType();
      noteChild(obj->target);
      noteMapper(obj->mapper);
      if (auto* ref = t->asTypeReference(); ref != nullptr) {
        h = mixRankHash(h, ref->node != nullptr ? 1ULL : 0ULL);
        noteNode(ref->node);
        // Deferred TypeReferences (ref->node != nullptr) populate resolvedTypeArguments lazily in getTypeArguments;
        // rank them strictly from their immutable defining creation state (target, node, mapper, alias).
        if (ref->node == nullptr) {
          for (Type* arg : ref->resolvedTypeArguments) {
            noteChild(arg);
          }
        }
      }
      if (t->kind == TypeKind::InstantiationExpression) {
        noteNode(t->asInstantiationExpressionType()->node);
      }
      if (t->kind == TypeKind::Tuple) {
        auto* tup = t->asTupleType();
        h = mixRankHash(h, tup->readonly ? 1ULL : 0ULL);
        h = mixRankHash(h, static_cast<uint64_t>(tup->combinedFlags));
        for (const TupleElementInfo& info : tup->elementInfos) {
          h = mixRankHash(h, static_cast<uint64_t>(info.flags));
          noteNode(info.labeledDeclaration);
        }
      }
      if (t->kind == TypeKind::Object && censusEagerAnonymous_.contains(t->id)) {
        if (auto it = patternForType_.find(t); it != patternForType_.end()) {
          noteNode(it->second);
        }
        if (obj->members != nullptr && obj->members->size() > 0) {
          std::vector<std::pair<std::string_view, ast::Symbol*>> sortedMembers;
          sortedMembers.reserve(obj->members->size());
          for (size_t i = 0; i < obj->members->size(); ++i) {
            sortedMembers.emplace_back(obj->members->keyAt(i), obj->members->symbolAt(i));
          }
          std::ranges::sort(sortedMembers, [](const auto& a, const auto& b) { return a.first < b.first; });
          h = mixRankHash(h, static_cast<uint64_t>(sortedMembers.size()));
          for (const auto& [name, sym] : sortedMembers) {
            h = hashStringRank(h, name);
            noteEagerSymbol(sym, 0);
          }
        }
        auto callSigs = obj->callSignatures();
        h = mixRankHash(h, static_cast<uint64_t>(callSigs.size()));
        for (Signature* sig : callSigs) {
          noteSignature(sig, 0);
        }
        auto constructSigs = obj->constructSignatures();
        h = mixRankHash(h, static_cast<uint64_t>(constructSigs.size()));
        for (Signature* sig : constructSigs) {
          noteSignature(sig, 0);
        }
        auto indexInfos = obj->getIndexInfos();
        h = mixRankHash(h, static_cast<uint64_t>(indexInfos.size()));
        for (IndexInfo* info : indexInfos) {
          if (info != nullptr) {
            h = mixRankHash(h, info->isReadonly ? 1ULL : 0ULL);
            noteNode(info->declaration);
            noteChild(info->keyType);
            noteChild(info->valueType);
          }
        }
      }
      break;
    }
    case TypeKind::Mapped: {
      auto* mt = t->asMappedType();
      noteNode(mt->declaration);
      noteChild(mt->target);
      noteMapper(mt->mapper);
      break;
    }
    case TypeKind::ReverseMapped: {
      auto* rm = t->asReverseMappedType();
      noteChild(rm->source);
      noteChild(rm->mappedType);
      noteChild(rm->constraintType);
      break;
    }
    case TypeKind::EvolvingArray:
      noteChild(t->asEvolvingArrayType()->elementType);
      break;
    case TypeKind::Union: {
      auto* u = t->asUnionType();
      noteUnorderedChildren(u->types);
      if (u->origin != nullptr) {
        noteChild(u->origin);
      }
      break;
    }
    case TypeKind::Intersection:
      for (Type* member : t->asIntersectionType()->types) {
        noteChild(member);
      }
      break;
  }

  censusRankVisiting_.pop_back();
  CensusTypeRank rank{.height = maxChildHeight + 1, .lastSyntax = lastSyntax, .contentHash = h};
  censusTypeRanks_[t->id] = rank;
  return rank;
}

int Checker::compareCensusTypeContent(Type* t1, Type* t2) {
  std::vector<std::pair<TypeId, TypeId>> active;

  auto writeKey = [&](Type* t) -> std::vector<CensusKeyItem> {
    std::vector<CensusKeyItem> items;
    if (t == nullptr) {
      return items;
    }
    auto pushWord = [&](uint64_t w) { items.push_back(CensusKeyItem{CensusKeyItem::Kind::Word, w, {}, nullptr}); };
    auto pushStr = [&](std::string_view s) {
      items.push_back(CensusKeyItem{CensusKeyItem::Kind::String, 0, s, nullptr});
    };
    auto pushType = [&](Type* c) {
      if (c != nullptr && c != t) {
        items.push_back(CensusKeyItem{CensusKeyItem::Kind::Type, 0, {}, c});
      } else {
        pushWord(0);
      }
    };
    auto pushNode = [&](ast::Node* n) {
      if (n == nullptr || core::hasFlag(n->flags, ast::NodeFlags::Synthesized) || n->pos() < 0) {
        pushWord(0);
        return;
      }
      ast::SourceFile* sf = ast::getSourceFileOfNode(n);
      uint64_t fileIdx = 0;
      if (sf != nullptr) {
        if (auto it = fileIndexMap_.find(sf); it != fileIndexMap_.end()) {
          fileIdx = static_cast<uint64_t>(it->second) + 1;
        }
      }
      pushWord((fileIdx << 32) | static_cast<uint32_t>(n->pos()));
      pushWord(static_cast<uint64_t>(n->kind));
    };
    auto pushSymbol = [&](ast::Symbol* sym) {
      if (sym == nullptr) {
        pushWord(0);
        return;
      }
      pushWord(1);
      pushStr(sym->name());
      pushWord(static_cast<uint64_t>(sym->flags()));
      pushWord(static_cast<uint64_t>(sym->checkFlags()));
      if (sym->valueDeclaration() != nullptr) {
        pushNode(sym->valueDeclaration());
      } else if (!sym->declarations().empty()) {
        pushNode(sym->declarations()[0]);
      } else {
        pushWord(0);
      }
    };
    std::function<void(TypeMapper*)> pushMapper = [&](TypeMapper* m) {
      if (m == nullptr) {
        pushWord(0);
        return;
      }
      pushWord(static_cast<uint64_t>(m->kind) + 1);
      switch (m->kind) {
        case TypeMapperKind::Simple: {
          auto* sm = static_cast<SimpleTypeMapper*>(m);
          pushType(sm->source);
          pushType(sm->target);
          break;
        }
        case TypeMapperKind::Array: {
          auto* am = static_cast<ArrayTypeMapper*>(m);
          pushWord(am->sources.size());
          for (Type* s : am->sources) pushType(s);
          pushWord(am->targets.size());
          for (Type* tgt : am->targets) pushType(tgt);
          break;
        }
        case TypeMapperKind::ArrayToSingle: {
          auto* asm_ = static_cast<ArrayToSingleTypeMapper*>(m);
          pushWord(asm_->sources.size());
          for (Type* s : asm_->sources) pushType(s);
          pushType(asm_->target);
          break;
        }
        case TypeMapperKind::Merged: {
          auto* mm = static_cast<MergedTypeMapper*>(m);
          pushMapper(mm->m1);
          pushMapper(mm->m2);
          break;
        }
        case TypeMapperKind::Composite: {
          auto* cm = static_cast<CompositeTypeMapper*>(m);
          pushMapper(cm->m1);
          pushMapper(cm->m2);
          break;
        }
        case TypeMapperKind::Deferred: {
          auto* dm = static_cast<DeferredTypeMapper*>(m);
          pushWord(dm->sources.size());
          for (Type* s : dm->sources) pushType(s);
          pushNode(dm->reference);
          break;
        }
        default:
          break;
      }
    };
    std::function<void(ast::Symbol*, int)> pushEagerSymbol = [&](ast::Symbol* sym, int depth) {
      if (sym == nullptr || depth > 4) {
        pushWord(0);
        return;
      }
      pushSymbol(sym);
      pushWord(sym->declarations().size());
      for (ast::Node* decl : sym->declarations()) pushNode(decl);
      if (auto* sl = spreadLinks_.tryGet(sym); sl != nullptr) {
        pushWord(1);
        pushEagerSymbol(sl->leftSpread, depth + 1);
        pushEagerSymbol(sl->rightSpread, depth + 1);
      } else {
        pushWord(0);
      }
      if (core::hasFlag(sym->flags(), ast::SymbolFlags::Transient)) {
        bool isLazyTransient =
            core::hasFlag(sym->checkFlags(), ast::CheckFlags::Instantiated | ast::CheckFlags::Mapped |
                                                 ast::CheckFlags::ReverseMapped | ast::CheckFlags::DeferredType);
        if (auto* vl = valueSymbolLinks_.tryGet(sym); vl != nullptr) {
          pushType(isLazyTransient ? nullptr : vl->resolvedType);
          pushEagerSymbol(vl->target != sym ? vl->target : nullptr, depth + 1);
          pushMapper(vl->mapper);
        }
        if (core::hasFlag(sym->checkFlags(), ast::CheckFlags::Mapped)) {
          if (auto* ml = mappedSymbolLinks_.tryGet(sym); ml != nullptr) {
            pushType(ml->keyType);
            pushEagerSymbol(ml->syntheticOrigin, depth + 1);
          }
        }
        if (core::hasFlag(sym->checkFlags(), ast::CheckFlags::ReverseMapped)) {
          if (auto* rml = reverseMappedSymbolLinks_.tryGet(sym); rml != nullptr) {
            pushType(rml->propertyType);
            pushType(rml->mappedType);
            pushType(rml->constraintType);
          }
        }
        if (core::hasFlag(sym->checkFlags(), ast::CheckFlags::DeferredType)) {
          if (auto* dl = deferredSymbolLinks_.tryGet(sym); dl != nullptr) {
            pushType(dl->parent);
            pushWord(dl->constituents.size());
            for (Type* c : dl->constituents) pushType(c);
          }
        }
      }
    };
    std::function<void(Signature*, int)> pushSignature = [&](Signature* sig, int depth) {
      if (sig == nullptr || depth > 4) {
        pushWord(0);
        return;
      }
      pushWord(static_cast<uint64_t>(sig->getFlags()));
      pushWord(static_cast<uint64_t>(sig->minArgumentCount));
      pushNode(sig->declaration);
      pushWord(sig->typeParameters().size());
      for (Type* tp : sig->typeParameters()) pushType(tp);
      pushEagerSymbol(sig->thisParameter(), depth + 1);
      pushWord(sig->parameters.size());
      for (ast::Symbol* p : sig->parameters) pushEagerSymbol(p, depth + 1);
      pushSignature(sig->target != sig ? sig->target : nullptr, depth + 1);
      pushMapper(sig->mapper);
      if (sig->declaration == nullptr) {
        pushType(sig->resolvedReturnType);
      }
    };

    pushWord(static_cast<uint64_t>(t->kind));
    pushWord(static_cast<uint64_t>(t->flags & kCensusDefiningTypeFlags));
    pushWord(censusDefiningObjectFlags(t));
    pushWord((censusStartupTypeCount_ > 0 && t->id <= censusStartupTypeCount_) ? t->id : 0);
    pushSymbol(t->symbol);
    if (t->alias != nullptr) {
      pushSymbol(t->alias->symbol);
      pushWord(t->alias->typeArguments.size());
      for (Type* arg : t->alias->typeArguments) pushType(arg);
    } else {
      pushWord(0);
    }

    switch (t->kind) {
      case TypeKind::Intrinsic:
        pushStr(t->asIntrinsicType()->intrinsicName);
        break;
      case TypeKind::Literal: {
        const LiteralType* lit = t->asLiteralType();
        const LiteralValue& val = lit->value;
        pushWord((lit->regularType != nullptr && lit->regularType != t) ? 1ULL : 0ULL);
        pushWord(static_cast<uint64_t>(val.index()));
        if (const auto* s = std::get_if<std::string_view>(&val)) {
          pushStr(*s);
        } else if (const auto* n = std::get_if<jsnum::Number>(&val)) {
          uint64_t bits = 0;
          std::memcpy(&bits, &n->value, sizeof(bits));
          pushWord(bits);
        } else if (const auto* b = std::get_if<bool>(&val)) {
          pushWord(*b ? 1ULL : 0ULL);
        } else if (const auto* bi = std::get_if<BigIntValue>(&val)) {
          pushWord(bi->negative ? 1ULL : 0ULL);
          pushStr(bi->base10Value);
        }
        break;
      }
      case TypeKind::TypeParameter: {
        auto* tp = t->asTypeParameter();
        pushWord((tp->isThisType ? 1ULL : 0ULL) | (tp->isDistributed ? 2ULL : 0ULL));
        if (auto it = censusTupleTypeParamOrigin_.find(t->id); it != censusTupleTypeParamOrigin_.end()) {
          pushWord(1);
          pushWord(it->second.second);
          const TupleType* tup = it->second.first->asTupleType();
          pushWord(tup->readonly ? 1ULL : 0ULL);
          pushWord(static_cast<uint64_t>(tup->combinedFlags));
          pushWord(tup->elementInfos.size());
          for (const TupleElementInfo& info : tup->elementInfos) {
            pushWord(static_cast<uint64_t>(info.flags));
            pushNode(info.labeledDeclaration);
          }
        } else {
          pushWord(0);
        }
        pushType(tp->target);
        if (auto it = censusClonedTypeParamOuterMapper_.find(t->id); it != censusClonedTypeParamOuterMapper_.end()) {
          pushWord(1);
          pushWord(it->second.second);
          pushMapper(it->second.first);
        } else {
          pushWord(0);
          pushMapper(tp->mapper);
        }
        break;
      }
      case TypeKind::Index:
        pushWord(static_cast<uint64_t>(t->asIndexType()->indexFlags));
        pushType(t->asIndexType()->target);
        break;
      case TypeKind::IndexedAccess:
        pushWord(static_cast<uint64_t>(t->asIndexedAccessType()->accessFlags));
        pushType(t->asIndexedAccessType()->objectType);
        pushType(t->asIndexedAccessType()->indexType);
        break;
      case TypeKind::TemplateLiteral: {
        auto* tl = t->asTemplateLiteralType();
        pushWord(tl->texts.size());
        for (std::string_view txt : tl->texts) pushStr(txt);
        pushWord(tl->types.size());
        for (Type* child : tl->types) pushType(child);
        break;
      }
      case TypeKind::StringMapping:
        pushType(t->asStringMappingType()->target);
        break;
      case TypeKind::Substitution:
        pushType(t->asSubstitutionType()->baseType);
        pushType(t->asSubstitutionType()->constraint);
        break;
      case TypeKind::Conditional: {
        auto* c = t->asConditionalType();
        pushNode(c->root != nullptr ? c->root->node : nullptr);
        pushType(c->checkType);
        pushType(c->extendsType);
        pushMapper(c->mapper);
        break;
      }
      case TypeKind::Object:
      case TypeKind::Interface:
      case TypeKind::Tuple:
      case TypeKind::TypeReference:
      case TypeKind::InstantiationExpression: {
        auto* obj = t->asObjectType();
        pushType(obj->target);
        pushMapper(obj->mapper);
        if (auto* ref = t->asTypeReference(); ref != nullptr) {
          pushWord(ref->node != nullptr ? 1ULL : 0ULL);
          pushNode(ref->node);
          if (ref->node == nullptr) {
            pushWord(ref->resolvedTypeArguments.size());
            for (Type* arg : ref->resolvedTypeArguments) pushType(arg);
          }
        }
        if (t->kind == TypeKind::InstantiationExpression) {
          pushNode(t->asInstantiationExpressionType()->node);
        }
        if (t->kind == TypeKind::Tuple) {
          auto* tup = t->asTupleType();
          pushWord(tup->readonly ? 1ULL : 0ULL);
          pushWord(static_cast<uint64_t>(tup->combinedFlags));
          pushWord(tup->elementInfos.size());
          for (const TupleElementInfo& info : tup->elementInfos) {
            pushWord(static_cast<uint64_t>(info.flags));
            pushNode(info.labeledDeclaration);
          }
        }
        if (t->kind == TypeKind::Object && censusEagerAnonymous_.contains(t->id)) {
          auto patIt = patternForType_.find(t);
          pushNode(patIt != patternForType_.end() ? patIt->second : nullptr);
          if (obj->members != nullptr && obj->members->size() > 0) {
            std::vector<std::pair<std::string_view, ast::Symbol*>> sortedMembers;
            sortedMembers.reserve(obj->members->size());
            for (size_t i = 0; i < obj->members->size(); ++i) {
              sortedMembers.emplace_back(obj->members->keyAt(i), obj->members->symbolAt(i));
            }
            std::ranges::sort(sortedMembers, [](const auto& a, const auto& b) { return a.first < b.first; });
            pushWord(sortedMembers.size());
            for (const auto& [name, sym] : sortedMembers) {
              pushStr(name);
              pushEagerSymbol(sym, 0);
            }
          } else {
            pushWord(0);
          }
          auto callSigs = obj->callSignatures();
          pushWord(callSigs.size());
          for (Signature* sig : callSigs) pushSignature(sig, 0);
          auto constructSigs = obj->constructSignatures();
          pushWord(constructSigs.size());
          for (Signature* sig : constructSigs) pushSignature(sig, 0);
          auto indexInfos = obj->getIndexInfos();
          pushWord(indexInfos.size());
          for (IndexInfo* info : indexInfos) {
            if (info != nullptr) {
              pushWord(info->isReadonly ? 1ULL : 0ULL);
              pushNode(info->declaration);
              pushType(info->keyType);
              pushType(info->valueType);
            } else {
              pushWord(0);
            }
          }
        }
        break;
      }
      case TypeKind::Mapped: {
        auto* mt = t->asMappedType();
        pushNode(mt->declaration);
        pushType(mt->target);
        pushMapper(mt->mapper);
        break;
      }
      case TypeKind::ReverseMapped: {
        auto* rm = t->asReverseMappedType();
        pushType(rm->source);
        pushType(rm->mappedType);
        pushType(rm->constraintType);
        break;
      }
      case TypeKind::EvolvingArray:
        pushType(t->asEvolvingArrayType()->elementType);
        break;
      case TypeKind::Union: {
        auto* u = t->asUnionType();
        std::vector<Type*> sorted(u->types.begin(), u->types.end());
        std::ranges::sort(sorted, [&](Type* a, Type* b) {
          CensusTypeRank ra = getCensusTypeRank(a);
          CensusTypeRank rb = getCensusTypeRank(b);
          if (ra.height != rb.height) return ra.height < rb.height;
          if (ra.lastSyntax != rb.lastSyntax) return ra.lastSyntax < rb.lastSyntax;
          return ra.contentHash < rb.contentHash;
        });
        pushWord(sorted.size());
        for (Type* m : sorted) pushType(m);
        pushType(u->origin);
        break;
      }
      case TypeKind::Intersection: {
        auto* i = t->asIntersectionType();
        pushWord(i->types.size());
        for (Type* m : i->types) pushType(m);
        break;
      }
      case TypeKind::UniqueESSymbol:
        pushStr(t->asUniqueESSymbolType()->name);
        break;
    }
    return items;
  };

  std::function<int(Type*, Type*)> cmpTypes = [&](Type* a, Type* b) -> int {
    if (a == b) {
      return 0;
    }
    if (a == nullptr || b == nullptr) {
      return a == nullptr ? -1 : 1;
    }
    CensusTypeRank ra = getCensusTypeRank(a);
    CensusTypeRank rb = getCensusTypeRank(b);
    if (ra.height != rb.height) {
      return ra.height < rb.height ? -1 : 1;
    }
    if (ra.lastSyntax != rb.lastSyntax) {
      return ra.lastSyntax < rb.lastSyntax ? -1 : 1;
    }
    if (ra.contentHash != rb.contentHash) {
      return ra.contentHash < rb.contentHash ? -1 : 1;
    }
    auto pair = std::pair{a->id, b->id};
    if (std::ranges::find(active, pair) != active.end() || active.size() >= 16) {
      return 0;
    }
    active.push_back(pair);
    std::vector<CensusKeyItem> ka = writeKey(a);
    std::vector<CensusKeyItem> kb = writeKey(b);
    int res = 0;
    if (ka.size() != kb.size()) {
      res = ka.size() < kb.size() ? -1 : 1;
    } else {
      for (size_t i = 0; i < ka.size() && res == 0; ++i) {
        if (ka[i].kind != kb[i].kind) {
          res = static_cast<int>(ka[i].kind) < static_cast<int>(kb[i].kind) ? -1 : 1;
        } else if (ka[i].kind == CensusKeyItem::Kind::Word) {
          res = ka[i].word < kb[i].word ? -1 : (ka[i].word > kb[i].word ? 1 : 0);
        } else if (ka[i].kind == CensusKeyItem::Kind::String) {
          res = compareStrings(ka[i].text, kb[i].text);
        } else {
          res = cmpTypes(ka[i].type, kb[i].type);
        }
      }
    }
    active.pop_back();
    return res;
  };

  return cmpTypes(t1, t2);
}

bool Checker::isCensusTypeBuiltFrom(Type* whole, Type* part) {
  if (whole == nullptr || part == nullptr) {
    return false;
  }
  uint32_t floor = getCensusTypeRank(part).height;
  ankerl::unordered_dense::set<TypeId> visited;
  std::vector<Type*> work;
  work.push_back(whole);
  visited.insert(whole->id);

  auto pushChild = [&](Type* c) -> bool {
    if (c == part) {
      return true;
    }
    if (c != nullptr && getCensusTypeRank(c).height > floor && visited.insert(c->id).second) {
      work.push_back(c);
    }
    return false;
  };

  std::function<bool(TypeMapper*)> visitMapper = [&](TypeMapper* m) -> bool {
    if (m == nullptr) {
      return false;
    }
    switch (m->kind) {
      case TypeMapperKind::Simple: {
        auto* sm = static_cast<SimpleTypeMapper*>(m);
        return pushChild(sm->source) || pushChild(sm->target);
      }
      case TypeMapperKind::Array: {
        auto* am = static_cast<ArrayTypeMapper*>(m);
        for (Type* s : am->sources) {
          if (pushChild(s)) {
            return true;
          }
        }
        for (Type* tgt : am->targets) {
          if (pushChild(tgt)) {
            return true;
          }
        }
        return false;
      }
      case TypeMapperKind::ArrayToSingle: {
        auto* asm_ = static_cast<ArrayToSingleTypeMapper*>(m);
        for (Type* s : asm_->sources) {
          if (pushChild(s)) {
            return true;
          }
        }
        return pushChild(asm_->target);
      }
      case TypeMapperKind::Merged: {
        auto* mm = static_cast<MergedTypeMapper*>(m);
        return visitMapper(mm->m1) || visitMapper(mm->m2);
      }
      case TypeMapperKind::Composite: {
        auto* cm = static_cast<CompositeTypeMapper*>(m);
        return visitMapper(cm->m1) || visitMapper(cm->m2);
      }
      case TypeMapperKind::Deferred: {
        auto* dm = static_cast<DeferredTypeMapper*>(m);
        for (Type* s : dm->sources) {
          if (pushChild(s)) {
            return true;
          }
        }
        return false;
      }
      default:
        return false;
    }
  };

  while (!work.empty()) {
    Type* cur = work.back();
    work.pop_back();
    if (cur->alias != nullptr) {
      for (Type* arg : cur->alias->typeArguments) {
        if (pushChild(arg)) {
          return true;
        }
      }
    }
    switch (cur->kind) {
      case TypeKind::TypeParameter: {
        auto* tp = cur->asTypeParameter();
        TypeMapper* m = tp->mapper;
        if (auto it = censusClonedTypeParamOuterMapper_.find(cur->id); it != censusClonedTypeParamOuterMapper_.end()) {
          m = it->second.first;
        }
        if (pushChild(tp->target) || visitMapper(m)) {
          return true;
        }
        break;
      }
      case TypeKind::Index:
        if (pushChild(cur->asIndexType()->target)) {
          return true;
        }
        break;
      case TypeKind::IndexedAccess:
        if (pushChild(cur->asIndexedAccessType()->objectType) || pushChild(cur->asIndexedAccessType()->indexType)) {
          return true;
        }
        break;
      case TypeKind::TemplateLiteral:
        for (Type* child : cur->asTemplateLiteralType()->types) {
          if (pushChild(child)) {
            return true;
          }
        }
        break;
      case TypeKind::StringMapping:
        if (pushChild(cur->asStringMappingType()->target)) {
          return true;
        }
        break;
      case TypeKind::Substitution:
        if (pushChild(cur->asSubstitutionType()->baseType) || pushChild(cur->asSubstitutionType()->constraint)) {
          return true;
        }
        break;
      case TypeKind::Conditional: {
        auto* c = cur->asConditionalType();
        if (pushChild(c->checkType) || pushChild(c->extendsType) || visitMapper(c->mapper)) {
          return true;
        }
        break;
      }
      case TypeKind::Object:
      case TypeKind::Interface:
      case TypeKind::Tuple:
      case TypeKind::TypeReference:
      case TypeKind::InstantiationExpression: {
        auto* obj = cur->asObjectType();
        if (pushChild(obj->target) || visitMapper(obj->mapper)) {
          return true;
        }
        if (auto* ref = cur->asTypeReference(); ref != nullptr && ref->node == nullptr) {
          for (Type* arg : ref->resolvedTypeArguments) {
            if (pushChild(arg)) {
              return true;
            }
          }
        }
        break;
      }
      case TypeKind::Mapped:
        if (pushChild(cur->asMappedType()->target) || visitMapper(cur->asMappedType()->mapper)) {
          return true;
        }
        break;
      case TypeKind::ReverseMapped: {
        auto* rm = cur->asReverseMappedType();
        if (pushChild(rm->source) || pushChild(rm->mappedType) || pushChild(rm->constraintType)) {
          return true;
        }
        break;
      }
      case TypeKind::EvolvingArray:
        if (pushChild(cur->asEvolvingArrayType()->elementType)) {
          return true;
        }
        break;
      case TypeKind::Union:
      case TypeKind::Intersection:
        for (Type* m : cur->types()) {
          if (pushChild(m)) {
            return true;
          }
        }
        break;
      default:
        break;
    }
  }
  return false;
}
#endif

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
  return core::hasFlag(t->flags, TypeFlags::Freshable) && t->asLiteralType()->freshType == t;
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

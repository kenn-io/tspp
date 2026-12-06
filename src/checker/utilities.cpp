// Port of tsc/internal/checker/utilities.go (functions used so far, in Go order).

#include <algorithm>
#include <cmath>

#include "checker/checker.hpp"
#include "scanner/scanner.hpp"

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
  core::TextRange loc = core::undefinedTextRange();
  if (node != nullptr) {
    file = ast::getSourceFileOfNode(node);
    loc = scanner::getErrorRangeForNode(file, node);
  }
  return ast::newDiagnostic(file, loc, message, std::move(args));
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

bool isThisTypeParameter(const Type* t) {
  return core::hasFlag(t->flags, TypeFlags::TypeParameter) && static_cast<const TypeParameter*>(t)->isThisType;
}

Type* getNonDistributedTypeParameter(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::TypeParameter)) {
    TypeParameter* tp = t->asTypeParameter();
    if (tp->isDistributed && tp->target != nullptr) {
      return tp->target;
    }
  }
  return t;
}

bool isFreshLiteralType(Type* t) {
  return core::hasFlag(t->flags, TypeFlags::Freshable) && t->asLiteralType()->freshType == t;
}

std::string_view getStringLiteralValue(Type* t) { return std::get<std::string_view>(t->asLiteralType()->value); }

jsnum::Number getNumberLiteralValue(Type* t) { return std::get<jsnum::Number>(t->asLiteralType()->value); }

BigIntValue getBigIntLiteralValue(Type* t) { return std::get<BigIntValue>(t->asLiteralType()->value); }

}  // namespace tspp::checker

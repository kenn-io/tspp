// Port of tsc/internal/checker/checker.go (part 4: getTypeFromTypeNode, type construction, literals, unions,
// template literals, TypeFacts, mapType/filterType).
//
// Functions appear in Go's order so subsequent slices slot in cleanly.

#include <algorithm>
#include <array>
#include <utility>

#include "ast/ast.hpp"
#include "checker/checker.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/utilities.hpp"
#include "stringutil/util.hpp"

namespace tspp::checker {

namespace {

constexpr size_t maxTemplateLiteralTypeLength = 1'000'000;
constexpr size_t maxTemplateLiteralTypeSpans = 100'000;

std::string getSymbolPath(ast::Symbol* symbol) {
  if (symbol->parent() != nullptr) {
    return getSymbolPath(symbol->parent()) + "." + std::string(symbol->name());
  }
  return std::string(symbol->name());
}

bool isZeroBigInt(Type* t) { return getBigIntLiteralValue(t) == BigIntValue{}; }

}  // namespace

Type* Checker::getTypeFromTypeNode(ast::Node* node) { return getTypeFromTypeNodeWorker(node); }

Type* Checker::getTypeFromTypeNodeWorker(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::AnyKeyword:
    case ast::Kind::JSDocAllType:
      return anyType_;
    case ast::Kind::JSDocNonNullableType:
      return getTypeFromTypeNode(node->type());
    case ast::Kind::JSDocNullableType: {
      Type* t = getTypeFromTypeNode(node->type());
      return strictNullChecks_ ? getNullableType(t, TypeFlags::Null) : t;
    }
    case ast::Kind::JSDocVariadicType:
      return createArrayType(getTypeFromTypeNode(node->asJSDocVariadicType()->type));
    case ast::Kind::JSDocOptionalType:
      return addOptionality(getTypeFromTypeNode(node->type()));
    case ast::Kind::UnknownKeyword:
      return unknownType_;
    case ast::Kind::StringKeyword:
      return stringType_;
    case ast::Kind::NumberKeyword:
      return numberType_;
    case ast::Kind::BigIntKeyword:
      return bigintType_;
    case ast::Kind::BooleanKeyword:
      return booleanType_;
    case ast::Kind::SymbolKeyword:
      return esSymbolType_;
    case ast::Kind::VoidKeyword:
      return voidType_;
    case ast::Kind::UndefinedKeyword:
      return undefinedType_;
    case ast::Kind::NullKeyword:
      return nullType_;
    case ast::Kind::NeverKeyword:
      return neverType_;
    case ast::Kind::ObjectKeyword:
      return nonPrimitiveType_;
    case ast::Kind::IntrinsicKeyword:
      return intrinsicMarkerType_;
    case ast::Kind::ThisType:
    case ast::Kind::ThisKeyword:
      recordNotPorted("getTypeFromThisTypeNode");
      return errorType_;
    case ast::Kind::LiteralType:
      return getTypeFromLiteralTypeNode(node);
    case ast::Kind::TypeReference:
    case ast::Kind::ExpressionWithTypeArguments:
      return getTypeFromTypeReference(node);
    case ast::Kind::TypePredicate:
      return node->asTypePredicateNode()->assertsModifier != nullptr ? voidType_ : booleanType_;
    case ast::Kind::TypeQuery:
      recordNotPorted("getTypeFromTypeQueryNode");
      return errorType_;
    case ast::Kind::ArrayType:
    case ast::Kind::TupleType:
      recordNotPorted("getTypeFromArrayOrTupleTypeNode");
      return errorType_;
    case ast::Kind::OptionalType:
      recordNotPorted("getTypeFromOptionalTypeNode");
      return errorType_;
    case ast::Kind::UnionType:
      return getTypeFromUnionTypeNode(node);
    case ast::Kind::IntersectionType:
      recordNotPorted("getTypeFromIntersectionTypeNode");
      return errorType_;
    case ast::Kind::NamedTupleMember:
      recordNotPorted("getTypeFromNamedTupleTypeNode");
      return errorType_;
    case ast::Kind::ParenthesizedType:
      return getTypeFromTypeNode(node->type());
    case ast::Kind::RestType:
      recordNotPorted("getTypeFromRestTypeNode");
      return errorType_;
    case ast::Kind::FunctionType:
    case ast::Kind::ConstructorType:
    case ast::Kind::TypeLiteral:
      recordNotPorted("getTypeFromTypeLiteralOrFunctionOrConstructorTypeNode");
      return errorType_;
    case ast::Kind::TypeOperator:
      recordNotPorted("getTypeFromTypeOperatorNode");
      return errorType_;
    case ast::Kind::IndexedAccessType:
      recordNotPorted("getTypeFromIndexedAccessTypeNode");
      return errorType_;
    case ast::Kind::TemplateLiteralType:
      recordNotPorted("getTypeFromTemplateTypeNode");
      return errorType_;
    case ast::Kind::MappedType:
      recordNotPorted("getTypeFromMappedTypeNode");
      return errorType_;
    case ast::Kind::ConditionalType:
      recordNotPorted("getTypeFromConditionalTypeNode");
      return errorType_;
    case ast::Kind::InferType:
      recordNotPorted("getTypeFromInferTypeNode");
      return errorType_;
    case ast::Kind::ImportType:
      recordNotPorted("getTypeFromImportTypeNode");
      return errorType_;
    case ast::Kind::Identifier:
    case ast::Kind::QualifiedName:
    case ast::Kind::PropertyAccessExpression:
      recordNotPorted("getTypeFromTypeNode:entityName");
      return errorType_;
    default:
      return errorType_;
  }
}

Type* Checker::getTypeFromLiteralTypeNode(ast::Node* node) {
  if (node->asLiteralTypeNode()->literal->kind == ast::Kind::NullKeyword) {
    return nullType_;
  }
  TypeNodeLinks* links = typeNodeLinks_.get(node);
  if (links->resolvedType == nullptr) {
    links->resolvedType = getRegularTypeOfLiteralType(checkExpression(node->asLiteralTypeNode()->literal));
  }
  return links->resolvedType;
}

Type* Checker::getTypeFromTypeReference(ast::Node* node) {
  TypeNodeLinks* links = typeNodeLinks_.get(node);
  if (links->resolvedType == nullptr) {
    if (ast::isConstTypeReference(node) && ast::isAssertionExpression(node->parent)) {
      links->resolvedType = checkExpressionCached(node->parent->expression());
    } else if (core::hasFlag(node->flags, ast::NodeFlags::JSDoc)) {
      recordNotPorted("getIntendedTypeFromJSDocTypeReference");
      links->resolvedType = errorType_;
    } else {
      links->resolvedType = getTypeReferenceType(node, getSymbolFromTypeReference(node));
    }
  }
  return links->resolvedType;
}

ast::Symbol* Checker::getSymbolFromTypeReference(ast::Node* node) {
  SymbolNodeLinks* links = symbolNodeLinks_.get(node);
  if (links->resolvedSymbol == nullptr) {
    links->resolvedSymbol = resolveTypeReferenceName(node, ast::SymbolFlags::Type, false /*ignoreErrors*/);
  }
  return links->resolvedSymbol;
}

ast::Symbol* Checker::resolveTypeReferenceName(ast::Node* typeReference, ast::SymbolFlags meaning, bool ignoreErrors) {
  ast::Node* name = getTypeReferenceName(typeReference);
  if (name == nullptr) {
    return unknownSymbol_;
  }
  ast::Symbol* symbol = resolveEntityName(name, meaning, ignoreErrors, false /*dontResolveAlias*/, nullptr);
  if (symbol != nullptr && symbol != unknownSymbol_) {
    return symbol;
  }
  if (ignoreErrors) {
    return unknownSymbol_;
  }
  return getUnresolvedSymbolForEntityName(name);
}

ast::Symbol* Checker::getUnresolvedSymbolForEntityName(ast::Node* name) {
  ast::Node* identifier = nullptr;
  switch (name->kind) {
    case ast::Kind::QualifiedName:
      identifier = name->asQualifiedName()->right;
      break;
    case ast::Kind::PropertyAccessExpression:
      identifier = name->name();
      break;
    default:
      identifier = name;
      break;
  }
  std::string_view text = identifier->text();
  if (!text.empty()) {
    ast::Symbol* parentSymbol = nullptr;
    switch (name->kind) {
      case ast::Kind::QualifiedName:
        parentSymbol = getUnresolvedSymbolForEntityName(name->asQualifiedName()->left);
        break;
      case ast::Kind::PropertyAccessExpression:
        parentSymbol = getUnresolvedSymbolForEntityName(name->expression());
        break;
      default:
        break;
    }
    std::string path =
        parentSymbol != nullptr ? getSymbolPath(parentSymbol) + "." + std::string(text) : std::string(text);
    if (auto it = unresolvedSymbols_.find(path); it != unresolvedSymbols_.end()) {
      return it->second;
    }
    ast::Symbol* result = newSymbolEx(ast::SymbolFlags::TypeAlias, text, ast::CheckFlags::Unresolved);
    unresolvedSymbols_[std::move(path)] = result;
    result->setParent(parentSymbol);
    typeAliasLinks_.get(result)->declaredType = unresolvedType_;
    return result;
  }
  return unknownSymbol_;
}

Type* Checker::getTypeReferenceType(ast::Node* node, ast::Symbol* symbol) {
  if (symbol == unknownSymbol_) {
    return errorType_;
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class | ast::SymbolFlags::Interface)) {
    return getTypeFromClassOrInterfaceReference(node, symbol);
  }
  if (core::hasFlag(symbol->flags(), ast::SymbolFlags::TypeAlias)) {
    if (core::hasFlag(symbol->checkFlags(), ast::CheckFlags::Unresolved)) {
      return unresolvedType_;
    }
    recordNotPorted("getTypeFromTypeAliasReference");
    return errorType_;
  }
  Type* res = tryGetDeclaredTypeOfSymbol(symbol);
  if (res != nullptr && checkNoTypeArguments(node, symbol)) {
    return getRegularTypeOfLiteralType(res);
  }
  return errorType_;
}

Type* Checker::getTypeFromClassOrInterfaceReference(ast::Node* node, ast::Symbol* symbol) {
  Type* t = getDeclaredTypeOfClassOrInterface(getMergedSymbol(symbol));
  InterfaceType* d = t->asInterfaceType();
  auto typeParameters = d->localTypeParameters();
  if (!typeParameters.empty()) {
    recordNotPorted("getTypeFromClassOrInterfaceReference:generic");
    return errorType_;
  }
  if (checkNoTypeArguments(node, symbol)) {
    return t;
  }
  return errorType_;
}

bool Checker::checkNoTypeArguments(ast::Node* node, ast::Symbol* symbol) {
  if (!node->typeArguments().empty()) {
    std::string typeName = symbol != nullptr ? symbolToString(symbol)
                                             : scanner::declarationNameToString(node->asTypeReferenceNode()->typeName);
    error(node, diagnostics::Type_0_is_not_generic, {std::move(typeName)});
    return false;
  }
  return true;
}

Type* Checker::getTypeFromUnionTypeNode(ast::Node* node) {
  TypeNodeLinks* links = typeNodeLinks_.get(node);
  if (links->resolvedType == nullptr) {
    auto typeNodes = node->asUnionTypeNode()->types->nodes;
    std::vector<Type*> types;
    types.reserve(typeNodes.size());
    for (ast::Node* tn : typeNodes) {
      types.push_back(getTypeFromTypeNode(tn));
    }
    links->resolvedType = getUnionTypeEx(types, UnionReduction::Literal, nullptr /*alias*/, nullptr /*origin*/);
  }
  return links->resolvedType;
}

Type* Checker::newType(TypeFlags flags, ObjectFlags objectFlags, Type* t, TypeKind kind) {
  typeCount_++;
  t->flags = flags;
  t->objectFlags = objectFlags & ~(ObjectFlags::CouldContainTypeVariablesComputed |
                                   ObjectFlags::CouldContainTypeVariables | ObjectFlags::MembersResolved);
  t->id = typeCount_;
  t->kind = kind;
  return t;
}

Type* Checker::newIntrinsicType(TypeFlags flags, std::string_view intrinsicName) {
  return newIntrinsicTypeEx(flags, intrinsicName, ObjectFlags::None);
}

Type* Checker::newIntrinsicTypeEx(TypeFlags flags, std::string_view intrinsicName, ObjectFlags objectFlags) {
  IntrinsicType* data = arena_.make<IntrinsicType>();
  data->intrinsicName = intrinsicName;
  return newType(flags, objectFlags, data->asType(), TypeKind::Intrinsic);
}

Type* Checker::createWideningType(Type* nonWideningType) {
  if (strictNullChecks_) {
    return nonWideningType;
  }
  Type* t = newIntrinsicType(nonWideningType->flags, nonWideningType->asIntrinsicType()->intrinsicName);
  t->objectFlags |= ObjectFlags::ContainsWideningType;
  return t;
}

Type* Checker::createUnknownUnionType() {
  if (strictNullChecks_) {
    std::array<Type*, 3> parts = {undefinedType_, nullType_, unknownEmptyObjectType_};
    return getUnionType(parts);
  }
  return unknownType_;
}

Type* Checker::newLiteralType(TypeFlags flags, LiteralValue value, Type* regularType) {
  LiteralType* data = arena_.make<LiteralType>();
  data->value = value;
  Type* t = newType(flags, ObjectFlags::None, data->asType(), TypeKind::Literal);
  data->regularType = regularType != nullptr ? regularType : t;
  return t;
}

Type* Checker::newObjectType(ObjectFlags objectFlags, ast::Symbol* symbol) {
  Type* t = nullptr;
  TypeKind kind = TypeKind::Object;
  if (core::hasFlag(objectFlags, ObjectFlags::ClassOrInterface)) {
    t = arena_.make<InterfaceType>()->asType();
    kind = TypeKind::Interface;
  } else if (core::hasFlag(objectFlags, ObjectFlags::Tuple)) {
    t = arena_.make<TupleType>()->asType();
    kind = TypeKind::Tuple;
  } else if (core::hasFlag(objectFlags, ObjectFlags::Reference)) {
    t = arena_.make<TypeReference>()->asType();
    kind = TypeKind::TypeReference;
  } else if (core::hasFlag(objectFlags, ObjectFlags::Mapped)) {
    t = arena_.make<MappedType>()->asType();
    kind = TypeKind::Mapped;
  } else if (core::hasFlag(objectFlags, ObjectFlags::ReverseMapped)) {
    t = arena_.make<ReverseMappedType>()->asType();
    kind = TypeKind::ReverseMapped;
  } else if (core::hasFlag(objectFlags, ObjectFlags::EvolvingArray)) {
    t = arena_.make<EvolvingArrayType>()->asType();
    kind = TypeKind::EvolvingArray;
  } else if (core::hasFlag(objectFlags, ObjectFlags::InstantiationExpressionType)) {
    t = arena_.make<InstantiationExpressionType>()->asType();
    kind = TypeKind::InstantiationExpression;
  } else if (core::hasFlag(objectFlags, ObjectFlags::Anonymous)) {
    t = arena_.make<ObjectType>()->asType();
    kind = TypeKind::Object;
  } else {
    core::fatal("Unhandled case in newObjectType");
  }
  newType(TypeFlags::Object, objectFlags, t, kind);
  t->symbol = symbol;
  return t;
}

Type* Checker::newAnonymousType(ast::Symbol* symbol, ast::SymbolTable* members,
                                std::span<Signature* const> callSignatures,
                                std::span<Signature* const> constructSignatures,
                                std::span<IndexInfo* const> indexInfos) {
  Type* t = newObjectType(ObjectFlags::Anonymous, symbol);
  setStructuredTypeMembers(t, members, callSignatures, constructSignatures, indexInfos);
  return t;
}

Type* Checker::createTypeReference(Type* target, std::span<Type* const> typeArguments) {
  return createTypeReferenceEx(target, typeArguments, ObjectFlags::None);
}

Type* Checker::createTypeReferenceEx(Type* target, std::span<Type* const> typeArguments, ObjectFlags objectFlags) {
  CacheHashKey id = getTypeListKey(typeArguments);
  InterfaceType* intf = target->asInterfaceType();
  InstantiationMap& inst = ensureInstantiations(intf);
  if (auto it = inst.find(id); it != inst.end()) {
    return it->second;
  }
  Type* t =
      newObjectType(ObjectFlags::Reference | objectFlags | getPropagatingFlagsOfTypes(typeArguments, TypeFlags::None),
                    target->symbol);
  TypeReference* d = t->asTypeReference();
  d->target = target;
  setResolvedTypeArguments(d, arena_.copyArray(typeArguments));
  inst[id] = t;
  return t;
}

void Checker::setStructuredTypeMembers(Type* t, ast::SymbolTable* members, std::span<Signature* const> callSignatures,
                                       std::span<Signature* const> constructSignatures,
                                       std::span<IndexInfo* const> indexInfos) {
  t->objectFlags |= ObjectFlags::MembersResolved;
  StructuredType* data = t->asStructuredType();
  setStructuredMembers(data, members);
  setStructuredProperties(data, getNamedMembers(members));
  setStructuredTypeSignatures(data, callSignatures, constructSignatures, indexInfos);
}

void Checker::setStructuredTypeSignatures(StructuredType* data, std::span<Signature* const> callSignatures,
                                          std::span<Signature* const> constructSignatures,
                                          std::span<IndexInfo* const> indexInfos) {
  if (structuredExtra(data) == nullptr && callSignatures.empty() && constructSignatures.empty() && indexInfos.empty()) {
    return;
  }
  StructuredTypeExtra* extra = ensureStructuredExtra(data);
  if (!callSignatures.empty()) {
    if (!constructSignatures.empty()) {
      std::vector<Signature*> combined;
      combined.reserve(callSignatures.size() + constructSignatures.size());
      combined.insert(combined.end(), callSignatures.begin(), callSignatures.end());
      combined.insert(combined.end(), constructSignatures.begin(), constructSignatures.end());
      extra->signatures = arena_.copyArray<Signature*>(combined);
    } else {
      extra->signatures = arena_.copyArray(callSignatures);
    }
    extra->callSignatureCount = static_cast<int32_t>(callSignatures.size());
  } else {
    extra->signatures =
        constructSignatures.empty() ? std::span<Signature* const>{} : arena_.copyArray(constructSignatures);
    extra->callSignatureCount = 0;
  }
  extra->indexInfos = indexInfos.empty() ? std::span<IndexInfo* const>{} : arena_.copyArray(indexInfos);
}

Type* Checker::newTypeParameter(ast::Symbol* symbol) {
  Type* t = newType(TypeFlags::TypeParameter, ObjectFlags::None, arena_.make<TypeParameter>()->asType(),
                    TypeKind::TypeParameter);
  t->symbol = symbol;
  return t;
}

ObjectFlags Checker::getPropagatingFlagsOfTypes(std::span<Type* const> types, TypeFlags excludeKinds) {
  ObjectFlags result = ObjectFlags::None;
  for (const Type* t : types) {
    if (!core::hasFlag(t->flags, excludeKinds)) {
      result |= t->objectFlags;
    }
  }
  return result & ObjectFlags::PropagatingFlags;
}

Type* Checker::newUnionType(ObjectFlags objectFlags, std::span<Type* const> types) {
  UnionType* data = arena_.make<UnionType>();
  data->types = arena_.copyArray(types);
  return newType(TypeFlags::Union, objectFlags, data->asType(), TypeKind::Union);
}

Type* Checker::newIntersectionType(ObjectFlags objectFlags, std::span<Type* const> types) {
  IntersectionType* data = arena_.make<IntersectionType>();
  data->types = arena_.copyArray(types);
  return newType(TypeFlags::Intersection, objectFlags, data->asType(), TypeKind::Intersection);
}

Type* Checker::newTemplateLiteralType(std::span<std::string_view const> texts, std::span<Type* const> types) {
  TemplateLiteralType* data = arena_.make<TemplateLiteralType>();
  std::span<std::string_view> copiedTexts = arena_.makeArray<std::string_view>(texts.size());
  for (size_t i = 0; i < texts.size(); ++i) {
    copiedTexts[i] = arena_.copyString(texts[i]);
  }
  data->texts = copiedTexts;
  data->types = arena_.copyArray(types);
  return newType(TypeFlags::TemplateLiteral, ObjectFlags::None, data->asType(), TypeKind::TemplateLiteral);
}

Signature* Checker::newSignature(SignatureFlags flags, ast::Node* declaration, std::span<Type* const> typeParameters,
                                 ast::Symbol* thisParameter, std::span<ast::Symbol* const> parameters,
                                 Type* resolvedReturnType, TypePredicate* resolvedTypePredicate,
                                 int32_t minArgumentCount) {
  signatureCount_++;
  Signature* sig = arena_.make<Signature>();
  sig->id = signatureCount_;
  sig->flags = flags;
  sig->declaration = declaration;
  setSignatureTypeParameters(sig, typeParameters);
  sig->parameters = arena_.copyArray(parameters);
  setSignatureThisParameter(sig, thisParameter);
  sig->resolvedReturnType = resolvedReturnType;
  setSignatureResolvedTypePredicate(sig, resolvedTypePredicate);
  sig->minArgumentCount = minArgumentCount;
  sig->resolvedMinArgumentCount = -1;
  return sig;
}

Type* Checker::getRegularTypeOfLiteralType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Freshable)) {
    return t->asLiteralType()->regularType;
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    UnionType* u = t->asUnionType();
    if (unionRegularType(u) == nullptr) {
      setUnionRegularType(u, mapType(t, [this](Type* m) { return getRegularTypeOfLiteralType(m); }));
    }
    return unionRegularType(u);
  }
  return t;
}

Type* Checker::getFreshTypeOfLiteralType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Freshable)) {
    LiteralType* d = t->asLiteralType();
    if (d->freshType == nullptr) {
      Type* f = newLiteralType(t->flags, d->value, t);
      f->symbol = t->symbol;
      f->asLiteralType()->freshType = f;
      d->freshType = f;
    }
    return d->freshType;
  }
  return t;
}

Type* Checker::getStringLiteralType(std::string_view value) {
  if (auto it = stringLiteralTypes_.find(value); it != stringLiteralTypes_.end()) {
    return it->second;
  }
  std::string_view owned = arena_.copyString(value);
  Type* t = newLiteralType(TypeFlags::StringLiteral, owned, nullptr);
  stringLiteralTypes_[owned] = t;
  return t;
}

Type* Checker::getNumberLiteralType(jsnum::Number value) {
  if (value.isNaN()) {
    if (nanType_ == nullptr) {
      nanType_ = newLiteralType(TypeFlags::NumberLiteral, value, nullptr);
    }
    return nanType_;
  }
  if (auto it = numberLiteralTypes_.find(value); it != numberLiteralTypes_.end()) {
    return it->second;
  }
  Type* t = newLiteralType(TypeFlags::NumberLiteral, value, nullptr);
  numberLiteralTypes_[value] = t;
  return t;
}

Type* Checker::getBigIntLiteralType(BigIntValue value) {
  if (auto it = bigintLiteralTypes_.find(value); it != bigintLiteralTypes_.end()) {
    return it->second;
  }
  BigIntValue owned{value.negative, arena_.copyString(value.base10Value)};
  Type* t = newLiteralType(TypeFlags::BigIntLiteral, owned, nullptr);
  bigintLiteralTypes_[owned] = t;
  return t;
}

Type* Checker::getBaseTypeOfLiteralType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::EnumLike)) {
    recordNotPorted("getBaseTypeOfEnumLikeType");
    return t;
  }
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral | TypeFlags::TemplateLiteral | TypeFlags::StringMapping)) {
    return stringType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::NumberLiteral)) {
    return numberType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::BigIntLiteral)) {
    return bigintType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::BooleanLiteral)) {
    return booleanType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    return getBaseTypeOfLiteralTypeUnion(t);
  }
  return t;
}

Type* Checker::getBaseTypeOfLiteralTypeForComparison(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral | TypeFlags::TemplateLiteral | TypeFlags::StringMapping)) {
    return stringType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::NumberLiteral | TypeFlags::Enum)) {
    return numberType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::BigIntLiteral)) {
    return bigintType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::BooleanLiteral)) {
    return booleanType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    return mapType(t, [this](Type* m) { return getBaseTypeOfLiteralTypeForComparison(m); });
  }
  return t;
}

Type* Checker::getBaseTypeOfLiteralTypeUnion(Type* t) {
  CachedTypeKey key{CachedTypeKind::LiteralUnionBaseType, t->id};
  if (auto it = cachedTypes_.find(key); it != cachedTypes_.end()) {
    return it->second;
  }
  Type* result = mapType(t, [this](Type* m) { return getBaseTypeOfLiteralType(m); });
  cachedTypes_[key] = result;
  return result;
}

Type* Checker::getWidenedLiteralType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::EnumLike) && isFreshLiteralType(t)) {
    recordNotPorted("getBaseTypeOfEnumLikeType");
    return t;
  }
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral) && isFreshLiteralType(t)) {
    return stringType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::NumberLiteral) && isFreshLiteralType(t)) {
    return numberType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::BigIntLiteral) && isFreshLiteralType(t)) {
    return bigintType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::BooleanLiteral) && isFreshLiteralType(t)) {
    return booleanType_;
  }
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    return mapType(t, [this](Type* m) { return getWidenedLiteralType(m); });
  }
  return t;
}

Type* Checker::getUnionType(std::span<Type* const> types) {
  return getUnionTypeEx(types, UnionReduction::Literal, nullptr, nullptr);
}

Type* Checker::getUnionTypeEx(std::span<Type* const> types, UnionReduction unionReduction, TypeAlias* alias,
                              Type* origin) {
  if (types.empty()) {
    return neverType_;
  }
  if (types.size() == 1) {
    return types[0];
  }
  if (types.size() == 2 && origin == nullptr &&
      (core::hasFlag(types[0]->flags, TypeFlags::Union) || core::hasFlag(types[1]->flags, TypeFlags::Union))) {
    TypeId id1 = types[0]->id;
    TypeId id2 = types[1]->id;
    if (id1 > id2) {
      std::swap(id1, id2);
    }
    UnionOfUnionKey key{id1, id2, unionReduction, getAliasKey(alias)};
    if (auto it = unionOfUnionTypes_.find(key); it != unionOfUnionTypes_.end()) {
      return it->second;
    }
    Type* t = getUnionTypeWorker(types, unionReduction, alias, nullptr);
    unionOfUnionTypes_[key] = t;
    return t;
  }
  return getUnionTypeWorker(types, unionReduction, alias, origin);
}

Type* Checker::getUnionTypeWorker(std::span<Type* const> types, UnionReduction unionReduction, TypeAlias* alias,
                                  Type* origin) {
  auto [typeSet, includes] = addTypesToUnion(types);
  if (unionReduction != UnionReduction::None) {
    if (core::hasFlag(includes, TypeFlags::AnyOrUnknown)) {
      if (core::hasFlag(includes, TypeFlags::Any)) {
        if (core::hasFlag(includes, TypeFlags::IncludesWildcard)) {
          return wildcardType_;
        }
        if (core::hasFlag(includes, TypeFlags::IncludesError)) {
          return errorType_;
        }
        return anyType_;
      }
      return unknownType_;
    }
    if (core::hasFlag(includes, TypeFlags::Undefined)) {
      if (typeSet.size() >= 2 && typeSet[0] == undefinedType_ && typeSet[1] == missingType_) {
        typeSet.erase(typeSet.begin() + 1);
      }
    }
    if (core::hasFlag(includes, TypeFlags::Enum | TypeFlags::Literal | TypeFlags::UniqueESSymbol |
                                    TypeFlags::TemplateLiteral | TypeFlags::StringMapping) ||
        (core::hasFlag(includes, TypeFlags::Void) && core::hasFlag(includes, TypeFlags::Undefined))) {
      removeRedundantLiteralTypes(typeSet, includes, unionReduction == UnionReduction::Subtype);
    }
    if (core::hasFlag(includes, TypeFlags::StringLiteral) &&
        core::hasFlag(includes, TypeFlags::TemplateLiteral | TypeFlags::StringMapping)) {
      recordNotPorted("removeStringLiteralsMatchedByTemplateLiterals");
    }
    if (core::hasFlag(includes, TypeFlags::IncludesConstrainedTypeVariable)) {
      recordNotPorted("removeConstrainedTypeVariables");
    }
    if (unionReduction == UnionReduction::Subtype && typeSet.size() >= 2) {
      bool hasObjectTypes = core::hasFlag(includes, TypeFlags::Object);
      bool hasStructuredOrInstantiable = std::ranges::any_of(
          typeSet, [](const Type* m) { return core::hasFlag(m->flags, TypeFlags::StructuredOrInstantiable); });
      if (hasObjectTypes || hasStructuredOrInstantiable) {
        bool onlyCanonicalEmptyObjects = std::ranges::all_of(typeSet, [this](const Type* m) {
          if (core::hasFlag(m->flags, TypeFlags::Object)) {
            return m == emptyObjectType_ || m == emptyTypeLiteralType_ || m == unknownEmptyObjectType_;
          }
          return !core::hasFlag(m->flags, TypeFlags::StructuredOrInstantiable);
        });
        if (onlyCanonicalEmptyObjects) {
          for (size_t i = typeSet.size(); i > 0; --i) {
            Type* source = typeSet[i - 1];
            for (Type* target : typeSet) {
              if (source != target && isTypeRelatedTo(source, target, &strictSubtypeRelation_)) {
                typeSet.erase(typeSet.begin() + static_cast<ptrdiff_t>(i - 1));
                break;
              }
            }
          }
        } else {
          recordNotPorted("removeSubtypes");
        }
      }
    }
    if (typeSet.empty()) {
      if (core::hasFlag(includes, TypeFlags::Null)) {
        return core::hasFlag(includes, TypeFlags::IncludesNonWideningType) ? nullType_ : nullWideningType_;
      }
      if (core::hasFlag(includes, TypeFlags::Undefined)) {
        return core::hasFlag(includes, TypeFlags::IncludesNonWideningType) ? undefinedType_ : undefinedWideningType_;
      }
      return neverType_;
    }
  }
  if (origin == nullptr && core::hasFlag(includes, TypeFlags::Union)) {
    std::vector<Type*> namedUnions = addNamedUnions({}, types);
    ankerl::unordered_dense::set<Type*> namedTypes;
    for (Type* u : namedUnions) {
      for (Type* member : u->types()) {
        namedTypes.insert(member);
      }
    }
    std::vector<Type*> reducedTypes;
    for (Type* member : typeSet) {
      if (!namedTypes.contains(member)) {
        reducedTypes.push_back(member);
      }
    }
    if (alias == nullptr && namedUnions.size() == 1 && reducedTypes.empty()) {
      return namedUnions[0];
    }
    size_t namedTypesCount = 0;
    for (Type* u : namedUnions) {
      namedTypesCount += u->types().size();
    }
    if (namedTypesCount + reducedTypes.size() == typeSet.size()) {
      for (Type* u : namedUnions) {
        insertType(reducedTypes, u);
      }
      origin = newUnionType(ObjectFlags::None, reducedTypes);
    }
  }
  ObjectFlags objectFlags =
      (core::hasFlag(includes, TypeFlags::NotPrimitiveUnion) ? ObjectFlags::None : ObjectFlags::PrimitiveUnion) |
      (core::hasFlag(includes, TypeFlags::Intersection) ? ObjectFlags::ContainsIntersections : ObjectFlags::None);
  return getUnionTypeFromSortedList(typeSet, objectFlags, alias, origin);
}

Type* Checker::getUnionTypeFromSortedList(std::span<Type* const> types, ObjectFlags precomputedObjectFlags,
                                          TypeAlias* alias, Type* origin) {
  if (types.empty()) {
    return neverType_;
  }
  if (types.size() == 1) {
    return types[0];
  }
  CacheHashKey key = getUnionKey(types, origin, alias);
  if (auto it = unionTypes_.find(key); it != unionTypes_.end()) {
    return it->second;
  }
  Type* t = newUnionType(precomputedObjectFlags | getPropagatingFlagsOfTypes(types, TypeFlags::Nullable), types);
  t->asUnionType()->origin = origin;
  t->alias = alias;
  if (types.size() == 2 && core::hasFlag(types[0]->flags, TypeFlags::BooleanLiteral) &&
      core::hasFlag(types[1]->flags, TypeFlags::BooleanLiteral)) {
    t->flags |= TypeFlags::Boolean;
  }
  unionTypes_[key] = t;
  return t;
}

std::pair<std::vector<Type*>, TypeFlags> Checker::addTypesToUnion(std::span<Type* const> sourceTypes) {
  std::vector<Type*> types;
  types.reserve(sourceTypes.size());
  TypeFlags includes = TypeFlags::None;

  auto addType = [&](Type* t) {
    TypeFlags flags = t->flags;
    if (core::hasFlag(flags, TypeFlags::Never)) {
      return;
    }
    includes |= flags & TypeFlags::IncludesMask;
    if (core::hasFlag(flags, TypeFlags::Instantiable)) {
      includes |= TypeFlags::IncludesInstantiable;
    }
    if (core::hasFlag(flags, TypeFlags::Intersection) &&
        core::hasFlag(t->objectFlags, ObjectFlags::IsConstrainedTypeVariable)) {
      includes |= TypeFlags::IncludesConstrainedTypeVariable;
    }
    if (t == wildcardType_) {
      includes |= TypeFlags::IncludesWildcard;
    }
    if (isErrorType(t)) {
      includes |= TypeFlags::IncludesError;
    }
    if (!strictNullChecks_ && core::hasFlag(flags, TypeFlags::Nullable)) {
      if (!core::hasFlag(t->objectFlags, ObjectFlags::ContainsWideningType)) {
        includes |= TypeFlags::IncludesNonWideningType;
      }
      return;
    }
    types.push_back(t);
  };

  Type* lastType = nullptr;
  for (Type* t : sourceTypes) {
    if (t != lastType) {
      if (core::hasFlag(t->flags, TypeFlags::Union)) {
        UnionType* u = t->asUnionType();
        if (t->alias != nullptr || u->origin != nullptr) {
          includes |= TypeFlags::Union;
        }
        for (Type* s : u->types) {
          addType(s);
        }
      } else {
        addType(t);
      }
      lastType = t;
    }
  }
  if (types.size() >= 2) {
    std::stable_sort(types.begin(), types.end(), [this](Type* a, Type* b) { return compareTypes(a, b) < 0; });
    size_t unique = 1;
    for (size_t i = 1; i < types.size(); ++i) {
      if (types[i] != types[unique - 1]) {
        types[unique++] = types[i];
      }
    }
    types.resize(unique);
  }
  return {std::move(types), includes};
}

std::vector<Type*> Checker::addNamedUnions(std::vector<Type*> namedUnions, std::span<Type* const> types) {
  for (Type* t : types) {
    if (core::hasFlag(t->flags, TypeFlags::Union)) {
      UnionType* u = t->asUnionType();
      if (t->alias != nullptr || (u->origin != nullptr && !core::hasFlag(u->origin->flags, TypeFlags::Union))) {
        if (std::ranges::find(namedUnions, t) == namedUnions.end()) {
          namedUnions.push_back(t);
        }
      } else if (u->origin != nullptr && core::hasFlag(u->origin->flags, TypeFlags::Union)) {
        namedUnions = addNamedUnions(std::move(namedUnions), u->origin->types());
      }
    }
  }
  return namedUnions;
}

void Checker::removeRedundantLiteralTypes(std::vector<Type*>& types, TypeFlags includes, bool reduceVoidUndefined) {
  for (size_t i = types.size(); i > 0;) {
    --i;
    Type* t = types[i];
    TypeFlags flags = t->flags;
    bool remove =
        (core::hasFlag(flags, TypeFlags::StringLiteral | TypeFlags::TemplateLiteral | TypeFlags::StringMapping) &&
         core::hasFlag(includes, TypeFlags::String)) ||
        (core::hasFlag(flags, TypeFlags::NumberLiteral) && core::hasFlag(includes, TypeFlags::Number)) ||
        (core::hasFlag(flags, TypeFlags::BigIntLiteral) && core::hasFlag(includes, TypeFlags::BigInt)) ||
        (core::hasFlag(flags, TypeFlags::UniqueESSymbol) && core::hasFlag(includes, TypeFlags::ESSymbol)) ||
        (reduceVoidUndefined && core::hasFlag(flags, TypeFlags::Undefined) &&
         core::hasFlag(includes, TypeFlags::Void)) ||
        (isFreshLiteralType(t) && containsType(types, t->asLiteralType()->regularType));
    if (remove) {
      types.erase(types.begin() + static_cast<ptrdiff_t>(i));
    }
  }
}

bool Checker::isPatternLiteralPlaceholderType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Intersection)) {
    bool seenPlaceholder = false;
    for (Type* s : t->types()) {
      if (core::hasFlag(s->flags, TypeFlags::Literal | TypeFlags::Nullable) || isPatternLiteralPlaceholderType(s)) {
        seenPlaceholder = true;
      } else if (!core::hasFlag(s->flags, TypeFlags::Object)) {
        return false;
      }
    }
    return seenPlaceholder;
  }
  return core::hasFlag(t->flags, TypeFlags::Any | TypeFlags::String | TypeFlags::Number | TypeFlags::BigInt) ||
         isPatternLiteralType(t);
}

bool Checker::isPatternLiteralType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::TemplateLiteral)) {
    return std::ranges::all_of(t->asTemplateLiteralType()->types,
                               [this](Type* sub) { return isPatternLiteralPlaceholderType(sub); });
  }
  if (core::hasFlag(t->flags, TypeFlags::StringMapping)) {
    return isPatternLiteralPlaceholderType(t->target());
  }
  return false;
}

bool Checker::isTypeAssignableToKind(Type* source, TypeFlags kind) {
  return isTypeAssignableToKindEx(source, kind, false /*strict*/);
}

bool Checker::isTypeAssignableToKindEx(Type* source, TypeFlags kind, bool strict) {
  if (core::hasFlag(source->flags, kind)) {
    return true;
  }
  if (strict && core::hasFlag(source->flags,
                              TypeFlags::AnyOrUnknown | TypeFlags::Void | TypeFlags::Undefined | TypeFlags::Null)) {
    return false;
  }
  return (core::hasFlag(kind, TypeFlags::NumberLike) && isTypeAssignableTo(source, numberType_)) ||
         (core::hasFlag(kind, TypeFlags::BigIntLike) && isTypeAssignableTo(source, bigintType_)) ||
         (core::hasFlag(kind, TypeFlags::StringLike) && isTypeAssignableTo(source, stringType_)) ||
         (core::hasFlag(kind, TypeFlags::BooleanLike) && isTypeAssignableTo(source, booleanType_)) ||
         (core::hasFlag(kind, TypeFlags::Void) && isTypeAssignableTo(source, voidType_)) ||
         (core::hasFlag(kind, TypeFlags::Never) && isTypeAssignableTo(source, neverType_)) ||
         (core::hasFlag(kind, TypeFlags::Null) && isTypeAssignableTo(source, nullType_)) ||
         (core::hasFlag(kind, TypeFlags::Undefined) && isTypeAssignableTo(source, undefinedType_)) ||
         (core::hasFlag(kind, TypeFlags::ESSymbol) && isTypeAssignableTo(source, esSymbolType_)) ||
         (core::hasFlag(kind, TypeFlags::NonPrimitive) && isTypeAssignableTo(source, nonPrimitiveType_));
}

bool Checker::maybeTypeOfKind(Type* t, TypeFlags flags) {
  if (core::hasFlag(t->flags, flags)) {
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::UnionOrIntersection)) {
    return std::ranges::any_of(t->types(), [&](Type* m) { return maybeTypeOfKind(m, flags); });
  }
  return false;
}

bool Checker::maybeTypeOfKindConsideringBaseConstraint(Type* t, TypeFlags flags) {
  if (core::hasFlag(t->flags, TypeFlags::Instantiable)) {
    recordNotPorted("getBaseConstraintOfType");
  }
  return maybeTypeOfKind(t, flags);
}

Type* Checker::removeDefinitelyFalsyTypes(Type* t) {
  return strictNullChecks_ ? getTypeWithFacts(t, TypeFacts::Truthy) : t;
}

Type* Checker::extractDefinitelyFalsyTypes(Type* t) {
  return mapType(t, [this](Type* m) -> Type* {
    if (core::hasFlag(m->flags, TypeFlags::String)) {
      return emptyStringType_;
    }
    if (core::hasFlag(m->flags, TypeFlags::Number)) {
      return zeroType_;
    }
    if (core::hasFlag(m->flags, TypeFlags::BigInt)) {
      return zeroBigIntType_;
    }
    if (m == regularFalseType_ || m == falseType_ ||
        core::hasFlag(m->flags, TypeFlags::Void | TypeFlags::Undefined | TypeFlags::Null | TypeFlags::AnyOrUnknown) ||
        (core::hasFlag(m->flags, TypeFlags::StringLiteral) && getStringLiteralValue(m).empty()) ||
        (core::hasFlag(m->flags, TypeFlags::NumberLiteral) && getNumberLiteralValue(m) == jsnum::Number(0.0)) ||
        (core::hasFlag(m->flags, TypeFlags::BigIntLiteral) && isZeroBigInt(m))) {
      return m;
    }
    return neverType_;
  });
}

Type* Checker::getTemplateLiteralType(std::span<std::string_view const> texts, std::span<Type* const> types) {
  for (size_t i = 0; i < types.size(); ++i) {
    if (core::hasFlag(types[i]->flags, TypeFlags::Never | TypeFlags::Union)) {
      recordNotPorted("getTemplateLiteralType:unionDistribution");
      return errorType_;
    }
  }
  if (std::ranges::find(types, wildcardType_) != types.end()) {
    return wildcardType_;
  }
  std::vector<Type*> newTypes;
  std::vector<std::string> newTextsOwned;
  std::string sb(texts[0]);
  size_t textLength = 0;
  bool tooLarge = false;

  std::function<bool(std::span<std::string_view const>, std::span<Type* const>)> addSpans =
      [&](std::span<std::string_view const> curTexts, std::span<Type* const> curTypes) -> bool {
    for (size_t i = 0; i < curTypes.size(); ++i) {
      Type* t = curTypes[i];
      if (core::hasFlag(t->flags, TypeFlags::Literal | TypeFlags::Null | TypeFlags::Undefined)) {
        sb += getTemplateStringForType(t);
        sb += curTexts[i + 1];
      } else if (core::hasFlag(t->flags, TypeFlags::TemplateLiteral)) {
        TemplateLiteralType* tpl = t->asTemplateLiteralType();
        sb += tpl->texts[0];
        if (!addSpans(tpl->texts, tpl->types)) {
          return false;
        }
        sb += curTexts[i + 1];
      } else if (isGenericIndexType(t) || isPatternLiteralPlaceholderType(t)) {
        newTypes.push_back(t);
        newTextsOwned.push_back(stringutil::combineSurrogatePairs(sb));
        textLength += sb.size();
        sb.clear();
        sb += curTexts[i + 1];
      } else {
        return false;
      }
      if (textLength + sb.size() > maxTemplateLiteralTypeLength || newTypes.size() > maxTemplateLiteralTypeSpans) {
        tooLarge = true;
        return false;
      }
    }
    return true;
  };

  if (!addSpans(texts, types)) {
    if (tooLarge) {
      error(currentNode_, diagnostics::Type_instantiation_is_excessively_deep_and_possibly_infinite);
      return errorType_;
    }
    return stringType_;
  }
  if (newTypes.empty()) {
    return getStringLiteralType(stringutil::combineSurrogatePairs(sb));
  }
  newTextsOwned.push_back(stringutil::combineSurrogatePairs(sb));
  std::vector<std::string_view> newTexts;
  newTexts.reserve(newTextsOwned.size());
  for (const std::string& s : newTextsOwned) {
    newTexts.push_back(s);
  }
  if (std::ranges::all_of(newTexts, [](std::string_view s) { return s.empty(); })) {
    if (std::ranges::all_of(newTypes, [](const Type* t) { return core::hasFlag(t->flags, TypeFlags::String); })) {
      return stringType_;
    }
    if (newTypes.size() == 1 && isPatternLiteralType(newTypes[0])) {
      return newTypes[0];
    }
  }
  CacheHashKey key = getTemplateTypeKey(newTexts, newTypes);
  if (auto it = templateLiteralTypes_.find(key); it != templateLiteralTypes_.end()) {
    return it->second;
  }
  Type* t = newTemplateLiteralType(newTexts, newTypes);
  templateLiteralTypes_[key] = t;
  return t;
}

std::string Checker::getTemplateStringForType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::StringLiteral)) {
    return std::string(getStringLiteralValue(t));
  }
  if (core::hasFlag(t->flags, TypeFlags::NumberLiteral)) {
    return getNumberLiteralValue(t).toString();
  }
  if (core::hasFlag(t->flags, TypeFlags::BooleanLiteral)) {
    return std::get<bool>(t->asLiteralType()->value) ? "true" : "false";
  }
  if (core::hasFlag(t->flags, TypeFlags::BigIntLiteral)) {
    return getBigIntLiteralValue(t).toPseudoBigInt().toString();
  }
  if (core::hasFlag(t->flags, TypeFlags::Nullable)) {
    return std::string(t->asIntrinsicType()->intrinsicName);
  }
  return "";
}

Type* Checker::mapType(Type* t, const std::function<Type*(Type*)>& mapper) {
  if (core::hasFlag(t->flags, TypeFlags::Never)) {
    return t;
  }
  if (!core::hasFlag(t->flags, TypeFlags::Union)) {
    return mapper(t);
  }
  std::vector<Type*> mapped;
  auto members = t->types();
  mapped.reserve(members.size());
  for (Type* member : members) {
    Type* m = mapper(member);
    if (m != nullptr) {
      mapped.push_back(m);
    }
  }
  return getUnionType(mapped);
}

Type* Checker::filterType(Type* t, const std::function<bool(Type*)>& predicate) {
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    auto members = t->types();
    std::vector<Type*> filtered;
    filtered.reserve(members.size());
    for (Type* member : members) {
      if (predicate(member)) {
        filtered.push_back(member);
      }
    }
    if (filtered.size() == members.size()) {
      return t;
    }
    return getUnionTypeEx(filtered, UnionReduction::None, nullptr, nullptr);
  }
  return predicate(t) ? t : neverType_;
}

Type* Checker::extractTypesOfKind(Type* t, TypeFlags kind) {
  return filterType(t, [kind](Type* m) { return core::hasFlag(m->flags, kind); });
}

Type* Checker::convertAutoToAny(Type* t) {
  if (t == autoType_) {
    return anyType_;
  }
  if (t == autoArrayType_) {
    return anyArrayType_;
  }
  return t;
}

Type* Checker::getNormalizedType(Type* t, bool /*writing*/) {
  if (isFreshLiteralType(t)) {
    return t->asLiteralType()->regularType;
  }
  if (core::hasFlag(t->flags, TypeFlags::Simplifiable | TypeFlags::Substitution)) {
    recordNotPorted("getNormalizedType:simplifiable");
  }
  return t;
}

bool Checker::isUnknownLikeUnionType(Type* t) {
  if (core::hasFlag(t->flags, TypeFlags::Union)) {
    if (!core::hasFlag(t->objectFlags, ObjectFlags::IsUnknownLikeUnionComputed)) {
      bool isUnknownLike =
          strictNullChecks_ && core::hasFlag(t->flags, TypeFlags::Union) &&
          std::ranges::any_of(t->types(),
                              [](const Type* m) { return core::hasFlag(m->flags, TypeFlags::Undefined); }) &&
          std::ranges::any_of(t->types(), [](const Type* m) { return core::hasFlag(m->flags, TypeFlags::Null); }) &&
          std::ranges::any_of(t->types(), [this](Type* m) { return isEmptyAnonymousObjectType(m); });
      t->objectFlags |= ObjectFlags::IsUnknownLikeUnionComputed |
                        (isUnknownLike ? ObjectFlags::IsUnknownLikeUnion : ObjectFlags::None);
    }
    return core::hasFlag(t->objectFlags, ObjectFlags::IsUnknownLikeUnion);
  }
  return false;
}

bool Checker::isEmptyObjectType(Type* t) {
  if (t == emptyObjectType_ || t == emptyTypeLiteralType_ || t == unknownEmptyObjectType_) {
    return true;
  }
  if (core::hasFlag(t->flags, TypeFlags::Object)) {
    recordNotPorted("resolveStructuredTypeMembers");
  }
  return false;
}

bool Checker::isEmptyAnonymousObjectType(Type* t) {
  return core::hasFlag(t->objectFlags, ObjectFlags::Anonymous) && isEmptyObjectType(t);
}

TypeFacts Checker::getTypeFacts(Type* t, TypeFacts mask) { return getTypeFactsWorker(t, mask) & mask; }

bool Checker::hasTypeFacts(Type* t, TypeFacts mask) { return getTypeFacts(t, mask) != TypeFacts::None; }

TypeFacts Checker::getTypeFactsWorker(Type* t, TypeFacts callerOnlyNeeds) {
  if (core::hasFlag(t->flags, TypeFlags::Intersection | TypeFlags::Instantiable)) {
    recordNotPorted("getTypeFacts:intersectionOrInstantiable");
    return TypeFacts::UnknownFacts;
  }
  TypeFlags flags = t->flags;
  if (core::hasFlag(flags, TypeFlags::String | TypeFlags::StringMapping)) {
    return strictNullChecks_ ? TypeFacts::StringStrictFacts : TypeFacts::StringFacts;
  }
  if (core::hasFlag(flags, TypeFlags::StringLiteral | TypeFlags::TemplateLiteral)) {
    bool isEmpty = core::hasFlag(flags, TypeFlags::StringLiteral) && getStringLiteralValue(t).empty();
    if (strictNullChecks_) {
      return isEmpty ? TypeFacts::EmptyStringStrictFacts : TypeFacts::NonEmptyStringStrictFacts;
    }
    return isEmpty ? TypeFacts::EmptyStringFacts : TypeFacts::NonEmptyStringFacts;
  }
  if (core::hasFlag(flags, TypeFlags::Number | TypeFlags::Enum)) {
    return strictNullChecks_ ? TypeFacts::NumberStrictFacts : TypeFacts::NumberFacts;
  }
  if (core::hasFlag(flags, TypeFlags::NumberLiteral)) {
    bool isZero = getNumberLiteralValue(t).value == 0.0;
    if (strictNullChecks_) {
      return isZero ? TypeFacts::ZeroNumberStrictFacts : TypeFacts::NonZeroNumberStrictFacts;
    }
    return isZero ? TypeFacts::ZeroNumberFacts : TypeFacts::NonZeroNumberFacts;
  }
  if (core::hasFlag(flags, TypeFlags::BigInt)) {
    return strictNullChecks_ ? TypeFacts::BigIntStrictFacts : TypeFacts::BigIntFacts;
  }
  if (core::hasFlag(flags, TypeFlags::BigIntLiteral)) {
    bool isZero = isZeroBigInt(t);
    if (strictNullChecks_) {
      return isZero ? TypeFacts::ZeroBigIntStrictFacts : TypeFacts::NonZeroBigIntStrictFacts;
    }
    return isZero ? TypeFacts::ZeroBigIntFacts : TypeFacts::NonZeroBigIntFacts;
  }
  if (core::hasFlag(flags, TypeFlags::Boolean)) {
    return strictNullChecks_ ? TypeFacts::BooleanStrictFacts : TypeFacts::BooleanFacts;
  }
  if (core::hasFlag(flags, TypeFlags::BooleanLike)) {
    bool isFalse = t == falseType_ || t == regularFalseType_;
    if (strictNullChecks_) {
      return isFalse ? TypeFacts::FalseStrictFacts : TypeFacts::TrueStrictFacts;
    }
    return isFalse ? TypeFacts::FalseFacts : TypeFacts::TrueFacts;
  }
  if (core::hasFlag(flags, TypeFlags::Object)) {
    TypeFacts possibleFacts =
        strictNullChecks_
            ? (TypeFacts::EmptyObjectStrictFacts | TypeFacts::FunctionStrictFacts | TypeFacts::ObjectStrictFacts)
            : (TypeFacts::EmptyObjectFacts | TypeFacts::FunctionFacts | TypeFacts::ObjectFacts);
    if ((callerOnlyNeeds & possibleFacts) == TypeFacts::None) {
      return TypeFacts::None;
    }
    if (core::hasFlag(t->objectFlags, ObjectFlags::Anonymous) && isEmptyObjectType(t)) {
      return strictNullChecks_ ? TypeFacts::EmptyObjectStrictFacts : TypeFacts::EmptyObjectFacts;
    }
    return strictNullChecks_ ? TypeFacts::ObjectStrictFacts : TypeFacts::ObjectFacts;
  }
  if (core::hasFlag(flags, TypeFlags::Void)) {
    return TypeFacts::VoidFacts;
  }
  if (core::hasFlag(flags, TypeFlags::Undefined)) {
    return TypeFacts::UndefinedFacts;
  }
  if (core::hasFlag(flags, TypeFlags::Null)) {
    return TypeFacts::NullFacts;
  }
  if (core::hasFlag(flags, TypeFlags::ESSymbolLike)) {
    return strictNullChecks_ ? TypeFacts::SymbolStrictFacts : TypeFacts::SymbolFacts;
  }
  if (core::hasFlag(flags, TypeFlags::NonPrimitive)) {
    return strictNullChecks_ ? TypeFacts::ObjectStrictFacts : TypeFacts::ObjectFacts;
  }
  if (core::hasFlag(flags, TypeFlags::Never)) {
    return TypeFacts::None;
  }
  if (core::hasFlag(flags, TypeFlags::Union)) {
    TypeFacts facts = TypeFacts::None;
    for (Type* member : t->types()) {
      facts |= getTypeFactsWorker(member, callerOnlyNeeds);
    }
    return facts;
  }
  return TypeFacts::UnknownFacts;
}

Type* Checker::getTypeWithFacts(Type* t, TypeFacts include) {
  return filterType(t, [&](Type* m) { return hasTypeFacts(m, include); });
}

bool Checker::containsType(std::span<Type* const> types, Type* t) {
  return std::binary_search(types.begin(), types.end(), t, [this](Type* a, Type* b) { return compareTypes(a, b) < 0; });
}

void Checker::insertType(std::vector<Type*>& types, Type* t) {
  auto it =
      std::lower_bound(types.begin(), types.end(), t, [this](Type* a, Type* b) { return compareTypes(a, b) < 0; });
  if (it == types.end() || *it != t) {
    types.insert(it, t);
  }
}

}  // namespace tspp::checker

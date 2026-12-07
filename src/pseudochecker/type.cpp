#include "pseudochecker/type.hpp"

#include "core/assert.hpp"

namespace tspp::pseudochecker {

namespace {

PseudoType undefinedInstance{PseudoTypeKind::Undefined};
PseudoType nullInstance{PseudoTypeKind::Null};
PseudoType anyInstance{PseudoTypeKind::Any};
PseudoType stringInstance{PseudoTypeKind::String};
PseudoType numberInstance{PseudoTypeKind::Number};
PseudoType bigIntInstance{PseudoTypeKind::BigInt};
PseudoType booleanInstance{PseudoTypeKind::Boolean};
PseudoType falseInstance{PseudoTypeKind::False};
PseudoType trueInstance{PseudoTypeKind::True};

template <class T>
T* as(PseudoType* t, bool matches) {
  TSPP_ASSERT(matches, "pseudo-type of another kind");
  return static_cast<T*>(t);
}

template <class T>
std::span<T* const> copy(core::Arena& arena, std::span<T* const> items) {
  return arena.copyArray<T*>(items);
}

}  // namespace

PseudoType* const pseudoTypeUndefined = &undefinedInstance;
PseudoType* const pseudoTypeNull = &nullInstance;
PseudoType* const pseudoTypeAny = &anyInstance;
PseudoType* const pseudoTypeString = &stringInstance;
PseudoType* const pseudoTypeNumber = &numberInstance;
PseudoType* const pseudoTypeBigInt = &bigIntInstance;
PseudoType* const pseudoTypeBoolean = &booleanInstance;
PseudoType* const pseudoTypeFalse = &falseInstance;
PseudoType* const pseudoTypeTrue = &trueInstance;

PseudoType* newPseudoTypeDirect(core::Arena& arena, ast::Node* typeNode) {
  return arena.make<PseudoTypeDirect>(PseudoTypeDirect{{PseudoTypeKind::Direct}, typeNode});
}

PseudoTypeDirect* PseudoType::asPseudoTypeDirect() {
  return as<PseudoTypeDirect>(this, kind == PseudoTypeKind::Direct);
}

PseudoType* newPseudoTypeInferred(core::Arena& arena, ast::Node* expr, bool isSignatureReturn) {
  return arena.make<PseudoTypeInferred>(PseudoTypeInferred{{PseudoTypeKind::Inferred}, expr, {}, isSignatureReturn});
}

PseudoType* newPseudoTypeInferredWithErrors(core::Arena& arena, ast::Node* expr, bool isSignatureReturn,
                                            std::span<ast::Node* const> errorNodes) {
  return arena.make<PseudoTypeInferred>(
      PseudoTypeInferred{{PseudoTypeKind::Inferred}, expr, copy(arena, errorNodes), isSignatureReturn});
}

PseudoTypeInferred* PseudoType::asPseudoTypeInferred() {
  return as<PseudoTypeInferred>(this, kind == PseudoTypeKind::Inferred);
}

PseudoType* newPseudoTypeNoResult(core::Arena& arena, ast::Node* decl) {
  return arena.make<PseudoTypeNoResult>(PseudoTypeNoResult{{PseudoTypeKind::NoResult}, decl});
}

PseudoTypeNoResult* PseudoType::asPseudoTypeNoResult() {
  return as<PseudoTypeNoResult>(this, kind == PseudoTypeKind::NoResult);
}

PseudoType* newPseudoTypeMaybeConstLocation(core::Arena& arena, ast::Node* loc, PseudoType* ct, PseudoType* reg) {
  return arena.make<PseudoTypeMaybeConstLocation>(
      PseudoTypeMaybeConstLocation{{PseudoTypeKind::MaybeConstLocation}, loc, ct, reg});
}

PseudoTypeMaybeConstLocation* PseudoType::asPseudoTypeMaybeConstLocation() {
  return as<PseudoTypeMaybeConstLocation>(this, kind == PseudoTypeKind::MaybeConstLocation);
}

PseudoType* newPseudoTypeUnion(core::Arena& arena, std::span<PseudoType* const> types) {
  return arena.make<PseudoTypeUnion>(PseudoTypeUnion{{PseudoTypeKind::Union}, copy(arena, types)});
}

PseudoTypeUnion* PseudoType::asPseudoTypeUnion() { return as<PseudoTypeUnion>(this, kind == PseudoTypeKind::Union); }

PseudoParameter* newPseudoParameter(core::Arena& arena, bool isRest, ast::Node* name, bool isOptional, PseudoType* t) {
  return arena.make<PseudoParameter>(PseudoParameter{isRest, name, isOptional, t});
}

PseudoType* newPseudoTypeSingleCallSignature(core::Arena& arena, ast::Node* signature,
                                             std::span<PseudoParameter* const> parameters,
                                             std::span<ast::Node* const> typeParameters, PseudoType* returnType) {
  return arena.make<PseudoTypeSingleCallSignature>(PseudoTypeSingleCallSignature{{PseudoTypeKind::SingleCallSignature},
                                                                                 signature,
                                                                                 copy(arena, parameters),
                                                                                 copy(arena, typeParameters),
                                                                                 returnType});
}

PseudoTypeSingleCallSignature* PseudoType::asPseudoTypeSingleCallSignature() {
  return as<PseudoTypeSingleCallSignature>(this, kind == PseudoTypeKind::SingleCallSignature);
}

PseudoType* newPseudoTypeTuple(core::Arena& arena, std::span<PseudoType* const> elements) {
  return arena.make<PseudoTypeTuple>(PseudoTypeTuple{{PseudoTypeKind::Tuple}, copy(arena, elements)});
}

PseudoTypeTuple* PseudoType::asPseudoTypeTuple() { return as<PseudoTypeTuple>(this, kind == PseudoTypeKind::Tuple); }

ast::Node* PseudoObjectElement::signature() {
  switch (kind) {
    case PseudoObjectElementKind::Method:
      return asPseudoObjectMethod()->signature;
    case PseudoObjectElementKind::SetAccessor:
      return asPseudoSetAccessor()->signature;
    case PseudoObjectElementKind::GetAccessor:
      return asPseudoGetAccessor()->signature;
    default:
      return nullptr;
  }
}

PseudoObjectElement* newPseudoObjectMethod(core::Arena& arena, ast::Node* signature, ast::Node* name, bool optional,
                                           std::span<ast::Node* const> typeParameters,
                                           std::span<PseudoParameter* const> parameters, PseudoType* returnType) {
  return arena.make<PseudoObjectMethod>(PseudoObjectMethod{{name, optional, PseudoObjectElementKind::Method},
                                                           signature,
                                                           copy(arena, typeParameters),
                                                           copy(arena, parameters),
                                                           returnType});
}

PseudoObjectMethod* PseudoObjectElement::asPseudoObjectMethod() {
  TSPP_ASSERT(kind == PseudoObjectElementKind::Method, "pseudo object element of another kind");
  return static_cast<PseudoObjectMethod*>(this);
}

PseudoObjectElement* newPseudoPropertyAssignment(core::Arena& arena, bool readonly, ast::Node* name, bool optional,
                                                 PseudoType* t) {
  return arena.make<PseudoPropertyAssignment>(
      PseudoPropertyAssignment{{name, optional, PseudoObjectElementKind::PropertyAssignment}, readonly, t});
}

PseudoPropertyAssignment* PseudoObjectElement::asPseudoPropertyAssignment() {
  TSPP_ASSERT(kind == PseudoObjectElementKind::PropertyAssignment, "pseudo object element of another kind");
  return static_cast<PseudoPropertyAssignment*>(this);
}

PseudoObjectElement* newPseudoSetAccessor(core::Arena& arena, ast::Node* signature, ast::Node* name, bool optional,
                                          PseudoParameter* p) {
  return arena.make<PseudoSetAccessor>(
      PseudoSetAccessor{{name, optional, PseudoObjectElementKind::SetAccessor}, signature, p});
}

PseudoSetAccessor* PseudoObjectElement::asPseudoSetAccessor() {
  TSPP_ASSERT(kind == PseudoObjectElementKind::SetAccessor, "pseudo object element of another kind");
  return static_cast<PseudoSetAccessor*>(this);
}

PseudoObjectElement* newPseudoGetAccessor(core::Arena& arena, ast::Node* signature, ast::Node* name, bool optional,
                                          PseudoType* t) {
  return arena.make<PseudoGetAccessor>(
      PseudoGetAccessor{{name, optional, PseudoObjectElementKind::GetAccessor}, signature, t});
}

PseudoGetAccessor* PseudoObjectElement::asPseudoGetAccessor() {
  TSPP_ASSERT(kind == PseudoObjectElementKind::GetAccessor, "pseudo object element of another kind");
  return static_cast<PseudoGetAccessor*>(this);
}

PseudoType* newPseudoTypeObjectLiteral(core::Arena& arena, std::span<PseudoObjectElement* const> elements) {
  return arena.make<PseudoTypeObjectLiteral>(
      PseudoTypeObjectLiteral{{PseudoTypeKind::ObjectLiteral}, copy(arena, elements)});
}

PseudoTypeObjectLiteral* PseudoType::asPseudoTypeObjectLiteral() {
  return as<PseudoTypeObjectLiteral>(this, kind == PseudoTypeKind::ObjectLiteral);
}

PseudoType* newPseudoTypeStringLiteral(core::Arena& arena, ast::Node* node) {
  return arena.make<PseudoTypeLiteral>(PseudoTypeLiteral{{PseudoTypeKind::StringLiteral}, node});
}

PseudoType* newPseudoTypeNumericLiteral(core::Arena& arena, ast::Node* node) {
  return arena.make<PseudoTypeLiteral>(PseudoTypeLiteral{{PseudoTypeKind::NumericLiteral}, node});
}

PseudoType* newPseudoTypeBigIntLiteral(core::Arena& arena, ast::Node* node) {
  return arena.make<PseudoTypeLiteral>(PseudoTypeLiteral{{PseudoTypeKind::BigIntLiteral}, node});
}

PseudoTypeLiteral* PseudoType::asPseudoTypeLiteral() {
  return as<PseudoTypeLiteral>(this, kind == PseudoTypeKind::StringLiteral || kind == PseudoTypeKind::NumericLiteral ||
                                         kind == PseudoTypeKind::BigIntLiteral);
}

}  // namespace tspp::pseudochecker

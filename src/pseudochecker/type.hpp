#pragma once

// Go pseudochecker/type.go. Pseudo-types are skeletons of types: partially interpreted expressions and type nodes
// composed to show how a type should be built from them. A checker can map one to a real type, and a node builder
// can map one to type nodes without making any intermediate types. Unlike checker types, they are never normalized,
// and several pseudo-types may describe the same type. They live in their pseudochecker's arena.

#include <cstdint>
#include <span>

#include "ast/node.hpp"
#include "core/arena.hpp"

namespace tspp::pseudochecker {

enum class PseudoTypeKind : int16_t {
  Direct,
  Inferred,
  NoResult,
  MaybeConstLocation,
  Union,
  Undefined,
  Null,
  Any,
  String,
  Number,
  BigInt,
  Boolean,
  False,
  True,
  SingleCallSignature,
  Tuple,
  ObjectLiteral,
  StringLiteral,
  NumericLiteral,
  BigIntLiteral,
};

struct PseudoTypeDirect;
struct PseudoTypeInferred;
struct PseudoTypeNoResult;
struct PseudoTypeMaybeConstLocation;
struct PseudoTypeUnion;
struct PseudoTypeSingleCallSignature;
struct PseudoTypeTuple;
struct PseudoTypeObjectLiteral;
struct PseudoTypeLiteral;

struct PseudoType {
  PseudoTypeKind kind;

  PseudoTypeDirect* asPseudoTypeDirect();
  PseudoTypeInferred* asPseudoTypeInferred();
  PseudoTypeNoResult* asPseudoTypeNoResult();
  PseudoTypeMaybeConstLocation* asPseudoTypeMaybeConstLocation();
  PseudoTypeUnion* asPseudoTypeUnion();
  PseudoTypeSingleCallSignature* asPseudoTypeSingleCallSignature();
  PseudoTypeTuple* asPseudoTypeTuple();
  PseudoTypeObjectLiteral* asPseudoTypeObjectLiteral();
  PseudoTypeLiteral* asPseudoTypeLiteral();
};

// The kinds without data share one instance each.
extern PseudoType* const pseudoTypeUndefined;
extern PseudoType* const pseudoTypeNull;
extern PseudoType* const pseudoTypeAny;
extern PseudoType* const pseudoTypeString;
extern PseudoType* const pseudoTypeNumber;
extern PseudoType* const pseudoTypeBigInt;
extern PseudoType* const pseudoTypeBoolean;
extern PseudoType* const pseudoTypeFalse;
extern PseudoType* const pseudoTypeTrue;

// The type a type node refers to.
struct PseudoTypeDirect : PseudoType {
  ast::Node* typeNode;
};

PseudoType* newPseudoTypeDirect(core::Arena& arena, ast::Node* typeNode);

// The type of an expression too complex for the pseudochecker. Most such locations are errors under
// isolatedDeclarations; errorNodes holds the specific nodes to report (shorthand properties, spreads, and so on).
struct PseudoTypeInferred : PseudoType {
  ast::Node* expression;
  std::span<ast::Node* const> errorNodes;
  bool isSignatureReturn;
};

PseudoType* newPseudoTypeInferred(core::Arena& arena, ast::Node* expr, bool isSignatureReturn);
PseudoType* newPseudoTypeInferredWithErrors(core::Arena& arena, ast::Node* expr, bool isSignatureReturn,
                                            std::span<ast::Node* const> errorNodes);

// Like PseudoTypeInferred, but for the type of a signature or declaration rather than an expression.
struct PseudoTypeNoResult : PseudoType {
  ast::Node* declaration;
};

PseudoType* newPseudoTypeNoResult(core::Arena& arena, ast::Node* decl);

// The const and regular types of a location, for the builder to choose from by the location's context. A builder
// that does no contextual typing must reject these in a contextually typed position, where either could be wrong.
struct PseudoTypeMaybeConstLocation : PseudoType {
  ast::Node* node;
  PseudoType* constType;
  PseudoType* regularType;
};

PseudoType* newPseudoTypeMaybeConstLocation(core::Arena& arena, ast::Node* loc, PseudoType* ct, PseudoType* reg);

struct PseudoTypeUnion : PseudoType {
  std::span<PseudoType* const> types;
};

PseudoType* newPseudoTypeUnion(core::Arena& arena, std::span<PseudoType* const> types);

struct PseudoParameter {
  bool rest;
  ast::Node* name;
  bool optional;
  PseudoType* type;
};

PseudoParameter* newPseudoParameter(core::Arena& arena, bool isRest, ast::Node* name, bool isOptional, PseudoType* t);

// An object type with a single call signature, such as an arrow function or function expression.
struct PseudoTypeSingleCallSignature : PseudoType {
  ast::Node* signature;
  std::span<PseudoParameter* const> parameters;
  std::span<ast::Node* const> typeParameters;
  PseudoType* returnType;
};

PseudoType* newPseudoTypeSingleCallSignature(core::Arena& arena, ast::Node* signature,
                                             std::span<PseudoParameter* const> parameters,
                                             std::span<ast::Node* const> typeParameters, PseudoType* returnType);

// A tuple from an `as const` array literal.
struct PseudoTypeTuple : PseudoType {
  std::span<PseudoType* const> elements;
};

PseudoType* newPseudoTypeTuple(core::Arena& arena, std::span<PseudoType* const> elements);

enum class PseudoObjectElementKind : int8_t {
  Method,
  PropertyAssignment,
  SetAccessor,
  GetAccessor,
};

struct PseudoObjectMethod;
struct PseudoPropertyAssignment;
struct PseudoSetAccessor;
struct PseudoGetAccessor;

struct PseudoObjectElement {
  ast::Node* name;
  bool optional;
  PseudoObjectElementKind kind;

  ast::Node* signature();
  PseudoObjectMethod* asPseudoObjectMethod();
  PseudoPropertyAssignment* asPseudoPropertyAssignment();
  PseudoSetAccessor* asPseudoSetAccessor();
  PseudoGetAccessor* asPseudoGetAccessor();
};

struct PseudoObjectMethod : PseudoObjectElement {
  ast::Node* signature;
  std::span<ast::Node* const> typeParameters;
  std::span<PseudoParameter* const> parameters;
  PseudoType* returnType;
};

PseudoObjectElement* newPseudoObjectMethod(core::Arena& arena, ast::Node* signature, ast::Node* name, bool optional,
                                           std::span<ast::Node* const> typeParameters,
                                           std::span<PseudoParameter* const> parameters, PseudoType* returnType);

struct PseudoPropertyAssignment : PseudoObjectElement {
  bool readonly;
  PseudoType* type;
};

PseudoObjectElement* newPseudoPropertyAssignment(core::Arena& arena, bool readonly, ast::Node* name, bool optional,
                                                 PseudoType* t);

struct PseudoSetAccessor : PseudoObjectElement {
  ast::Node* signature;
  PseudoParameter* parameter;
};

PseudoObjectElement* newPseudoSetAccessor(core::Arena& arena, ast::Node* signature, ast::Node* name, bool optional,
                                          PseudoParameter* p);

struct PseudoGetAccessor : PseudoObjectElement {
  ast::Node* signature;
  PseudoType* type;
};

PseudoObjectElement* newPseudoGetAccessor(core::Arena& arena, ast::Node* signature, ast::Node* name, bool optional,
                                          PseudoType* t);

// An object type from an object literal.
struct PseudoTypeObjectLiteral : PseudoType {
  std::span<PseudoObjectElement* const> elements;
};

PseudoType* newPseudoTypeObjectLiteral(core::Arena& arena, std::span<PseudoObjectElement* const> elements);

// A literal type.
struct PseudoTypeLiteral : PseudoType {
  ast::Node* node;
};

PseudoType* newPseudoTypeStringLiteral(core::Arena& arena, ast::Node* node);
PseudoType* newPseudoTypeNumericLiteral(core::Arena& arena, ast::Node* node);
PseudoType* newPseudoTypeBigIntLiteral(core::Arena& arena, ast::Node* node);

}  // namespace tspp::pseudochecker

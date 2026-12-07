#include <algorithm>
#include <ranges>
#include <vector>

#include "ast/ast.hpp"
#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "core/assert.hpp"
#include "pseudochecker/checker.hpp"

namespace tspp::pseudochecker {

namespace {

[[noreturn]] void failBadSyntaxKind(std::string_view message) { core::fatal(message); }

bool isContextuallyTyped(ast::Node* node);

bool isInferredWithoutErrors(PseudoType* t) {
  return t->kind == PseudoTypeKind::Inferred && t->asPseudoTypeInferred()->errorNodes.empty();
}

}  // namespace

PseudoType* PseudoChecker::getReturnTypeOfSignature(ast::Node* signatureNode) {
  switch (signatureNode->kind) {
    case ast::Kind::GetAccessor:
      return getTypeOfAccessor(signatureNode);
    case ast::Kind::MethodDeclaration:
    case ast::Kind::FunctionDeclaration:
    case ast::Kind::Constructor:
    case ast::Kind::MethodSignature:
    case ast::Kind::CallSignature:
    case ast::Kind::ConstructSignature:
    case ast::Kind::SetAccessor:
    case ast::Kind::IndexSignature:
    case ast::Kind::FunctionType:
    case ast::Kind::ConstructorType:
    case ast::Kind::FunctionExpression:
    case ast::Kind::ArrowFunction:
    case ast::Kind::JSDocSignature:
      return createReturnFromSignature(signatureNode);
    default:
      failBadSyntaxKind("Node needs to be an inferrable node");
  }
}

PseudoType* PseudoChecker::getTypeOfAccessor(ast::Node* accessor) { return typeFromAccessor(accessor); }

PseudoType* PseudoChecker::getTypeOfExpression(ast::Node* node) { return typeFromExpression(node); }

PseudoType* PseudoChecker::getTypeOfDeclaration(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::Parameter:
      return typeFromParameter(node);
    case ast::Kind::VariableDeclaration:
      return typeFromVariable(node);
    case ast::Kind::PropertySignature:
    case ast::Kind::PropertyDeclaration:
    case ast::Kind::JSDocPropertyTag:
      return typeFromProperty(node);
    case ast::Kind::BindingElement:
      return newPseudoTypeNoResult(arena_, node);
    case ast::Kind::ExportAssignment:
      return typeFromExpression(node->expression());
    case ast::Kind::PropertyAccessExpression:
    case ast::Kind::ElementAccessExpression:
    case ast::Kind::BinaryExpression:
      return typeFromExpandoProperty(node);
    case ast::Kind::PropertyAssignment:
    case ast::Kind::ShorthandPropertyAssignment:
      return typeFromPropertyAssignment(node);
    case ast::Kind::CallExpression:
      // Go leaves Object.defineProperty value and exports declarations unhandled here.
      return newPseudoTypeNoResult(arena_, node);
    default:
      failBadSyntaxKind("node needs to be an inferrable node");
  }
}

PseudoType* PseudoChecker::typeFromPropertyAssignment(ast::Node* node) {
  if (ast::Node* annotation = node->type(); annotation != nullptr) {
    return newPseudoTypeDirect(arena_, annotation);
  }
  if (node->kind == ast::Kind::PropertyAssignment) {
    if (ast::Node* init = node->initializer(); init != nullptr) {
      PseudoType* expr = typeFromExpression(init);
      if (expr != nullptr && !isInferredWithoutErrors(expr)) {
        return expr;
      }
      // An inferred type without error nodes falls back to NoResult.
    }
  }
  return newPseudoTypeNoResult(arena_, node);
}

// Not redundant with the reparser; see expandoFunctionSymbolProperty.ts and similar.
PseudoType* PseudoChecker::typeFromExpandoProperty(ast::Node* node) {
  if (ast::Node* declaredType = node->type(); declaredType != nullptr) {
    return newPseudoTypeDirect(arena_, declaredType);
  }
  // As an expando, the expression is also a declaration with a symbol, which needs the declaration fallback.
  return newPseudoTypeNoResult(arena_, node);
}

PseudoType* PseudoChecker::typeFromProperty(ast::Node* node) {
  if (ast::Node* t = node->type(); t != nullptr) {
    return newPseudoTypeDirect(arena_, t);
  }
  if (ast::isPropertyDeclaration(node)) {
    ast::Node* init = node->initializer();
    if (init != nullptr && !isContextuallyTyped(node)) {
      // Fail explicitly on readonly template literals, leaving room for literal freshness.
      if (ast::hasModifier(node, ast::ModifierFlags::Readonly) && ast::isTemplateExpression(init)) {
        return newPseudoTypeNoResult(arena_, node);
      }
      PseudoType* expr = typeFromExpression(init);
      if (expr != nullptr && !isInferredWithoutErrors(expr)) {
        ast::Node* postfixToken = node->postfixToken();
        if (expr->kind != PseudoTypeKind::Direct && postfixToken != nullptr &&
            postfixToken->kind == ast::Kind::QuestionToken) {
          // The type comes from the initializer of a property with `?`, so it gets `| undefined`.
          return addUndefinedIfDefinitelyRequired(expr);
        }
        return expr;
      }
      // An inferred type without error nodes falls back to NoResult.
    }
  }
  return newPseudoTypeNoResult(arena_, node);
}

PseudoType* PseudoChecker::typeFromVariable(ast::Node* declaration) {
  if (ast::Node* t = declaration->type(); t != nullptr) {
    return newPseudoTypeDirect(arena_, t);
  }
  ast::Node* init = declaration->initializer();
  ast::Symbol* symbol = ast::nodeSymbol(declaration);
  if (init != nullptr && symbol != nullptr &&
      (symbol->declarations().size() == 1 || std::ranges::count_if(symbol->declarations(), [](ast::Node* d) {
                                               return ast::isVariableDeclaration(d);
                                             }) == 1)) {
    if (!isContextuallyTyped(declaration)) {
      // Strada forces an inference fallback on const variables with template expression initializers, leaving
      // room for template literal freshness.
      if (ast::isVarConst(declaration) && ast::isTemplateExpression(init)) {
        return newPseudoTypeNoResult(arena_, declaration);
      }
      PseudoType* expr = typeFromExpression(init);
      if (expr != nullptr && !isInferredWithoutErrors(expr)) {
        return expr;
      }
      // An inferred type without error nodes falls back to NoResult.
    }
  }
  return newPseudoTypeNoResult(arena_, declaration);
}

PseudoType* PseudoChecker::typeFromAccessor(ast::Node* accessor) {
  ast::AllAccessorDeclarations accessorDeclarations =
      ast::getAllAccessorDeclarationsForDeclaration(accessor, ast::nodeSymbol(accessor)->declarations());
  ast::Node* accessorType = getTypeAnnotationFromAllAccessorDeclarations(accessor, accessorDeclarations);
  if (accessorType != nullptr && !ast::isTypePredicateNode(accessorType)) {
    return newPseudoTypeDirect(arena_, accessorType);
  }
  if (accessorDeclarations.getAccessor != nullptr) {
    PseudoType* res = createReturnFromSignature(accessorDeclarations.getAccessor);
    if (isInferredWithoutErrors(res)) {
      // Move the error up to the accessors.
      std::vector<ast::Node*> errorNodes{accessorDeclarations.getAccessor};
      if (accessorDeclarations.setAccessor != nullptr) {
        errorNodes.push_back(accessorDeclarations.setAccessor);
      }
      res = newPseudoTypeInferredWithErrors(arena_, res->asPseudoTypeInferred()->expression,
                                            res->asPseudoTypeInferred()->isSignatureReturn, errorNodes);
    }
    return res;
  }
  return newPseudoTypeNoResult(arena_, accessor);
}

ast::Node* PseudoChecker::getTypeAnnotationFromAllAccessorDeclarations(ast::Node* node,
                                                                       const ast::AllAccessorDeclarations& accessors) {
  ast::Node* accessorType = getTypeAnnotationFromAccessor(node);
  if (accessorType == nullptr && node != accessors.firstAccessor) {
    accessorType = getTypeAnnotationFromAccessor(accessors.firstAccessor);
  }
  if (accessorType == nullptr && accessors.secondAccessor != nullptr && node != accessors.secondAccessor) {
    accessorType = getTypeAnnotationFromAccessor(accessors.secondAccessor);
  }
  return accessorType;
}

ast::Node* PseudoChecker::getTypeAnnotationFromAccessor(ast::Node* node) {
  if (node == nullptr) {
    return nullptr;
  }
  // Go: support for taking the type from a full signature is still to do.
  if (node->kind == ast::Kind::GetAccessor) {
    return node->type();
  }
  std::span<ast::Node* const> parameters = node->parameters();
  if (parameters.empty()) {
    return nullptr;
  }
  ast::Node* p = parameters[0];
  if (!ast::isParameterDeclaration(p)) {
    return nullptr;
  }
  return p->type();
}

namespace {

bool isValueSignatureDeclaration(ast::Node* node) {
  return ast::isFunctionExpression(node) || ast::isArrowFunction(node) || ast::isMethodDeclaration(node) ||
         ast::isAccessor(node) || ast::isFunctionDeclaration(node) || ast::isConstructorDeclaration(node);
}

}  // namespace

// Never returns nullptr; returns a NoResult pseudo-type instead.
PseudoType* PseudoChecker::createReturnFromSignature(ast::Node* fn) {
  if (ast::isFunctionLike(fn)) {
    // Go: support for taking the type from a full signature is still to do.
    if (ast::Node* r = fn->functionLikeData()->type; r != nullptr) {
      return newPseudoTypeDirect(arena_, r);
    }
  }
  if (isValueSignatureDeclaration(fn)) {
    return typeFromSingleReturnExpression(fn);
  }
  return newPseudoTypeNoResult(arena_, fn);
}

PseudoType* PseudoChecker::typeFromSingleReturnExpression(ast::Node* fn) {
  ast::Node* candidateExpr = nullptr;
  if (fn != nullptr && !ast::nodeIsMissing(fn->body())) {
    if (core::hasFlag(ast::getFunctionFlags(fn), ast::FunctionFlags::AsyncGenerator)) {
      return newPseudoTypeInferred(arena_, fn, true);
    }
    ast::Node* body = fn->body();
    if (ast::isBlock(body)) {
      ast::forEachReturnStatement(body, [&](ast::Node* stmt) {
        if (stmt->parent != body) {  // Go asks why nested return statements bail.
          candidateExpr = nullptr;
          return true;
        }
        if (candidateExpr == nullptr) {
          candidateExpr = stmt->expression();
        } else {
          candidateExpr = nullptr;
          return true;
        }
        return false;
      });
    } else {
      candidateExpr = body;
    }
  }
  if (candidateExpr != nullptr) {
    if (isContextuallyTyped(candidateExpr)) {
      ast::Node* t = nullptr;
      if (candidateExpr->kind == ast::Kind::TypeAssertionExpression || candidateExpr->kind == ast::Kind::AsExpression) {
        t = candidateExpr->type();
      }
      if (t != nullptr && !ast::isConstTypeReference(t)) {
        return newPseudoTypeDirect(arena_, t);
      }
    } else {
      return typeFromExpression(candidateExpr);
    }
  }
  return newPseudoTypeInferred(arena_, fn, true);
}

// checkExpression for pseudo-types.
PseudoType* PseudoChecker::typeFromExpression(ast::Node* node) {
  switch (node->kind) {
    case ast::Kind::OmittedExpression:
      return pseudoTypeUndefined;
    case ast::Kind::ParenthesizedExpression:
      // Assertions are transformed on reparse; just unwrap.
      return typeFromExpression(node->expression());
    case ast::Kind::Identifier:
      // Go: Strada checks that `node` refers to the global `undefined` symbol; this matches the name only.
      if (node->text() == "undefined") {
        return pseudoTypeUndefined;
      }
      break;
    case ast::Kind::NullKeyword:
      return pseudoTypeNull;
    case ast::Kind::ArrowFunction:
    case ast::Kind::FunctionExpression:
      return typeFromFunctionLikeExpression(node);
    case ast::Kind::TypeAssertionExpression:
    case ast::Kind::AsExpression:
      return typeFromTypeAssertion(node->expression(), node->type());
    case ast::Kind::PrefixUnaryExpression:
      if (ast::isPrimitiveLiteralValue(node, true)) {
        return typeFromPrimitiveLiteralPrefix(node);
      }
      break;
    case ast::Kind::ArrayLiteralExpression:
      return typeFromArrayLiteral(node);
    case ast::Kind::ObjectLiteralExpression:
      return typeFromObjectLiteral(node);
    case ast::Kind::ClassExpression: {
      // No annotation or directly mappable syntax is possible.
      ast::Node* errorNodes[] = {node};
      return newPseudoTypeInferredWithErrors(arena_, node, false, errorNodes);
    }
    case ast::Kind::TemplateExpression:
      // A template literal with holes as const is not supported.
      if (isInConstContext(node)) {
        return newPseudoTypeInferred(arena_, node, false);
      }
      return newPseudoTypeMaybeConstLocation(arena_, node, newPseudoTypeInferred(arena_, node, false),
                                             pseudoTypeString);
    case ast::Kind::NumericLiteral:
      return newPseudoTypeMaybeConstLocation(arena_, node, newPseudoTypeNumericLiteral(arena_, node), pseudoTypeNumber);
    case ast::Kind::NoSubstitutionTemplateLiteral:
    case ast::Kind::StringLiteral:
      return newPseudoTypeMaybeConstLocation(arena_, node, newPseudoTypeStringLiteral(arena_, node), pseudoTypeString);
    case ast::Kind::BigIntLiteral:
      return newPseudoTypeMaybeConstLocation(arena_, node, newPseudoTypeBigIntLiteral(arena_, node), pseudoTypeBigInt);
    case ast::Kind::TrueKeyword:
      return newPseudoTypeMaybeConstLocation(arena_, node, pseudoTypeTrue, pseudoTypeBoolean);
    case ast::Kind::FalseKeyword:
      return newPseudoTypeMaybeConstLocation(arena_, node, pseudoTypeFalse, pseudoTypeBoolean);
    default:
      break;
  }
  return newPseudoTypeInferred(arena_, node, false);
}

PseudoType* PseudoChecker::typeFromObjectLiteral(ast::Node* node) {
  if (std::vector<ast::Node*> errorNodes = canGetTypeFromObjectLiteral(node); !errorNodes.empty()) {
    return newPseudoTypeInferredWithErrors(arena_, node, false, errorNodes);
  }
  // In a const context producing an object literal type, there are no shorthand or spread assignments.
  std::span<ast::Node* const> properties = node->properties();
  if (properties.empty()) {
    return newPseudoTypeObjectLiteral(arena_, {});
  }
  std::vector<PseudoObjectElement*> results;
  results.reserve(properties.size());
  for (ast::Node* e : properties) {
    switch (e->kind) {
      case ast::Kind::MethodDeclaration: {
        ast::Node* postfixToken = e->postfixToken();
        bool optional = postfixToken != nullptr && postfixToken->kind == ast::Kind::QuestionToken;
        if (ast::Node* fullSignature = e->functionLikeData()->fullSignature; fullSignature != nullptr) {
          results.push_back(newPseudoPropertyAssignment(arena_, false, e->name(), optional,
                                                        newPseudoTypeDirect(arena_, fullSignature)));
        } else {
          results.push_back(newPseudoObjectMethod(
              arena_, e, e->name(), optional, cloneTypeParameters(e->functionLikeData()->typeParameters),
              cloneParameters(e->functionLikeData()->parameters), createReturnFromSignature(e)));
        }
        break;
      }
      case ast::Kind::PropertyAssignment: {
        ast::Node* postfixToken = e->postfixToken();
        results.push_back(newPseudoPropertyAssignment(
            arena_, false, e->name(), postfixToken != nullptr && postfixToken->kind == ast::Kind::QuestionToken,
            typeFromExpression(e->initializer())));
        break;
      }
      case ast::Kind::SetAccessor:
      case ast::Kind::GetAccessor:
        if (PseudoObjectElement* member = getAccessorMember(e, e->name()); member != nullptr) {
          results.push_back(member);
        }
        break;
      default:
        break;
    }
  }
  return newPseudoTypeObjectLiteral(arena_, results);
}

// Roughly typeFromObjectLiteralAccessor in Strada.
PseudoObjectElement* PseudoChecker::getAccessorMember(ast::Node* accessor, ast::Node* name) {
  ast::AllAccessorDeclarations allAccessors =
      ast::getAllAccessorDeclarationsForDeclaration(accessor, ast::nodeSymbol(accessor)->declarations());

  if (allAccessors.getAccessor != nullptr && allAccessors.getAccessor->type() != nullptr &&
      allAccessors.setAccessor != nullptr && !allAccessors.setAccessor->parameters().empty() &&
      allAccessors.setAccessor->parameters()[0]->type() != nullptr) {
    // Both accessors have types, which may differ, so both are kept.
    if (ast::isGetAccessorDeclaration(accessor)) {
      return newPseudoGetAccessor(arena_, accessor, name, false, typeFromAccessor(accessor));
    }
    return newPseudoSetAccessor(arena_, accessor, name, false,
                                cloneParameters(accessor->functionLikeData()->parameters)[0]);
  }

  if (accessor == allAccessors.firstAccessor) {
    // Only one annotated accessor: write a property, readonly for a lone get accessor.
    PseudoType* accessorType = typeFromAccessor(accessor);
    bool readonly = ast::isGetAccessorDeclaration(accessor) && allAccessors.secondAccessor == nullptr;
    return newPseudoPropertyAssignment(arena_, readonly, name, false, accessorType);
  }
  return nullptr;
}

// The nodes that keep an object literal from being typed by the pseudochecker (shorthand and spread properties,
// non-literal computed names); empty when it can be typed.
std::vector<ast::Node*> PseudoChecker::canGetTypeFromObjectLiteral(ast::Node* node) {
  std::vector<ast::Node*> errorNodes;
  for (ast::Node* e : node->properties()) {
    if (core::hasFlag(e->flags, ast::NodeFlags::ThisNodeHasError)) {
      errorNodes.push_back(e);
      continue;
    }
    if (e->kind == ast::Kind::ShorthandPropertyAssignment || e->kind == ast::Kind::SpreadAssignment) {
      errorNodes.push_back(e);
      continue;
    }
    if (core::hasFlag(e->name()->flags, ast::NodeFlags::ThisNodeHasError)) {
      errorNodes.push_back(e->name());
      continue;
    }
    if (e->name()->kind == ast::Kind::PrivateIdentifier) {
      errorNodes.push_back(e);
      continue;
    }
    if (e->name()->kind == ast::Kind::ComputedPropertyName) {
      if (!ast::isPrimitiveLiteralValue(e->name()->expression(), false)) {
        errorNodes.push_back(e->name());
      }
    }
  }
  return errorNodes;
}

PseudoType* PseudoChecker::typeFromArrayLiteral(ast::Node* node) {
  if (std::vector<ast::Node*> errorNodes = canGetTypeFromArrayLiteral(node); !errorNodes.empty()) {
    return newPseudoTypeInferredWithErrors(arena_, node, false, errorNodes);
  }
  if (isInConstContext(node) && isContextuallyTyped(node)) {
    // An `as const` array with a contextual type has a variable readonly state.
    return newPseudoTypeInferred(arena_, node, false);
  }
  // In a const context producing a tuple type, there are no spread elements.
  std::vector<PseudoType*> results;
  results.reserve(node->elements().size());
  for (ast::Node* e : node->elements()) {
    results.push_back(typeFromExpression(e));
  }
  return newPseudoTypeTuple(arena_, results);
}

// The nodes that keep an array literal from being typed: the literal itself outside a const context, or its first
// spread element inside one; empty when it can be typed.
std::vector<ast::Node*> PseudoChecker::canGetTypeFromArrayLiteral(ast::Node* node) {
  if (!isInConstContext(node)) {
    return {node};
  }
  for (ast::Node* e : node->elements()) {
    if (e->kind == ast::Kind::SpreadElement) {
      return {e};
    }
  }
  return {};
}

namespace {

// See `isConstContext` in the checker: any node kind mentioned there.
bool isConstContextPropagatingKind(ast::Kind kind) {
  switch (kind) {
    case ast::Kind::ArrayLiteralExpression:
    case ast::Kind::ObjectLiteralExpression:
    case ast::Kind::ParenthesizedExpression:
    case ast::Kind::SpreadElement:
    case ast::Kind::PropertyAssignment:
    case ast::Kind::ShorthandPropertyAssignment:
    case ast::Kind::TemplateSpan:
    case ast::Kind::PrefixUnaryExpression:
      return true;
    default:
      return false;
  }
}

}  // namespace

// Whether the node is in a const context, found by walking up its parents rather than by tracking a scope, which
// `typeof` queries could make unreliable.
bool isInConstContext(ast::Node* node) {
  // An expression is in a const context if an ancestor is a const assertion.
  ast::Node* maybeAssertion = ast::findAncestor(node->parent, [](ast::Node* n) {
    // Stop at assertions or anything else that neither creates nor transfers const-ness.
    return ast::isAssertionExpression(n) || !isConstContextPropagatingKind(n->kind);
  });
  return maybeAssertion != nullptr && ast::isConstAssertion(maybeAssertion);
}

PseudoType* PseudoChecker::typeFromPrimitiveLiteralPrefix(ast::Node* node) {
  auto* prefix = node->asPrefixUnaryExpression();
  ast::Node* expr = node;
  if (prefix->operator_ == ast::Kind::PlusToken) {
    expr = prefix->operand;
  }
  ast::Node* inner = prefix->operand;
  if (inner->kind == ast::Kind::BigIntLiteral) {
    return newPseudoTypeMaybeConstLocation(arena_, node, newPseudoTypeBigIntLiteral(arena_, expr), pseudoTypeBigInt);
  }
  if (inner->kind == ast::Kind::NumericLiteral) {
    return newPseudoTypeMaybeConstLocation(arena_, node, newPseudoTypeNumericLiteral(arena_, expr), pseudoTypeNumber);
  }
  failBadSyntaxKind("unexpected operand of a primitive literal prefix");
}

PseudoType* PseudoChecker::typeFromTypeAssertion(ast::Node* expression, ast::Node* typeNode) {
  if (ast::isConstTypeReference(typeNode)) {
    return typeFromExpression(expression);
  }
  return newPseudoTypeDirect(arena_, typeNode);
}

PseudoType* PseudoChecker::typeFromFunctionLikeExpression(ast::Node* node) {
  ast::FunctionLikeBase* data = node->functionLikeData();
  if (data->fullSignature != nullptr) {
    return newPseudoTypeDirect(arena_, data->fullSignature);
  }
  PseudoType* returnType = createReturnFromSignature(node);
  std::span<ast::Node* const> typeParameters = cloneTypeParameters(data->typeParameters);
  std::span<PseudoParameter* const> parameters = cloneParameters(data->parameters);
  return newPseudoTypeSingleCallSignature(arena_, node, parameters, typeParameters, returnType);
}

std::span<ast::Node* const> PseudoChecker::cloneTypeParameters(ast::NodeList* nodes) {
  if (nodes == nullptr || nodes->nodes.empty()) {
    return {};
  }
  return arena_.copyArray<ast::Node*>(nodes->nodes);
}

namespace {

bool isUndefinedPseudoType(PseudoType* t) {
  return t->kind == PseudoTypeKind::Undefined ||
         (t->kind == PseudoTypeKind::MaybeConstLocation &&
          isUndefinedPseudoType(t->asPseudoTypeMaybeConstLocation()->constType));
}

bool typeNodeCouldReferToUndefined(ast::Node* node) {
  while (node->kind == ast::Kind::ParenthesizedType) {
    node = node->type();
  }
  switch (node->kind) {
    // These need symbolic or type resolution to know whether they refer to `undefined`, so they might.
    case ast::Kind::TypeReference:
    case ast::Kind::IndexedAccessType:
    case ast::Kind::TypeQuery:
    case ast::Kind::OptionalType:
    case ast::Kind::RestType:
    case ast::Kind::ImportType:
      return true;
    case ast::Kind::IntersectionType:
      return std::ranges::all_of(node->asIntersectionTypeNode()->types->nodes, typeNodeCouldReferToUndefined);
    case ast::Kind::UnionType:
      return std::ranges::any_of(node->asUnionTypeNode()->types->nodes, typeNodeCouldReferToUndefined);
    case ast::Kind::ConditionalType:  // Go treats this as possibly undefined, though a union of both branches fits.
      return true;
    case ast::Kind::TypeOperator:  // Go: suspect, a subset of `string | number | symbol` or `symbol`.
      return true;
    case ast::Kind::TypePredicate:  // Go: suspect, kept for Strada compatibility.
      return true;
    case ast::Kind::UndefinedKeyword:
      return true;
    default:
      return false;
  }
}

}  // namespace

// The inverse of `canAddUndefined` in Strada's expressionToTypeNode.
bool couldAlreadyReferToUndefinedType(PseudoType* t) {
  if (t->kind == PseudoTypeKind::NoResult || t->kind == PseudoTypeKind::Inferred || isUndefinedPseudoType(t)) {
    return true;
  }
  if (t->kind == PseudoTypeKind::MaybeConstLocation) {
    // Asking at all means the location is not const.
    return couldAlreadyReferToUndefinedType(t->asPseudoTypeMaybeConstLocation()->regularType);
  }
  if (t->kind == PseudoTypeKind::Direct) {
    return typeNodeCouldReferToUndefined(t->asPseudoTypeDirect()->typeNode);
  }
  if (t->kind == PseudoTypeKind::Union) {
    return std::ranges::any_of(t->asPseudoTypeUnion()->types, couldAlreadyReferToUndefinedType);
  }
  return false;
}

namespace {

bool isOptionalInitializedOrRestParameter(ast::Node* node) {
  auto* p = node->asParameterDeclaration();
  return p->dotDotDotToken != nullptr || p->initializer != nullptr || p->questionToken != nullptr;
}

// The index just past the last required parameter: a parameter with no question token, initializer or rest token.
// "Has a required parameter after index i" is then `i + 1 < lastRequired`.
int lastRequiredParamIndex(std::span<ast::Node* const> params) {
  for (int i = static_cast<int>(params.size()) - 1; i >= 0; --i) {
    if (!isOptionalInitializedOrRestParameter(params[static_cast<size_t>(i)])) {
      return i + 1;
    }
  }
  return 0;
}

}  // namespace

PseudoType* PseudoChecker::addUndefinedIfDefinitelyRequired(PseudoType* expr) {
  // Strada asked the emit resolver whether `undefined` was needed; the syntactic checks give the same result,
  // because a pseudo-type that does not match the checker's type is discarded later for an inference error.
  if (couldAlreadyReferToUndefinedType(expr)) {
    return expr;
  }
  PseudoType* types[] = {expr, pseudoTypeUndefined};
  return newPseudoTypeUnion(arena_, types);
}

PseudoType* PseudoChecker::typeFromParameter(ast::Node* node) {
  ast::Node* parent = node->parent;
  if (parent->kind == ast::Kind::SetAccessor) {
    return getTypeOfAccessor(parent);
  }
  // Without an initializer, parameter position never matters.
  if (node->initializer() == nullptr) {
    if (ast::Node* t = node->type(); t != nullptr) {
      return newPseudoTypeDirect(arena_, t);
    }
    return newPseudoTypeNoResult(arena_, node);
  }
  std::span<ast::Node* const> p = parent->parameters();
  int selfIdx = static_cast<int>(std::ranges::find(p, node) - p.begin());
  if (static_cast<size_t>(selfIdx) == p.size()) {
    selfIdx = -1;
  }
  int lastRequired = lastRequiredParamIndex(p);
  return typeFromParameterWorker(node, selfIdx, lastRequired);
}

PseudoType* PseudoChecker::typeFromParameterWorker(ast::Node* node, int selfIdx, int lastRequired) {
  ast::Node* parent = node->parent;
  if (parent->kind == ast::Kind::SetAccessor) {
    return getTypeOfAccessor(parent);
  }
  bool hasRequiredAfter = selfIdx < lastRequired - 1;
  if (ast::Node* declaredType = node->type(); declaredType != nullptr) {
    PseudoType* result = newPseudoTypeDirect(arena_, declaredType);
    // Under strict null checks, an initialized parameter followed by a required one gets `| undefined`, as the
    // checker's getTypeOfParameter adds optionality for initialized parameters.
    if (strictNullChecks_ && node->initializer() != nullptr && hasRequiredAfter) {
      return addUndefinedIfDefinitelyRequired(result);
    }
    return result;
  }
  if (node->initializer() != nullptr && ast::isIdentifier(node->name()) && !isContextuallyTyped(node)) {
    PseudoType* expr = typeFromExpression(node->initializer());
    if (expr != nullptr && isInferredWithoutErrors(expr)) {
      // Move the error up to the parameter.
      ast::Node* errorNodes[] = {node};
      expr = newPseudoTypeInferredWithErrors(arena_, expr->asPseudoTypeInferred()->expression, false, errorNodes);
    }
    if (!strictNullChecks_) {
      return expr;
    }
    if (!hasRequiredAfter) {
      return expr;
    }
    // A required parameter after this one means `| undefined` must be written on this one, if not already there.
    return addUndefinedIfDefinitelyRequired(expr);
  }
  // Strada's isolatedDeclarations checker does not infer a parameter type from binding pattern names, though the
  // real checker does; Go keeps that limitation.
  return newPseudoTypeNoResult(arena_, node);
}

std::span<PseudoParameter* const> PseudoChecker::cloneParameters(ast::NodeList* nodes) {
  if (nodes == nullptr || nodes->nodes.empty()) {
    return {};
  }
  int lastRequired = lastRequiredParamIndex(nodes->nodes);
  std::vector<PseudoParameter*> result;
  result.reserve(nodes->nodes.size());
  for (size_t i = 0; i < nodes->nodes.size(); ++i) {
    ast::Node* e = nodes->nodes[i];
    auto* p = e->asParameterDeclaration();
    bool optional = p->questionToken != nullptr;
    if (!optional && p->initializer != nullptr) {
      // An initialized parameter is optional only if every later parameter is optional, initialized or rest,
      // matching the checker's isOptionalParameter.
      optional = static_cast<int>(i) >= lastRequired - 1;
    }
    result.push_back(newPseudoParameter(arena_, p->dotDotDotToken != nullptr, e->name(), optional,
                                        typeFromParameterWorker(e, static_cast<int>(i), lastRequired)));
  }
  return arena_.copyArray<PseudoParameter*>(result);
}

namespace {

bool isContextuallyTyped(ast::Node* node) {
  return ast::findAncestor(node->parent, [](ast::Node* n) {
           // Calls or parent type annotations (but not a function expression's return type) may affect the inferred
           // type, so local inference is unreliable.
           if (ast::isCallExpression(n)) {
             return true;
           }
           if (ast::isSatisfiesExpression(n)) {
             return true;
           }
           if ((ast::isVariableParameterOrProperty(n) || ast::isAssertionExpression(n)) && n->type() != nullptr &&
               !ast::isConstAssertion(n)) {
             return true;
           }
           return ast::isJsxElement(n) || ast::isJsxExpression(n);
         }) != nullptr;
}

}  // namespace

}  // namespace tspp::pseudochecker

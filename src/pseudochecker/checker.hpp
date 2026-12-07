#pragma once

// Go pseudochecker/checker.go: a limited "checker" that returns pseudo-types of expressions, mostly those that
// trivially have type nodes. Declaration emit and isolatedDeclarations use it to decide which syntax a declaration's
// type can be written from.

#include <span>
#include <vector>

#include "ast/node.hpp"
#include "ast/utilities.hpp"
#include "core/arena.hpp"
#include "pseudochecker/type.hpp"

namespace tspp::pseudochecker {

class PseudoChecker {
 public:
  PseudoChecker(bool strictNullChecks, bool exactOptionalPropertyTypes)
      : strictNullChecks_(strictNullChecks), exactOptionalPropertyTypes_(exactOptionalPropertyTypes) {}
  PseudoChecker(const PseudoChecker&) = delete;
  PseudoChecker& operator=(const PseudoChecker&) = delete;

  // The pseudo-types, which live as long as this checker.
  core::Arena& arena() { return arena_; }

  // lookup.go
  PseudoType* getReturnTypeOfSignature(ast::Node* signatureNode);
  PseudoType* getTypeOfAccessor(ast::Node* accessor);
  PseudoType* getTypeOfExpression(ast::Node* node);
  PseudoType* getTypeOfDeclaration(ast::Node* node);

 private:
  PseudoType* typeFromPropertyAssignment(ast::Node* node);
  PseudoType* typeFromExpandoProperty(ast::Node* node);
  PseudoType* typeFromProperty(ast::Node* node);
  PseudoType* typeFromVariable(ast::Node* declaration);
  PseudoType* typeFromAccessor(ast::Node* accessor);
  ast::Node* getTypeAnnotationFromAllAccessorDeclarations(ast::Node* node,
                                                          const ast::AllAccessorDeclarations& accessors);
  ast::Node* getTypeAnnotationFromAccessor(ast::Node* node);
  PseudoType* createReturnFromSignature(ast::Node* fn);
  PseudoType* typeFromSingleReturnExpression(ast::Node* fn);
  PseudoType* typeFromExpression(ast::Node* node);
  PseudoType* typeFromObjectLiteral(ast::Node* node);
  PseudoObjectElement* getAccessorMember(ast::Node* accessor, ast::Node* name);
  std::vector<ast::Node*> canGetTypeFromObjectLiteral(ast::Node* node);
  PseudoType* typeFromArrayLiteral(ast::Node* node);
  std::vector<ast::Node*> canGetTypeFromArrayLiteral(ast::Node* node);
  PseudoType* typeFromPrimitiveLiteralPrefix(ast::Node* node);
  PseudoType* typeFromTypeAssertion(ast::Node* expression, ast::Node* typeNode);
  PseudoType* typeFromFunctionLikeExpression(ast::Node* node);
  std::span<ast::Node* const> cloneTypeParameters(ast::NodeList* nodes);
  PseudoType* addUndefinedIfDefinitelyRequired(PseudoType* expr);
  PseudoType* typeFromParameter(ast::Node* node);
  PseudoType* typeFromParameterWorker(ast::Node* node, int selfIdx, int lastRequired);
  std::span<PseudoParameter* const> cloneParameters(ast::NodeList* nodes);

  core::Arena arena_;
  bool strictNullChecks_;
  [[maybe_unused]] bool exactOptionalPropertyTypes_;
};

bool isInConstContext(ast::Node* node);
bool couldAlreadyReferToUndefinedType(PseudoType* t);

}  // namespace tspp::pseudochecker

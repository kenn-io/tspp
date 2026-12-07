#pragma once

// Port of tsc/internal/checker/emitresolver.go: the checker queries declaration emit makes. The parts ported so far.

#include <string_view>
#include <vector>

#include "ast/modifierflags.gen.hpp"
#include "ast/node.hpp"
#include "ast/symbolflags.gen.hpp"
#include "printer/emitresolver.hpp"

namespace tspp::checker {

class Checker;

class EmitResolver {
 public:
  explicit EmitResolver(Checker& checker) : checker_(&checker) {}

  bool isOptionalParameter(ast::Node* node);
  bool isLateBound(ast::Node* node);
  bool isDeclarationVisible(ast::Node* node);
  void precalculateDeclarationEmitVisibility(ast::SourceFile* file);
  printer::SymbolAccessibilityResult isEntityNameVisible(ast::Node* entityName, ast::Node* enclosingDeclaration);
  bool isImplementationOfOverload(ast::Node* node);
  bool isLiteralConstDeclaration(ast::Node* node);
  printer::SymbolAccessibilityResult isSymbolAccessible(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                                        ast::SymbolFlags meaning, bool shouldComputeAliasToMarkVisible);
  ast::ModifierFlags getEffectiveDeclarationFlags(ast::Node* node, ast::ModifierFlags flags);
  bool requiresAddingImplicitUndefined(ast::Node* node, ast::Symbol* symbol, ast::Node* enclosingDeclaration);
  // Go CreateTypeOfDeclaration, CreateReturnTypeOfSignatureDeclaration and the other node builder entry points
  // declaration emit uses: tspp builds no type nodes, so these only establish that serializing the type would report
  // nothing, and record the call unported when they cannot.
  // They return the aliasing statements the tracker paints late.
  std::string getElementAccessExpressionName(ast::Node* expression);
  ast::Node* getReferencedValueDeclaration(ast::Node* node);
  ast::Node* getReferencedMemberValueDeclaration(ast::Node* node);
  std::vector<ast::Node*> createTypeOfDeclaration(ast::Node* declaration, ast::Node* enclosingDeclaration);
  std::vector<ast::Node*> createLateBoundIndexSignatures(ast::Node* container, ast::Node* enclosingDeclaration);
  std::vector<ast::Node*> createLiteralConstValue(ast::Node* node);
  std::vector<ast::Node*> createTypeOfExpression(ast::Node* expression, ast::Node* enclosingDeclaration);
  bool isThisPropertyAssignmentDeclarationRedundant(ast::Node* node);
  std::vector<ast::Node*> createReturnTypeOfSignatureDeclaration(ast::Node* signatureDeclaration,
                                                                 ast::Node* enclosingDeclaration);
  void recordNotPorted(std::string_view fn);
  Checker& checker() { return *checker_; }

 private:
  bool aliasMarkingVisitor(ast::Node* node);
  void markLinkedAliases(ast::Node* node);

  Checker* checker_;
};

}  // namespace tspp::checker

#pragma once

// Port of tsc/internal/checker/emitresolver.go: the checker queries declaration emit makes. The parts ported so far.

#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "ast/modifierflags.gen.hpp"
#include "ast/node.hpp"
#include "ast/symbolflags.gen.hpp"
#include "evaluator/evaluator.hpp"
#include "nodebuilder/types.hpp"
#include "printer/emitresolver.hpp"

namespace tspp::printer {
class EmitContext;
}

namespace tspp::checker {

class Checker;
class NodeBuilder;

class EmitResolver {
 public:
  explicit EmitResolver(Checker& checker);
  ~EmitResolver();
  EmitResolver(const EmitResolver&) = delete;
  EmitResolver& operator=(const EmitResolver&) = delete;

  bool isOptionalParameter(ast::Node* node);
  bool isLateBound(ast::Node* node);
  evaluator::Result getEnumMemberValue(ast::Node* node);
  bool isDeclarationVisible(ast::Node* node);
  void precalculateDeclarationEmitVisibility(ast::SourceFile* file);
  printer::SymbolAccessibilityResult isEntityNameVisible(ast::Node* entityName, ast::Node* enclosingDeclaration);
  bool isImplementationOfOverload(ast::Node* node);
  bool isImportRequiredByAugmentation(ast::Node* decl);
  bool isDefinitelyReferenceToGlobalSymbolObject(ast::Node* node);
  bool isLiteralConstDeclaration(ast::Node* node);
  bool isExpandoFunctionDeclaration(ast::Node* node);
  printer::SymbolAccessibilityResult isSymbolAccessible(ast::Symbol* symbol, ast::Node* enclosingDeclaration,
                                                        ast::SymbolFlags meaning, bool shouldComputeAliasToMarkVisible);
  ast::ModifierFlags getEffectiveDeclarationFlags(ast::Node* node, ast::ModifierFlags flags);
  bool requiresAddingImplicitUndefined(ast::Node* node, ast::Symbol* symbol, ast::Node* enclosingDeclaration);
  // Go MarkLinkedReferencesRecursively: marks the aliases every node of file references, as import elision needs.
  void markLinkedReferencesRecursively(ast::SourceFile* file);
  std::string getElementAccessExpressionName(ast::Node* expression);
  ast::Node* getReferencedValueDeclaration(ast::Node* node);
  ast::Node* getReferencedMemberValueDeclaration(ast::Node* node);
  // The node builder entry points. tspp prints no declaration files, so declaration emit keeps the builder's nodes
  // only to tell whether it failed; the tracker receives what the builder reports.
  ast::Node* createReturnTypeOfSignatureDeclaration(ast::Node* signatureDeclaration, ast::Node* enclosingDeclaration,
                                                    nodebuilder::Flags flags, nodebuilder::InternalFlags internalFlags,
                                                    nodebuilder::SymbolTracker* tracker);
  std::vector<ast::Node*> createTypeParametersOfSignatureDeclaration(ast::Node* signatureDeclaration,
                                                                     ast::Node* enclosingDeclaration,
                                                                     nodebuilder::Flags flags,
                                                                     nodebuilder::InternalFlags internalFlags,
                                                                     nodebuilder::SymbolTracker* tracker);
  ast::Node* createTypeOfDeclaration(ast::Node* declaration, ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                                     nodebuilder::InternalFlags internalFlags, nodebuilder::SymbolTracker* tracker);
  ast::Node* createLiteralConstValue(ast::Node* node, nodebuilder::SymbolTracker* tracker);
  ast::Node* createTypeOfExpression(ast::Node* expression, ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                                    nodebuilder::InternalFlags internalFlags, nodebuilder::SymbolTracker* tracker);
  std::vector<ast::Node*> createLateBoundIndexSignatures(ast::Node* container, ast::Node* enclosingDeclaration,
                                                         nodebuilder::Flags flags,
                                                         nodebuilder::InternalFlags internalFlags,
                                                         nodebuilder::SymbolTracker* tracker);
  evaluator::Value getConstantValue(ast::Node* node);
  std::span<ast::Symbol* const> getPropertiesOfContainerFunction(ast::Node* node);
  ast::Node* tryJSTypeNodeToTypeNode(ast::Node* typeNode, ast::Node* enclosingDeclaration, nodebuilder::Flags flags,
                                     nodebuilder::InternalFlags internalFlags, nodebuilder::SymbolTracker* tracker);
  bool isThisPropertyAssignmentDeclarationRedundant(ast::Node* node);
  void recordNotPorted(std::string_view fn);
  Checker& checker() { return *checker_; }

 private:
  bool aliasMarkingVisitor(ast::Node* node);
  void markLinkedAliases(ast::Node* node);

  NodeBuilder& nodeBuilder();

  Checker* checker_;
  // Checker-owned, so the nodes built for one file outlive its resolver; see Checker::declarationEmitContext.
  printer::EmitContext* emitContext_;
  std::unique_ptr<NodeBuilder> requestNodeBuilder_;
};

}  // namespace tspp::checker

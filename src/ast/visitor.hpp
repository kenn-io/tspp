#pragma once

// Port of tsc/internal/ast/visitor.go: NodeVisitor, which rebuilds a tree through the factory's update methods.

#include <functional>
#include <span>

#include "ast/node.hpp"
#include "core/assert.hpp"

namespace tspp::ast {

class NodeVisitor;

// These hooks are used to intercept the default behavior of the visitor. An empty function is an unset hook.
struct NodeVisitorHooks {
  // Overrides visiting a Node. Only invoked by the visitEachChild method on a given Node subtype.
  std::function<Node*(Node* node, NodeVisitor& v)> visitNode;
  // Overrides visiting a TokenNode. Only invoked by the visitEachChild method on a given Node subtype.
  std::function<Node*(Node* node, NodeVisitor& v)> visitToken;
  // Overrides visiting a NodeList. Only invoked by the visitEachChild method on a given Node subtype.
  std::function<NodeList*(NodeList* nodes, NodeVisitor& v)> visitNodes;
  // Overrides visiting a ModifierList. Only invoked by the visitEachChild method on a given Node subtype.
  std::function<ModifierList*(ModifierList* nodes, NodeVisitor& v)> visitModifiers;
  // Overrides visiting a Node when it is the embedded statement body of an iteration statement, `if` statement, or
  // `with` statement. Only invoked by the visitEachChild method on a given Node subtype.
  std::function<Node*(Node* node, NodeVisitor& v)> visitEmbeddedStatement;
  // Overrides visiting a Node when it is the embedded statement body of an iteration statement. Only invoked by the
  // visitEachChild method on a given Node subtype.
  std::function<Node*(Node* node, NodeVisitor& v)> visitIterationBody;
  // Overrides visiting a ParameterList. Only invoked by the visitEachChild method on a given Node subtype.
  std::function<NodeList*(NodeList* nodes, NodeVisitor& v)> visitParameters;
  // Overrides visiting a function body. Only invoked by the visitEachChild method on a given Node subtype.
  std::function<Node*(Node* node, NodeVisitor& v)> visitFunctionBody;
  // Overrides visiting a variable environment. Only invoked by the visitEachChild method on a given Node subtype.
  std::function<NodeList*(NodeList* nodes, NodeVisitor& v)> visitTopLevelStatements;
};

class NodeVisitor {
 public:
  NodeVisitor(std::function<Node*(Node* node)> visit, NodeFactory* factory, NodeVisitorHooks hooks);

  std::function<Node*(Node* node)> visit;  // Required. The callback used to visit a node
  NodeFactory* factory;                    // Required. The NodeFactory used to produce new nodes
  NodeVisitorHooks hooks;                  // Hooks to be invoked when visiting a node

  Node* visitNode(Node* node);
  Node* visitEmbeddedStatement(Node* node);
  NodeList* visitNodes(NodeList* nodes);
  ModifierList* visitModifiers(ModifierList* nodes);
  // Go returns (result, changed); `changed` is the out parameter here.
  std::span<Node* const> visitSlice(std::span<Node* const> nodes, bool& changed);
  Node* visitEachChild(Node* node);

  // The unexported Go helpers that generated visitEachChild implementations call: each applies its hook if set.
  // Where an unexported name collides with an exported one once both are lowerCamel, it gains a Hooked suffix.
  Node* visitNodeHooked(Node* node);
  Node* visitEmbeddedStatementHooked(Node* node);
  Node* visitIterationBody(Node* node);
  Node* visitFunctionBody(Node* node);
  Node* visitToken(Node* node);
  NodeList* visitNodesHooked(NodeList* nodes);
  ModifierList* visitModifiersHooked(ModifierList* nodes);
  NodeList* visitParameters(NodeList* nodes);
  NodeList* visitTopLevelStatements(NodeList* nodes);
  Node* liftToBlock(Node* node);

  // core.SameMap over a raw node slice with requiredChild(n, visitNode(n)), as generated visitors do.
  std::span<Node* const> sameMapNodes(std::span<Node* const> nodes);
};

// Panics if visiting a non-nil required child returned nil.
template <class T>
T* requiredChild(T* original, T* child) {
  TSPP_ASSERT(original == nullptr || child != nullptr, "Visitor returned nil for a required child");
  return child;
}

}  // namespace tspp::ast

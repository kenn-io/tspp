// Port of tsc/internal/ast/visitor.go.

#include "ast/visitor.hpp"

#include <utility>
#include <vector>

#include "ast/ast.hpp"

namespace tspp::ast {

NodeVisitor::NodeVisitor(std::function<Node*(Node* node)> visitFn, NodeFactory* nodeFactory, NodeVisitorHooks nodeHooks)
    : visit(std::move(visitFn)), factory(nodeFactory), hooks(std::move(nodeHooks)) {
  TSPP_ASSERT(factory != nullptr, "NodeVisitor needs a factory");
}

// Visits a Node, possibly returning a new Node in its place.
//
//   - If the input node is nil, then the output is nil.
//   - If v.Visit is nil, then the output is the input.
//   - If v.Visit returns nil, then the output is nil.
//   - If v.Visit returns a SyntaxList Node, then the output is the only child of the SyntaxList Node.
Node* NodeVisitor::visitNode(Node* node) {
  if (node == nullptr || !visit) {
    return node;
  }
  Node* visited = visit(node);
  if (visited != nullptr && visited->kind == Kind::SyntaxList) {
    std::span<Node* const> nodes = visited->asSyntaxList()->children;
    if (nodes.size() != 1) {
      core::fatal("Expected only a single node to be written to output");
    }
    visited = nodes[0];
    if (visited != nullptr && visited->kind == Kind::SyntaxList) {
      core::fatal("The result of visiting and lifting a Node may not be SyntaxList");
    }
  }
  return visited;
}

// Visits an embedded Statement (i.e., the single statement body of a loop, `if..else` branch, etc.), possibly
// returning a new Statement in its place.
Node* NodeVisitor::visitEmbeddedStatement(Node* node) {
  if (node == nullptr || !visit) {
    return node;
  }
  Node* visited = visit(node);
  if (visited == nullptr) {
    return nullptr;
  }
  return liftToBlock(visited);
}

// Visits a NodeList, possibly returning a new NodeList in its place. If this method returns a new NodeList for any
// reason, it will have the same Loc as the input NodeList.
NodeList* NodeVisitor::visitNodes(NodeList* nodes) {
  if (nodes == nullptr || !visit) {
    return nodes;
  }
  bool changed = false;
  std::span<Node* const> result = visitSlice(nodes->nodes, changed);
  if (changed) {
    NodeList* list = factory->newNodeList(result);
    list->loc = nodes->loc;
    return list;
  }
  return nodes;
}

// Visits a ModifierList, possibly returning a new ModifierList in its place.
ModifierList* NodeVisitor::visitModifiers(ModifierList* nodes) {
  if (nodes == nullptr || !visit) {
    return nodes;
  }
  bool changed = false;
  std::span<Node* const> result = visitSlice(nodes->nodes, changed);
  if (changed) {
    ModifierList* list = factory->newModifierList(result);
    list->loc = nodes->loc;
    return list;
  }
  return nodes;
}

// Visits a slice of Nodes, returning the resulting slice and whether the slice was changed. A changed slice is
// returned as a temporary that the caller copies (newNodeList and newModifierList copy into the arena).
std::span<Node* const> NodeVisitor::visitSlice(std::span<Node* const> nodes, bool& changed) {
  changed = false;
  if (nodes.empty() || !visit) {
    return nodes;
  }
  for (size_t i = 0; i < nodes.size(); i++) {
    Node* node = nodes[i];
    Node* visited = visit(node);
    if (visited == nullptr || visited != node) {
      std::vector<Node*> updated(nodes.begin(), nodes.begin() + static_cast<ptrdiff_t>(i));
      for (;;) {
        // finish prior loop
        if (visited == nullptr) {
          // do nothing
        } else if (visited->kind == Kind::SyntaxList) {
          std::span<Node* const> children = visited->asSyntaxList()->children;
          updated.insert(updated.end(), children.begin(), children.end());
        } else {
          updated.push_back(visited);
        }
        i++;
        // loop over remaining elements
        if (i >= nodes.size()) {
          break;
        }
        node = nodes[i];
        visited = visit(node);
      }
      changed = true;
      return factory->arena().copyArray<Node*>(updated);
    }
  }
  return nodes;
}

// Visits each child of a Node, possibly returning a new Node of the same kind in its place.
Node* NodeVisitor::visitEachChild(Node* node) {
  if (node == nullptr || !visit) {
    return node;
  }
  return node->visitEachChild(*this);
}

Node* NodeVisitor::visitNodeHooked(Node* node) {
  if (hooks.visitNode) {
    return hooks.visitNode(node, *this);
  }
  return visitNode(node);
}

Node* NodeVisitor::visitEmbeddedStatementHooked(Node* node) {
  if (hooks.visitEmbeddedStatement) {
    return hooks.visitEmbeddedStatement(node, *this);
  }
  if (hooks.visitNode) {
    return liftToBlock(hooks.visitNode(node, *this));
  }
  return visitEmbeddedStatement(node);
}

Node* NodeVisitor::visitIterationBody(Node* node) {
  if (hooks.visitIterationBody) {
    return hooks.visitIterationBody(node, *this);
  }
  return visitEmbeddedStatementHooked(node);
}

Node* NodeVisitor::visitFunctionBody(Node* node) {
  if (hooks.visitFunctionBody) {
    return hooks.visitFunctionBody(node, *this);
  }
  return visitNodeHooked(node);
}

Node* NodeVisitor::visitToken(Node* node) {
  if (hooks.visitToken) {
    return hooks.visitToken(node, *this);
  }
  return visitNode(node);
}

NodeList* NodeVisitor::visitNodesHooked(NodeList* nodes) {
  if (hooks.visitNodes) {
    return hooks.visitNodes(nodes, *this);
  }
  return visitNodes(nodes);
}

ModifierList* NodeVisitor::visitModifiersHooked(ModifierList* nodes) {
  if (hooks.visitModifiers) {
    return hooks.visitModifiers(nodes, *this);
  }
  return visitModifiers(nodes);
}

NodeList* NodeVisitor::visitParameters(NodeList* nodes) {
  if (hooks.visitParameters) {
    return hooks.visitParameters(nodes, *this);
  }
  return visitNodesHooked(nodes);
}

NodeList* NodeVisitor::visitTopLevelStatements(NodeList* nodes) {
  if (hooks.visitTopLevelStatements) {
    return hooks.visitTopLevelStatements(nodes, *this);
  }
  return visitNodesHooked(nodes);
}

Node* NodeVisitor::liftToBlock(Node* node) {
  std::span<Node* const> nodes;
  Node* single[1] = {node};
  if (node != nullptr) {
    if (node->kind == Kind::SyntaxList) {
      nodes = node->asSyntaxList()->children;
    } else {
      nodes = single;
    }
  }
  if (nodes.size() == 1) {
    node = nodes[0];
  } else {
    node = factory->newBlock(factory->newNodeList(nodes), true /*multiLine*/);
  }
  if (node->kind == Kind::SyntaxList) {
    core::fatal("The result of visiting and lifting a Node may not be SyntaxList");
  }
  return node;
}

std::span<Node* const> NodeVisitor::sameMapNodes(std::span<Node* const> nodes) {
  for (size_t i = 0; i < nodes.size(); i++) {
    Node* mapped = requiredChild(nodes[i], visitNodeHooked(nodes[i]));
    if (mapped != nodes[i]) {
      std::span<Node*> result = factory->arena().makeArray<Node*>(nodes.size());
      for (size_t j = 0; j < i; j++) {
        result[j] = nodes[j];
      }
      result[i] = mapped;
      for (size_t j = i + 1; j < nodes.size(); j++) {
        result[j] = requiredChild(nodes[j], visitNodeHooked(nodes[j]));
      }
      return result;
    }
  }
  return nodes;
}

}  // namespace tspp::ast

// Port of tsc/internal/ast/deepclone.go.

#include "ast/ast.hpp"
#include "ast/visitor.hpp"

namespace tspp::ast {

namespace {

// Go builds this visitor from closures that refer to the visitor itself; the visit callback here does the same
// through a pointer set once the visitor exists.
NodeVisitor getDeepCloneVisitor(NodeFactory& f, bool syntheticLocation, NodeVisitor*& self) {
  NodeVisitorHooks hooks;
  hooks.visitNodes = [syntheticLocation](NodeList* nodes, NodeVisitor& v) -> NodeList* {
    if (nodes == nullptr) {
      return nullptr;
    }
    NodeList* visited = v.visitNodes(nodes);
    NodeList* newList;
    if (visited != nodes) {
      newList = visited;
    } else {
      newList = nodes->clone(*v.factory);
    }
    if (syntheticLocation) {
      newList->loc = core::newTextRange(-1, -1);
      if (nodes->hasTrailingComma()) {
        newList->nodes.back()->loc = core::newTextRange(-2, -2);
      }
    }
    return newList;
  };
  hooks.visitModifiers = [syntheticLocation](ModifierList* nodes, NodeVisitor& v) -> ModifierList* {
    if (nodes == nullptr) {
      return nullptr;
    }
    ModifierList* visited = v.visitModifiers(nodes);
    ModifierList* newList;
    if (visited != nodes) {
      newList = visited;
    } else {
      newList = nodes->clone(*v.factory);
    }
    if (syntheticLocation) {
      newList->loc = core::newTextRange(-1, -1);
      if (nodes->hasTrailingComma()) {
        newList->nodes.back()->loc = core::newTextRange(-2, -2);
      }
    }
    return newList;
  };
  auto visit = [&f, syntheticLocation, &self](Node* node) -> Node* {
    Node* visited = self->visitEachChild(node);
    if (visited != node) {
      if (syntheticLocation) {
        visited->loc = core::newTextRange(-1, -1);
      }
      return visited;
    }
    // forcibly clone leaf nodes, which will then cascade new nodes/arrays upwards via `update` calls
    Node* c = node->clone(f);
    // In strada, `factory.cloneNode` was dynamic and did _not_ clone positions for any "special cases", meanwhile
    // Node.Clone in corsa reliably uses `Update` calls for all nodes and so copies locations by default. Deep clones
    // are done to copy a node across files, so here, we explicitly make the location range synthetic on all cloned
    // nodes
    if (syntheticLocation) {
      c->loc = core::newTextRange(-1, -1);
    }
    return c;
  };
  return NodeVisitor(visit, &f, std::move(hooks));
}

}  // namespace

Node* NodeFactory::deepCloneNode(Node* node) {
  NodeVisitor* self = nullptr;
  NodeVisitor visitor = getDeepCloneVisitor(*this, true /*syntheticLocation*/, self);
  self = &visitor;
  return visitor.visitNode(node);
}

Node* NodeFactory::deepCloneReparse(Node* node) {
  if (node != nullptr) {
    NodeVisitor* self = nullptr;
    NodeVisitor visitor = getDeepCloneVisitor(*this, false /*syntheticLocation*/, self);
    self = &visitor;
    node = visitor.visitNode(node);
    setParentInChildren(node);
    node->flags |= NodeFlags::Reparsed;
  }
  return node;
}

ModifierList* NodeFactory::deepCloneReparseModifiers(ModifierList* modifiers) {
  NodeVisitor* self = nullptr;
  NodeVisitor visitor = getDeepCloneVisitor(*this, false /*syntheticLocation*/, self);
  self = &visitor;
  return visitor.visitModifiers(modifiers);
}

}  // namespace tspp::ast

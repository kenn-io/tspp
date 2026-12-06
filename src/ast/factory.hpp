#pragma once

// NodeFactory from tsc/internal/ast/ast.go. Every node and list it creates lives in its arena; the factory owns
// the arena, so a source file keeps its factory (and so its nodes) alive.

#include <functional>
#include <span>
#include <string_view>

#include "ast/node.hpp"
#include "ast/nodes.gen.hpp"
#include "core/arena.hpp"

namespace tspp::ast {

struct NodeFactoryHooks {
  std::function<void(Node* node)> onCreate;                  // Hooks the creation of a node.
  std::function<void(Node* node, Node* original)> onUpdate;  // Hooks the updating of a node.
  std::function<void(Node* node, Node* original)> onClone;   // Hooks the cloning of a node.
};

class NodeFactory {
 public:
  explicit NodeFactory(NodeFactoryHooks hooks = {}) : hooks_(std::move(hooks)) {}

  core::Arena& arena() { return arena_; }
  int32_t nodeCount() const { return nodeCount_; }
  int32_t textCount() const { return textCount_; }

  // Text that lies inside this range (the source text) is stored as a view into it; other text is copied into the
  // arena, so a node's text never refers to a temporary buffer.
  void setSourceText(std::string_view text) { sourceText_ = text; }

  NodeList* newNodeList(std::span<Node* const> nodes);
  ModifierList* newModifierList(std::span<Node* const> nodes);
  Node* newModifier(Kind kind);

  Node* updateNode(Node* updated, Node* original);
  Node* cloneNode(Node* updated, Node* original);

#include "ast/factory_methods.gen.inc"

 private:
  Node* newNode(Kind kind, Node* node);
  std::string_view internText(std::string_view text);
  std::span<const std::string_view> internTexts(std::span<const std::string_view> texts);

  core::Arena arena_;
  NodeFactoryHooks hooks_;
  std::string_view sourceText_;
  int32_t nodeCount_ = 0;
  int32_t textCount_ = 0;
};

}  // namespace tspp::ast

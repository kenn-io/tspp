#pragma once

// NodeFactory from tsc/internal/ast/ast.go. Every node and list it creates lives in its arena; the factory owns
// the arena, so a source file keeps its factory (and so its nodes) alive.

#include <array>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "ast/node.hpp"
#include "ast/nodes.gen.hpp"
#include "ast/parseoptions.hpp"
#include "core/arena.hpp"

namespace tspp::ast {

struct NodeFactoryHooks {
  std::function<void(Node* node)> onCreate;                  // Hooks the creation of a node.
  std::function<void(Node* node, Node* original)> onUpdate;  // Hooks the updating of a node.
  std::function<void(Node* node, Node* original)> onClone;   // Hooks the cloning of a node.
};

class NodeFactory {
 public:
  explicit NodeFactory(NodeFactoryHooks hooks = {}, size_t initialArenaSize = 4 * 1024);
  ~NodeFactory();
  NodeFactory(const NodeFactory&) = delete;
  NodeFactory& operator=(const NodeFactory&) = delete;

  core::Arena& arena() { return arena_; }
  int32_t nodeCount() const { return nodeCount_; }
  int32_t textCount() const { return textCount_; }
  void setDenseFileUid(uint32_t fileUid) { denseFileUid_ = fileUid; }
  uint32_t denseFileUid() const { return denseFileUid_; }
  std::array<uint32_t, 3> denseNodeCounts() const { return denseNodeCounts_; }

  // Text that lies inside this range (the source text) is stored as a view into it; other text is copied into the
  // arena, so a node's text never refers to a temporary buffer.
  void setSourceText(std::string_view text) { sourceText_ = text; }

  // ast.go NewSourceFile. A SourceFile holds strings and vectors, so it lives on the heap rather than in the arena;
  // the factory owns it until releaseSourceFile hands it to the caller.
  Node* newSourceFile(const SourceFileParseOptions& opts, std::string_view text, NodeList* statements,
                      Node* endOfFileToken);
  std::unique_ptr<SourceFile> releaseSourceFile(SourceFile* file);

  NodeList* newNodeList(std::span<Node* const> nodes);
  ModifierList* newModifierList(std::span<Node* const> nodes);
  Node* newModifier(Kind kind);

  Node* updateNode(Node* updated, Node* original);
  Node* cloneNode(Node* updated, Node* original);

  // deepclone.go
  Node* deepCloneNode(Node* node);
  Node* deepCloneReparse(Node* node);
  ModifierList* deepCloneReparseModifiers(ModifierList* modifiers);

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
  uint32_t denseFileUid_ = 0;
  std::array<uint32_t, 3> denseNodeCounts_ = {};
  std::vector<std::unique_ptr<SourceFile>> sourceFiles_;
};

}  // namespace tspp::ast

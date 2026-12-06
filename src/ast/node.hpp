#pragma once

// The node header and node lists of tsc/internal/ast/ast.go. Every concrete node struct (nodes.gen.hpp) derives
// from Node first, so a Node* and the concrete pointer have the same address, as in Go, where every concrete node
// embeds Node at offset zero.

#include <cstdint>
#include <span>
#include <string_view>

#include "ast/forward.gen.hpp"
#include "ast/kind.gen.hpp"
#include "ast/modifierflags.gen.hpp"
#include "ast/nodeflags.gen.hpp"
#include "ast/tokenflags.hpp"
#include "core/function_ref.hpp"
#include "core/text.hpp"

namespace tspp::ast {

struct Node;
struct Symbol;
struct FlowNode;
class SymbolTable;
class NodeFactory;
struct SourceFile;

// Returns true to stop the traversal.
using Visitor = core::FunctionRef<bool(Node*)>;

struct NodeList {
  core::TextRange loc;
  std::span<Node* const> nodes;

  int32_t pos() const { return loc.pos(); }
  int32_t end() const { return loc.end(); }
  bool hasTrailingComma() const;
  NodeList* clone(NodeFactory& f) const;
};

struct ModifierList : NodeList {
  ModifierFlags modifierFlags = ModifierFlags::None;

  ModifierList* clone(NodeFactory& f) const;
};

struct Node {
  Kind kind = Kind::Unknown;
  NodeFlags flags = NodeFlags::None;
  core::TextRange loc;
  Node* parent = nullptr;

  int32_t pos() const { return loc.pos(); }
  int32_t end() const { return loc.end(); }

#include "ast/node_methods.gen.inc"
};

// Go's NodeBase embeds NodeDefault, which embeds Node.
struct NodeBase : Node {};

}  // namespace tspp::ast

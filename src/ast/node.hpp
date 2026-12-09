#pragma once

// The node header and node lists of tsc/internal/ast/ast.go. Every concrete node struct (nodes.gen.hpp) derives
// from Node first, so a Node* and the concrete pointer have the same address, as in Go, where every concrete node
// embeds Node at offset zero.

#include <atomic>
#include <cstdint>
#include <span>
#include <string>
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
class NodeVisitor;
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
  std::atomic<uint64_t> id{0};  // assigned on first getNodeId

  int32_t pos() const { return loc.pos(); }
  int32_t end() const { return loc.end(); }

#include "ast/node_methods.gen.inc"

  // Shared node accessors from ast.go (Go's MutableNode setters are plain setters here).
  NodeList* parameterList();
  std::span<Node* const> parameters();
  Node* body();
  std::string_view text();
  std::string textString();
  Node* expression();
  std::string_view rawText();
  void setExpression(Node* expr);
  NodeList* argumentList();
  std::span<Node* const> arguments();
  NodeList* typeArgumentList();
  std::span<Node* const> typeArguments();
  NodeList* typeParameterList();
  std::span<Node* const> typeParameters();
  NodeList* memberList();
  std::span<Node* const> members();
  NodeList* statementList();
  std::span<Node* const> statements();
  bool canHaveStatements();
  ModifierFlags modifierFlags();
  std::span<Node* const> modifierNodes();
  Node* type();
  void setType(Node* t);
  Node* initializer();
  void setInitializer(Node* initializer);
  Node* tagName();
  Node* propertyName();
  Node* propertyNameOrName();
  bool isTypeOnly();
  NodeList* commentList();
  std::span<Node* const> comments();
  Node* label();
  Node* attributes();
  NodeList* children();
  Node* moduleSpecifier();
  Node* importClause();
  Node* statement();
  NodeList* propertyList();
  std::span<Node* const> properties();
  NodeList* elementList();
  std::span<Node* const> elements();
  Node* postfixToken();
  Node* questionToken();
  Node* questionDotToken();
  Node* typeExpression();
  Node* className();
  // Go's JSDoc(file): parses a TypeScript file's JSDoc for this node on first use. A null file is found from the
  // node.
  std::span<Node* const> jsDoc(SourceFile* file);
  // Go's EagerJSDoc(file): JSDoc already parsed and cached, without triggering lazy parsing.
  std::span<Node* const> eagerJSDoc(SourceFile* file);
};

// Go's NodeBase embeds NodeDefault, which embeds Node.
struct NodeBase : Node {};

static_assert(sizeof(Node) == 32, "ast::Node must remain 32 bytes");

}  // namespace tspp::ast

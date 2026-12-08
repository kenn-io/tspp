#pragma once

// tspp-dump ast: prints a parsed SourceFile in the format tools/oracle/parse/main.go prints (see that file). The
// per-node member dumpers are generated from tsgo's schema into astdump.gen.cpp, as the oracle's are.

#include <cstdint>
#include <cstdio>
#include <deque>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

#include "ast/ast.hpp"

namespace tspp::dump {

// Numbers symbols and flow nodes in the order the dump first reaches them, and queues them so each prints once after
// the tree (tools/oracle/parse/bind.go).
struct BinderState {
  std::unordered_map<ast::Symbol*, int> symbols;
  std::deque<ast::Symbol*> symbolQueue;
  std::unordered_map<ast::FlowNode*, int> flows;
  std::deque<ast::FlowNode*> flowQueue;

  std::string symbolRef(ast::Symbol* s);
  std::string flowRef(ast::FlowNode* f);
  std::string tableRef(ast::SymbolTable* t);
};

class AstDumper {
 public:
  // Writes to out through a bounded buffer, as the oracle writes through bufio: a deeply nested unit's dump can be
  // far larger than the memory its tree takes.
  AstDumper(std::FILE* out, ast::SourceFile* file) : out_(out), file_(file) {}
  void setLazyJSDoc(bool lazy) { lazyJSDoc_ = lazy; }
  ~AstDumper() { flush(); }
  AstDumper(const AstDumper&) = delete;
  AstDumper& operator=(const AstDumper&) = delete;

  void flush();

  void str(std::string_view name, std::string_view v);
  void boolean(std::string_view name, bool v);
  void kind(std::string_view name, ast::Kind k);
  void hex(std::string_view name, int64_t v);
  void node(std::string_view name, ast::Node* child, ast::Node* parent);
  void nodeList(std::string_view name, ast::NodeList* list, ast::Node* parent);
  void modifiers(std::string_view name, ast::ModifierList* list, ast::Node* parent);
  void nodes(std::string_view name, std::span<ast::Node* const> nodes, ast::Node* parent);

  void visit(ast::Node* n, ast::Node* parent);
  void sourceFile(ast::SourceFile* f);
  // Set before sourceFile to dump binder results too.
  void setBinder(BinderState* binder) { binder_ = binder; }
  void binderResults(ast::SourceFile* f);

 private:
  void line(std::string_view text);
  void elements(std::span<ast::Node* const> nodes, ast::Node* parent);
  void diagnostics(std::string_view prefix, std::span<const ast::DiagnosticPtr> diags);
  void references(std::string_view prefix, std::span<const ast::FileReference> refs);
  void binderFields(ast::Node* n);
  std::string flowNodeTarget(ast::Node* n);

  static constexpr size_t bufferLimit = size_t{1} << 20;

  std::FILE* out_;
  std::string buffer_;
  ast::SourceFile* file_;
  bool lazyJSDoc_ = false;
  BinderState* binder_ = nullptr;
  int depth_ = 0;
};

// Generated (astdump.gen.cpp): one dumper call per schema member of n, in schema order.
void dumpFields(AstDumper& d, ast::Node* n);

// Escapes printable ASCII as is and every other byte, backslash and space as \xNN, as the oracles do.
std::string escape(std::string_view s);

// Parses each unit listed in a manifest (see tools/oracle/parse/main.go) and dumps it to stdout.
// With bind, binds each unit and dumps its symbols and flow graph too. With lazyJSDoc, dumps every node's JSDoc,
// parsing it on first use in TypeScript files.
int dumpAst(std::string_view manifest, bool bind, bool lazyJSDoc = false, bool astnavMode = false);

}  // namespace tspp::dump

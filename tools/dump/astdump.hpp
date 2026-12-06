#pragma once

// tspp-dump ast: prints a parsed SourceFile in the format tools/oracle/parse/main.go prints (see that file). The
// per-node member dumpers are generated from tsgo's schema into astdump.gen.cpp, as the oracle's are.

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "ast/ast.hpp"

namespace tspp::dump {

class AstDumper {
 public:
  AstDumper(std::string& out, ast::SourceFile* file) : out_(out), file_(file) {}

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

 private:
  void line(std::string_view text);
  void elements(std::span<ast::Node* const> nodes, ast::Node* parent);
  void diagnostics(std::string_view prefix, std::span<const ast::DiagnosticPtr> diags);
  void references(std::string_view prefix, std::span<const ast::FileReference> refs);

  std::string& out_;
  ast::SourceFile* file_;
  int depth_ = 0;
};

// Generated (astdump.gen.cpp): one dumper call per schema member of n, in schema order.
void dumpFields(AstDumper& d, ast::Node* n);

// Escapes printable ASCII as is and every other byte, backslash and space as \xNN, as the oracles do.
std::string escape(std::string_view s);

// Parses each unit listed in a manifest (see tools/oracle/parse/main.go) and dumps it to stdout.
int dumpAst(std::string_view manifest);

}  // namespace tspp::dump

#pragma once

// The AST: port of tsc/internal/ast (ast.go, ast_generated.go and their companions). Include this header to use
// nodes; it pulls in the generated node structs, casts, guards and the factory.

#include <optional>

#include "ast/ast_types.hpp"
#include "ast/casts.gen.hpp"
#include "ast/diagnostic.hpp"
#include "ast/factory.hpp"
#include "ast/flow.hpp"
#include "ast/functionflags.gen.hpp"
#include "ast/node.hpp"
#include "ast/nodes.gen.hpp"
#include "ast/parseoptions.hpp"
#include "ast/precedence.hpp"
#include "ast/sourcefile.hpp"
#include "ast/symbol.hpp"
#include "ast/utilities.hpp"
#include "ast/visitor.hpp"

namespace tspp::ast {

bool visit(Visitor v, Node* node);
bool visitNodes(Visitor v, std::span<Node* const> nodes);
bool visitNodeList(Visitor v, NodeList* nodeList);
bool visitModifiers(Visitor v, ModifierList* modifiers);
std::optional<core::ModuleKind> getResolutionModeOverride(Node* importAttributes);
inline bool isDeclarationNode(Node* node) { return node->declarationData() != nullptr; }
// Go ast.go GetDeclarationName.
std::string_view getDeclarationName(Node* declaration);
inline Symbol* nodeSymbol(Node* node) {
  DeclarationBase* data = node->declarationData();
  return data != nullptr ? data->symbol : nullptr;
}
inline Symbol* nodeLocalSymbol(Node* node) {
  ExportableBase* data = node->exportableData();
  return data != nullptr ? data->localSymbol : nullptr;
}
inline SymbolTable* nodeLocals(Node* node) {
  LocalsContainerBase* data = node->localsContainerData();
  return data != nullptr ? data->locals : nullptr;
}
inline bool isTypeOrJSTypeAliasDeclaration(const Node* node) {
  return node->kind == Kind::TypeAliasDeclaration || node->kind == Kind::JSTypeAliasDeclaration;
}

}  // namespace tspp::ast

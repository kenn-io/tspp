#pragma once

// Port of tsc/internal/transformers/declarations/diagnostics.go: the diagnostic a declaration reports when its type
// uses a name that declaration emit cannot write, and the isolatedDeclarations errors.

#include <functional>
#include <optional>

#include "ast/diagnostic.hpp"
#include "ast/node.hpp"
#include "diagnostics/diagnostics.hpp"
#include "printer/emitresolver.hpp"

namespace tspp::checker {
class EmitResolver;
}

namespace tspp::declarations {

struct SymbolAccessibilityDiagnostic {
  ast::Node* errorNode = nullptr;
  const diagnostics::Message* diagnosticMessage = nullptr;
  ast::Node* typeName = nullptr;
};

using GetSymbolAccessibilityDiagnostic =
    std::function<std::optional<SymbolAccessibilityDiagnostic>(const printer::SymbolAccessibilityResult&)>;

GetSymbolAccessibilityDiagnostic createGetSymbolAccessibilityDiagnosticForNodeName(ast::Node* node);
GetSymbolAccessibilityDiagnostic createGetSymbolAccessibilityDiagnosticForNode(ast::Node* node);

// The isolatedDeclarations error for a node whose type declaration emit would have to infer.
using GetIsolatedDeclarationError = std::function<ast::DiagnosticPtr(ast::Node*)>;
GetIsolatedDeclarationError createGetIsolatedDeclarationErrors(checker::EmitResolver& resolver);

// symbolAccessibilityDiagnosticContext describes how to produce a symbol accessibility diagnostic for the declaration
// currently being emitted. Diagnostics are rarely reported, so for the common node-based contexts the selector closure
// is only created once a diagnostic is actually needed.
struct SymbolAccessibilityDiagnosticContext {
  ast::Node* node = nullptr;
  bool forNodeName = false;
  GetSymbolAccessibilityDiagnostic custom;

  std::optional<SymbolAccessibilityDiagnostic> getDiagnostic(
      const printer::SymbolAccessibilityResult& symbolAccessibilityResult) const;
};

inline SymbolAccessibilityDiagnosticContext diagnosticContextForNode(ast::Node* node) { return {node, false, {}}; }
inline SymbolAccessibilityDiagnosticContext diagnosticContextForNodeName(ast::Node* node) { return {node, true, {}}; }
inline SymbolAccessibilityDiagnosticContext customDiagnosticContext(GetSymbolAccessibilityDiagnostic fn) {
  return {nullptr, false, std::move(fn)};
}

}  // namespace tspp::declarations

// Port of tsc/internal/checker/grammarchecks.go (functions used so far, in Go order).

#include "checker/checker.hpp"
#include "diagnostics/messages.gen.hpp"
#include "scanner/scanner.hpp"

namespace tspp::checker {

bool Checker::grammarErrorOnFirstToken(ast::Node* node, const diagnostics::Message& message,
                                       std::vector<std::string> args) {
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
  if (!hasParseDiagnostics(sourceFile)) {
    core::TextRange span = scanner::getRangeOfTokenAtPosition(sourceFile, node->pos());
    addDiagnostic(ast::newDiagnostic(sourceFile, span, message, std::move(args)));
    return true;
  }
  return false;
}

bool Checker::grammarErrorAtPos(ast::Node* nodeForSourceFile, int32_t start, int32_t length,
                                const diagnostics::Message& message, std::vector<std::string> args) {
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(nodeForSourceFile);
  if (!hasParseDiagnostics(sourceFile)) {
    addDiagnostic(ast::newDiagnostic(sourceFile, core::TextRange(start, start + length), message, std::move(args)));
    return true;
  }
  return false;
}

bool Checker::grammarErrorOnNode(ast::Node* node, const diagnostics::Message& message, std::vector<std::string> args) {
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
  if (!hasParseDiagnostics(sourceFile)) {
    error(node, message, std::move(args));
    return true;
  }
  return false;
}

bool Checker::grammarErrorOnNodeSkippedOnNoEmit(ast::Node* node, const diagnostics::Message& message,
                                                std::vector<std::string> args) {
  ast::SourceFile* sourceFile = ast::getSourceFileOfNode(node);
  if (!hasParseDiagnostics(sourceFile)) {
    ast::DiagnosticPtr d = newDiagnosticForNode(node, message, std::move(args));
    d->setSkippedOnNoEmit();
    addDiagnostic(std::move(d));
    return true;
  }
  return false;
}

bool Checker::checkGrammarTopLevelElementForRequiredDeclareModifier(ast::Node* node) {
  if (node->kind == ast::Kind::InterfaceDeclaration || node->kind == ast::Kind::TypeAliasDeclaration ||
      node->kind == ast::Kind::ImportDeclaration || node->kind == ast::Kind::JSImportDeclaration ||
      node->kind == ast::Kind::ImportEqualsDeclaration || node->kind == ast::Kind::ExportDeclaration ||
      node->kind == ast::Kind::ExportAssignment || node->kind == ast::Kind::NamespaceExportDeclaration ||
      ast::hasSyntacticModifier(
          node, ast::ModifierFlags::Ambient | ast::ModifierFlags::Export | ast::ModifierFlags::Default)) {
    return false;
  }
  return grammarErrorOnFirstToken(
      node, diagnostics::Top_level_declarations_in_d_ts_files_must_start_with_either_a_declare_or_export_modifier);
}

bool Checker::checkGrammarTopLevelElementsForRequiredDeclareModifier(ast::SourceFile* file) {
  if (file->statements == nullptr) {
    return false;
  }
  for (ast::Node* decl : file->statements->nodes) {
    if (ast::isDeclarationNode(decl) || decl->kind == ast::Kind::VariableStatement) {
      if (checkGrammarTopLevelElementForRequiredDeclareModifier(decl)) {
        return true;
      }
    }
  }
  return false;
}

bool Checker::checkGrammarSourceFile(ast::SourceFile* node) {
  return core::hasFlag(node->flags, ast::NodeFlags::Ambient) &&
         checkGrammarTopLevelElementsForRequiredDeclareModifier(node);
}

bool Checker::checkGrammarStatementInAmbientContext(ast::Node* node) {
  if (core::hasFlag(node->flags, ast::NodeFlags::Ambient)) {
    NodeLinks* links = nodeLinks_.get(node);
    if (!links->hasReportedStatementInAmbientContext &&
        (ast::isFunctionLike(node->parent) || ast::isAccessor(node->parent))) {
      links->hasReportedStatementInAmbientContext =
          grammarErrorOnFirstToken(node, diagnostics::An_implementation_cannot_be_declared_in_ambient_contexts);
      return links->hasReportedStatementInAmbientContext;
    }
    if (node->parent->kind == ast::Kind::Block || node->parent->kind == ast::Kind::ModuleBlock ||
        node->parent->kind == ast::Kind::SourceFile) {
      NodeLinks* parentLinks = nodeLinks_.get(node->parent);
      if (!parentLinks->hasReportedStatementInAmbientContext) {
        parentLinks->hasReportedStatementInAmbientContext =
            grammarErrorOnFirstToken(node, diagnostics::Statements_are_not_allowed_in_ambient_contexts);
        return parentLinks->hasReportedStatementInAmbientContext;
      }
    }
  }
  return false;
}

}  // namespace tspp::checker

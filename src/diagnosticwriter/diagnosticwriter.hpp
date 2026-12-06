#pragma once

// Port of tsc/internal/diagnosticwriter/diagnosticwriter.go: tsc's plain and --pretty diagnostic output, and the
// error summary. Diagnostics are ast::Diagnostics (Go also wraps LSP ones), and tspp runs no content mappers, so a
// diagnostic always renders against its file's own text. Messages are not localized.

#include <span>
#include <string>
#include <string_view>

#include "ast/ast.hpp"
#include "tspath/path.hpp"

namespace tspp::diagnosticwriter {

struct FormattingOptions {
  tspath::CaseSensitivity caseSensitivity;
  tspath::RootedDirectoryPath currentDirectory;
  std::string newLine;
};

// Writes text in formatStyle, then resets the style.
using FormattedWriter = void (*)(std::string& output, std::string_view text, std::string_view formatStyle);

void formatDiagnosticsWithColorAndContext(std::string& output, std::span<const ast::DiagnosticPtr> diags,
                                          const FormattingOptions& formatOpts);
void formatDiagnosticWithColorAndContext(std::string& output, const ast::Diagnostic& diagnostic,
                                         const FormattingOptions& formatOpts);
std::string flattenDiagnosticMessage(const ast::Diagnostic& d, std::string_view newLine);
void writeFlattenedDiagnosticMessage(std::string& writer, const ast::Diagnostic& diagnostic, std::string_view newline);
// formatOpts may be null: the file name is then written as is.
void writeLocation(std::string& output, ast::SourceFile* file, int32_t pos, const FormattingOptions* formatOpts,
                   FormattedWriter writeWithStyleAndReset);
void writeErrorSummaryText(std::string& output, std::span<const ast::DiagnosticPtr> allDiagnostics,
                           const FormattingOptions& formatOpts);
void writeFormatDiagnostics(std::string& output, std::span<const ast::DiagnosticPtr> diagnostics,
                            const FormattingOptions& formatOpts);
void writeFormatDiagnostic(std::string& output, const ast::Diagnostic& diagnostic,
                           const FormattingOptions& formatOpts);

}  // namespace tspp::diagnosticwriter

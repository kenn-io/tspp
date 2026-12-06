// Port of tsc/internal/diagnosticwriter/diagnosticwriter.go (without the watch-mode status writers and the
// content-mapper rendering).

#include "diagnosticwriter/diagnosticwriter.hpp"

#include <algorithm>
#include <map>
#include <vector>

#include "core/assert.hpp"
#include "core/core.hpp"
#include "diagnostics/messages.gen.hpp"
#include "gostd/unicode.hpp"
#include "gostd/utf8.hpp"
#include "scanner/scanner.hpp"

namespace tspp::diagnosticwriter {

namespace {

std::string formatFileNameRelativeTo(const tspath::RootedFilePath& fileName,
                                     const tspath::RootedDirectoryPath& directory,
                                     tspath::CaseSensitivity caseSensitivity) {
  if (tspath::RelativePath relativePath; caseSensitivity.relativePathFromDirectory(directory, fileName, relativePath)) {
    return relativePath.asString();
  }
  return fileName.asString();
}

constexpr std::string_view foregroundColorEscapeGrey = "\x1b[90m";
constexpr std::string_view foregroundColorEscapeRed = "\x1b[91m";
constexpr std::string_view foregroundColorEscapeYellow = "\x1b[93m";
constexpr std::string_view foregroundColorEscapeBlue = "\x1b[94m";
constexpr std::string_view foregroundColorEscapeCyan = "\x1b[96m";

constexpr std::string_view gutterStyleSequence = "\x1b[7m";
constexpr std::string_view gutterSeparator = " ";
constexpr std::string_view resetEscapeSequence = "\x1b[0m";
constexpr std::string_view ellipsis = "...";

void writeCodeSnippet(std::string& writer, ast::SourceFile* sourceFile, int32_t start, int32_t length,
                      std::string_view squiggleColor, std::string_view indent, const FormattingOptions& formatOpts);
std::string_view diagnosticPrefix(const ast::Diagnostic& diagnostic);
std::string_view getCategoryFormat(diagnostics::Category category);
void writeWithStyleAndReset(std::string& output, std::string_view text, std::string_view formatStyle);

// Go fmt's %*s and %*d: right-aligned in width.
std::string padLeft(std::string_view text, size_t width) {
  std::string result;
  if (text.size() < width) {
    result.append(width - text.size(), ' ');
  }
  result += text;
  return result;
}

// Go scanner.GetECMALineAndUTF16CharacterOfPosition.
std::pair<int32_t, int32_t> getECMALineAndUTF16CharacterOfPosition(ast::SourceFile* file, int32_t pos) {
  std::span<const core::TextPos> lineMap = scanner::getECMALineStarts(file);
  int32_t line = scanner::computeLineOfPosition(lineMap, pos);
  int32_t lineStart = lineMap[static_cast<size_t>(line)];
  return {line, core::utf16Len(file->text.substr(static_cast<size_t>(lineStart), static_cast<size_t>(pos - lineStart)))};
}

// Go strings.TrimRightFunc(s, unicode.IsSpace).
std::string_view trimRightSpace(std::string_view s) {
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeLastRuneInString(s);
    if (!gostd::unicode::isSpace(r)) {
      break;
    }
    s.remove_suffix(static_cast<size_t>(size));
  }
  return s;
}

}  // namespace

void formatDiagnosticsWithColorAndContext(std::string& output, std::span<const ast::DiagnosticPtr> diags,
                                          const FormattingOptions& formatOpts) {
  if (diags.empty()) {
    return;
  }
  for (size_t i = 0; i < diags.size(); ++i) {
    if (i > 0) {
      output += formatOpts.newLine;
    }
    formatDiagnosticWithColorAndContext(output, *diags[i], formatOpts);
  }
}

void formatDiagnosticWithColorAndContext(std::string& output, const ast::Diagnostic& diagnostic,
                                         const FormattingOptions& formatOpts) {
  if (diagnostic.file() != nullptr) {
    writeLocation(output, diagnostic.file(), diagnostic.pos(), &formatOpts, writeWithStyleAndReset);
    output += " - ";
  }

  writeWithStyleAndReset(output, diagnostics::categoryName(diagnostic.category()),
                         getCategoryFormat(diagnostic.category()));
  output += std::string(foregroundColorEscapeGrey) + " " + std::string(diagnosticPrefix(diagnostic)) +
            std::to_string(diagnostic.code()) + ": " + std::string(resetEscapeSequence);
  writeFlattenedDiagnosticMessage(output, diagnostic, formatOpts.newLine);

  if (diagnostic.file() != nullptr && diagnostic.code() != diagnostics::File_appears_to_be_binary.code) {
    output += formatOpts.newLine;
    writeCodeSnippet(output, diagnostic.file(), diagnostic.pos(), diagnostic.len(),
                     getCategoryFormat(diagnostic.category()), "", formatOpts);
    output += formatOpts.newLine;
  }

  for (const ast::DiagnosticPtr& relatedInformation : diagnostic.relatedInformation()) {
    if (ast::SourceFile* file = relatedInformation->file()) {
      output += formatOpts.newLine;
      output += "  ";
      int32_t pos = relatedInformation->pos();
      writeLocation(output, file, pos, &formatOpts, writeWithStyleAndReset);
      output += " - ";
      writeFlattenedDiagnosticMessage(output, *relatedInformation, formatOpts.newLine);
      writeCodeSnippet(output, file, pos, relatedInformation->len(), foregroundColorEscapeCyan, "    ", formatOpts);
    }
    output += formatOpts.newLine;
  }
}

namespace {

void writeCodeSnippet(std::string& writer, ast::SourceFile* sourceFile, int32_t start, int32_t length,
                      std::string_view squiggleColor, std::string_view indent, const FormattingOptions& formatOpts) {
  auto [firstLine, firstLineChar] = getECMALineAndUTF16CharacterOfPosition(sourceFile, start);
  auto [lastLine, lastLineChar] = getECMALineAndUTF16CharacterOfPosition(sourceFile, start + length);
  if (length == 0) {
    lastLineChar++;  // When length is zero, squiggle the character right after the start position.
  }

  int32_t lastLineOfFile =
      scanner::getECMALineOfPosition(sourceFile, static_cast<int32_t>(sourceFile->text.size()));

  bool hasMoreThanFiveLines = lastLine - firstLine >= 4;
  size_t gutterWidth = std::to_string(lastLine + 1).size();
  if (hasMoreThanFiveLines) {
    gutterWidth = std::max(ellipsis.size(), gutterWidth);
  }

  std::span<const core::TextPos> lineStarts = scanner::getECMALineStarts(sourceFile);
  for (int32_t i = firstLine; i <= lastLine; i++) {
    writer += formatOpts.newLine;

    // If the error spans over 5 lines, we'll only show the first 2 and last 2 lines,
    // so we'll skip ahead to the second-to-last line.
    if (hasMoreThanFiveLines && firstLine + 1 < i && i < lastLine - 1) {
      writer += indent;
      writer += gutterStyleSequence;
      writer += padLeft(ellipsis, gutterWidth);
      writer += resetEscapeSequence;
      writer += gutterSeparator;
      writer += formatOpts.newLine;
      i = lastLine - 1;
    }

    int32_t lineStart = lineStarts[static_cast<size_t>(i)];
    int32_t lineEnd = i < lastLineOfFile ? static_cast<int32_t>(lineStarts[static_cast<size_t>(i + 1)])
                                         : static_cast<int32_t>(sourceFile->text.size());

    // trim from end, then convert tabs to single spaces
    std::string lineContent(trimRightSpace(
        sourceFile->text.substr(static_cast<size_t>(lineStart), static_cast<size_t>(lineEnd - lineStart))));
    std::replace(lineContent.begin(), lineContent.end(), '\t', ' ');

    // Output the gutter and the actual contents of the line.
    writer += indent;
    writer += gutterStyleSequence;
    writer += padLeft(std::to_string(i + 1), gutterWidth);
    writer += resetEscapeSequence;
    writer += gutterSeparator;
    writer += lineContent;
    writer += formatOpts.newLine;

    // Output the gutter and the error span for the line using tildes.
    writer += indent;
    writer += gutterStyleSequence;
    writer += padLeft("", gutterWidth);
    writer += resetEscapeSequence;
    writer += gutterSeparator;
    writer += squiggleColor;
    if (i == firstLine) {
      // If we're on the last line, then limit it to the last character of the last line.
      // Otherwise, we'll just squiggle the rest of the line, giving 'slice' no end position.
      int32_t lastCharForLine = i == lastLine ? lastLineChar : core::utf16Len(lineContent);
      // Fill with spaces until the first character,
      // then squiggle the remainder of the line.
      writer.append(static_cast<size_t>(std::max(firstLineChar, 0)), ' ');
      writer.append(static_cast<size_t>(std::max(lastCharForLine - firstLineChar, 0)), '~');
    } else if (i == lastLine) {
      // Squiggle until the final character.
      writer.append(static_cast<size_t>(std::max(lastLineChar, 0)), '~');
    } else {
      // Squiggle the entire line.
      writer.append(static_cast<size_t>(core::utf16Len(lineContent)), '~');
    }

    writer += resetEscapeSequence;
  }
}

}  // namespace

std::string flattenDiagnosticMessage(const ast::Diagnostic& d, std::string_view newLine) {
  std::string output;
  writeFlattenedDiagnosticMessage(output, d, newLine);
  return output;
}

namespace {

void flattenDiagnosticMessageChain(std::string& writer, const ast::Diagnostic& chain, std::string_view newLine,
                                   int level) {
  writer += newLine;
  for (int i = 0; i < level; ++i) {
    writer += "  ";
  }
  writer += chain.toString();
  for (const ast::DiagnosticPtr& child : chain.messageChain()) {
    flattenDiagnosticMessageChain(writer, *child, newLine, level + 1);
  }
}

}  // namespace

void writeFlattenedDiagnosticMessage(std::string& writer, const ast::Diagnostic& diagnostic,
                                     std::string_view newline) {
  writer += diagnostic.toString();
  for (const ast::DiagnosticPtr& chain : diagnostic.messageChain()) {
    flattenDiagnosticMessageChain(writer, *chain, newline, 1 /*level*/);
  }
}

namespace {

// diagnosticPrefix returns the prefix shown before a diagnostic's code: "TS" for compiler diagnostics. (Go also
// shows a content mapper's custom source for its diagnostics.)
std::string_view diagnosticPrefix(const ast::Diagnostic& /*diagnostic*/) { return "TS"; }

std::string_view getCategoryFormat(diagnostics::Category category) {
  switch (category) {
    case diagnostics::Category::Error:
      return foregroundColorEscapeRed;
    case diagnostics::Category::Warning:
      return foregroundColorEscapeYellow;
    case diagnostics::Category::Suggestion:
      return foregroundColorEscapeGrey;
    case diagnostics::Category::Message:
      return foregroundColorEscapeBlue;
  }
  core::fatal("Unhandled diagnostic category");
}

void writeWithStyleAndReset(std::string& output, std::string_view text, std::string_view formatStyle) {
  output += formatStyle;
  output += text;
  output += resetEscapeSequence;
}

}  // namespace

void writeLocation(std::string& output, ast::SourceFile* file, int32_t pos, const FormattingOptions* formatOpts,
                   FormattedWriter writeWithStyleAndResetFn) {
  auto [firstLine, firstChar] = getECMALineAndUTF16CharacterOfPosition(file, pos);
  std::string relativeFileName =
      formatOpts != nullptr
          ? formatFileNameRelativeTo(file->fileName(), formatOpts->currentDirectory, formatOpts->caseSensitivity)
          : file->fileName().asString();
  writeWithStyleAndResetFn(output, relativeFileName, foregroundColorEscapeCyan);
  output += ":";
  writeWithStyleAndResetFn(output, std::to_string(firstLine + 1), foregroundColorEscapeYellow);
  output += ":";
  writeWithStyleAndResetFn(output, std::to_string(firstChar + 1), foregroundColorEscapeYellow);
}

namespace {

// Some of these lived in watch.ts, but they're not specific to the watch API.

struct ErrorSummary {
  int totalErrorCount = 0;
  std::vector<const ast::Diagnostic*> globalErrors;
  // Go keys a map by file and sorts the keys by file name.
  std::map<std::string, std::pair<ast::SourceFile*, std::vector<const ast::Diagnostic*>>> errorsByFile;
};

ErrorSummary getErrorSummary(std::span<const ast::DiagnosticPtr> diags) {
  ErrorSummary summary;
  for (const ast::DiagnosticPtr& diagnostic : diags) {
    if (diagnostic->category() != diagnostics::Category::Error) {
      continue;
    }
    summary.totalErrorCount++;
    if (diagnostic->file() == nullptr) {
      summary.globalErrors.push_back(diagnostic.get());
    } else {
      auto& entry = summary.errorsByFile[diagnostic->file()->fileName().asString()];
      entry.first = diagnostic->file();
      entry.second.push_back(diagnostic.get());
    }
  }
  return summary;
}

std::string prettyPathForFileError(ast::SourceFile* file, const std::vector<const ast::Diagnostic*>& fileErrors,
                                   const FormattingOptions& formatOpts) {
  if (file == nullptr || fileErrors.empty()) {
    return "";
  }
  int32_t line = scanner::getECMALineOfPosition(file, fileErrors[0]->pos());
  std::string fileName =
      formatFileNameRelativeTo(file->fileName(), formatOpts.currentDirectory, formatOpts.caseSensitivity);
  return fileName + std::string(foregroundColorEscapeGrey) + ":" + std::to_string(line + 1) +
         std::string(resetEscapeSequence);
}

void writeTabularErrorsDisplay(std::string& output, const ErrorSummary& errorSummary,
                               const FormattingOptions& formatOpts) {
  size_t maxErrors = 0;
  for (const auto& [name, entry] : errorSummary.errorsByFile) {
    maxErrors = std::max(maxErrors, entry.second.size());
  }

  // !!!
  // TODO (drosen): This was never localized.
  // Should make this better.
  std::string headerRow(diagnostics::Errors_Files.text);
  size_t space = headerRow.find(' ');
  size_t leftColumnHeadingLength = space == std::string::npos ? headerRow.size() : space;
  size_t lengthOfBiggestErrorCount = std::to_string(maxErrors).size();
  size_t leftPaddingGoal = std::max(leftColumnHeadingLength, lengthOfBiggestErrorCount);
  size_t headerPadding =
      lengthOfBiggestErrorCount > leftColumnHeadingLength ? lengthOfBiggestErrorCount - leftColumnHeadingLength : 0;

  output.append(headerPadding, ' ');
  output += headerRow;
  output += formatOpts.newLine;

  for (const auto& [name, entry] : errorSummary.errorsByFile) {
    output += padLeft(std::to_string(entry.second.size()), leftPaddingGoal) + "  ";
    output += prettyPathForFileError(entry.first, entry.second, formatOpts);
    output += formatOpts.newLine;
  }
}

}  // namespace

void writeErrorSummaryText(std::string& output, std::span<const ast::DiagnosticPtr> allDiagnostics,
                           const FormattingOptions& formatOpts) {
  // Roughly corresponds to 'getErrorSummaryText' from watch.ts
  ErrorSummary errorSummary = getErrorSummary(allDiagnostics);
  int totalErrorCount = errorSummary.totalErrorCount;
  if (totalErrorCount == 0) {
    return;
  }

  std::string firstFileName;
  if (!errorSummary.errorsByFile.empty()) {
    const auto& first = errorSummary.errorsByFile.begin()->second;
    firstFileName = prettyPathForFileError(first.first, first.second, formatOpts);
  }
  size_t numErroringFiles = errorSummary.errorsByFile.size();

  std::string message;
  if (totalErrorCount == 1) {
    // Special-case a single error.
    if (!errorSummary.globalErrors.empty() || firstFileName.empty()) {
      message = diagnostics::format(diagnostics::Found_1_error.text, {});
    } else {
      std::vector<std::string> args = {firstFileName};
      message = diagnostics::format(diagnostics::Found_1_error_in_0.text, args);
    }
  } else if (numErroringFiles == 0) {
    // No file-specific errors.
    std::vector<std::string> args = {std::to_string(totalErrorCount)};
    message = diagnostics::format(diagnostics::Found_0_errors.text, args);
  } else if (numErroringFiles == 1) {
    // One file with errors.
    std::vector<std::string> args = {std::to_string(totalErrorCount), firstFileName};
    message = diagnostics::format(diagnostics::Found_0_errors_in_the_same_file_starting_at_Colon_1.text, args);
  } else {
    // Multiple files with errors.
    std::vector<std::string> args = {std::to_string(totalErrorCount), std::to_string(numErroringFiles)};
    message = diagnostics::format(diagnostics::Found_0_errors_in_1_files.text, args);
  }
  output += formatOpts.newLine;
  output += message;
  output += formatOpts.newLine;
  output += formatOpts.newLine;
  if (numErroringFiles > 1) {
    writeTabularErrorsDisplay(output, errorSummary, formatOpts);
    output += formatOpts.newLine;
  }
}

void writeFormatDiagnostics(std::string& output, std::span<const ast::DiagnosticPtr> diagnostics,
                            const FormattingOptions& formatOpts) {
  for (const ast::DiagnosticPtr& diagnostic : diagnostics) {
    writeFormatDiagnostic(output, *diagnostic, formatOpts);
  }
}

void writeFormatDiagnostic(std::string& output, const ast::Diagnostic& diagnostic,
                           const FormattingOptions& formatOpts) {
  if (ast::SourceFile* file = diagnostic.file()) {
    auto [line, character] = getECMALineAndUTF16CharacterOfPosition(file, diagnostic.pos());
    std::string relativeFileName =
        formatFileNameRelativeTo(file->fileName(), formatOpts.currentDirectory, formatOpts.caseSensitivity);
    output += relativeFileName + "(" + std::to_string(line + 1) + "," + std::to_string(character + 1) + "): ";
  }
  output += std::string(diagnostics::categoryName(diagnostic.category())) + " " +
            std::string(diagnosticPrefix(diagnostic)) + std::to_string(diagnostic.code()) + ": ";
  writeFlattenedDiagnosticMessage(output, diagnostic, formatOpts.newLine);
  output += formatOpts.newLine;
}

}  // namespace tspp::diagnosticwriter

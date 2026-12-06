// Port of tsc/internal/testutil/tsbaseline/error_baseline.go. Its regular expressions are matched by hand.

#include <algorithm>

#include "core/core.hpp"
#include "diagnosticwriter/diagnosticwriter.hpp"
#include "gostd/utf8.hpp"
#include "testutil/tsbaseline/tsbaseline.hpp"
#include "tspath/path.hpp"

namespace tspp::testutil::tsbaseline {

namespace {

// IO
constexpr std::string_view harnessNewLine = "\r\n";

const diagnosticwriter::FormattingOptions& formatOpts() {
  // Go sets only NewLine; the zero CaseSensitivity is CaseInsensitive.
  static const diagnosticwriter::FormattingOptions opts{
      .caseSensitivity = tspath::caseInsensitive, .currentDirectory = {}, .newLine = std::string(harnessNewLine)};
  return opts;
}

bool isDigit(char c) { return c >= '0' && c <= '9'; }

// The length of a case-insensitive (RE2 (?i), simple case folding) match of the ASCII pattern at text[i:], or 0.
// Among the pattern's letters only 's' folds with a non-ASCII rune, U+017F.
size_t matchFold(std::string_view text, size_t i, std::string_view pattern) {
  size_t start = i;
  for (char p : pattern) {
    if (i < text.size() && (text[i] == p || (p >= 'a' && p <= 'z' && text[i] == p - 'a' + 'A'))) {
      i++;
    } else if (p == 's' && text.substr(i).starts_with("\xC5\xBF")) {
      i += 2;
    } else {
      return 0;
    }
  }
  return i - start;
}

// Matches \d+ at text[i:], returning the end, or npos.
size_t matchDigits(std::string_view text, size_t i) {
  size_t start = i;
  while (i < text.size() && isDigit(text[i])) {
    i++;
  }
  return i == start ? std::string_view::npos : i;
}

// Matches `(?i)(lib.*\.d\.ts)` followed by `\(\d+,\d+\)` (parens) or `:\d+:\d+` at text[i:], where `.` stops at '\n'.
// The greedy `.*` takes the last `.d.ts` on the line that the location follows. Sets the end of the group and of the
// match.
bool matchLibLocation(std::string_view text, size_t i, bool parens, size_t& groupEnd, size_t& matchEnd) {
  size_t libLength = matchFold(text, i, "lib");
  if (libLength == 0) {
    return false;
  }
  size_t lineEnd = text.find('\n', i);
  if (lineEnd == std::string_view::npos) {
    lineEnd = text.size();
  }
  for (size_t p = lineEnd; p-- > i + libLength;) {
    size_t dtsLength = matchFold(text, p, ".d.ts");
    if (dtsLength == 0) {
      continue;
    }
    size_t j = p + dtsLength;
    char open = parens ? '(' : ':';
    char middle = parens ? ',' : ':';
    if (j >= text.size() || text[j] != open) {
      continue;
    }
    j = matchDigits(text, j + 1);
    if (j == std::string_view::npos || j >= text.size() || text[j] != middle) {
      continue;
    }
    j = matchDigits(text, j + 1);
    if (j == std::string_view::npos) {
      continue;
    }
    if (parens) {
      if (j >= text.size() || text[j] != ')') {
        continue;
      }
      j++;
    }
    groupEnd = p + dtsLength;
    matchEnd = j;
    return true;
  }
  return false;
}

// diagnosticsLocationPrefix `(?im)^(lib.*\.d\.ts)\(\d+,\d+\)` replaced with `$1(--,--)`.
std::string replaceDiagnosticsLocationPrefix(std::string_view text) {
  std::string result;
  size_t i = 0;
  while (i <= text.size()) {
    // i is at a line start.
    size_t groupEnd = 0;
    size_t matchEnd = 0;
    if (matchLibLocation(text, i, true /*parens*/, groupEnd, matchEnd)) {
      result += text.substr(i, groupEnd - i);
      result += "(--,--)";
      i = matchEnd;
    }
    size_t newline = text.find('\n', i);
    if (newline == std::string_view::npos) {
      result += text.substr(i);
      break;
    }
    result += text.substr(i, newline + 1 - i);
    i = newline + 1;
  }
  return result;
}

// diagnosticsLocationPattern `(?i)(lib.*\.d\.ts):\d+:\d+` replaced with `$1:--:--`.
std::string replaceDiagnosticsLocationPattern(std::string_view text) {
  std::string result;
  size_t i = 0;
  while (i < text.size()) {
    size_t groupEnd = 0;
    size_t matchEnd = 0;
    if (matchLibLocation(text, i, false /*parens*/, groupEnd, matchEnd)) {
      result += text.substr(i, groupEnd - i);
      result += ":--:--";
      i = matchEnd;
    } else {
      result += text[i++];
    }
  }
  return result;
}

// Go lineDelimiter.Split(text, -1) with lineDelimiter `\r?\n`.
std::vector<std::string_view> splitLines(std::string_view text) {
  std::vector<std::string_view> lines;
  size_t start = 0;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\n') {
      size_t end = i > start && text[i - 1] == '\r' ? i - 1 : i;
      lines.push_back(text.substr(start, end - start));
      start = i + 1;
    }
  }
  lines.push_back(text.substr(start));
  return lines;
}

// nonWhitespace (`\S`) replaced with " ": each rune that is not ASCII whitespace becomes one space.
std::string blankNonWhitespace(std::string_view text) {
  std::string result;
  size_t i = 0;
  while (i < text.size()) {
    char c = text[i];
    if (c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == ' ') {
      result += c;
      i++;
      continue;
    }
    result += ' ';
    i += static_cast<size_t>(gostd::utf8::decodeRuneInString(text.substr(i)).size);
  }
  return result;
}

size_t runeCount(std::string_view text) {
  size_t count = 0;
  for (size_t i = 0; i < text.size(); count++) {
    i += static_cast<size_t>(gostd::utf8::decodeRuneInString(text.substr(i)).size);
  }
  return count;
}

void plainWriter(std::string& output, std::string_view text, std::string_view /*formatStyle*/) { output += text; }

std::string formatLocation(ast::SourceFile* file, int32_t pos) {
  std::string output;
  diagnosticwriter::writeLocation(output, file, pos, &formatOpts(), plainWriter);
  return output;
}

std::string minimalDiagnosticsToString(std::span<const ast::DiagnosticPtr> diagnostics, bool pretty) {
  std::string output;
  if (pretty) {
    diagnosticwriter::formatDiagnosticsWithColorAndContext(output, diagnostics, formatOpts());
  } else {
    diagnosticwriter::writeFormatDiagnostics(output, diagnostics, formatOpts());
  }
  return output;
}

std::vector<std::string> iterateErrorBaseline(std::span<const harnessutil::TestFile> inputFiles,
                                              std::span<const ast::DiagnosticPtr> inputDiagnostics, bool pretty,
                                              std::string& failures);

}  // namespace

std::string doErrorBaseline(std::string_view baselinePath, std::span<const harnessutil::TestFile> inputFiles,
                            std::span<const ast::DiagnosticPtr> errors, bool pretty, const baseline::Options& opts) {
  std::string path(baselinePath);
  if (path.ends_with(".tsx")) {
    path.resize(path.size() - 4);
    path += ".errors.txt";
  } else if (path.ends_with(".ts")) {
    path.resize(path.size() - 3);
    path += ".errors.txt";
  }
  std::string failures;
  std::string errorBaseline;
  if (!errors.empty()) {
    errorBaseline = getErrorBaseline(inputFiles, errors, pretty, failures);
  } else {
    errorBaseline = baseline::noContent;
  }
  std::string mismatch = baseline::run(path, errorBaseline, opts);
  if (!mismatch.empty()) {
    failures += mismatch + "\n";
  }
  if (std::ranges::any_of(errors, [](const ast::DiagnosticPtr& d) { return d->code() == -1; })) {
    failures +=
        "Found diagnostic with code -1, which is used to log critical assertion violations in the baseline. Inspect "
        "and fix those failures.\n";
  }
  return failures;
}

std::string getErrorBaseline(std::span<const harnessutil::TestFile> inputFiles,
                             std::span<const ast::DiagnosticPtr> diagnostics, bool pretty, std::string& failures) {
  std::vector<std::string> outputLines = iterateErrorBaseline(inputFiles, diagnostics, pretty, failures);

  if (pretty) {
    std::string summary;
    diagnosticwriter::writeErrorSummaryText(summary, diagnostics, formatOpts());
    outputLines.push_back(removeTestPathPrefixes(summary, false));
  }
  std::string result;
  for (const std::string& line : outputLines) {
    result += line;
  }
  return result;
}

namespace {

std::vector<std::string> iterateErrorBaseline(std::span<const harnessutil::TestFile> inputFiles,
                                              std::span<const ast::DiagnosticPtr> inputDiagnostics, bool pretty,
                                              std::string& failures) {
  std::vector<ast::DiagnosticPtr> diagnostics(inputDiagnostics.begin(), inputDiagnostics.end());
  std::ranges::sort(diagnostics, [](const ast::DiagnosticPtr& a, const ast::DiagnosticPtr& b) {
    return ast::compareDiagnostics(*a, *b) < 0;
  });

  std::string outputLines;
  // Count up all errors that were found in files other than lib.d.ts so we don't miss any
  size_t totalErrorsReportedInNonLibraryNonTsconfigFiles = 0;

  bool firstLine = true;
  auto newLine = [&]() -> std::string_view {
    if (firstLine) {
      firstLine = false;
      return "";
    }
    return "\r\n";
  };

  std::vector<std::string> result;

  auto outputErrorText = [&](const ast::Diagnostic& diag) {
    std::string message = diagnosticwriter::flattenDiagnosticMessage(diag, harnessNewLine);

    std::vector<std::string> errLines;
    std::string withoutPrefixes = removeTestPathPrefixes(message, false);
    size_t start = 0;
    for (;;) {
      size_t newline = withoutPrefixes.find('\n', start);
      std::string_view line = std::string_view(withoutPrefixes)
                                  .substr(start, newline == std::string::npos ? std::string::npos : newline - start);
      if (line.ends_with('\r')) {
        line.remove_suffix(1);
      }
      if (!line.empty()) {
        errLines.push_back("!!! " + std::string(diagnostics::categoryName(diag.category())) + " TS" +
                           std::to_string(diag.code()) + ": " + std::string(line));
      }
      if (newline == std::string::npos) {
        break;
      }
      start = newline + 1;
    }

    for (const ast::DiagnosticPtr& info : diag.relatedInformation()) {
      std::string location;
      if (info->file() != nullptr) {
        location = " " + formatLocation(info->file(), info->pos());
      }
      location = removeTestPathPrefixes(location, false);
      if (!location.empty() && isDefaultLibraryFile(info->file()->fileName().asString())) {
        location = replaceDiagnosticsLocationPattern(location);
      }
      errLines.push_back("!!! related TS" + std::to_string(info->code()) + location + ": " +
                         diagnosticwriter::flattenDiagnosticMessage(*info, harnessNewLine));
    }

    for (const std::string& e : errLines) {
      outputLines += newLine();
      outputLines += e;
    }

    // do not count errors from lib.d.ts here, they are computed separately as numLibraryDiagnostics
    // if lib.d.ts is explicitly included in input files and there are some errors in it (i.e. because of duplicate
    // identifiers) then they will be added twice thus triggering 'total errors' assertion with condition
    // Similarly for tsconfig, which may be in the input files and contain errors.
    // 'totalErrorsReportedInNonLibraryNonTsconfigFiles + numLibraryDiagnostics + numTsconfigDiagnostics,
    // diagnostics.length
    if (diag.file() == nullptr || (!isDefaultLibraryFile(diag.file()->fileName().asString()) &&
                                   !isTsConfigFile(diag.file()->fileName().asString()))) {
      totalErrorsReportedInNonLibraryNonTsconfigFiles++;
    }
  };

  std::string topDiagnostics = minimalDiagnosticsToString(diagnostics, pretty);
  topDiagnostics = removeTestPathPrefixes(topDiagnostics, false);
  topDiagnostics = replaceDiagnosticsLocationPrefix(topDiagnostics);

  result.push_back(topDiagnostics + std::string(harnessNewLine) + std::string(harnessNewLine));

  // Report global errors
  for (const ast::DiagnosticPtr& error : diagnostics) {
    if (error->file() == nullptr) {
      outputErrorText(*error);
    }
  }

  result.push_back(std::move(outputLines));
  outputLines.clear();

  // 'merge' the lines of each input file with any errors associated with it. (Go also tracks case-duplicated files
  // in a map it never fills, so none are.)
  for (const harnessutil::TestFile& inputFile : inputFiles) {
    // Filter down to the errors in the file
    std::string unitName = removeTestPathPrefixes(inputFile.unitName, false);
    std::vector<const ast::Diagnostic*> fileErrors;
    for (const ast::DiagnosticPtr& e : diagnostics) {
      if (e->file() != nullptr && tspath::comparePaths(removeTestPathPrefixes(e->file()->fileName().asString(), false),
                                                       unitName, tspath::caseInsensitive) == 0) {
        fileErrors.push_back(&*e);
      }
    }

    // Header
    outputLines += newLine();
    outputLines += "==== " + unitName + " (" + std::to_string(fileErrors.size()) + " errors) ====";

    // Make sure we emit something for every error
    size_t markedErrorCount = 0;
    // For each line, emit the line followed by any error squiggles matching this line

    core::ECMALineStarts lineStarts = core::computeECMALineStarts(inputFile.content);
    std::vector<std::string_view> lines = splitLines(inputFile.content);

    for (size_t lineIndex = 0; lineIndex < lines.size(); ++lineIndex) {
      std::string_view line = lines[lineIndex];
      if (line.ends_with('\r')) {
        line.remove_suffix(1);
      }

      auto thisLineStart = static_cast<int64_t>(lineStarts[lineIndex]);
      int64_t nextLineStart = 0;
      bool lastLine = lineIndex == lines.size() - 1;
      // On the last line of the file, fake the next line start number so that we handle errors on the last character
      // of the file correctly
      if (lastLine) {
        nextLineStart = static_cast<int64_t>(inputFile.content.size());
      } else {
        nextLineStart = static_cast<int64_t>(lineStarts[lineIndex + 1]);
      }
      // Emit this line from the original file
      outputLines += newLine();
      outputLines += "    ";
      outputLines += line;
      for (const ast::Diagnostic* errDiagnostic : fileErrors) {
        // Does any error start or continue on to this line? Emit squiggles
        int64_t errStart = errDiagnostic->pos();
        int64_t end = errStart + errDiagnostic->len();
        if (end >= thisLineStart && (errStart < nextLineStart || lastLine)) {
          // How many characters from the start of this line the error starts at (could be positive or negative)
          int64_t relativeOffset = errStart - thisLineStart;
          // How many characters of the error are on this line (might be longer than this line in reality)
          int64_t length = (end - errStart) - std::max<int64_t>(0, thisLineStart - errStart);
          // Calculate the start of the squiggle
          int64_t squiggleStart = std::max<int64_t>(0, relativeOffset);
          auto lineLength = static_cast<int64_t>(line.size());
          if (squiggleStart > lineLength) {
            // Go slices past the line and panics.
            failures += "Panic on creating error baseline: squiggle starts past the end of line " +
                        std::to_string(lineIndex + 1) + " of " + inputFile.unitName + "\n";
            return result;
          }
          outputLines += newLine();
          outputLines += "    ";
          outputLines += blankNonWhitespace(line.substr(0, static_cast<size_t>(squiggleStart)));
          // This was `new Array(count).join("~")`; which maps 0 to "", 1 to "", 2 to "~", 3 to "~~", etc.
          int64_t squiggleEnd = std::max(squiggleStart, std::min(squiggleStart + length, lineLength));
          outputLines += std::string(runeCount(line.substr(static_cast<size_t>(squiggleStart),
                                                           static_cast<size_t>(squiggleEnd - squiggleStart))),
                                     '~');
          // If the error ended here, or we're at the end of the file, emit its message
          if (lastLine || nextLineStart > end) {
            outputErrorText(*errDiagnostic);
            markedErrorCount++;
          }
        }
      }
    }

    // Verify we didn't miss any errors in this file
    if (markedErrorCount != fileErrors.size()) {
      failures += "count of errors in " + inputFile.unitName + ": " + std::to_string(markedErrorCount) +
                  " != " + std::to_string(fileErrors.size()) + "\n";
    }
    result.push_back(std::move(outputLines));
    outputLines.clear();
  }

  size_t numLibraryDiagnostics = 0;
  size_t numTsconfigDiagnostics = 0;
  for (const ast::DiagnosticPtr& d : diagnostics) {
    if (d->file() == nullptr) {
      continue;
    }
    const std::string& fileName = d->file()->fileName().asString();
    if (isDefaultLibraryFile(fileName) || isBuiltFile(fileName)) {
      numLibraryDiagnostics++;
    }
    if (isTsConfigFile(fileName)) {
      numTsconfigDiagnostics++;
    }
  }
  // Verify we didn't miss any errors in total. (tspp runs no content mappers, so there are no content mapper
  // supplemental diagnostics to add.)
  if (totalErrorsReportedInNonLibraryNonTsconfigFiles + numLibraryDiagnostics + numTsconfigDiagnostics !=
      diagnostics.size()) {
    failures += "total number of errors: " +
                std::to_string(totalErrorsReportedInNonLibraryNonTsconfigFiles + numLibraryDiagnostics +
                               numTsconfigDiagnostics) +
                " != " + std::to_string(diagnostics.size()) + "\n";
  }

  return result;
}

}  // namespace

}  // namespace tspp::testutil::tsbaseline

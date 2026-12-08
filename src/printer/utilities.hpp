#pragma once

// Port of tsc/internal/printer/utilities.go. The parts ported so far.

#include <cstdint>
#include <string>
#include <string_view>

#include "ast/node.hpp"
#include "ast/sourcefile.hpp"
#include "core/flags.hpp"
#include "core/text.hpp"

namespace tspp::printer {

enum class GetLiteralTextFlags : uint32_t {
  None = 0,
  NeverAsciiEscape = 1u << 0,
  JsxAttributeEscape = 1u << 1,
  TerminateUnterminatedLiterals = 1u << 2,
  AllowNumericSeparator = 1u << 3,
};
TSPP_BITMASK(GetLiteralTextFlags)

enum class QuoteChar : char {
  SingleQuote = '\'',
  DoubleQuote = '"',
  Backtick = '`',
};

void escapeStringWorker(std::string_view s, QuoteChar quoteChar, GetLiteralTextFlags flags, std::string& b);
std::string escapeString(std::string_view s, QuoteChar quoteChar);
std::string escapeNonAsciiString(std::string_view s, QuoteChar quoteChar);
std::string getLiteralText(ast::Node* node, ast::SourceFile* sourceFile, GetLiteralTextFlags flags);
bool rangeIsOnSingleLine(core::TextRange r, ast::SourceFile* sourceFile);
bool rangeStartPositionsAreOnSameLine(core::TextRange range1, core::TextRange range2, ast::SourceFile* sourceFile);
bool rangeEndPositionsAreOnSameLine(core::TextRange range1, core::TextRange range2, ast::SourceFile* sourceFile);
bool rangeStartIsOnSameLineAsRangeEnd(core::TextRange range1, core::TextRange range2, ast::SourceFile* sourceFile);
bool rangeEndIsOnSameLineAsRangeStart(core::TextRange range1, core::TextRange range2, ast::SourceFile* sourceFile);
int32_t getStartPositionOfRange(core::TextRange r, ast::SourceFile* sourceFile, bool includeComments);
bool positionsAreOnSameLine(int32_t pos1, int32_t pos2, ast::SourceFile* sourceFile);
int32_t getLinesBetweenPositions(ast::SourceFile* sourceFile, int32_t pos1, int32_t pos2);
class EmitContext;
bool originalNodesHaveSameParent(const EmitContext& emitContext, ast::Node* nodeA, ast::Node* nodeB);
// Go greatestEnd: the greatest of end and the ends of the nodes and lists given, skipping null ones.
template <typename... Ts>
int32_t greatestEnd(int32_t end, Ts*... nodes) {
  ((end = nodes != nullptr && end < nodes->loc.end() ? nodes->loc.end() : end), ...);
  return end;
}
ast::Node* skipSynthesizedParentheses(ast::Node* node);

}  // namespace tspp::printer

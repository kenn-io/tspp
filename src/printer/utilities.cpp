// Port of tsc/internal/printer/utilities.go. The parts ported so far.

#include "printer/utilities.hpp"

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "core/assert.hpp"
#include "gostd/utf8.hpp"
#include "printer/emitcontext.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"
#include "stringutil/util.hpp"

namespace tspp::printer {

namespace {

void encodeUtf16EscapeSequence(std::string& b, Rune charCode) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  b.append("\\u");
  b.push_back(kHex[(charCode >> 12) & 0xF]);
  b.push_back(kHex[(charCode >> 8) & 0xF]);
  b.push_back(kHex[(charCode >> 4) & 0xF]);
  b.push_back(kHex[charCode & 0xF]);
}

// Go escapedCharsMap.
const char* escapedChar(Rune ch) {
  switch (ch) {
    case '\t':
      return "\\t";
    case '\v':
      return "\\v";
    case '\f':
      return "\\f";
    case '\b':
      return "\\b";
    case '\r':
      return "\\r";
    case '\n':
      return "\\n";
    case '\\':
      return "\\\\";
    case '"':
      return "\\\"";
    case '\'':
      return "\\'";
    case '`':
      return "\\`";
    case '$':
      return "\\$";  // when quoteChar == '`'
    case 0x2028:
      return "\\u2028";  // lineSeparator
    case 0x2029:
      return "\\u2029";  // paragraphSeparator
    case 0x0085:
      return "\\u0085";  // nextLine
    default:
      return nullptr;
  }
}

}  // namespace

void escapeStringWorker(std::string_view s, QuoteChar quoteChar, GetLiteralTextFlags flags, std::string& b) {
  size_t pos = 0;
  size_t i = 0;
  while (i < s.size()) {
    auto [ch, size] = stringutil::decodeJSStringRune(s.substr(i));
    bool escape = false;
    if (ch >= 0xD800 && ch <= 0xDFFF) {
      escape = true;
    } else if (ch == gostd::utf8::runeError && size == 1) {
      // A stray byte that is not valid UTF-8. Escape it as the Unicode replacement character so the output is always
      // well-formed rather than containing raw invalid bytes.
      escape = true;
    }
    // This consists of the first 19 unprintable ASCII characters, canonical escapes, lineSeparator,
    // paragraphSeparator, and nextLine.
    if (ch == '\\') {
      if (!core::hasFlag(flags, GetLiteralTextFlags::JsxAttributeEscape)) {
        escape = true;
      }
    } else if (ch == '$') {
      if (quoteChar == QuoteChar::Backtick && i + 1 < s.size() && s[i + 1] == '{') {
        escape = true;
      }
    } else if (ch == static_cast<Rune>(quoteChar) || ch == 0x2028 || ch == 0x2029 || ch == 0x0085 || ch == '\r') {
      escape = true;
    } else if (ch == '\n') {
      if (quoteChar != QuoteChar::Backtick) {
        // Template strings preserve simple LF newlines, still encode CRLF (or CR).
        escape = true;
      }
    } else if (ch <= 0x001F || (!core::hasFlag(flags, GetLiteralTextFlags::NeverAsciiEscape) && ch > 0x007F)) {
      escape = true;
    }
    if (escape) {
      if (pos < i) {
        // Write string up to this point
        b.append(s.substr(pos, i - pos));
      }
      if (core::hasFlag(flags, GetLiteralTextFlags::JsxAttributeEscape)) {
        if (ch == 0) {
          b.append("&#0;");
        } else if (ch == '"') {
          b.append("&quot;");
        } else if (ch == '\'') {
          b.append("&apos;");
        } else {
          b.append("&#x");
          static constexpr char kHex[] = "0123456789ABCDEF";
          std::string hex;
          for (Rune c = ch; c != 0; c >>= 4) {
            hex.insert(hex.begin(), kHex[c & 0xF]);
          }
          b.append(hex);
          b.push_back(';');
        }
      } else if (ch == '\r' && quoteChar == QuoteChar::Backtick && i + 1 < s.size() && s[i + 1] == '\n') {
        // Template strings preserve simple LF newlines, but still must escape CRLF.
        size++;
        b.append("\\r\\n");
      } else if (ch > 0xFFFF) {
        // encode as surrogate pair
        Rune cp = ch - 0x10000;
        encodeUtf16EscapeSequence(b, ((cp & 0b11111111110000000000) >> 10) + 0xD800);
        encodeUtf16EscapeSequence(b, (cp & 0b00000000001111111111) + 0xDC00);
      } else if (ch >= 0xD800 && ch <= 0xDFFF) {
        encodeUtf16EscapeSequence(b, ch);
      } else if (ch == 0) {
        if (i + 1 < s.size() && stringutil::isDigit(static_cast<Rune>(s[i + 1]))) {
          // If the null character is followed by digits, print as a hex escape to prevent the result from parsing as
          // an octal (which is forbidden in strict mode)
          b.append("\\x00");
        } else {
          // Otherwise, keep printing a literal \0 for the null character
          b.append("\\0");
        }
      } else if (const char* match = escapedChar(ch); match != nullptr) {
        b.append(match);
      } else {
        encodeUtf16EscapeSequence(b, ch);
      }
      pos = i + static_cast<size_t>(size);
    }
    i += static_cast<size_t>(size);
  }
  if (pos < i) {
    b.append(s.substr(pos));
  }
}

std::string escapeString(std::string_view s, QuoteChar quoteChar) {
  std::string b;
  b.reserve(s.size() + 2);
  escapeStringWorker(s, quoteChar, GetLiteralTextFlags::NeverAsciiEscape, b);
  return b;
}

std::string escapeNonAsciiString(std::string_view s, QuoteChar quoteChar) {
  std::string b;
  b.reserve(s.size() + 2);
  escapeStringWorker(s, quoteChar, GetLiteralTextFlags::None, b);
  return b;
}

namespace {

bool canUseOriginalText(ast::Node* node, GetLiteralTextFlags flags) {
  // A synthetic node has no original text, nor does a node without a parent as we would be unable to find the
  // containing SourceFile. We also cannot use the original text if the literal was unterminated and the caller has
  // requested proper termination of unterminated literals
  // The printer never asks to terminate unterminated literals (Go's option is unimplemented too).
  TSPP_ASSERT(!core::hasFlag(flags, GetLiteralTextFlags::TerminateUnterminatedLiterals),
              "terminating unterminated literals is not ported");
  if (ast::nodeIsSynthesized(node) || node->parent == nullptr) {
    return false;
  }
  if (node->kind == ast::Kind::NumericLiteral) {
    ast::TokenFlags tokenFlags = node->asNumericLiteral()->tokenFlags;
    // For a numeric literal, we cannot use the original text if the original text was an invalid literal
    if (core::hasFlag(tokenFlags, ast::TokenFlags::IsInvalid)) {
      return false;
    }
    // We also cannot use the original text if the literal contains numeric separators, but numeric separators are
    // not permitted
    if (core::hasFlag(tokenFlags, ast::TokenFlags::ContainsSeparator)) {
      return core::hasFlag(flags, GetLiteralTextFlags::AllowNumericSeparator);
    }
  }
  // Finally, we do not use the original text of a BigInt literal
  return node->kind != ast::Kind::BigIntLiteral;
}

}  // namespace

std::string getLiteralText(ast::Node* node, ast::SourceFile* sourceFile, GetLiteralTextFlags flags) {
  // If we don't need to downlevel and we can reach the original source text using the node's parent reference, then
  // simply get the text as it was originally written.
  if (sourceFile != nullptr && canUseOriginalText(node, flags)) {
    return scanner::getSourceTextOfNodeFromSourceFile(sourceFile, node, false /*includeTrivia*/);
  }
  // If we can't reach the original source text, use the canonical form if it's a number, or a (possibly escaped)
  // quoted form of the original text if it's string-like.
  switch (node->kind) {
    case ast::Kind::StringLiteral: {
      QuoteChar quoteChar = core::hasFlag(node->asStringLiteral()->tokenFlags, ast::TokenFlags::SingleQuote)
                                ? QuoteChar::SingleQuote
                                : QuoteChar::DoubleQuote;
      std::string_view text = node->text();
      std::string b;
      b.reserve(text.size() + 2);
      b.push_back(static_cast<char>(quoteChar));
      escapeStringWorker(text, quoteChar, flags, b);
      b.push_back(static_cast<char>(quoteChar));
      return b;
    }
    case ast::Kind::NoSubstitutionTemplateLiteral:
    case ast::Kind::TemplateHead:
    case ast::Kind::TemplateMiddle:
    case ast::Kind::TemplateTail: {
      // If a NoSubstitutionTemplateLiteral appears to have a substitution in it, the original text had to include a
      // backslash: `not \${a} substitution`.
      std::string_view text = node->text();
      std::string_view rawText = node->templateLiteralLikeData()->rawText;
      std::string b;
      switch (node->kind) {
        case ast::Kind::NoSubstitutionTemplateLiteral:
        case ast::Kind::TemplateHead:
          b.push_back('`');
          break;
        default:
          b.push_back('}');
          break;
      }
      if (!rawText.empty() || text.empty()) {
        // If rawText is set, it is expected to be valid.
        b.append(rawText);
      } else {
        escapeStringWorker(text, QuoteChar::Backtick, flags, b);
      }
      switch (node->kind) {
        case ast::Kind::NoSubstitutionTemplateLiteral:
        case ast::Kind::TemplateTail:
          b.push_back('`');
          break;
        default:
          b.append("${");
          break;
      }
      return b;
    }
    case ast::Kind::NumericLiteral:
    case ast::Kind::BigIntLiteral:
      return std::string(node->text());
    case ast::Kind::RegularExpressionLiteral:
      return std::string(node->text());
    default:
      core::fatal("Unsupported LiteralLikeNode");
  }
}

bool rangeIsOnSingleLine(core::TextRange r, ast::SourceFile* sourceFile) {
  return rangeStartIsOnSameLineAsRangeEnd(r, r, sourceFile);
}

bool rangeStartPositionsAreOnSameLine(core::TextRange range1, core::TextRange range2, ast::SourceFile* sourceFile) {
  return positionsAreOnSameLine(getStartPositionOfRange(range1, sourceFile, false /*includeComments*/),
                                getStartPositionOfRange(range2, sourceFile, false /*includeComments*/), sourceFile);
}

bool rangeEndPositionsAreOnSameLine(core::TextRange range1, core::TextRange range2, ast::SourceFile* sourceFile) {
  return positionsAreOnSameLine(range1.end(), range2.end(), sourceFile);
}

bool rangeStartIsOnSameLineAsRangeEnd(core::TextRange range1, core::TextRange range2, ast::SourceFile* sourceFile) {
  return positionsAreOnSameLine(getStartPositionOfRange(range1, sourceFile, false /*includeComments*/), range2.end(),
                                sourceFile);
}

bool rangeEndIsOnSameLineAsRangeStart(core::TextRange range1, core::TextRange range2, ast::SourceFile* sourceFile) {
  return positionsAreOnSameLine(range1.end(), getStartPositionOfRange(range2, sourceFile, false /*includeComments*/),
                                sourceFile);
}

int32_t getStartPositionOfRange(core::TextRange r, ast::SourceFile* sourceFile, bool includeComments) {
  if (r.pos() < 0) {
    return -1;
  }
  scanner::SkipTriviaOptions options;
  options.stopAtComments = includeComments;
  return scanner::skipTriviaEx(sourceFile->text, r.pos(), &options);
}

bool positionsAreOnSameLine(int32_t pos1, int32_t pos2, ast::SourceFile* sourceFile) {
  return getLinesBetweenPositions(sourceFile, pos1, pos2) == 0;
}

int32_t getLinesBetweenPositions(ast::SourceFile* sourceFile, int32_t pos1, int32_t pos2) {
  if (pos1 == pos2) {
    return 0;
  }
  std::span<const core::TextPos> lineStarts = scanner::getECMALineStarts(sourceFile);
  int32_t lower = pos1 < pos2 ? pos1 : pos2;
  bool isNegative = lower == pos2;
  int32_t upper = isNegative ? pos1 : pos2;
  int32_t lowerLine = scanner::computeLineOfPosition(lineStarts, lower);
  int32_t upperLine =
      lowerLine + scanner::computeLineOfPosition(lineStarts.subspan(static_cast<size_t>(lowerLine)), upper);
  return isNegative ? lowerLine - upperLine : upperLine - lowerLine;
}

bool originalNodesHaveSameParent(const EmitContext& emitContext, ast::Node* nodeA, ast::Node* nodeB) {
  nodeA = emitContext.mostOriginal(nodeA);
  if (nodeA->parent != nullptr) {
    // For performance, do not call `MostOriginal` for `nodeB` if `nodeA` doesn't even have a parent node.
    nodeB = emitContext.mostOriginal(nodeB);
    return nodeA->parent == nodeB->parent;
  }
  return false;
}

ast::Node* skipSynthesizedParentheses(ast::Node* node) {
  while (node->kind == ast::Kind::ParenthesizedExpression && ast::nodeIsSynthesized(node)) {
    node = node->expression();
  }
  return node;
}

}  // namespace tspp::printer

#include "scanner/utilities.hpp"

#include "ast/ast.hpp"
#include "core/assert.hpp"
#include "core/core.hpp"
#include "gostd/strings.hpp"
#include "gostd/unicode.hpp"
#include "gostd/utf8.hpp"
#include "scanner/scanner.hpp"
#include "stringutil/util.hpp"

namespace tspp::scanner {

namespace {

std::string_view trimLeftWhiteSpaceLike(std::string_view s) {
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeRuneInString(s);
    if (!stringutil::isWhiteSpaceLike(r)) {
      break;
    }
    s.remove_prefix(static_cast<size_t>(size));
  }
  return s;
}

std::string_view trimRightLineBreaks(std::string_view s) {
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeLastRuneInString(s);
    if (!stringutil::isLineBreak(r)) {
      break;
    }
    s.remove_suffix(static_cast<size_t>(size));
  }
  return s;
}

}  // namespace

bool isJSDocTypeExpressionOrChild(ast::Node* node) {
  if (ast::isJSDocTypeExpression(node)) {
    return true;
  }
  if (!core::hasFlag(node->flags, ast::NodeFlags::JSDoc | ast::NodeFlags::Reparsed)) {
    return false;
  }
  for (ast::Node* current = node; current != nullptr; current = current->parent) {
    if (ast::isTypeNode(current)) {
      return true;
    }
  }
  return false;
}

std::string normalizeJSDocTypeSourceText(std::string_view text) {
  core::ECMALineStarts lineStarts = core::computeECMALineStarts(text);
  if (lineStarts.size() == 1) {
    return std::string(stripLeadingJSDocComment(text));
  }
  std::string result;
  result.reserve(text.size());
  for (size_t i = 0; i < lineStarts.size(); ++i) {
    if (i > 0) {
      result.push_back('\n');
    }
    size_t lineEnd = i + 1 < lineStarts.size() ? static_cast<size_t>(lineStarts[i + 1]) : text.size();
    auto lineStart = static_cast<size_t>(lineStarts[i]);
    std::string_view line = trimRightLineBreaks(text.substr(lineStart, lineEnd - lineStart));
    result.append(stripLeadingJSDocComment(line));
  }
  return result;
}

std::string_view stripLeadingJSDocComment(std::string_view line) {
  line = trimLeftWhiteSpaceLike(line);
  if (!line.empty() && line[0] == '*') {
    line.remove_prefix(1);
  }
  return trimLeftWhiteSpaceLike(line);
}

std::string getSourceTextOfNodeFromSourceFile(ast::SourceFile* sourceFile, ast::Node* node, bool includeTrivia) {
  return getTextOfNodeFromSourceText(sourceFile->text, node, includeTrivia);
}

std::string getTextOfNodeFromSourceText(std::string_view sourceText, ast::Node* node, bool includeTrivia) {
  if (ast::nodeIsMissing(node)) {
    return "";
  }
  int32_t pos = node->pos();
  if (!includeTrivia) {
    pos = skipTrivia(sourceText, pos);
  }
  std::string text(sourceText.substr(pos, node->end() - pos));
  if (isJSDocTypeExpressionOrChild(node)) {
    text = normalizeJSDocTypeSourceText(text);
  }
  if (core::hasFlag(node->flags, ast::NodeFlags::ReparserTransformedLiteral)) {
    // This is similar to `getLiteralTextOfNode` in the printer, but without the context of an `emitContext` to
    // provide overrides
    if (ast::isStringLiteral(node)) {
      if (core::hasFlag(node->asStringLiteral()->tokenFlags, ast::TokenFlags::SingleQuote)) {
        return "'" + text + "'";
      }
      return "\"" + text + "\"";
    }
    if (ast::isIdentifier(node)) {
      return std::string(node->text());
    }
    // Only the above node kinds are currently transformed into one another by the reparser, requiring the textual
    // remapping. Fail on any other kinds.
    core::fatal("Unexpected reparser-transformed node kind");
  }
  return text;
}

std::string getTextOfNode(ast::Node* node) {
  return getSourceTextOfNodeFromSourceFile(ast::getSourceFileOfNode(node), node, false /*includeTrivia*/);
}

std::string getTextOfJSDocComment(ast::NodeList* comment) {
  if (comment == nullptr) {
    return "";
  }
  std::string b;
  for (ast::Node* n : comment->nodes) {
    switch (n->kind) {
      case ast::Kind::JSDocText:
        b += n->textString();
        break;
      case ast::Kind::JSDocLink:
      case ast::Kind::JSDocLinkCode:
      case ast::Kind::JSDocLinkPlain:
        b += getTextOfNode(n);
        break;
      default:
        break;
    }
  }
  return std::string(gostd::strings::trimRightFunc(b, gostd::unicode::isSpace));
}

std::string declarationNameToString(ast::Node* name) {
  if (name == nullptr || name->pos() == name->end()) {
    return "(Missing)";
  }
  return getTextOfNode(name);
}

bool isIdentifierText(std::string_view name, core::LanguageVariant languageVariant) {
  auto [first, size] = gostd::utf8::decodeRuneInString(name);
  if (!isIdentifierStart(first)) {
    return false;
  }
  for (auto i = static_cast<size_t>(size); i < name.size();) {
    auto [c, n] = gostd::utf8::decodeRuneInString(name.substr(i));
    if (!isIdentifierPartEx(c, languageVariant)) {
      return false;
    }
    i += static_cast<size_t>(n);
  }
  return true;
}

bool isIntrinsicJsxName(std::string_view name) {
  return !name.empty() && ((name[0] >= 'a' && name[0] <= 'z') || name.find('-') != std::string_view::npos);
}

}  // namespace tspp::scanner

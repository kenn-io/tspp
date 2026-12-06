// Port of tsc/internal/parser/utilities.go.

#include "parser/utilities.hpp"

#include <algorithm>

#include "scanner/scanner.hpp"

namespace tspp::parser {

core::LanguageVariant getLanguageVariant(core::ScriptKind scriptKind) {
  switch (scriptKind) {
    case core::ScriptKind::TSX:
    case core::ScriptKind::JSX:
    case core::ScriptKind::JS:
    case core::ScriptKind::JSON:
      // .tsx and .jsx files are treated as jsx language variant.
      return core::LanguageVariant::JSX;
    default:
      return core::LanguageVariant::Standard;
  }
}

std::vector<ast::CommentRange> getJSDocCommentRanges(std::vector<ast::CommentRange> commentRanges, Node* node,
                                                     std::string_view text) {
  auto append = [&commentRanges](const ast::CommentRange& commentRange) {
    commentRanges.push_back(commentRange);
    return true;
  };
  switch (node->kind) {
    case Kind::Parameter:
    case Kind::TypeParameter:
    case Kind::FunctionExpression:
    case Kind::ArrowFunction:
    case Kind::ParenthesizedExpression:
    case Kind::VariableDeclaration:
    case Kind::ExportSpecifier:
      scanner::getTrailingCommentRanges(text, node->pos(), append);
      scanner::getLeadingCommentRanges(text, node->pos(), append);
      break;
    default:
      scanner::getLeadingCommentRanges(text, node->pos(), append);
      break;
  }
  // Keep if the comment starts with '/**' but not if it is '/**/'
  std::erase_if(commentRanges, [node, text](const ast::CommentRange& comment) {
    int32_t commentStart = comment.pos();
    int32_t commentLen = comment.end() - commentStart;
    return comment.end() > node->end() || commentLen < 4 || text[commentStart + 1] != '*' ||
           text[commentStart + 2] != '*' || text[commentStart + 3] == '/';
  });
  return commentRanges;
}

bool isKeywordOrPunctuation(Kind token) { return ast::isKeywordKind(token) || ast::isPunctuationKind(token); }

bool isJSDocLikeText(std::string_view text) {
  return text.size() >= 4 && text[1] == '*' && text[2] == '*' && text[3] != '/';
}

}  // namespace tspp::parser

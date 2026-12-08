// Port of tsc/internal/ls/format.go: getRangeOfEnclosingComment, which hover uses. The formatter is not ported.

#include "ast/ast.hpp"
#include "ast/utilities.hpp"
#include "astnav/tokens.hpp"
#include "ls/languageservice.hpp"
#include "scanner/scanner.hpp"

namespace tspp::ls {

std::optional<ast::CommentRange> getRangeOfEnclosingComment(ast::SourceFile* file, int32_t position,
                                                            ast::Node* precedingToken, ast::Node* tokenAtPosition) {
  ast::Node* jsdoc = ast::findAncestor(tokenAtPosition, [](ast::Node* n) { return n->kind == ast::Kind::JSDoc; });
  if (jsdoc != nullptr) {
    tokenAtPosition = jsdoc->parent;
  }
  int32_t tokenStart = astnav::getStartOfNode(tokenAtPosition, file, false /*includeJSDoc*/);
  if (tokenStart <= position && position < tokenAtPosition->end()) {
    return std::nullopt;
  }

  // Between two consecutive tokens, all comments are either trailing on the former or leading on the latter (and none
  // are in both lists).
  std::vector<ast::CommentRange> commentRanges;
  if (precedingToken != nullptr) {
    scanner::getTrailingCommentRanges(file->text, precedingToken->end(), [&](const ast::CommentRange& r) {
      commentRanges.push_back(r);
      return true;
    });
  }
  std::vector<ast::CommentRange> leadingRangesOfNextToken = getLeadingCommentRangesOfNode(tokenAtPosition, file);
  commentRanges.insert(commentRanges.end(), leadingRangesOfNextToken.begin(), leadingRangesOfNextToken.end());
  for (const ast::CommentRange& commentRange : commentRanges) {
    // The end marker of a single-line comment does not include the newline character. In the following case where
    // the cursor is at `^`, we are inside a comment:
    //
    //    // asdf   ^\n
    //
    // But for closed multi-line comments, we don't want to be inside the comment in the following case:
    //
    //    /* asdf */^
    //
    // Internally, we represent the end of the comment prior to the newline and at the '/', respectively.
    //
    // However, unterminated multi-line comments lack a `/`, end at the end of the file, and *do* contain their end.
    if (commentRange.containsExclusive(position) ||
        (position == commentRange.end() && (commentRange.kind == ast::Kind::SingleLineCommentTrivia ||
                                            position == static_cast<int32_t>(file->text.size())))) {
      return commentRange;
    }
  }
  return std::nullopt;
}

}  // namespace tspp::ls

#pragma once

// Port of tsc/internal/astnav/tokens.go: finding the token at or before a position. The parser keeps no node for
// punctuation and keywords, so these functions scan for them and make each through SourceFile::getOrCreateToken.
//
// Not ported yet: GetPossibleSymbolReferenceNodes, GetPossibleSymbolReferencePositions, findRightmostNode and
// FindNextToken, which nothing uses.

#include <cstdint>
#include <functional>

#include "ast/node.hpp"
#include "ast/sourcefile.hpp"

namespace tspp::astnav {

ast::Node* getTouchingPropertyName(ast::SourceFile* sourceFile, int32_t position);
ast::Node* getTouchingToken(ast::SourceFile* sourceFile, int32_t position);
ast::Node* getTokenAtPosition(ast::SourceFile* sourceFile, int32_t position);
void visitEachChildAndJSDoc(ast::Node* node, ast::SourceFile* sourceFile,
                            std::function<ast::Node*(ast::Node*, ast::NodeVisitor&)> visitNode,
                            std::function<ast::NodeList*(ast::NodeList*, ast::NodeVisitor&)> visitNodes);
// Finds the leftmost token satisfying `position < token.end()`. If the leftmost token satisfying `position <
// token.end()` is invalid, or if position is in the trivia of that leftmost token, we will find the rightmost valid
// token with `token.end() <= position`.
ast::Node* findPrecedingToken(ast::SourceFile* sourceFile, int32_t position);
ast::Node* findPrecedingTokenEx(ast::SourceFile* sourceFile, int32_t position, ast::Node* startNode, bool excludeJSDoc);
int32_t getStartOfNode(ast::Node* node, ast::SourceFile* file, bool includeJSDoc);
// Searches for a child node or token of the specified kind within a containing node. This function scans through
// both AST nodes and intervening tokens to find the first match.
ast::Node* findChildOfKind(ast::Node* containingNode, ast::Kind kind, ast::SourceFile* sourceFile);

}  // namespace tspp::astnav

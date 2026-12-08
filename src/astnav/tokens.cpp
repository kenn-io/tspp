#include "astnav/tokens.hpp"

#include <algorithm>
#include <span>
#include <string>
#include <vector>

#include "ast/ast.hpp"
#include "ast/utilities.hpp"
#include "ast/visitor.hpp"
#include "core/assert.hpp"
#include "core/binarysearch.hpp"
#include "scanner/scanner.hpp"

namespace tspp::astnav {

using ast::Kind;
using ast::Node;
using ast::NodeFlags;
using ast::NodeList;
using ast::NodeVisitor;
using ast::SourceFile;

namespace {

using VisitNodeFn = std::function<Node*(Node*, NodeVisitor&)>;
using VisitNodesFn = std::function<NodeList*(NodeList*, NodeVisitor&)>;

bool isReparsed(const Node* node) { return core::hasFlag(node->flags, NodeFlags::Reparsed); }

bool shouldRescanLessThanLessThanToken(scanner::Scanner& /*s*/, Node* containingNode, Kind token) {
  return token == Kind::LessThanLessThanToken && ast::isJsxChild(containingNode);
}

Kind scanNavigationToken(scanner::Scanner& s, Node* containingNode) {
  Kind token = s.token();
  if (shouldRescanLessThanLessThanToken(s, containingNode, token)) {
    return s.reScanJsxToken(true /*allowMultilineJsxText*/);
  }
  return token;
}

NodeVisitor getNodeVisitor(VisitNodeFn visitNode, VisitNodesFn visitNodes);
void visitEachChildAndJSDocWith(Node* node, SourceFile* sourceFile, NodeVisitor& visitor);
bool shouldSkipChild(Node* node);

int32_t getPosition(Node* node, SourceFile* sourceFile, bool allowPositionInLeadingTrivia) {
  if (allowPositionInLeadingTrivia) {
    return node->pos();
  }
  return scanner::getTokenPosOfNode(node, sourceFile, true /*includeJSDoc*/);
}

// getTokenAtPosition returns a token at the given position in the source file. The token can be a real node in the
// AST, or a synthesized token constructed with information from the scanner. Synthesized tokens are only created
// when needed, and they are stored in the source file's token cache such that multiple calls to getTokenAtPosition
// with the same position will return the same object in memory. If there is no token at the given position
// (possible when `allowPositionInLeadingTrivia` is false), the lowest node that encloses the position is returned.
Node* getTokenAtPositionImpl(SourceFile* sourceFile, int32_t position, bool allowPositionInLeadingTrivia,
                             bool (*includePrecedingTokenAtEndPosition)(Node*)) {
  // `next` tracks the node whose children will be visited on the next iteration. `prevSubtree` is a node whose end
  // position is equal to the target position, only if `includePrecedingTokenAtEndPosition` is provided. Once set,
  // the next iteration of the loop will test the rightmost token of `prevSubtree` to see if it should be returned.
  Node* next = nullptr;
  Node* prevSubtree = nullptr;
  Node* current = sourceFile;
  // `left` tracks the lower boundary of the node/token that could be returned, and is eventually the scanner's
  // start position, if the scanner is used.
  int32_t left = 0;
  // `nodeAfterLeft` tracks the first node we visit after visiting the node that advances `left`. When scanning in
  // between nodes for token, we should only scan up to the start of `nodeAfterLeft`.
  Node* nodeAfterLeft = nullptr;

  auto getIncludedPrecedingToken = [&](Node* subtree) -> Node* {
    Node* child = findPrecedingTokenEx(sourceFile, position, subtree, false /*excludeJSDoc*/);
    if (child != nullptr && child->end() == position && includePrecedingTokenAtEndPosition(child)) {
      return child;
    }
    return nullptr;
  };

  auto testNode = [&](Node* node) -> int {
    if (node->kind != Kind::EndOfFile && node->end() == position && includePrecedingTokenAtEndPosition != nullptr &&
        !isReparsed(node)) {
      if (prevSubtree != nullptr && getIncludedPrecedingToken(prevSubtree) != nullptr) {
        return 0;
      }
      prevSubtree = node;
    }

    // A node "contains" the position if position < end, except nodes at the file end treat end as inclusive
    // (there's nowhere else to look). This applies to the EOF token itself, and to JSDoc nodes reaching EOF (e.g.
    // unterminated JSDoc comments).
    if (node->end() < position ||
        (node->end() == position && node->kind != Kind::EndOfFile &&
         (!ast::isJSDocKind(node->kind) || node->end() != sourceFile->endOfFileToken->end()))) {
      return -1;
    }
    int32_t nodePos = getPosition(node, sourceFile, allowPositionInLeadingTrivia);
    if (nodePos > position) {
      return 1;
    }
    return 0;
  };

  // We zero in on the node that contains the target position by visiting each child and JSDoc comment of the current
  // node. Node children are walked in order, while node lists are binary searched.
  auto visitNode = [&](Node* node, NodeVisitor&) -> Node* {
    // We can't abort visiting children, so once a match is found, we set `next` and do nothing on subsequent visits.
    if (node == nullptr || isReparsed(node)) {
      return node;
    }
    if (nodeAfterLeft == nullptr) {
      nodeAfterLeft = node;
    }
    if (next == nullptr) {
      switch (testNode(node)) {
        case -1:
          if (!ast::isJSDocKind(node->kind)) {
            // We can't move the left boundary into or beyond JSDoc, because we may end up returning the token after
            // this JSDoc, constructing it with the scanner, and we need to include all its leading trivia in its
            // position.
            left = node->end();
          }
          nodeAfterLeft = nullptr;
          break;
        case 0:
          next = node;
          break;
        default:
          break;
      }
    }
    return node;
  };

  auto visitNodeList = [&](NodeList* nodeList, NodeVisitor&) -> NodeList* {
    if (nodeList == nullptr || nodeList->nodes.empty()) {
      return nodeList;
    }
    if (nodeAfterLeft == nullptr) {
      for (Node* node : nodeList->nodes) {
        if (!isReparsed(node)) {
          nodeAfterLeft = node;
          break;
        }
      }
    }
    if (next == nullptr) {
      if (nodeList->end() == position && includePrecedingTokenAtEndPosition != nullptr) {
        left = nodeList->end();
        nodeAfterLeft = nullptr;
        for (auto it = nodeList->nodes.rbegin(); it != nodeList->nodes.rend(); ++it) {
          if (!isReparsed(*it)) {
            prevSubtree = *it;
            break;
          }
        }
      } else if (nodeList->end() <= position) {
        left = nodeList->end();
        nodeAfterLeft = nullptr;
      } else if (nodeList->pos() <= position) {
        std::span<Node* const> nodes = nodeList->nodes;
        auto [index, match] = core::binarySearchUniqueFunc(nodes, [&](int middle, Node* node) -> int {
          if (isReparsed(node)) {
            return 0;
          }
          int cmp = testNode(node);
          if (cmp < 0) {
            left = node->end();
            nodeAfterLeft = nullptr;
            for (size_t i = middle + 1; i < nodes.size(); i++) {
              if (!isReparsed(nodes[i])) {
                nodeAfterLeft = nodes[i];
                break;
              }
            }
          }
          return cmp;
        });
        std::vector<Node*> filtered;
        if (match && isReparsed(nodes[index])) {
          // filter and search again
          for (Node* node : nodes) {
            if (!isReparsed(node)) {
              filtered.push_back(node);
            }
          }
          nodes = filtered;
          std::tie(index, match) = core::binarySearchUniqueFunc(nodes, [&](int middle, Node* node) -> int {
            int cmp = testNode(node);
            if (cmp < 0) {
              left = node->end();
              if (static_cast<size_t>(middle) + 1 < nodes.size()) {
                nodeAfterLeft = nodes[middle + 1];
              } else {
                nodeAfterLeft = nullptr;
              }
            }
            return cmp;
          });
        }
        if (match) {
          next = nodes[index];
        }
      }
    }
    return nodeList;
  };

  NodeVisitor visitor = getNodeVisitor(visitNode, visitNodeList);
  while (true) {
    visitEachChildAndJSDocWith(current, sourceFile, visitor);
    // If prevSubtree was set on the last iteration, it ends at the target position. Check if the rightmost token of
    // prevSubtree should be returned based on the `includePrecedingTokenAtEndPosition` callback.
    if (prevSubtree != nullptr) {
      if (Node* child = getIncludedPrecedingToken(prevSubtree); child != nullptr) {
        // Optimization: includePrecedingTokenAtEndPosition only ever returns true for real AST nodes, so we don't
        // run the scanner here.
        return child;
      }
      prevSubtree = nullptr;
    }

    // No node was found that contains the target position, so we've gone as deep as we can in the AST. We've either
    // found a token, or we need to run the scanner to construct one that isn't stored in the AST.
    if (next == nullptr) {
      if (ast::isTokenKind(current->kind) || shouldSkipChild(current)) {
        return current;
      }
      std::unique_ptr<scanner::Scanner> s = scanner::getScannerForSourceFile(sourceFile, left);
      int32_t end = current->end();
      // We should only scan up to the start of the next node in the AST after the node ending at position `left`.
      // It is necessary to enforce this invariant in cases where `position` occurs in between two node/tokens, such
      // that we would not find a token in the loop below before we reach the next node. We can fall into this case
      // when `allowPositionInLeadingTrivia` is false and `position` is in a leading trivia, or when `position` would
      // be in the leading trivia of a node but this node is inside JSDoc.
      if (nodeAfterLeft != nullptr) {
        end = nodeAfterLeft->pos();
      }
      while (left < end) {
        Kind token = scanNavigationToken(*s, current);
        int32_t tokenFullStart = s->tokenFullStart();
        int32_t tokenStart = allowPositionInLeadingTrivia ? tokenFullStart : s->tokenStart();
        int32_t tokenEnd = s->tokenEnd();
        ast::TokenFlags flags = s->tokenFlags();
        if (tokenEnd > end) {
          break;
        }
        if (tokenStart <= position && position < tokenEnd) {
          if (token == Kind::Identifier || !ast::isTokenKind(token)) {
            if (ast::isJSDocKind(current->kind)) {
              return current;
            }
            core::fatal("did not expect " + ast::kindName(current->kind) + " to have " + ast::kindName(token) +
                        " in its trivia");
          }
          return sourceFile->getOrCreateToken(token, tokenFullStart, tokenEnd, current, flags);
        }
        if (includePrecedingTokenAtEndPosition != nullptr && tokenEnd == position) {
          Node* prevToken = sourceFile->getOrCreateToken(token, tokenFullStart, tokenEnd, current, flags);
          if (includePrecedingTokenAtEndPosition(prevToken)) {
            return prevToken;
          }
        }
        left = tokenEnd;
        s->scan();
      }
      return current;
    }
    current = next;
    left = current->pos();
    nodeAfterLeft = nullptr;
    next = nullptr;
  }
}

void visitEachChildAndJSDocWith(Node* node, SourceFile* sourceFile, NodeVisitor& visitor) {
  for (Node* jsdoc : node->jsDoc(sourceFile)) {
    if (visitor.hooks.visitNode) {
      visitor.hooks.visitNode(jsdoc, visitor);
    } else {
      visitor.visitNode(jsdoc);
    }
  }
  visitor.visitEachChild(node);
}

constexpr int comparisonLessThan = -1;
constexpr int comparisonEqualTo = 0;
constexpr int comparisonGreaterThan = 1;

bool isValidPrecedingNode(Node* node, SourceFile* sourceFile) {
  if (node->kind == Kind::EndOfFile) {
    return !node->jsDoc(sourceFile).empty();
  }
  int32_t start = getStartOfNode(node, sourceFile, false /*includeJSDoc*/);
  int32_t width = node->end() - start;
  return !(ast::isWhitespaceOnlyJsxText(node) || width == 0);
}

// Looks for rightmost valid token in the range [startPos, endPos). If position is >= 0, looks for rightmost valid
// token that precedes or touches that position.
Node* findRightmostValidToken(int32_t endPos, SourceFile* sourceFile, Node* containingNode, int32_t position,
                              bool excludeJSDoc) {
  if (position == -1) {
    position = containingNode->end();
  }
  std::function<Node*(Node*, int32_t)> find = [&](Node* n, int32_t rangeEnd) -> Node* {
    if (n == nullptr) {
      return nullptr;
    }
    if (ast::isNonWhitespaceToken(n)) {
      return n;
    }

    Node* rightmostValidNode = nullptr;
    std::vector<Node*> rightmostVisitedNodes;  // Nodes after the last valid node.
    bool hasChildren = false;
    auto shouldVisitNode = [&](Node* node) {
      // Node is synthetic or out of the desired range: don't visit it.
      return !(isReparsed(node) || node->end() > rangeEnd ||
               getStartOfNode(node, sourceFile, !excludeJSDoc /*includeJSDoc*/) >= position);
    };
    auto visitNode = [&](Node* node, NodeVisitor&) -> Node* {
      if (node == nullptr || isReparsed(node)) {
        return node;
      }
      hasChildren = true;
      if (!shouldVisitNode(node)) {
        return node;
      }
      rightmostVisitedNodes.push_back(node);
      if (isValidPrecedingNode(node, sourceFile)) {
        rightmostValidNode = node;
        rightmostVisitedNodes.clear();
      }
      return node;
    };
    auto visitNodes = [&](NodeList* nodeList, NodeVisitor&) -> NodeList* {
      if (nodeList != nullptr && !nodeList->nodes.empty()) {
        hasChildren = true;
        std::span<Node* const> nodes = nodeList->nodes;
        auto [index, _] = core::binarySearchUniqueFunc(nodes, [&](int, Node* node) -> int {
          if (node->end() > rangeEnd) {
            return comparisonGreaterThan;
          }
          return comparisonLessThan;
        });
        int validIndex = -1;
        for (int i = index - 1; i >= 0; i--) {
          if (!shouldVisitNode(nodes[i])) {
            continue;
          }
          if (isValidPrecedingNode(nodes[i], sourceFile)) {
            validIndex = i;
            rightmostValidNode = nodes[i];
            break;
          }
        }
        for (int i = validIndex + 1; i < index; i++) {
          if (!shouldVisitNode(nodes[i])) {
            continue;
          }
          rightmostVisitedNodes.push_back(nodes[i]);
        }
      }
      return nodeList;
    };
    visitEachChildAndJSDoc(n, sourceFile, visitNode, visitNodes);

    // Three cases:
    // 1. The answer is a token of `rightmostValidNode`.
    // 2. The answer is one of the unvisited tokens that occur after the rightmost valid node.
    // 3. The current node is a childless, token-less node. The answer is the current node.

    // Case 2: Look at unvisited trailing tokens that occur in between the rightmost visited nodes.
    if (!shouldSkipChild(n)) {  // JSDoc nodes don't include trivia tokens as children.
      int32_t startPos = rightmostValidNode != nullptr ? rightmostValidNode->end() : n->pos();
      std::unique_ptr<scanner::Scanner> s = scanner::getScannerForSourceFile(sourceFile, startPos);
      std::vector<Node*> tokens;
      for (Node* visitedNode : rightmostVisitedNodes) {
        // Trailing tokens that occur before this node.
        while (startPos < std::min(visitedNode->pos(), position)) {
          Kind token = scanNavigationToken(*s, n);
          int32_t tokenStart = s->tokenStart();
          if (tokenStart >= std::min(visitedNode->pos(), position)) {
            break;
          }
          int32_t tokenFullStart = s->tokenFullStart();
          int32_t tokenEnd = s->tokenEnd();
          startPos = tokenEnd;
          ast::TokenFlags flags = s->tokenFlags();
          tokens.push_back(sourceFile->getOrCreateToken(token, tokenFullStart, tokenEnd, n, flags));
          s->scan();
        }
        startPos = visitedNode->end();
        s->resetPos(startPos);
        s->scan();
      }
      // Trailing tokens after last visited node.
      while (startPos < std::min(rangeEnd, position)) {
        Kind token = scanNavigationToken(*s, n);
        int32_t tokenStart = s->tokenStart();
        if (tokenStart >= std::min(rangeEnd, position)) {
          break;
        }
        int32_t tokenFullStart = s->tokenFullStart();
        int32_t tokenEnd = s->tokenEnd();
        startPos = tokenEnd;
        ast::TokenFlags flags = s->tokenFlags();
        tokens.push_back(sourceFile->getOrCreateToken(token, tokenFullStart, tokenEnd, n, flags));
        s->scan();
      }

      // Find preceding valid token.
      for (auto it = tokens.rbegin(); it != tokens.rend(); ++it) {
        if (!ast::isWhitespaceOnlyJsxText(*it)) {
          return *it;
        }
      }
    }

    // Case 3: childless node.
    if (!hasChildren) {
      if (n != containingNode) {
        return n;
      }
      return nullptr;
    }
    // Case 1: recur on rightmostValidNode.
    if (rightmostValidNode != nullptr) {
      rangeEnd = rightmostValidNode->end();
    }
    return find(rightmostValidNode, rangeEnd);
  };

  return find(containingNode, endPos);
}

NodeVisitor getNodeVisitor(VisitNodeFn visitNode, VisitNodesFn visitNodes) {
  VisitNodeFn wrappedVisitNode;
  VisitNodesFn wrappedVisitNodes;
  if (visitNode) {
    wrappedVisitNode = [visitNode](Node* n, NodeVisitor& v) -> Node* {
      if (ast::isJSDocSingleCommentNodeComment(n)) {
        return n;
      }
      return visitNode(n, v);
    };
  }
  if (visitNodes) {
    wrappedVisitNodes = [visitNodes](NodeList* n, NodeVisitor& v) -> NodeList* {
      if (ast::isJSDocSingleCommentNodeList(n)) {
        return n;
      }
      return visitNodes(n, v);
    };
  }
  ast::NodeVisitorHooks hooks;
  hooks.visitNode = wrappedVisitNode;
  hooks.visitToken = wrappedVisitNode;
  hooks.visitNodes = wrappedVisitNodes;
  hooks.visitModifiers = [wrappedVisitNodes](ast::ModifierList* modifiers, NodeVisitor& visitor) {
    if (modifiers != nullptr) {
      wrappedVisitNodes(modifiers, visitor);
    }
    return modifiers;
  };
  // Go passes no factory: visiting with identity callbacks never rebuilds a node. tspp's NodeVisitor requires one, so
  // each thread keeps a factory that stays empty.
  static thread_local ast::NodeFactory unusedFactory;
  return NodeVisitor([](Node* node) { return node; }, &unusedFactory, std::move(hooks));
}

bool shouldSkipChild(Node* node) {
  return node->kind == Kind::JSDoc || node->kind == Kind::JSDocText || node->kind == Kind::JSDocTypeLiteral ||
         node->kind == Kind::JSDocSignature || ast::isJSDocLinkLike(node) || ast::isJSDocTag(node);
}

}  // namespace

Node* getTouchingPropertyName(SourceFile* sourceFile, int32_t position) {
  return getTokenAtPositionImpl(sourceFile, position, false /*allowPositionInLeadingTrivia*/, [](Node* node) {
    return ast::isPropertyNameLiteral(node) || ast::isKeywordKind(node->kind) || ast::isPrivateIdentifier(node);
  });
}

Node* getTouchingToken(SourceFile* sourceFile, int32_t position) {
  return getTokenAtPositionImpl(sourceFile, position, false /*allowPositionInLeadingTrivia*/, nullptr);
}

Node* getTokenAtPosition(SourceFile* sourceFile, int32_t position) {
  return getTokenAtPositionImpl(sourceFile, position, true /*allowPositionInLeadingTrivia*/, nullptr);
}

void visitEachChildAndJSDoc(Node* node, SourceFile* sourceFile, VisitNodeFn visitNode, VisitNodesFn visitNodes) {
  NodeVisitor visitor = getNodeVisitor(std::move(visitNode), std::move(visitNodes));
  visitEachChildAndJSDocWith(node, sourceFile, visitor);
}

Node* findPrecedingToken(SourceFile* sourceFile, int32_t position) {
  return findPrecedingTokenEx(sourceFile, position, nullptr, false);
}

Node* findPrecedingTokenEx(SourceFile* sourceFile, int32_t position, Node* startNode, bool excludeJSDoc) {
  std::function<Node*(Node*)> find = [&](Node* n) -> Node* {
    if (ast::isNonWhitespaceToken(n) && n->kind != Kind::EndOfFile) {
      return n;
    }

    // `foundChild` is the leftmost node that contains the target position. `prevChild` is the last visited child of
    // the current node.
    Node* foundChild = nullptr;
    Node* prevChild = nullptr;
    auto visitNode = [&](Node* node, NodeVisitor&) -> Node* {
      // skip synthesized nodes (that will exist now because of jsdoc handling)
      if (node == nullptr || isReparsed(node)) {
        return node;
      }
      if (foundChild != nullptr) {  // We cannot abort visiting children, so once the desired child is found, we do
                                    // nothing.
        return node;
      }
      if (position < node->end() && (prevChild == nullptr || prevChild->end() <= position)) {
        foundChild = node;
      } else {
        prevChild = node;
      }
      return node;
    };
    auto visitNodes = [&](NodeList* nodeList, NodeVisitor&) -> NodeList* {
      if (foundChild != nullptr) {
        return nodeList;
      }
      if (nodeList != nullptr && !nodeList->nodes.empty()) {
        std::span<Node* const> nodes = nodeList->nodes;
        auto [index, match] = core::binarySearchUniqueFunc(nodes, [&](int middle, Node*) -> int {
          // synthetic jsdoc nodes should have jsdocNode.End() <= n.Pos()
          if (isReparsed(nodes[middle])) {
            return comparisonLessThan;
          }
          if (position < nodes[middle]->end()) {
            if (middle == 0 || position >= nodes[middle - 1]->end()) {
              return comparisonEqualTo;
            }
            return comparisonGreaterThan;
          }
          return comparisonLessThan;
        });

        if (match) {
          foundChild = nodes[index];
        }

        int validLookupIndex = match ? index - 1 : static_cast<int>(nodes.size()) - 1;
        for (int i = validLookupIndex; i >= 0; i--) {
          if (isReparsed(nodes[i])) {
            continue;
          }
          if (prevChild == nullptr) {
            prevChild = nodes[i];
          }
        }
      }
      return nodeList;
    };
    visitEachChildAndJSDoc(n, sourceFile, visitNode, visitNodes);

    if (foundChild != nullptr) {
      // Note that the span of a node's tokens is [getStartOfNode(node, ...), node.end). Given that `position <
      // child.end` and child has constituent tokens, we distinguish these cases:
      // 1) `position` precedes `child`'s tokens or `child` has no tokens (ie: in a comment or whitespace preceding
      // `child`): we need to find the last token in a previous child node or child tokens.
      // 2) `position` is within the same span: we recurse on `child`.
      int32_t start = getStartOfNode(foundChild, sourceFile, !excludeJSDoc /*includeJSDoc*/);
      bool lookInPreviousChild = start >= position ||  // cursor in the leading trivia or preceding tokens
                                 !isValidPrecedingNode(foundChild, sourceFile);
      if (lookInPreviousChild) {
        if (position >= foundChild->pos()) {
          // Find jsdoc preceding the foundChild.
          Node* jsDoc = nullptr;
          std::span<Node* const> nodeJSDoc = n->jsDoc(sourceFile);
          for (auto it = nodeJSDoc.rbegin(); it != nodeJSDoc.rend(); ++it) {
            if ((*it)->pos() >= foundChild->pos()) {
              jsDoc = *it;
              break;
            }
          }
          if (jsDoc != nullptr) {
            if (!excludeJSDoc && position < jsDoc->end()) {
              return find(jsDoc);
            }
            return findRightmostValidToken(jsDoc->end(), sourceFile, n, position, excludeJSDoc);
          }
          return findRightmostValidToken(foundChild->pos(), sourceFile, n, -1 /*position*/, excludeJSDoc);
        }
        // Answer is in tokens between two visited children.
        return findRightmostValidToken(foundChild->pos(), sourceFile, n, position, excludeJSDoc);
      }
      // position is in [foundChild.getStart(), foundChild.End): recur.
      return find(foundChild);
    }

    // We have two cases here: either the position is at the end of the file, or the desired token is in the
    // unvisited trailing tokens of the current node.
    if (position >= n->end()) {
      return findRightmostValidToken(n->end(), sourceFile, n, -1 /*position*/, excludeJSDoc);
    }
    return findRightmostValidToken(n->end(), sourceFile, n, position, excludeJSDoc);
  };

  Node* node = startNode != nullptr ? startNode : sourceFile;
  Node* result = find(node);
  if (result != nullptr && ast::isWhitespaceOnlyJsxText(result)) {
    core::fatal("Expected result to be a non-whitespace token.");
  }
  return result;
}

int32_t getStartOfNode(Node* node, SourceFile* file, bool includeJSDoc) {
  return scanner::getTokenPosOfNode(node, file, includeJSDoc);
}

Node* findChildOfKind(Node* containingNode, Kind kind, SourceFile* sourceFile) {
  int32_t lastNodePos = containingNode->pos();
  std::unique_ptr<scanner::Scanner> scan = scanner::getScannerForSourceFile(sourceFile, lastNodePos);

  Node* foundChild = nullptr;
  auto visitNode = [&](Node* node) -> bool {
    if (node == nullptr || isReparsed(node)) {
      return false;
    }
    // Look for child in preceding tokens.
    int32_t startPos = lastNodePos;
    while (startPos < node->pos()) {
      Kind tokenKind = scan->token();
      int32_t tokenEnd = scan->tokenEnd();
      if (tokenKind == kind) {
        int32_t tokenFullStart = scan->tokenFullStart();
        ast::TokenFlags flags = scan->tokenFlags();
        foundChild = sourceFile->getOrCreateToken(tokenKind, tokenFullStart, tokenEnd, containingNode, flags);
        return true;
      }
      startPos = tokenEnd;
      scan->scan();
    }

    if (node->kind == kind) {
      foundChild = node;
      return true;
    }

    lastNodePos = node->end();
    scan->resetPos(lastNodePos);
    return false;
  };

  ast::forEachChildAndJSDoc(containingNode, sourceFile, visitNode);

  if (foundChild != nullptr) {
    return foundChild;
  }

  // Look for child in trailing tokens.
  int32_t startPos = lastNodePos;
  while (startPos < containingNode->end()) {
    Kind tokenKind = scan->token();
    int32_t tokenEnd = scan->tokenEnd();
    if (tokenKind == kind) {
      int32_t tokenFullStart = scan->tokenFullStart();
      ast::TokenFlags flags = scan->tokenFlags();
      return sourceFile->getOrCreateToken(tokenKind, tokenFullStart, tokenEnd, containingNode, flags);
    }
    startPos = tokenEnd;
    scan->scan();
  }
  return nullptr;
}

}  // namespace tspp::astnav

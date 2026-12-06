// Port of tsc/internal/parser/jsdoc.go.

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "gostd/unicode.hpp"
#include "gostd/utf8.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "scanner/scanner.hpp"
#include "stringutil/util.hpp"

namespace tspp::parser {

namespace diag = diagnostics;
using ast::NodeFlags;

namespace {

// Go strings.TrimRightFunc.
template <class F>
std::string_view trimRightFunc(std::string_view s, F&& f) {
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeLastRuneInString(s);
    if (!f(r)) {
      break;
    }
    s.remove_suffix(static_cast<size_t>(size));
  }
  return s;
}

// The views a JSDocText or JSDocLink stores; the factory copies text that is not part of the source.
std::vector<std::string_view> textViews(const std::vector<std::string>& comments) {
  return {comments.begin(), comments.end()};
}

}  // namespace

// parseJSDocForNode lazily parses JSDoc for a node in a TS file.
// Called on first access to Node.JSDoc() for non-JS source files, with the file's jsdocMu held exclusively; the new
// nodes go into the file's lazyJSDocFactory.
std::vector<Node*> parseJSDocForNode(ast::SourceFile* sourceFile, Node* node) {
  Parser p;
  p.initializeState(sourceFile->parseOptions, sourceFile->text, sourceFile->scriptKind);
  if (sourceFile->lazyJSDocFactory != nullptr) {
    p.factory = std::move(sourceFile->lazyJSDocFactory);
    p.factory->setSourceText(sourceFile->text);
  }
  std::vector<ast::CommentRange> ranges = getJSDocCommentRanges({}, node, sourceFile->text);
  std::vector<Node*> jsdoc;
  if (!ranges.empty()) {
    jsdoc.reserve(ranges.size());
    int32_t pos = node->pos();
    for (const ast::CommentRange& comment : ranges) {
      if (Node* parsed = p.parseJSDocComment(node, comment.pos(), comment.end(), pos); parsed != nullptr) {
        parsed->parent = node;
        jsdoc.push_back(parsed);
        pos = parsed->end();
      }
    }
  }
  sourceFile->lazyJSDocFactory = std::move(p.factory);
  return jsdoc;
}

namespace {

// Go's init: registers parseJSDocForNode with the ast package.
[[maybe_unused]] const bool parseJSDocForNodeRegistered = [] {
  ast::setParseJSDocForNode(parseJSDocForNode);
  return true;
}();

}  // namespace

std::span<Node* const> Parser::withJSDoc(Node* node, JsdocScannerInfo info) {
  if ((info & jsdocScannerInfoHasJSDoc) == 0) {
    return {};
  }
  // For TS/TSX files, defer JSDoc parsing to first access, unless the comment contains @see/@link (needed for
  // unused-identifier checks). @deprecated is detected via cheap text scan to set PossiblyContainsDeprecatedTag;
  // callers must confirm via JSDoc lookup.
  if (!isJavaScript()) {
    node->flags |= NodeFlags::HasJSDoc;
    if ((info & jsdocScannerInfoHasDeprecated) != 0) {
      node->flags |= NodeFlags::PossiblyContainsDeprecatedTag;
    }
    if ((info & jsdocScannerInfoHasSeeOrLink) == 0) {
      return {};
    }
    // Fall through to eager parse for @see/@link
  }
  std::vector<ast::CommentRange> ranges = getJSDocCommentRanges(std::move(jsdocCommentRangesSpace), node, sourceText);
  jsdocCommentRangesSpace.clear();
  // Should only be called once per node
  hasDeprecatedTag = false;
  std::vector<Node*> jsdoc;
  jsdoc.reserve(ranges.size());
  int32_t pos = node->pos();
  for (const ast::CommentRange& comment : ranges) {
    if (Node* parsed = parseJSDocComment(node, comment.pos(), comment.end(), pos); parsed != nullptr) {
      parsed->parent = node;
      jsdoc.push_back(parsed);
      pos = parsed->end();
    }
  }
  ranges.clear();
  jsdocCommentRangesSpace = std::move(ranges);
  if (!jsdoc.empty()) {
    if (!core::hasFlag(node->flags, NodeFlags::HasJSDoc)) {
      node->flags |= NodeFlags::HasJSDoc;
    }
    if (hasDeprecatedTag) {
      hasDeprecatedTag = false;
      node->flags |= NodeFlags::PossiblyContainsDeprecatedTag;
    }
    std::span<Node* const> jsDocs = factory->arena().copyArray<Node*>(jsdoc);
    if (isJavaScript()) {
      reparseTags(node, jsDocs);
    }
    jsdocInfos.push_back(JSDocInfo{node, jsDocs});
    return jsDocs;
  }
  return {};
}

Node* Parser::parseJSDocTypeExpression(bool mayOmitBraces) {
  int32_t pos = nodePos();
  bool hasBrace;
  if (mayOmitBraces) {
    hasBrace = parseOptional(Kind::OpenBraceToken);
  } else {
    hasBrace = parseExpected(Kind::OpenBraceToken);
  }
  NodeFlags saveContextFlags = contextFlags;
  setContextFlags(NodeFlags::JSDoc, true);
  Node* t = parseJSDocType();
  contextFlags = saveContextFlags;
  if (hasBrace) {
    parseExpectedJSDoc(Kind::CloseBraceToken);
  }
  return finishNode(factory->newJSDocTypeExpression(t), pos);
}

Node* Parser::parseJSDocNameReference() {
  int32_t pos = nodePos();
  bool hasBrace = parseOptional(Kind::OpenBraceToken);
  Node* entityName = parseJSDocLinkName();
  if (hasBrace) {
    parseExpectedJSDoc(Kind::CloseBraceToken);
  }
  scanner->resetPos(scanner->tokenFullStart());
  nextTokenJSDoc();
  return finishNode(factory->newJSDocNameReference(entityName), pos);
}

// Pass end=-1 to parse the text to the end
Node* Parser::parseJSDocComment(Node* parent, int32_t start, int32_t end, int32_t fullStart) {
  (void)parent;
  if (end == -1) {
    end = static_cast<int32_t>(sourceText.size());
  }
  // Check for /** (JSDoc opening part)
  if (!isJSDocLikeText(sourceText.substr(start))) {
    // TODO: This should be a panic, unless parseSingleJSDocComment is calling this (not ported yet)
    return nullptr;
  }
  std::string_view saveSourceText = sourceText;
  Kind saveToken = token;
  NodeFlags saveContextFlags = contextFlags;
  ParsingContexts saveParsingContexts = parsingContexts;
  scanner::ScannerState saveScannerState = scanner->mark();
  size_t saveDiagnosticsLength = diagnostics.size();
  bool saveHasParseError = hasParseError;
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;

  // initial indent is start+4 to account for leading `/** ` + 1 because \n is one character before the first
  // character in the line and, if there is no \n before start, -1 is one index before the first character in the
  // string
  size_t lastNewLine = sourceText.substr(0, start).rfind('\n');
  int32_t lastNewLineIndex = lastNewLine == std::string_view::npos ? -1 : static_cast<int32_t>(lastNewLine);
  int32_t initialIndent = start + 4 - (lastNewLineIndex + 1);
  // -2 for trailing `*/`
  sourceText = sourceText.substr(0, end - 2);
  scanner->setText(sourceText);
  // +3 for leading `/**`
  scanner->resetPos(start + 3);
  setContextFlags(NodeFlags::JSDoc, true);
  parsingContexts |= 1 << PCJSDocComment;

  Node* comment = parseJSDocCommentWorker(start, end, fullStart, initialIndent);
  // move jsdoc diagnostics to jsdocDiagnostics -- for JS files only
  if (core::hasFlag(contextFlags, NodeFlags::JavaScriptFile)) {
    jsdocDiagnostics.insert(jsdocDiagnostics.end(), diagnostics.begin() + static_cast<ptrdiff_t>(saveDiagnosticsLength),
                            diagnostics.end());
  }
  diagnostics.resize(saveDiagnosticsLength);

  sourceText = saveSourceText;
  scanner->setText(sourceText);
  parsingContexts = saveParsingContexts;
  contextFlags = saveContextFlags;
  scanner->rewind(std::move(saveScannerState));
  token = saveToken;
  hasParseError = saveHasParseError;
  statementHasAwaitIdentifier = saveHasAwaitIdentifier;
  return comment;
}

// @param offset - the offset in the containing file
// @param indent - the number of spaces to consider as the margin (applies to non-first lines only)
Node* Parser::parseJSDocCommentWorker(int32_t start, int32_t end, int32_t fullStart, int32_t indent) {
  // Initially we can parse out a tag. We also have seen a starting asterisk. This is so that /** * @type */ doesn't
  // parse.
  std::vector<Node*> tags;
  int32_t tagsPos = -1;
  int32_t tagsEnd = -1;
  JsdocState state = jsdocStateSawAsterisk;
  int32_t backtickCount = 0;
  bool inFencedCodeBlock = false;
  std::vector<Node*> commentParts;
  std::vector<std::string> comments = std::move(jsdocCommentsSpace);
  comments.clear();
  int32_t commentsPos = -1;
  int32_t linkEnd = start;
  int32_t margin = -1;
  auto pushComment = [&](std::string_view text) {
    if (margin == -1) {
      margin = indent;
    }
    comments.emplace_back(text);
    indent += static_cast<int32_t>(text.size());
  };

  nextTokenJSDoc();
  while (parseOptionalJsdoc(Kind::WhitespaceTrivia)) {
  }
  if (parseOptionalJsdoc(Kind::NewLineTrivia)) {
    state = jsdocStateBeginningOfLine;
    indent = 0;
  }
  for (;;) {
    // Detect fenced code blocks by counting consecutive backtick tokens. Three or more consecutive backticks toggle
    // the fenced code block state.
    if (token != Kind::BacktickToken && backtickCount > 0) {
      if (backtickCount >= 3) {
        inFencedCodeBlock = !inFencedCodeBlock;
      }
      backtickCount = 0;
    }
    bool exitLoop = false;
    switch (token) {
      case Kind::AtToken: {
        if (inFencedCodeBlock || !scanner->canFollowJSDocAt()) {
          if (inFencedCodeBlock) {
            state = jsdocStateSavingBackticks;
          } else {
            state = jsdocStateSavingComments;
          }
          pushComment(scanner->tokenText());
          break;
        }
        removeTrailingWhitespace(comments);
        if (commentsPos == -1) {
          commentsPos = nodePos();
        }
        Node* tag = parseTag(tags, indent);
        if (tagsPos == -1) {
          tagsPos = tag->pos();
        }
        tags.push_back(tag);
        tagsEnd = tag->end();
        // NOTE: According to usejsdoc.org, a tag goes to end of line, except the last tag. Real-world comments may
        // break this rule, so "BeginningOfLine" will not be a real line beginning for malformed examples like
        // `/** @param {string} x @returns {number} the length */`
        state = jsdocStateBeginningOfLine;
        margin = -1;
        break;
      }
      case Kind::NewLineTrivia:
        comments.emplace_back(scanner->tokenText());
        state = jsdocStateBeginningOfLine;
        indent = 0;
        break;
      case Kind::AsteriskToken: {
        std::string_view asterisk = scanner->tokenText();
        if (state == jsdocStateSawAsterisk) {
          // If we've already seen an asterisk, then we can no longer parse a tag on this line
          state = jsdocStateSavingComments;
          pushComment(asterisk);
        } else {
          if (state != jsdocStateBeginningOfLine) {
            core::fatal("state must be BeginningOfLine");
          }
          // Ignore the first asterisk on a line
          state = jsdocStateSawAsterisk;
          indent += static_cast<int32_t>(asterisk.size());
        }
        break;
      }
      case Kind::WhitespaceTrivia: {
        if (state == jsdocStateSavingComments || state == jsdocStateSavingBackticks) {
          core::fatal("whitespace shouldn't come from the scanner while saving top-level comment text");
        }
        // only collect whitespace if we're already saving comments or have just crossed the comment indent margin
        std::string_view whitespace = scanner->tokenText();
        auto whitespaceLen = static_cast<int32_t>(whitespace.size());
        if (margin > -1 && indent + whitespaceLen > margin) {
          int32_t existingIndent = margin - indent;
          if (existingIndent < 0) {
            existingIndent += whitespaceLen;
          }
          if (existingIndent < 0) {
            existingIndent = 0;
          }
          comments.emplace_back(whitespace.substr(existingIndent));
        }
        indent += whitespaceLen;
        break;
      }
      case Kind::EndOfFile:
        exitLoop = true;
        break;
      case Kind::JSDocCommentTextToken:
        if (state != jsdocStateSavingBackticks) {
          if (inFencedCodeBlock) {
            state = jsdocStateSavingBackticks;
          } else {
            state = jsdocStateSavingComments;
          }
        }
        pushComment(scanner->tokenValue());
        break;
      case Kind::BacktickToken:
        backtickCount++;
        if (state == jsdocStateSavingBackticks) {
          state = jsdocStateSavingComments;
        } else {
          state = jsdocStateSavingBackticks;
        }
        pushComment(scanner->tokenText());
        break;
      case Kind::OpenBraceToken: {
        if (inFencedCodeBlock) {
          state = jsdocStateSavingBackticks;
          pushComment(scanner->tokenText());
          break;
        }
        state = jsdocStateSavingComments;
        int32_t commentEnd = scanner->tokenFullStart();
        int32_t linkStart = scanner->tokenEnd() - 1;
        Node* link = parseJSDocLink(linkStart);
        if (link != nullptr) {
          if (linkEnd == start) {
            removeLeadingNewlines(comments);
          }
          Node* jsdocText = finishNodeWithEnd(factory->newJSDocText(textViews(comments)), linkEnd, commentEnd);
          commentParts.push_back(jsdocText);
          commentParts.push_back(link);
          comments.clear();
          linkEnd = scanner->tokenEnd();
          break;
        }
        [[fallthrough]];
      }
      default:
        // Anything else is doc comment text. We just save it. Because it wasn't a tag, we can no longer parse a tag
        // on this line until we hit the next line break.
        if (state != jsdocStateSavingBackticks) {
          if (inFencedCodeBlock) {
            state = jsdocStateSavingBackticks;
          } else {
            state = jsdocStateSavingComments;
          }
        }
        pushComment(scanner->tokenText());
        break;
    }
    if (exitLoop) {
      break;
    }
    if (state == jsdocStateSavingComments || state == jsdocStateSavingBackticks) {
      nextJSDocCommentTextToken(state == jsdocStateSavingBackticks);
    } else {
      nextTokenJSDoc();
    }
  }

  if (commentsPos == -1) {
    commentsPos = scanner->tokenFullStart();
  }
  if (!comments.empty()) {
    comments.back() = std::string(trimRightFunc(comments.back(), gostd::unicode::isSpace));
    Node* jsdocText = finishNodeWithEnd(factory->newJSDocText(textViews(comments)), linkEnd, commentsPos);
    commentParts.push_back(jsdocText);
  }
  comments.clear();
  jsdocCommentsSpace = std::move(comments);  // Reuse this buffer for further parses

  if (!commentParts.empty() && !tags.empty() && commentsPos == -1) {
    core::fatal("having parsed tags implies that the end of the comment span should be set");
  }
  NodeList* tagsNodeList = nullptr;
  if (tagsPos != -1) {
    tagsNodeList = newNodeList(core::newTextRange(tagsPos, tagsEnd), tags);
  }
  Node* jsdocComment =
      factory->newJSDoc(newNodeList(core::newTextRange(start, commentsPos), commentParts), tagsNodeList);
  return finishNodeWithEnd(jsdocComment, fullStart, end);
}

void removeLeadingNewlines(std::vector<std::string>& comments) {
  size_t i = 0;
  while (i < comments.size() && comments[i].find_first_not_of("\r\n") == std::string::npos) {
    i++;
  }
  comments.erase(comments.begin(), comments.begin() + static_cast<ptrdiff_t>(i));
}

std::string_view trimEnd(std::string_view s) { return trimRightFunc(s, stringutil::isWhiteSpaceLike); }

void removeTrailingWhitespace(std::vector<std::string>& comments) {
  size_t end = comments.size();
  for (size_t i = comments.size(); i-- > 0;) {
    std::string_view trimmed = trimEnd(comments[i]);
    if (trimmed.empty()) {
      end = i;
    } else {
      comments[i].resize(trimmed.size());
      break;
    }
  }
  comments.resize(end);
}

bool Parser::isNextNonwhitespaceTokenEndOfFile() {
  // We must use infinite lookahead, as there could be any number of newlines :(
  for (;;) {
    nextTokenJSDoc();
    if (token == Kind::EndOfFile) {
      return true;
    }
    if (!(token == Kind::WhitespaceTrivia || token == Kind::NewLineTrivia)) {
      return false;
    }
  }
}

void Parser::skipWhitespace() {
  if (token == Kind::WhitespaceTrivia || token == Kind::NewLineTrivia) {
    if (lookAhead(&Parser::isNextNonwhitespaceTokenEndOfFile)) {
      // Don't skip whitespace prior to EoF (or end of comment) - that shouldn't be included in any node's range
      return;
    }
  }
  while (token == Kind::WhitespaceTrivia || token == Kind::NewLineTrivia) {
    nextTokenJSDoc();
  }
}

std::string Parser::skipWhitespaceOrAsterisk() {
  if (token == Kind::WhitespaceTrivia || token == Kind::NewLineTrivia) {
    if (lookAhead(&Parser::isNextNonwhitespaceTokenEndOfFile)) {
      // Don't skip whitespace prior to EoF (or end of comment) - that shouldn't be included in any node's range
      return "";
    }
  }
  bool precedingLineBreak = scanner->hasPrecedingLineBreak();
  bool seenLineBreak = false;
  std::string indents;
  while ((precedingLineBreak && token == Kind::AsteriskToken) || token == Kind::WhitespaceTrivia ||
         token == Kind::NewLineTrivia) {
    indents.append(scanner->tokenText());
    if (token == Kind::NewLineTrivia) {
      precedingLineBreak = true;
      seenLineBreak = true;
      indents.clear();
    } else if (token == Kind::AsteriskToken) {
      precedingLineBreak = false;
    }
    nextTokenJSDoc();
  }
  if (seenLineBreak) {
    return indents;
  }
  return "";
}

Node* Parser::parseTag(std::span<Node* const> tags, int32_t margin) {
  if (token != Kind::AtToken) {
    core::fatal("should be called only at the start of a tag");
  }
  int32_t start = scanner->tokenStart();
  nextTokenJSDoc();

  Node* tagName = parseJSDocIdentifierName(&diag::Identifier_expected);
  std::string indentText = skipWhitespaceOrAsterisk();

  Node* tag;
  std::string_view name = tagName->text();
  if (name == "implements") {
    tag = parseImplementsTag(start, tagName, margin, indentText);
  } else if (name == "augments" || name == "extends") {
    tag = parseAugmentsTag(start, tagName, margin, indentText);
  } else if (name == "public") {
    tag = parseSimpleTag(
        start,
        [this](Node* tagNameNode, NodeList* comments) { return factory->newJSDocPublicTag(tagNameNode, comments); },
        tagName, margin, indentText);
  } else if (name == "private") {
    tag = parseSimpleTag(
        start,
        [this](Node* tagNameNode, NodeList* comments) { return factory->newJSDocPrivateTag(tagNameNode, comments); },
        tagName, margin, indentText);
  } else if (name == "protected") {
    tag = parseSimpleTag(
        start,
        [this](Node* tagNameNode, NodeList* comments) { return factory->newJSDocProtectedTag(tagNameNode, comments); },
        tagName, margin, indentText);
  } else if (name == "readonly") {
    tag = parseSimpleTag(
        start,
        [this](Node* tagNameNode, NodeList* comments) { return factory->newJSDocReadonlyTag(tagNameNode, comments); },
        tagName, margin, indentText);
  } else if (name == "override") {
    tag = parseSimpleTag(
        start,
        [this](Node* tagNameNode, NodeList* comments) { return factory->newJSDocOverrideTag(tagNameNode, comments); },
        tagName, margin, indentText);
  } else if (name == "deprecated") {
    hasDeprecatedTag = true;
    tag = parseSimpleTag(
        start,
        [this](Node* tagNameNode, NodeList* comments) { return factory->newJSDocDeprecatedTag(tagNameNode, comments); },
        tagName, margin, indentText);
  } else if (name == "this") {
    tag = parseThisTag(start, tagName, margin, indentText);
  } else if (name == "arg" || name == "argument" || name == "param") {
    tag = parseParameterOrPropertyTag(start, tagName, propertyLikeParseParameter, margin);
  } else if (name == "return" || name == "returns") {
    tag = parseReturnTag(tags, start, tagName, margin, indentText);
  } else if (name == "template") {
    tag = parseTemplateTag(start, tagName, margin, indentText);
  } else if (name == "type") {
    tag = parseTypeTag(tags, start, tagName, margin, indentText);
  } else if (name == "typedef") {
    tag = parseTypedefTag(start, tagName, margin, indentText);
  } else if (name == "callback") {
    tag = parseCallbackTag(start, tagName, margin, indentText);
  } else if (name == "overload") {
    tag = parseOverloadTag(start, tagName, margin, indentText);
  } else if (name == "satisfies") {
    tag = parseSatisfiesTag(start, tagName, margin, indentText);
  } else if (name == "see") {
    tag = parseSeeTag(start, tagName, margin, indentText);
  } else if (name == "exception" || name == "throws") {
    tag = parseThrowsTag(start, tagName, margin, indentText);
  } else if (name == "import") {
    tag = parseImportTag(start, tagName, margin, indentText);
  } else {
    tag = parseUnknownTag(start, tagName, margin, indentText);
  }
  if (tag == nullptr) {
    core::fatal("tag should not be nil");
  }
  return tag;
}

NodeList* Parser::parseTrailingTagComments(int32_t pos, int32_t end, int32_t margin, std::string_view indentText) {
  // some tags, like typedef and callback, have already parsed their comments earlier
  if (indentText.empty()) {
    margin += end - pos;
  }
  std::string_view initialMargin;
  if (margin < static_cast<int32_t>(indentText.size())) {
    initialMargin = indentText.substr(margin);
  }
  return parseTagComments(margin, &initialMargin);
}

NodeList* Parser::parseTagComments(int32_t indent, const std::string_view* initialMargin) {
  int32_t commentsPos = nodePos();
  std::vector<std::string> comments = std::move(jsdocTagCommentsSpace);
  comments.clear();
  std::vector<Node*> parts = std::move(jsdocTagCommentsPartsSpace);
  parts.clear();
  int32_t linkEnd = -1;
  JsdocState state = jsdocStateBeginningOfLine;
  int32_t backtickCount = 0;
  bool inFencedCodeBlock = false;
  if (indent < 0) {
    core::fatal("indent must be a natural number");
  }
  int32_t margin = -1;
  auto pushComment = [&](std::string_view text) {
    if (margin == -1) {
      margin = indent;
    }
    comments.emplace_back(text);
    indent += static_cast<int32_t>(text.size());
  };

  if (initialMargin != nullptr) {
    // jump straight to saving comments if there is some initial indentation
    if (!initialMargin->empty()) {
      pushComment(*initialMargin);
    }
    state = jsdocStateSawAsterisk;
  }
  Kind tok = token;
  for (;;) {
    // Detect fenced code blocks by counting consecutive backtick tokens. Three or more consecutive backticks toggle
    // the fenced code block state.
    if (tok != Kind::BacktickToken && backtickCount > 0) {
      if (backtickCount >= 3) {
        inFencedCodeBlock = !inFencedCodeBlock;
      }
      backtickCount = 0;
    }
    bool exitLoop = false;
    switch (tok) {
      case Kind::NewLineTrivia:
        state = jsdocStateBeginningOfLine;
        // don't use pushComment here because we want to keep the margin unchanged
        comments.emplace_back(scanner->tokenText());
        indent = 0;
        break;
      case Kind::AtToken:
        if (!inFencedCodeBlock && scanner->canFollowJSDocAt()) {
          scanner->resetPos(scanner->tokenEnd() - 1);
          exitLoop = true;
          break;
        }
        if (inFencedCodeBlock) {
          state = jsdocStateSavingBackticks;
        } else {
          state = jsdocStateSavingComments;
        }
        pushComment(scanner->tokenText());
        break;
      case Kind::EndOfFile:
        // Done
        exitLoop = true;
        break;
      case Kind::WhitespaceTrivia: {
        if (state == jsdocStateSavingComments || state == jsdocStateSavingBackticks) {
          core::fatal("whitespace shouldn't come from the scanner while saving comment text");
        }
        std::string_view whitespace = scanner->tokenText();
        auto whitespaceLen = static_cast<int32_t>(whitespace.size());
        // if the whitespace crosses the margin, take only the whitespace that passes the margin
        if (margin > -1 && indent + whitespaceLen > margin) {
          comments.emplace_back(whitespace.substr(std::max(margin - indent, 0)));
          if (inFencedCodeBlock) {
            state = jsdocStateSavingBackticks;
          } else {
            state = jsdocStateSavingComments;
          }
        }
        indent += whitespaceLen;
        break;
      }
      case Kind::OpenBraceToken: {
        if (inFencedCodeBlock) {
          state = jsdocStateSavingBackticks;
          pushComment(scanner->tokenText());
          break;
        }
        state = jsdocStateSavingComments;
        int32_t commentEnd = scanner->tokenFullStart();
        int32_t linkStart = scanner->tokenEnd() - 1;
        Node* link = parseJSDocLink(linkStart);
        if (link != nullptr) {
          int32_t commentStart = linkEnd > -1 ? linkEnd : commentsPos;
          Node* text = finishNodeWithEnd(factory->newJSDocText(textViews(comments)), commentStart, commentEnd);
          parts.push_back(text);
          parts.push_back(link);
          comments.clear();
          linkEnd = scanner->tokenEnd();
        } else {
          pushComment(scanner->tokenText());
        }
        break;
      }
      case Kind::BacktickToken:
        backtickCount++;
        if (state == jsdocStateSavingBackticks) {
          state = jsdocStateSavingComments;
        } else {
          state = jsdocStateSavingBackticks;
        }
        pushComment(scanner->tokenText());
        break;
      case Kind::JSDocCommentTextToken:
        if (state != jsdocStateSavingBackticks) {
          if (inFencedCodeBlock) {
            state = jsdocStateSavingBackticks;
          } else {
            state = jsdocStateSavingComments;
          }
          // leading identifiers start recording as well
        }
        pushComment(scanner->tokenValue());
        break;
      case Kind::AsteriskToken:
        if (state == jsdocStateBeginningOfLine) {
          // leading asterisks start recording on the *next* (non-whitespace) token
          state = jsdocStateSawAsterisk;
          indent += 1;
          break;
        }
        // record the * as a comment
        [[fallthrough]];
      default:
        if (state != jsdocStateSavingBackticks) {
          if (inFencedCodeBlock) {
            state = jsdocStateSavingBackticks;
          } else {
            state = jsdocStateSavingComments;
          }
          // leading identifiers start recording as well
        }
        pushComment(scanner->tokenText());
        break;
    }
    if (exitLoop) {
      break;
    }
    if (state == jsdocStateSavingComments || state == jsdocStateSavingBackticks) {
      tok = nextJSDocCommentTextToken(state == jsdocStateSavingBackticks);
    } else {
      tok = nextTokenJSDoc();
    }
  }

  removeLeadingNewlines(comments);
  removeTrailingWhitespace(comments);
  if (!comments.empty()) {
    int32_t commentStart = linkEnd > -1 ? linkEnd : commentsPos;
    Node* text = finishNode(factory->newJSDocText(textViews(comments)), commentStart);
    parts.push_back(text);
  }
  comments.clear();
  jsdocTagCommentsSpace = std::move(comments);

  NodeList* result = nullptr;
  if (!parts.empty()) {
    result = newNodeList(core::newTextRange(commentsPos, scanner->tokenEnd()), parts);
  }
  parts.clear();
  jsdocTagCommentsPartsSpace = std::move(parts);
  return result;
}

Node* Parser::parseJSDocLink(int32_t start) {
  ParserState state = mark();
  std::optional<std::string> linkType = parseJSDocLinkPrefix();
  if (!linkType) {
    rewind(std::move(state));
    return nullptr;
  }
  nextTokenJSDoc();
  // start at token after link, then skip any whitespace
  skipWhitespace();
  Node* name = parseJSDocLinkName();
  std::vector<std::string_view> text;
  while (token != Kind::CloseBraceToken && token != Kind::NewLineTrivia && token != Kind::EndOfFile) {
    text.push_back(scanner->tokenText());
    nextTokenJSDoc();  // Couldn't this be nextTokenCommentJSDoc?
  }
  Node* create;
  if (*linkType == "link") {
    create = factory->newJSDocLink(name, text);
  } else if (*linkType == "linkcode") {
    create = factory->newJSDocLinkCode(name, text);
  } else {
    create = factory->newJSDocLinkPlain(name, text);
  }
  return finishNodeWithEnd(create, start, scanner->tokenEnd());
}

Node* Parser::parseJSDocLinkName() {
  if (tokenIsIdentifierOrKeyword(token)) {
    int32_t pos = nodePos();
    Node* name = parseIdentifierName();
    while (parseOptional(Kind::DotToken)) {
      Node* right;
      if (token == Kind::PrivateIdentifier) {
        right = createMissingIdentifier();
      } else {
        right = parseIdentifierName();
      }
      name = finishNode(factory->newQualifiedName(name, right), pos);
    }
    while (token == Kind::PrivateIdentifier) {
      scanner->reScanHashToken();
      nextTokenJSDoc();
      Node* right = parseIdentifier();
      name = finishNode(factory->newQualifiedName(name, right), pos);
    }
    return name;
  }
  return nullptr;
}

// Go returns ("NONE", false) when there is no link prefix; that is std::nullopt here.
std::optional<std::string> Parser::parseJSDocLinkPrefix() {
  skipWhitespaceOrAsterisk();
  if (token == Kind::OpenBraceToken && nextTokenJSDoc() == Kind::AtToken &&
      tokenIsIdentifierOrKeyword(nextTokenJSDoc())) {
    std::string_view kind = scanner->tokenValue();
    if (isJSDocLinkTag(kind)) {
      return std::string(kind);
    }
  }
  return std::nullopt;
}

bool isJSDocLinkTag(std::string_view kind) { return kind == "link" || kind == "linkcode" || kind == "linkplain"; }

Node* Parser::parseUnknownTag(int32_t start, Node* tagName, int32_t indent, std::string_view indentText) {
  NodeList* comment = parseTrailingTagComments(start, nodePos(), indent, indentText);
  return finishNode(factory->newJSDocUnknownTag(tagName, comment), start);
}

Node* Parser::tryParseTypeExpression() {
  skipWhitespaceOrAsterisk();
  // An inline link starts the tag's description, not a type annotation.
  if (token == Kind::OpenBraceToken && lookAhead([this] { return !parseJSDocLinkPrefix().has_value(); })) {
    return parseJSDocTypeExpression(false /*mayOmitBraces*/);
  }
  return nullptr;
}

std::pair<Node*, bool> Parser::parseBracketNameInPropertyAndParamTag(PropertyLikeParse target) {
  // Looking for something like '[foo]', 'foo', '[foo.bar]' or 'foo.bar'
  bool isBracketed = parseOptionalJsdoc(Kind::OpenBracketToken);
  if (isBracketed) {
    skipWhitespace();
  }
  // a markdown-quoted name: `arg` is not legal jsdoc, but occurs in the wild
  bool isBackquoted = parseOptionalJsdoc(Kind::BacktickToken);
  Node* name = parseJSDocEntityName(target == propertyLikeParseParameter ? nullptr : &diag::Identifier_expected);
  if (isBackquoted) {
    parseExpectedTokenJSDoc(Kind::BacktickToken);
  }
  if (isBracketed) {
    skipWhitespace();
    // May have an optional default, e.g. '[foo = 42]'
    if (parseOptionalToken(Kind::EqualsToken) != nullptr) {
      parseExpression();
    }
    parseExpected(Kind::CloseBracketToken);
  }
  return {name, isBracketed};
}

bool isObjectOrObjectArrayTypeReference(Node* node) {
  switch (node->kind) {
    case Kind::ObjectKeyword:
      return true;
    case Kind::ArrayType:
      return isObjectOrObjectArrayTypeReference(node->asArrayTypeNode()->elementType);
    default:
      if (ast::isTypeReferenceNode(node)) {
        ast::TypeReferenceNode* ref = node->asTypeReferenceNode();
        return ast::isIdentifier(ref->typeName) && ref->typeName->text() == "Object" && ref->typeArguments == nullptr;
      }
      return false;
  }
}

Node* Parser::parseParameterOrPropertyTag(int32_t start, Node* tagName, PropertyLikeParse target, int32_t indent) {
  Node* typeExpression = tryParseTypeExpression();
  bool isNameFirst = typeExpression == nullptr;
  skipWhitespaceOrAsterisk();

  auto [name, isBracketed] = parseBracketNameInPropertyAndParamTag(target);
  std::string indentText = skipWhitespaceOrAsterisk();

  if (isNameFirst) {
    typeExpression = tryParseTypeExpression();
  }

  NodeList* comment = parseTrailingTagComments(start, nodePos(), indent, indentText);

  Node* nestedTypeLiteral = parseNestedTypeLiteral(typeExpression, name, target, indent);
  if (nestedTypeLiteral != nullptr) {
    typeExpression = nestedTypeLiteral;
    isNameFirst = true;
  }
  Kind kind = target == propertyLikeParseProperty ? Kind::JSDocPropertyTag : Kind::JSDocParameterTag;
  Node* result =
      factory->newJSDocParameterOrPropertyTag(kind, tagName, name, isBracketed, typeExpression, isNameFirst, comment);
  return finishNode(result, start);
}

Node* Parser::parseNestedTypeLiteral(Node* typeExpression, Node* name, PropertyLikeParse target, int32_t indent) {
  if (typeExpression != nullptr && isObjectOrObjectArrayTypeReference(typeExpression->type())) {
    int32_t pos = nodePos();
    std::vector<Node*> children;
    for (;;) {
      ParserState state = mark();
      Node* child = parseChildParameterOrPropertyTag(target, indent, name);
      if (child == nullptr) {
        rewind(std::move(state));
        break;
      }
      switch (child->kind) {
        case Kind::JSDocParameterTag:
        case Kind::JSDocPropertyTag:
          children.push_back(child);
          break;
        case Kind::JSDocTemplateTag:
          parseErrorAtRange(child->tagName()->loc,
                            diag::A_JSDoc_template_tag_may_not_follow_a_typedef_callback_or_overload_tag, {});
          break;
        default:
          break;
      }
    }
    if (!children.empty()) {
      Node* literal =
          finishNode(factory->newJSDocTypeLiteral(children, typeExpression->type()->kind == Kind::ArrayType), pos);
      return finishNode(factory->newJSDocTypeExpression(literal), pos);
    }
  }
  return nullptr;
}

Node* Parser::parseReturnTag(std::span<Node* const> previousTags, int32_t start, Node* tagName, int32_t indent,
                             std::string_view indentText) {
  if (std::any_of(previousTags.begin(), previousTags.end(), [](Node* n) { return ast::isJSDocReturnTag(n); })) {
    parseErrorAt(tagName->pos(), scanner->tokenStart(), diag::X_0_tag_already_specified, tagName->text());
  }
  Node* typeExpression = tryParseTypeExpression();
  NodeList* comment = parseTrailingTagComments(start, nodePos(), indent, indentText);
  return finishNode(factory->newJSDocReturnTag(tagName, typeExpression, comment), start);
}

// pass indent=-1 to skip parsing trailing comments (as when a type tag is nested in a typedef)
Node* Parser::parseTypeTag(std::span<Node* const> previousTags, int32_t start, Node* tagName, int32_t indent,
                           std::string_view indentText) {
  if (std::any_of(previousTags.begin(), previousTags.end(), [](Node* n) { return ast::isJSDocTypeTag(n); })) {
    parseErrorAt(tagName->pos(), scanner->tokenStart(), diag::X_0_tag_already_specified, tagName->text());
  }
  Node* typeExpression = parseJSDocTypeExpression(true);
  NodeList* comments = nullptr;
  if (indent != -1) {
    comments = parseTrailingTagComments(start, nodePos(), indent, indentText);
  }
  return finishNode(factory->newJSDocTypeTag(tagName, typeExpression, comments), start);
}

Node* Parser::parseSeeTag(int32_t start, Node* tagName, int32_t indent, std::string_view indentText) {
  bool hasNameReference = (isIdentifier() && !sourceText.substr(scanner->tokenEnd()).starts_with("://")) ||
                          (token == Kind::OpenBraceToken && lookAhead(&Parser::nextTokenIsIdentifierOrKeyword));
  Node* nameExpression = nullptr;
  if (hasNameReference) {
    nameExpression = parseJSDocNameReference();
  }
  NodeList* comments = parseTrailingTagComments(start, nodePos(), indent, indentText);
  return finishNode(factory->newJSDocSeeTag(tagName, nameExpression, comments), start);
}

Node* Parser::parseImplementsTag(int32_t start, Node* tagName, int32_t margin, std::string_view indentText) {
  Node* className = parseJSDocHeritageTypeReference();
  NodeList* comment = parseTrailingTagComments(start, nodePos(), margin, indentText);
  return finishNode(factory->newJSDocImplementsTag(tagName, className, comment), start);
}

Node* Parser::parseAugmentsTag(int32_t start, Node* tagName, int32_t margin, std::string_view indentText) {
  Node* className = parseJSDocHeritageTypeReference();
  NodeList* comment = parseTrailingTagComments(start, nodePos(), margin, indentText);
  return finishNode(factory->newJSDocAugmentsTag(tagName, className, comment), start);
}

Node* Parser::parseSatisfiesTag(int32_t start, Node* tagName, int32_t margin, std::string_view indentText) {
  Node* typeExpression = parseJSDocTypeExpression(false);
  NodeList* comments = parseTrailingTagComments(start, nodePos(), margin, indentText);
  return finishNode(factory->newJSDocSatisfiesTag(tagName, typeExpression, comments), start);
}

Node* Parser::parseThrowsTag(int32_t start, Node* tagName, int32_t margin, std::string_view indentText) {
  Node* typeExpression = tryParseTypeExpression();
  NodeList* comment = parseTrailingTagComments(start, nodePos(), margin, indentText);
  return finishNode(factory->newJSDocThrowsTag(tagName, typeExpression, comment), start);
}

Node* Parser::parseImportTag(int32_t start, Node* tagName, int32_t margin, std::string_view indentText) {
  int32_t afterImportTagPos = scanner->tokenFullStart();
  Node* identifier = nullptr;
  if (isIdentifier()) {
    identifier = parseIdentifier();
  }
  Node* importClause =
      tryParseImportClause(identifier, afterImportTagPos, Kind::TypeKeyword, true /*skipJSDocLeadingAsterisks*/);
  Node* moduleSpecifier = parseModuleSpecifier();
  Node* attributes = tryParseImportAttributes();
  NodeList* comments = parseTrailingTagComments(start, nodePos(), margin, indentText);
  return finishNode(factory->newJSDocImportTag(tagName, importClause, moduleSpecifier, attributes, comments), start);
}

Node* Parser::parseJSDocHeritageTypeReference() {
  bool usedBrace = parseOptional(Kind::OpenBraceToken);
  int32_t pos = nodePos();
  Node* typeName = parseJSDocIdentifierName(&diag::Identifier_expected);
  while (parseOptional(Kind::DotToken)) {
    Node* name = parseJSDocIdentifierName(&diag::Identifier_expected);
    typeName = finishNode(factory->newQualifiedName(typeName, name), pos);
  }
  scanner->setSkipJSDocLeadingAsterisks(true);
  NodeList* typeArguments = parseTypeArguments();
  scanner->setSkipJSDocLeadingAsterisks(false);
  Node* node = finishNode(factory->newTypeReferenceNode(typeName, typeArguments), pos);
  if (usedBrace) {
    skipWhitespace();
    parseExpected(Kind::CloseBraceToken);
  }
  return node;
}

Node* Parser::parseSimpleTag(int32_t start, core::FunctionRef<Node*(Node*, NodeList*)> createTag, Node* tagName,
                             int32_t margin, std::string_view indentText) {
  NodeList* comment = parseTrailingTagComments(start, nodePos(), margin, indentText);
  return finishNode(createTag(tagName, comment), start);
}

Node* Parser::parseThisTag(int32_t start, Node* tagName, int32_t margin, std::string_view indentText) {
  Node* typeExpression = parseJSDocTypeExpression(true);
  skipWhitespace();
  NodeList* comment = parseTrailingTagComments(start, nodePos(), margin, indentText);
  Node* result = factory->newJSDocThisTag(tagName, typeExpression, comment);
  return finishNode(result, start);
}

Node* Parser::parseJSDocTypeNameWithNamespace(bool nested) {
  int32_t start = scanner->tokenStart();
  if (!tokenIsIdentifierOrKeyword(token)) {
    return nullptr;
  }
  Node* typeNameOrNamespaceName = parseJSDocIdentifierName(nullptr);
  if (parseOptionalJsdoc(Kind::DotToken)) {
    Node* body = parseJSDocTypeNameWithNamespace(true /*nested*/);
    Node* jsDocNamespaceNode = factory->newModuleDeclaration(nullptr /*modifiers*/, Kind::NamespaceKeyword,
                                                             typeNameOrNamespaceName, nullptr /*attributes*/, body);
    if (nested) {
      jsDocNamespaceNode->flags |= NodeFlags::NestedNamespace;
    }
    return finishNode(jsDocNamespaceNode, start);
  }
  if (nested) {
    typeNameOrNamespaceName->flags |= NodeFlags::IdentifierIsInJSDocNamespace;
  }
  return typeNameOrNamespaceName;
}

Node* Parser::parseTypedefTag(int32_t start, Node* tagName, int32_t indent, std::string_view indentText) {
  Node* typeExpression = tryParseTypeExpression();
  skipWhitespaceOrAsterisk();
  Node* fullName = parseJSDocTypeNameWithNamespace(false /*nested*/);
  if (fullName == nullptr) {
    fullName = parseJSDocIdentifierName(&diag::Identifier_expected);
  }
  skipWhitespace();
  NodeList* comment = parseTagComments(indent, nullptr);

  int32_t end = -1;
  bool hasChildren = false;
  if (typeExpression == nullptr || isObjectOrObjectArrayTypeReference(typeExpression->type())) {
    Node* child = nullptr;
    ast::JSDocTypeTag* childTypeTag = nullptr;
    std::vector<Node*> jsdocPropertyTags;
    for (;;) {
      ParserState state = mark();
      child = parseChildPropertyTag(indent);
      if (child == nullptr) {
        rewind(std::move(state));
        break;
      }
      hasChildren = true;
      switch (child->kind) {
        case Kind::JSDocTemplateTag:
          parseErrorAtRange(child->tagName()->loc,
                            diag::A_JSDoc_template_tag_may_not_follow_a_typedef_callback_or_overload_tag, {});
          break;
        case Kind::JSDocTypeTag:
          if (childTypeTag == nullptr) {
            childTypeTag = child->asJSDocTypeTag();
          } else {
            ast::DiagnosticPtr lastError =
                parseErrorAtCurrentToken(diag::A_JSDoc_typedef_comment_may_not_contain_multiple_type_tags);
            if (lastError != nullptr) {
              ast::DiagnosticPtr related =
                  ast::newDiagnostic(nullptr, core::newTextRange(0, 0), diag::The_tag_was_first_specified_here);
              lastError->addRelatedInfo(std::move(related));
            }
          }
          break;
        default:
          jsdocPropertyTags.push_back(child);
          break;
      }
    }
    if (hasChildren) {
      bool isArrayType = typeExpression != nullptr && typeExpression->type()->kind == Kind::ArrayType;
      Node* jsdocTypeLiteral = factory->newJSDocTypeLiteral(jsdocPropertyTags, isArrayType);
      if (childTypeTag != nullptr && childTypeTag->typeExpression != nullptr &&
          !isObjectOrObjectArrayTypeReference(childTypeTag->typeExpression->type())) {
        typeExpression = childTypeTag->typeExpression;
      } else {
        // !!! This differs from Strada but prevents a crash
        int32_t pos = start;
        if (!jsdocPropertyTags.empty()) {
          pos = jsdocPropertyTags[0]->pos();
        }
        typeExpression = finishNode(jsdocTypeLiteral, pos);
      }
      end = typeExpression->end();
    }
  }

  // Only include the characters between the name end and the next token if a comment was actually parsed out -
  // otherwise it's just whitespace
  if (end == -1) {
    if (hasChildren && typeExpression != nullptr) {
      end = typeExpression->end();
    } else if (comment != nullptr) {
      end = nodePos();
    } else if (fullName != nullptr) {
      end = fullName->end();
    } else if (typeExpression != nullptr) {
      end = typeExpression->end();
    } else {
      end = tagName->end();
    }
  }

  if (comment == nullptr) {
    comment = parseTrailingTagComments(start, end, indent, indentText);
  }

  Node* typedefTag =
      finishNodeWithEnd(factory->newJSDocTypedefTag(tagName, typeExpression, fullName, comment), start, end);
  if (typeExpression != nullptr) {
    typeExpression->parent = typedefTag;  // forcibly overwrite parent potentially set by inner type expression parse
  }
  return typedefTag;
}

NodeList* Parser::parseCallbackTagParameters(int32_t indent) {
  Node* child = nullptr;
  std::vector<Node*> parameters;
  int32_t pos = nodePos();
  for (;;) {
    ParserState state = mark();
    child = parseChildParameterOrPropertyTag(propertyLikeParseCallbackParameter, indent, nullptr);
    if (child == nullptr) {
      rewind(std::move(state));
      break;
    }
    if (child->kind == Kind::JSDocTemplateTag) {
      parseErrorAtRange(child->tagName()->loc,
                        diag::A_JSDoc_template_tag_may_not_follow_a_typedef_callback_or_overload_tag, {});
    } else {
      parameters.push_back(child);
    }
  }
  return newNodeList(core::newTextRange(pos, nodePos()), parameters);
}

Node* Parser::parseJSDocSignature(int32_t start, int32_t indent) {
  NodeList* parameters = parseCallbackTagParameters(indent);
  Node* returnTag = nullptr;
  ParserState state = mark();
  if (parseOptionalJsdoc(Kind::AtToken)) {
    Node* tag = parseTag({}, indent);
    if (tag->kind == Kind::JSDocReturnTag) {
      returnTag = tag;
    }
  }
  if (returnTag == nullptr) {
    rewind(std::move(state));
  }
  return finishNode(factory->newJSDocSignature(nullptr, parameters, returnTag), start);
}

Node* Parser::parseCallbackTag(int32_t start, Node* tagName, int32_t indent, std::string_view indentText) {
  Node* fullName = parseJSDocTypeNameWithNamespace(false /*nested*/);
  if (fullName == nullptr) {
    fullName = parseJSDocIdentifierName(&diag::Identifier_expected);
  }
  skipWhitespace();
  NodeList* comment = parseTagComments(indent, nullptr);
  Node* typeExpression = parseJSDocSignature(nodePos(), indent);
  if (comment == nullptr) {
    comment = parseTrailingTagComments(start, nodePos(), indent, indentText);
  }
  int32_t end;
  if (comment != nullptr) {
    end = nodePos();
  } else {
    end = typeExpression->end();
  }
  return finishNodeWithEnd(factory->newJSDocCallbackTag(tagName, typeExpression, fullName, comment), start, end);
}

Node* Parser::parseOverloadTag(int32_t start, Node* tagName, int32_t indent, std::string_view indentText) {
  skipWhitespace();
  NodeList* comment = parseTagComments(indent, nullptr);
  Node* typeExpression = parseJSDocSignature(start, indent);
  if (comment == nullptr) {
    comment = parseTrailingTagComments(start, nodePos(), indent, indentText);
  }
  int32_t end;
  if (comment != nullptr) {
    end = nodePos();
  } else {
    end = typeExpression->end();
  }
  return finishNodeWithEnd(factory->newJSDocOverloadTag(tagName, typeExpression, comment), start, end);
}

bool textsEqual(Node* a, Node* b) {
  while (!ast::isIdentifier(a) || !ast::isIdentifier(b)) {
    if (!ast::isIdentifier(a) && !ast::isIdentifier(b) &&
        a->asQualifiedName()->right->text() == b->asQualifiedName()->right->text()) {
      a = a->asQualifiedName()->left;
      b = b->asQualifiedName()->left;
    } else {
      return false;
    }
  }
  return a->text() == b->text();
}

Node* Parser::parseChildPropertyTag(int32_t indent) {
  return parseChildParameterOrPropertyTag(propertyLikeParseProperty, indent, nullptr);
}

Node* Parser::parseChildParameterOrPropertyTag(PropertyLikeParse target, int32_t indent, Node* name) {
  bool canParseTag = true;
  bool seenAsterisk = false;
  for (;;) {
    switch (nextTokenJSDoc()) {
      case Kind::AtToken:
        if (canParseTag && scanner->canFollowJSDocAt()) {
          Node* child = tryParseChildTag(target, indent);
          if (child != nullptr && name != nullptr &&
              (child->kind == Kind::JSDocParameterTag || child->kind == Kind::JSDocPropertyTag) &&
              !ast::nodeIsMissing(child->name()) &&
              (ast::isIdentifier(child->name()) || !textsEqual(name, child->name()->asQualifiedName()->left))) {
            return nullptr;
          }
          return child;
        }
        seenAsterisk = false;
        break;
      case Kind::NewLineTrivia:
        canParseTag = true;
        seenAsterisk = false;
        break;
      case Kind::AsteriskToken:
        if (seenAsterisk) {
          canParseTag = false;
        }
        seenAsterisk = true;
        break;
      case Kind::Identifier:
        canParseTag = false;
        break;
      case Kind::EndOfFile:
        return nullptr;
      default:
        break;
    }
  }
}

Node* Parser::tryParseChildTag(PropertyLikeParse target, int32_t indent) {
  if (token != Kind::AtToken) {
    core::fatal("should only be called when at @");
  }
  int32_t start = scanner->tokenFullStart();
  nextTokenJSDoc();

  Node* tagName = parseJSDocIdentifierName(&diag::Identifier_expected);
  std::string indentText = skipWhitespaceOrAsterisk();
  int32_t t = 0;
  std::string_view name = tagName->text();
  if (name == "type") {
    if (target == propertyLikeParseProperty) {
      return parseTypeTag({}, start, tagName, -1, "");
    }
  } else if (name == "prop" || name == "property") {
    t = propertyLikeParseProperty;
  } else if (name == "arg" || name == "argument" || name == "param") {
    t = propertyLikeParseParameter | propertyLikeParseCallbackParameter;
  } else if (name == "template") {
    return parseTemplateTag(start, tagName, indent, indentText);
  } else if (name == "this") {
    return parseThisTag(start, tagName, indent, indentText);
  } else {
    return nullptr;
  }
  if ((target & t) == 0) {
    return nullptr;
  }
  return parseParameterOrPropertyTag(start, tagName, target, indent);
}

Node* Parser::parseTemplateTagTypeParameter() {
  int32_t typeParameterPos = nodePos();
  bool isBracketed = parseOptionalJsdoc(Kind::OpenBracketToken);
  if (isBracketed) {
    skipWhitespace();
  }
  ast::ModifierList* modifiers = parseModifiersEx(false, true /*permitConstAsModifier*/, false);
  Node* name =
      parseJSDocIdentifierName(&diag::Unexpected_token_A_type_parameter_name_was_expected_without_curly_braces);
  Node* defaultType = nullptr;
  if (isBracketed) {
    skipWhitespace();
    parseExpected(Kind::EqualsToken);
    NodeFlags saveContextFlags = contextFlags;
    setContextFlags(NodeFlags::JSDoc, true);
    defaultType = parseJSDocType();
    contextFlags = saveContextFlags;
    parseExpected(Kind::CloseBracketToken);
  }
  if (ast::nodeIsMissing(name)) {
    return nullptr;
  }
  return finishNode(factory->newTypeParameterDeclaration(modifiers, name, nullptr /*constraint*/,
                                                         nullptr /*expression*/, defaultType),
                    typeParameterPos);
}

NodeList* Parser::parseTemplateTagTypeParameters() {
  // Go builds an ast.TypeParameterList{} literal, whose Loc is the zero TextRange.
  std::vector<Node*> nodes;
  do {
    skipWhitespace();
    Node* node = parseTemplateTagTypeParameter();
    if (node != nullptr) {
      nodes.push_back(node);
    }
    skipWhitespaceOrAsterisk();
  } while (parseOptionalJsdoc(Kind::CommaToken));
  return newNodeList(core::newTextRange(0, 0), nodes);
}

Node* Parser::parseTemplateTag(int32_t start, Node* tagName, int32_t indent, std::string_view indentText) {
  // The template tag looks like one of the following:
  //   @template T,U,V
  //   @template {Constraint} T
  //
  // According to the [closure
  // docs](https://github.com/google/closure-compiler/wiki/Generic-Types#multiple-bounded-template-types):
  //   > Multiple bounded generics cannot be declared on the same line. For the sake of clarity, if multiple
  //   > templates share the same type bound they must be declared on separate lines.
  //
  // TODO: Determine whether we should enforce this in the checker.
  // TODO: Consider moving the `constraint` to the first type parameter as we could then remove
  // `getEffectiveConstraintOfTypeParameter`.
  // TODO: Consider only parsing a single type parameter if there is a constraint.
  Node* constraint = nullptr;
  if (token == Kind::OpenBraceToken) {
    constraint = parseJSDocTypeExpression(false);
  }
  NodeList* typeParameters = parseTemplateTagTypeParameters();
  NodeList* comment = parseTrailingTagComments(start, nodePos(), indent, indentText);
  Node* result = factory->newJSDocTemplateTag(tagName, constraint, typeParameters, comment);
  return finishNode(result, start);
}

bool Parser::parseOptionalJsdoc(Kind t) {
  if (token == t) {
    nextTokenJSDoc();
    return true;
  }
  return false;
}

Node* Parser::parseJSDocEntityName(const diag::Message* diagnosticMessage) {
  Node* entity = parseJSDocIdentifierName(diagnosticMessage);
  if (parseOptional(Kind::OpenBracketToken)) {
    parseExpected(Kind::CloseBracketToken);
    // Note that y[] is accepted as an entity name, but the postfix brackets are not saved for checking. Technically
    // usejsdoc.org requires them for specifying a property of a type equivalent to Array<{ x: ...}> but it's not
    // worth it to enforce that restriction.
  }
  while (parseOptional(Kind::DotToken)) {
    Node* name = parseJSDocIdentifierName(&diag::Identifier_expected);
    if (parseOptional(Kind::OpenBracketToken)) {
      parseExpected(Kind::CloseBracketToken);
    }
    int32_t pos = entity->pos();
    entity = finishNode(factory->newQualifiedName(entity, name), pos);
  }
  return entity;
}

Node* Parser::parseJSDocIdentifierName(const diag::Message* diagnosticMessage) {
  if (!tokenIsIdentifierOrKeyword(token)) {
    if (diagnosticMessage != nullptr) {
      parseErrorAtCurrentToken(*diagnosticMessage);
    } else if (isReservedWord(token)) {
      parseErrorAtCurrentToken(diag::Identifier_expected_0_is_a_reserved_word_that_cannot_be_used_here,
                               scanner->tokenText());
    }
    return finishNode(newIdentifier(""), nodePos());
  }
  int32_t pos = scanner->tokenStart();
  int32_t end = scanner->tokenEnd();
  // newIdentifier copies the token value before the scanner moves on.
  Node* identifier = newIdentifier(scanner->tokenValue());
  nextTokenJSDoc();
  return finishNodeWithEnd(identifier, pos, end);
}

}  // namespace tspp::parser

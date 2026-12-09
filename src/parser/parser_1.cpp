// Port of tsc/internal/parser/parser.go, part 1: entry points, state, lists and expected-token helpers.

#include <algorithm>
#include <memory>
#include <utility>

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"
#include "tspath/path.hpp"

namespace tspp::parser {

namespace diag = diagnostics;
using ast::NodeFlags;

namespace {

// A sentinel backing array that distinguishes "missing" node lists (where the expected opening token was not
// found) from ordinary empty node lists. The factory keeps an empty span's data pointer, so identity survives.
Node* const missingListNodes[1] = {nullptr};

}  // namespace

bool isMissingNodeList(const NodeList* list) {
  return list != nullptr && list->nodes.empty() && list->nodes.data() == missingListNodes;
}

Parser::Parser() = default;

std::unique_ptr<ast::SourceFile> parseSourceFile(const ast::SourceFileParseOptions& opts, std::string_view sourceText,
                                                 core::ScriptKind scriptKind) {
  Parser p;
  p.initializeState(opts, sourceText, scriptKind);
  p.factory->setDenseFileUid(ast::nextFileUid());
  p.nextToken();
  ast::SourceFile* result = p.scriptKind == core::ScriptKind::JSON ? p.parseJSONText() : p.parseSourceFileWorker();
  std::unique_ptr<ast::SourceFile> owned = p.factory->releaseSourceFile(result);
  owned->factory = std::move(p.factory);
  return owned;
}

bool parseIsolatedEntityName(std::string_view text) {
  Parser p;
  p.initializeState(ast::SourceFileParseOptions{}, text, core::ScriptKind::JS);
  p.nextToken();
  ast::Node* entityName = p.parseEntityName(true, false, nullptr);
  return entityName != nullptr && p.token == Kind::EndOfFile && p.diagnostics.empty();
}

ast::Node* parseIsolatedEntityName(std::string_view text, ast::NodeFactory& factory) {
  Parser p;
  p.initializeState(ast::SourceFileParseOptions{}, text, core::ScriptKind::JS);
  p.nextToken();
  ast::Node* entityName = p.parseEntityName(true, false, nullptr);
  if (entityName == nullptr || p.token != Kind::EndOfFile || !p.diagnostics.empty()) {
    return nullptr;
  }
  // The parser's nodes die with it; the clone lives in the caller's factory, with synthetic positions.
  return factory.deepCloneNode(entityName);
}

bool Parser::isJavaScript() { return scriptKind == core::ScriptKind::JS || scriptKind == core::ScriptKind::JSX; }

ast::SourceFile* Parser::parseJSONText() {
  int32_t pos = nodePos();
  NodeList* statements = nullptr;
  Node* eof = nullptr;

  if (token == Kind::EndOfFile) {
    statements = newNodeList(core::newTextRange(pos, nodePos()), {});
    eof = parseTokenNode();
  } else {
    // Go keeps either one expression or a slice of them; a vector of one is the single-expression case.
    std::vector<Node*> expressions;
    while (token != Kind::EndOfFile) {
      Node* expression = nullptr;
      switch (token) {
        case Kind::OpenBracketToken:
          expression = parseArrayLiteralExpression();
          break;
        case Kind::TrueKeyword:
        case Kind::FalseKeyword:
        case Kind::NullKeyword:
          expression = parseTokenNode();
          break;
        case Kind::MinusToken:
          if (lookAhead([this] { return nextToken() == Kind::NumericLiteral && nextToken() != Kind::ColonToken; })) {
            expression = parsePrefixUnaryExpression();
          } else {
            expression = parseObjectLiteralExpression();
          }
          break;
        case Kind::NumericLiteral:
        case Kind::StringLiteral:
          if (lookAhead([this] { return nextToken() != Kind::ColonToken; })) {
            expression = parseLiteralExpression();
            break;
          }
          [[fallthrough]];
        default:
          expression = parseObjectLiteralExpression();
          break;
      }

      // Error recovery: collect multiple top-level expressions
      if (!expressions.empty()) {
        expressions.push_back(expression);
      } else {
        expressions.push_back(expression);
        if (token != Kind::EndOfFile) {
          parseErrorAtCurrentToken(diag::Unexpected_token);
        }
      }
    }

    Node* expression;
    if (expressions.size() > 1) {
      expression = finishNode(
          factory->newArrayLiteralExpression(newNodeList(core::newTextRange(pos, nodePos()), expressions), false), pos);
    } else {
      expression = expressions[0];
    }
    Node* statement = finishNode(factory->newExpressionStatement(expression), pos);
    Node* statementNodes[] = {statement};
    statements = newNodeList(core::newTextRange(pos, nodePos()), statementNodes);
    eof = parseExpectedToken(Kind::EndOfFile);
  }
  Node* node = finishNode(factory->newSourceFile(opts, sourceText, statements, eof), pos);
  ast::SourceFile* result = node->asSourceFile();
  if (!result->statements->nodes.empty()) {
    validateJsonValue(result, result->statements->nodes[0]->expression());
  }
  finishSourceFile(result, false);
  return result;
}

core::TextRange getErrorSpanForNode(std::string_view sourceText, Node* node) {
  int32_t pos = node->pos();
  if (!ast::nodeIsMissing(node)) {
    pos = scanner::skipTrivia(sourceText, pos);
  }
  return core::newTextRange(pos, node->end());
}

void Parser::validateJsonValue(ast::SourceFile* sourceFile, Node* valueExpression) {
  if (valueExpression == nullptr) {
    return;
  }
  switch (valueExpression->kind) {
    case Kind::TrueKeyword:
    case Kind::FalseKeyword:
    case Kind::NullKeyword:
    case Kind::NumericLiteral:
      return;
    case Kind::StringLiteral:
      if (!isDoubleQuotedString(valueExpression)) {
        diagnostics.push_back(ast::newDiagnostic(sourceFile, getErrorSpanForNode(sourceText, valueExpression),
                                                 diag::String_literal_with_double_quotes_expected));
      }
      return;
    case Kind::PrefixUnaryExpression:
      if (valueExpression->asPrefixUnaryExpression()->operator_ != Kind::MinusToken ||
          valueExpression->asPrefixUnaryExpression()->operand->kind != Kind::NumericLiteral) {
        break;  // not valid JSON syntax
      }
      return;
    case Kind::ObjectLiteralExpression:
      validateJsonObjectLiteral(sourceFile, valueExpression->asObjectLiteralExpression());
      return;
    case Kind::ArrayLiteralExpression:
      for (Node* element : valueExpression->elements()) {
        validateJsonValue(sourceFile, element);
      }
      return;
    default:
      break;
  }
  diagnostics.push_back(ast::newDiagnostic(
      sourceFile, getErrorSpanForNode(sourceText, valueExpression),
      diag::Property_value_can_only_be_string_literal_numeric_literal_true_false_null_object_literal_or_array_literal));
}

bool isDoubleQuotedString(Node* node) {
  return ast::isStringLiteral(node) &&
         !core::hasFlag(node->asStringLiteral()->tokenFlags, ast::TokenFlags::SingleQuote);
}

// validateJsonObjectLiteral validates properties of a JSON object literal.
void Parser::validateJsonObjectLiteral(ast::SourceFile* sourceFile, ast::ObjectLiteralExpression* node) {
  for (Node* element : node->properties->nodes) {
    if (element->kind != Kind::PropertyAssignment) {
      diagnostics.push_back(
          ast::newDiagnostic(sourceFile, getErrorSpanForNode(sourceText, element), diag::Property_assignment_expected));
      continue;
    }
    if (element->name() != nullptr && !isDoubleQuotedString(element->name())) {
      diagnostics.push_back(ast::newDiagnostic(sourceFile, getErrorSpanForNode(sourceText, element->name()),
                                               diag::String_literal_with_double_quotes_expected));
    }
    validateJsonValue(sourceFile, element->asPropertyAssignment()->initializer);
  }
}

void Parser::initializeState(const ast::SourceFileParseOptions& options, std::string_view text, core::ScriptKind kind) {
  TSPP_ASSERT(kind != core::ScriptKind::Unknown, "ScriptKind must be specified when parsing source file");
  scanner = std::make_unique<scanner::Scanner>();
  // Empirical AST footprint is ~8.5 bytes per source byte; size the first chunk to fit most files in one allocation.
  size_t estimatedArena = std::clamp<size_t>((text.size() * 9 + 4095) & ~size_t{4095}, 4096, 1024 * 1024);
  factory = std::make_unique<ast::NodeFactory>(ast::NodeFactoryHooks{}, estimatedArena);
  factory->setSourceText(text);
  opts = options;
  sourceText = text;
  scriptKind = kind;
  languageVariant = getLanguageVariant(scriptKind);
  switch (scriptKind) {
    case core::ScriptKind::JS:
    case core::ScriptKind::JSX:
      contextFlags = NodeFlags::JavaScriptFile;
      break;
    case core::ScriptKind::JSON:
      contextFlags = NodeFlags::JavaScriptFile | NodeFlags::JsonFile;
      break;
    default:
      contextFlags = NodeFlags::None;
      break;
  }
  scanner->setText(sourceText);
  scanner->setOnError([this](const diag::Message& message, int32_t pos, int32_t length,
                             std::span<const std::string> args) { scanError(message, pos, length, args); });
  scanner->setLanguageVariant(languageVariant);
}

void Parser::scanError(const diag::Message& message, int32_t pos, int32_t length, std::span<const std::string> args) {
  parseErrorAtRange(core::newTextRange(pos, pos + length), message, std::vector<std::string>(args.begin(), args.end()));
}

ast::DiagnosticPtr Parser::parseErrorAtRange(core::TextRange loc, const diag::Message& message,
                                             std::vector<std::string> args) {
  // Don't report another error if it would just be at the same location as the last error
  ast::DiagnosticPtr result;
  if (diagnostics.empty() || diagnostics.back()->pos() != loc.pos()) {
    result = ast::newDiagnostic(nullptr, loc, message, std::move(args));
    diagnostics.push_back(result);
  }
  hasParseError = true;
  return result;
}

ParserState Parser::mark() {
  return ParserState{
      .scannerState = scanner->mark(),
      .contextFlags = contextFlags,
      .diagnosticsLen = diagnostics.size(),
      .jsDiagnosticsLen = jsDiagnostics.size(),
      .jsdocInfosLen = jsdocInfos.size(),
      .reparsedClonesLen = reparsedClones.size(),
      .statementHasAwaitIdentifier = statementHasAwaitIdentifier,
      .hasParseError = hasParseError,
      .commonJSModuleIndicator = commonJSModuleIndicator,
      .jsdocHasCommonJSConstruct = jsdocHasCommonJSConstruct,
  };
}

void Parser::rewind(ParserState&& state) {
  scanner->rewind(std::move(state.scannerState));
  token = scanner->token();
  contextFlags = state.contextFlags;
  // Lookahead rarely adds to these, so most rewinds leave them as they are.
  auto truncate = [](auto& v, size_t n) {
    if (v.size() != n) {
      v.resize(n);
    }
  };
  truncate(diagnostics, state.diagnosticsLen);
  truncate(jsDiagnostics, state.jsDiagnosticsLen);
  truncate(jsdocInfos, state.jsdocInfosLen);
  truncate(reparsedClones, state.reparsedClonesLen);
  statementHasAwaitIdentifier = state.statementHasAwaitIdentifier;
  hasParseError = state.hasParseError;
  commonJSModuleIndicator = state.commonJSModuleIndicator;
  jsdocHasCommonJSConstruct = state.jsdocHasCommonJSConstruct;
}

Kind Parser::nextToken() {
  // if the keyword had an escape
  if (ast::isKeyword(token) && (scanner->hasUnicodeEscape() || scanner->hasExtendedUnicodeEscape())) {
    // issue a parse error for the escape
    parseErrorAtCurrentToken(diag::Keywords_cannot_contain_escape_characters);
  }
  token = scanner->scan();
  return token;
}

Kind Parser::nextTokenWithoutCheck() {
  token = scanner->scan();
  return token;
}

Kind Parser::nextTokenJSDoc() {
  token = scanner->scanJSDocToken();
  return token;
}

Kind Parser::nextJSDocCommentTextToken(bool inBackticks) {
  token = scanner->scanJSDocCommentTextToken(inBackticks);
  return token;
}

int32_t Parser::nodePos() { return scanner->tokenFullStart(); }

bool Parser::hasPrecedingLineBreak() { return scanner->hasPrecedingLineBreak(); }

JsdocScannerInfo Parser::jsdocScannerInfo() {
  if (!scanner->hasPrecedingJSDocComment()) {
    return 0;
  }
  JsdocScannerInfo info = jsdocScannerInfoHasJSDoc;
  if (scanner->hasPrecedingJSDocWithDeprecatedTag()) {
    info |= jsdocScannerInfoHasDeprecated;
  }
  if (scanner->hasPrecedingJSDocWithSeeOrLink()) {
    info |= jsdocScannerInfoHasSeeOrLink;
  }
  return info;
}

ast::SourceFile* Parser::parseSourceFileWorker() {
  bool isDeclarationFile = tspath::isDeclarationFileName(opts.fileName.asString());
  if (isDeclarationFile) {
    contextFlags |= NodeFlags::Ambient;
  }
  int32_t pos = nodePos();
  NodeListBuilder statements(listStack);
  parseListIndex(statements, PCSourceElements, [this](int32_t i) { return parseToplevelStatement(i); });
  int32_t end = nodePos();
  JsdocScannerInfo endJSDoc = jsdocScannerInfo();
  Node* eof = parseTokenNode();
  withJSDoc(eof, endJSDoc);
  TSPP_ASSERT(eof->kind == Kind::EndOfFile, "Expected end of file token from scanner.");
  if (!reparseList.empty()) {
    for (Node* e : reparseList) {
      statements.push_back(e);
    }
    reparseList.clear();
  }
  Node* node = finishNode(
      factory->newSourceFile(opts, sourceText, newNodeList(core::newTextRange(pos, end), statements.nodes()), eof),
      pos);
  ast::SourceFile* result = node->asSourceFile();
  finishSourceFile(result, isDeclarationFile);
  if (!result->isDeclarationFile && result->externalModuleIndicator != nullptr && !possibleAwaitSpans.empty()) {
    Node* reparse = finishNode(reparseTopLevelAwait(result), pos);
    if (node != reparse) {
      // Reparsing can change which CommonJS constructs exist, so recompute from the final tree.
      if (core::hasFlag(contextFlags, NodeFlags::JavaScriptFile)) {
        commonJSModuleIndicator = findCommonJSModuleIndicator(reparse);
      }
      result = reparse->asSourceFile();
      finishSourceFile(result, isDeclarationFile);
    }
  }
  collectExternalModuleReferences(result);
  if (ast::isInJSFile(node)) {
    result->jsDiagnostics = attachFileToDiagnostics(jsDiagnostics, result);
  }
  return result;
}

void Parser::finishSourceFile(ast::SourceFile* result, bool isDeclarationFile) {
  std::span<const ast::CommentDirective> directives = scanner->commentDirectives();
  result->commentDirectives.assign(directives.begin(), directives.end());
  result->pragmas = getCommentPragmas(sourceText);
  processPragmasIntoFields(result);
  result->diagnostics = attachFileToDiagnostics(diagnostics, result);
  result->jsdocDiagnostics = attachFileToDiagnostics(jsdocDiagnostics, result);
  result->isDeclarationFile = isDeclarationFile;
  result->languageVariant = languageVariant;
  result->scriptKind = scriptKind;
  result->flags |= sourceFlags;
  result->nodeCount = factory->nodeCount();
  result->textCount = factory->textCount();
  result->fileUid = factory->denseFileUid();
  result->denseNodeCounts = factory->denseNodeCounts();
  result->identifierCount = identifierCount;
  result->jsdocCache = createJSDocCache();
  // For non-JS files, enable lazy JSDoc parsing on demand
  if (!isJavaScript()) {
    result->hasLazyJSDoc = true;
  }
  std::stable_sort(reparsedClones.begin(), reparsedClones.end(),
                   [](Node* a, Node* b) { return ast::compareNodePositions(a, b) < 0; });
  result->reparsedClones = reparsedClones;
  ast::setExternalModuleIndicator(result, opts.externalModuleIndicatorOptions);
  // CommonJS constructs only make a file a module when it has no ES module syntax.
  if (result->externalModuleIndicator == nullptr || result->externalModuleIndicator == result) {
    if (commonJSModuleIndicator == nullptr && jsdocHasCommonJSConstruct) {
      // Only reparsed JSDoc clones that survive into the tree are bound.
      commonJSModuleIndicator = findCommonJSModuleIndicator(result);
    }
    result->commonJSModuleIndicator = commonJSModuleIndicator;
  } else {
    result->commonJSModuleIndicator = nullptr;
  }
}

// checkCommonJSModuleIndicator records the first CommonJS construct in a JavaScript file (a require call, or an
// assignment or Object.defineProperty on exports or module.exports). The binder binds the same constructs as
// CommonJS exports. Nodes parsed within JSDoc are only bound if reparsed, so for those we just note that the final
// tree needs checking.
Node* Parser::checkCommonJSModuleIndicator(Node* node) {
  if (commonJSModuleIndicator == nullptr && core::hasFlag(node->flags, NodeFlags::JavaScriptFile) &&
      isCommonJSModuleIndicator(node)) {
    if (!core::hasFlag(node->flags, NodeFlags::JSDoc)) {
      commonJSModuleIndicator = node;
    } else {
      jsdocHasCommonJSConstruct = true;
    }
  }
  return node;
}

Node* findCommonJSModuleIndicator(Node* node) {
  Node* found = nullptr;
  auto visitor = [&found](auto& self, Node* n) -> bool {
    if (isCommonJSModuleIndicator(n)) {
      found = n;
      return true;
    }
    return n->forEachChild([&self](Node* child) { return self(self, child); });
  };
  visitor(visitor, node);
  return found;
}

bool isCommonJSModuleIndicator(Node* node) {
  switch (ast::getAssignmentDeclarationKind(node)) {
    case ast::JSDeclarationKind::ModuleExports:
    case ast::JSDeclarationKind::ExportsProperty:
    case ast::JSDeclarationKind::ObjectDefinePropertyExports:
      return true;
    default:
      break;
  }
  return ast::isRequireCall(node, false /*requireStringLiteralLikeArgument*/);
}

std::unordered_map<Node*, std::span<Node* const>> Parser::createJSDocCache() {
  std::unordered_map<Node*, std::span<Node* const>> result;
  if (jsdocInfos.empty()) {
    return result;
  }
  result.reserve(jsdocInfos.size());
  for (const JSDocInfo& info : jsdocInfos) {
    result[info.parent] = info.jsDocs;
  }
  return result;
}

Node* Parser::parseToplevelStatement(int32_t i) {
  statementHasAwaitIdentifier = false;
  Node* statement = parseStatement();
  // Reparsed nodes (e.g. JSDoc @typedef) produced while parsing this statement are inserted into the statement
  // list before this statement, so account for them when recording the statement's index for possibleAwaitSpans.
  i += static_cast<int32_t>(reparseList.size());
  if (statementHasAwaitIdentifier && !core::hasFlag(statement->flags, NodeFlags::AwaitContext)) {
    if (possibleAwaitSpans.empty() || possibleAwaitSpans.back() != i) {
      possibleAwaitSpans.push_back(i);
      possibleAwaitSpans.push_back(i + 1);
    } else {
      possibleAwaitSpans.back() = i + 1;
    }
  }
  return statement;
}

Node* Parser::reparseTopLevelAwait(ast::SourceFile* sourceFile) {
  TSPP_ASSERT(possibleAwaitSpans.size() % 2 == 0,
              "possibleAwaitSpans malformed: odd number of indices, not paired into spans.");
  std::vector<Node*> statements;
  std::vector<ast::DiagnosticPtr> savedParseDiagnostics = std::move(diagnostics);
  diagnostics.clear();

  std::span<Node* const> sourceStatements = sourceFile->statements->nodes;
  auto findDiagnosticFrom = [&savedParseDiagnostics](size_t from, int32_t pos) -> int64_t {
    for (size_t i = from; i < savedParseDiagnostics.size(); ++i) {
      if (savedParseDiagnostics[i]->pos() >= pos) {
        return static_cast<int64_t>(i - from);
      }
    }
    return -1;
  };

  size_t afterAwaitStatement = 0;
  for (size_t i = 0; i < possibleAwaitSpans.size(); i += 2) {
    auto nextAwaitStatement = static_cast<size_t>(possibleAwaitSpans[i]);
    // append all non-await statements between afterAwaitStatement and nextAwaitStatement
    Node* prevStatement = sourceStatements[afterAwaitStatement];
    Node* nextStatement = sourceStatements[nextAwaitStatement];
    statements.insert(statements.end(), sourceStatements.begin() + static_cast<std::ptrdiff_t>(afterAwaitStatement),
                      sourceStatements.begin() + static_cast<std::ptrdiff_t>(nextAwaitStatement));

    // append all diagnostics associated with the copied range
    int64_t diagnosticStart = findDiagnosticFrom(0, prevStatement->pos());
    int64_t diagnosticEnd = -1;
    if (diagnosticStart >= 0) {
      diagnosticEnd = findDiagnosticFrom(static_cast<size_t>(diagnosticStart), nextStatement->pos());
    }
    if (diagnosticStart >= 0) {
      auto begin = savedParseDiagnostics.begin() + diagnosticStart;
      auto finish = diagnosticEnd >= 0 ? begin + diagnosticEnd : savedParseDiagnostics.end();
      diagnostics.insert(diagnostics.end(), begin, finish);
    }

    ParserState state = mark();
    // reparse all statements between start and pos. We skip existing diagnostics for the same range and allow the
    // parser to generate new ones.
    contextFlags |= NodeFlags::AwaitContext;
    scanner->resetPos(nextStatement->pos());
    nextToken();

    afterAwaitStatement = static_cast<size_t>(possibleAwaitSpans[i + 1]);
    while (token != Kind::EndOfFile) {
      int32_t startPos = scanner->tokenFullStart();
      Node* statement = parseStatement();
      statements.push_back(statement);
      if (startPos == scanner->tokenFullStart()) {
        nextToken();
      }
      if (afterAwaitStatement < sourceStatements.size()) {
        Node* lastAwaitStatement = sourceStatements[afterAwaitStatement - 1];
        if (statement->end() == lastAwaitStatement->end()) {
          // done reparsing this section
          break;
        }
        if (statement->end() > lastAwaitStatement->end()) {
          // we ate into the next statement, so we must continue reparsing the next span
          i += 2;
          if (i < possibleAwaitSpans.size()) {
            afterAwaitStatement = static_cast<size_t>(possibleAwaitSpans[i + 1]);
          } else {
            afterAwaitStatement = sourceStatements.size();
          }
        }
      }
    }

    // Keep diagnostics from the reparse
    state.diagnosticsLen = diagnostics.size();
    rewind(std::move(state));
  }

  // append all statements between pos and the end of the list
  if (afterAwaitStatement < sourceStatements.size()) {
    Node* prevStatement = sourceStatements[afterAwaitStatement];
    statements.insert(statements.end(), sourceStatements.begin() + static_cast<std::ptrdiff_t>(afterAwaitStatement),
                      sourceStatements.end());

    // append all diagnostics associated with the copied range
    int64_t diagnosticStart = findDiagnosticFrom(0, prevStatement->pos());
    if (diagnosticStart >= 0) {
      diagnostics.insert(diagnostics.end(), savedParseDiagnostics.begin() + diagnosticStart,
                         savedParseDiagnostics.end());
    }
  }

  Node* result =
      factory->newSourceFile(sourceFile->parseOptions, sourceText, newNodeList(sourceFile->statements->loc, statements),
                             sourceFile->endOfFileToken);
  for (Node* s : statements) {
    s->parent = result;  // force (re)set parent to reparsed source file
  }
  return result;
}

void Parser::parseListIndex(NodeListBuilder& list, ParsingContext kind, ParseElementIndex parseElement) {
  ParsingContexts saveParsingContexts = parsingContexts;
  parsingContexts |= 1 << kind;
  std::vector<Node*> outerReparseList = std::move(reparseList);
  reparseList.clear();
  while (!isListTerminator(kind)) {
    if (isListElement(kind, false /*inErrorRecovery*/)) {
      Node* elt = parseElement(static_cast<int32_t>(list.size()));
      if (!reparseList.empty()) {
        for (Node* e : reparseList) {
          // Propagate @typedef type alias declarations outwards to a context that permits them.
          if ((ast::isJSTypeAliasDeclaration(e) || ast::isJSImportDeclaration(e)) && kind != PCSourceElements &&
              kind != PCBlockStatements) {
            outerReparseList.push_back(e);
          } else {
            list.push_back(e);
          }
        }
        reparseList.clear();
      }
      list.push_back(elt);
      continue;
    }
    if (abortParsingListOrMoveToNextToken(kind)) {
      break;
    }
  }
  reparseList = std::move(outerReparseList);
  parsingContexts = saveParsingContexts;
}

NodeList* Parser::parseList(ParsingContext kind, ParseElement parseElement) {
  int32_t pos = nodePos();
  NodeListBuilder nodes(listStack);
  parseListIndex(nodes, kind, [&parseElement](int32_t) { return parseElement(); });
  return newNodeList(core::newTextRange(pos, nodePos()), nodes.nodes());
}

// Return a non-null (but possibly empty) list if parsing was successful, or null if parseElement returned null
NodeList* Parser::parseDelimitedList(ParsingContext kind, ParseElement parseElement) {
  int32_t pos = nodePos();
  ParsingContexts saveParsingContexts = parsingContexts;
  parsingContexts |= 1 << kind;
  NodeListBuilder list(listStack);
  for (;;) {
    if (isListElement(kind, false /*inErrorRecovery*/)) {
      int32_t startPos = nodePos();
      Node* element = parseElement();
      if (element == nullptr) {
        parsingContexts = saveParsingContexts;
        // Return null to indicate parseElement failed
        return nullptr;
      }
      list.push_back(element);
      if (parseOptional(Kind::CommaToken)) {
        // No need to check for a zero length node since we know we parsed a comma
        continue;
      }
      if (isListTerminator(kind)) {
        break;
      }
      // We didn't get a comma, and the list wasn't terminated, explicitly parse out a comma so we give a good error
      // message.
      if (token != Kind::CommaToken && kind == PCEnumMembers) {
        parseErrorAtCurrentToken(diag::An_enum_member_name_must_be_followed_by_a_or);
      } else {
        parseExpected(Kind::CommaToken);
      }
      // If the token was a semicolon, and the caller allows that, then skip it and continue. This ensures we get
      // back on track and don't result in tons of parse errors. For example, this can happen when people do things
      // like use a semicolon to delimit object literal members. Note: we'll have already reported an error when we
      // called parseExpected above.
      if ((kind == PCObjectLiteralMembers || kind == PCImportAttributes) && token == Kind::SemicolonToken &&
          !hasPrecedingLineBreak()) {
        nextToken();
      }
      if (startPos == nodePos()) {
        // What we're parsing isn't actually remotely recognizable as a element and we've consumed no tokens
        // whatsoever. Consume a token to advance the parser in some way and avoid an infinite loop. This can happen
        // when we're speculatively parsing parenthesized expressions which we think may be arrow functions, or when
        // a modifier keyword which is disallowed as a parameter name (ie, `static` in strict mode) is supplied
        nextToken();
      }
      continue;
    }
    if (isListTerminator(kind)) {
      break;
    }
    if (abortParsingListOrMoveToNextToken(kind)) {
      break;
    }
  }
  parsingContexts = saveParsingContexts;
  return newNodeList(core::newTextRange(pos, nodePos()), list.nodes());
}

// Return a non-null (but possibly empty) list if parsing was successful, a missing list if the opening token
// wasn't found, or null if parseElement returned null.
NodeList* Parser::parseBracketedList(ParsingContext kind, ParseElement parseElement, Kind opening, Kind closing) {
  if (parseExpected(opening)) {
    NodeList* result = parseDelimitedList(kind, parseElement);
    parseExpected(closing);
    return result;
  }
  return createMissingList();
}

NodeList* Parser::parseEmptyNodeList() { return newNodeList(core::newTextRange(nodePos(), nodePos()), {}); }

NodeList* Parser::createMissingList() {
  NodeList* result = parseEmptyNodeList();
  result->nodes = std::span<Node* const>(missingListNodes, 0);
  return result;
}

// Returns true if we should abort parsing.
bool Parser::abortParsingListOrMoveToNextToken(ParsingContext kind) {
  parsingContextErrors(kind);
  if (isInSomeParsingContext()) {
    return true;
  }
  nextToken();
  return false;
}

// True if positioned at element or terminator of the current list or any enclosing list
bool Parser::isInSomeParsingContext() {
  // We should be in at least one parsing context, be it SourceElements while parsing a SourceFile, or JSDocComment
  // when lazily parsing JSDoc.
  TSPP_ASSERT(parsingContexts != 0, "Missing parsing context");
  for (int32_t k = 0; k < PCCount; ++k) {
    auto kind = static_cast<ParsingContext>(k);
    if ((parsingContexts & (1 << kind)) != 0) {
      if (isListElement(kind, true /*inErrorRecovery*/) || isListTerminator(kind)) {
        return true;
      }
    }
  }
  return false;
}

void Parser::parsingContextErrors(ParsingContext context) {
  switch (context) {
    case PCSourceElements:
      if (token == Kind::DefaultKeyword) {
        parseErrorAtCurrentToken(diag::X_0_expected, "export");
      } else {
        parseErrorAtCurrentToken(diag::Declaration_or_statement_expected);
      }
      break;
    case PCBlockStatements:
      parseErrorAtCurrentToken(diag::Declaration_or_statement_expected);
      break;
    case PCSwitchClauses:
      parseErrorAtCurrentToken(diag::X_case_or_default_expected);
      break;
    case PCSwitchClauseStatements:
      parseErrorAtCurrentToken(diag::Statement_expected);
      break;
    case PCRestProperties:
    case PCTypeMembers:
      parseErrorAtCurrentToken(diag::Property_or_signature_expected);
      break;
    case PCClassMembers:
      parseErrorAtCurrentToken(diag::Unexpected_token_A_constructor_method_accessor_or_property_was_expected);
      break;
    case PCEnumMembers:
      parseErrorAtCurrentToken(diag::Enum_member_expected);
      break;
    case PCHeritageClauseElement:
      parseErrorAtCurrentToken(diag::Expression_expected);
      break;
    case PCVariableDeclarations:
      if (ast::isKeyword(token)) {
        parseErrorAtCurrentToken(diag::X_0_is_not_allowed_as_a_variable_declaration_name,
                                 scanner::tokenToString(token));
      } else {
        parseErrorAtCurrentToken(diag::Variable_declaration_expected);
      }
      break;
    case PCObjectBindingElements:
      parseErrorAtCurrentToken(diag::Property_destructuring_pattern_expected);
      break;
    case PCArrayBindingElements:
      parseErrorAtCurrentToken(diag::Array_element_destructuring_pattern_expected);
      break;
    case PCArgumentExpressions:
      parseErrorAtCurrentToken(diag::Argument_expression_expected);
      break;
    case PCObjectLiteralMembers:
      parseErrorAtCurrentToken(diag::Property_assignment_expected);
      break;
    case PCArrayLiteralMembers:
      parseErrorAtCurrentToken(diag::Expression_or_comma_expected);
      break;
    case PCJSDocParameters:
      parseErrorAtCurrentToken(diag::Parameter_declaration_expected);
      break;
    case PCParameters:
      if (ast::isKeyword(token)) {
        parseErrorAtCurrentToken(diag::X_0_is_not_allowed_as_a_parameter_name, scanner::tokenToString(token));
      } else {
        parseErrorAtCurrentToken(diag::Parameter_declaration_expected);
      }
      break;
    case PCTypeParameters:
      parseErrorAtCurrentToken(diag::Type_parameter_declaration_expected);
      break;
    case PCTypeArguments:
      parseErrorAtCurrentToken(diag::Type_argument_expected);
      break;
    case PCTupleElementTypes:
      parseErrorAtCurrentToken(diag::Type_expected);
      break;
    case PCHeritageClauses:
      parseErrorAtCurrentToken(diag::Unexpected_token_expected);
      break;
    case PCImportOrExportSpecifiers:
      if (token == Kind::FromKeyword) {
        parseErrorAtCurrentToken(diag::X_0_expected, "}");
      } else {
        parseErrorAtCurrentToken(diag::Identifier_expected);
      }
      break;
    case PCJsxAttributes:
    case PCJsxChildren:
    case PCJSDocComment:
      parseErrorAtCurrentToken(diag::Identifier_expected);
      break;
    case PCImportAttributes:
      parseErrorAtCurrentToken(diag::Identifier_or_string_literal_expected);
      break;
    default:
      core::fatal("Unhandled case in parsingContextErrors");
  }
}

bool Parser::isListElement(ParsingContext parsingContext, bool inErrorRecovery) {
  switch (parsingContext) {
    case PCSourceElements:
    case PCBlockStatements:
    case PCSwitchClauseStatements:
      // If we're in error recovery, then we don't want to treat ';' as an empty statement. The problem is that ';'
      // can show up in far too many contexts, and if we see one and assume it's a statement, then we may bail out
      // inappropriately from whatever we're parsing. For example, if we have a semicolon in the middle of a class,
      // then we really don't want to assume the class is over and we're on a statement in the outer module. We just
      // want to consume and move on.
      return !(token == Kind::SemicolonToken && inErrorRecovery) && isStartOfStatement();
    case PCSwitchClauses:
      return token == Kind::CaseKeyword || token == Kind::DefaultKeyword;
    case PCTypeMembers:
      return lookAhead(&Parser::scanTypeMemberStart);
    case PCClassMembers:
      // We allow semicolons as class elements (as specified by ES6) as long as we're not in error recovery. If we're
      // in error recovery, we don't want an errant semicolon to be treated as a class member (since they're almost
      // always used for statements.
      return lookAhead(&Parser::scanClassMemberStart) || (token == Kind::SemicolonToken && !inErrorRecovery);
    case PCEnumMembers:
      // Include open bracket computed properties. This technically also lets in indexers, which would be a candidate
      // for improved error reporting.
      return token == Kind::OpenBracketToken || isLiteralPropertyName();
    case PCObjectLiteralMembers:
      switch (token) {
        case Kind::OpenBracketToken:
        case Kind::AsteriskToken:
        case Kind::DotDotDotToken:
        case Kind::DotToken:  // Not an object literal member, but don't want to close the object
          return true;
        default:
          return isLiteralPropertyName();
      }
    case PCRestProperties:
      return isLiteralPropertyName();
    case PCObjectBindingElements:
      return token == Kind::OpenBracketToken || token == Kind::DotDotDotToken || isLiteralPropertyName();
    case PCImportAttributes:
      return isImportAttributeName();
    case PCHeritageClauseElement:
      // If we see `{ ... }` then only consume it as an expression if it is followed by `,` or `{`. That way we won't
      // consume the body of a class in its heritage clause.
      if (token == Kind::OpenBraceToken) {
        return isValidHeritageClauseObjectLiteral();
      }
      if (!inErrorRecovery) {
        return isStartOfLeftHandSideExpression() && !isHeritageClauseExtendsOrImplementsKeyword();
      }
      // If we're in error recovery we tighten up what we're willing to match. That way we don't treat something
      // like "this" as a valid heritage clause element during recovery.
      return isIdentifier() && !isHeritageClauseExtendsOrImplementsKeyword();
    case PCVariableDeclarations:
      return isBindingIdentifierOrPrivateIdentifierOrPattern();
    case PCArrayBindingElements:
      return token == Kind::CommaToken || token == Kind::DotDotDotToken ||
             isBindingIdentifierOrPrivateIdentifierOrPattern();
    case PCTypeParameters:
      return token == Kind::InKeyword || token == Kind::ConstKeyword || isIdentifier();
    case PCArrayLiteralMembers:
      // Not an array literal member, but don't want to close the array
      if (token == Kind::CommaToken || token == Kind::DotToken) {
        return true;
      }
      [[fallthrough]];
    case PCArgumentExpressions:
      return token == Kind::DotDotDotToken || isStartOfExpression();
    case PCParameters:
      return isStartOfParameter(false /*isJSDocParameter*/);
    case PCJSDocParameters:
      return isStartOfParameter(true /*isJSDocParameter*/);
    case PCTypeArguments:
    case PCTupleElementTypes:
      return token == Kind::CommaToken || isStartOfType(false /*inStartOfParameter*/);
    case PCHeritageClauses:
      return isHeritageClause();
    case PCImportOrExportSpecifiers:
      // bail out if the next token is [FromKeyword StringLiteral]. That means we're in something like
      // `import { from "mod"`. Stop here can give better error message.
      if (token == Kind::FromKeyword && lookAhead(&Parser::nextTokenIsTokenStringLiteral)) {
        return false;
      }
      if (token == Kind::StringLiteral) {
        return true;  // For "arbitrary module namespace identifiers"
      }
      return tokenIsIdentifierOrKeyword(token);
    case PCJsxAttributes:
      return tokenIsIdentifierOrKeyword(token) || token == Kind::OpenBraceToken;
    case PCJsxChildren:
      return true;
    case PCJSDocComment:
      return true;
    default:
      break;
  }
  core::fatal("Unhandled case in isListElement");
}

bool Parser::isListTerminator(ParsingContext kind) {
  if (token == Kind::EndOfFile) {
    return true;
  }
  switch (kind) {
    case PCBlockStatements:
    case PCSwitchClauses:
    case PCTypeMembers:
    case PCClassMembers:
    case PCEnumMembers:
    case PCObjectLiteralMembers:
    case PCObjectBindingElements:
    case PCImportOrExportSpecifiers:
    case PCImportAttributes:
      return token == Kind::CloseBraceToken;
    case PCSwitchClauseStatements:
      return token == Kind::CloseBraceToken || token == Kind::CaseKeyword || token == Kind::DefaultKeyword;
    case PCHeritageClauseElement:
      return token == Kind::OpenBraceToken || token == Kind::ExtendsKeyword || token == Kind::ImplementsKeyword;
    case PCVariableDeclarations:
      // If we can consume a semicolon (either explicitly, or with ASI), then consider us done with parsing the list
      // of variable declarators. In the case where we're parsing the variable declarator of a 'for-in' statement, we
      // are done if we see an 'in' keyword in front of us. Same with for-of.
      // ERROR RECOVERY TWEAK: For better error recovery, if we see an '=>' then we just stop immediately. We've got
      // an arrow function here and it's going to be very unlikely that we'll resynchronize and get another variable
      // declaration.
      return canParseSemicolon() || token == Kind::InKeyword || token == Kind::OfKeyword ||
             token == Kind::EqualsGreaterThanToken;
    case PCTypeParameters:
      // Tokens other than '>' are here for better error recovery
      return token == Kind::GreaterThanToken || token == Kind::OpenParenToken || token == Kind::OpenBraceToken ||
             token == Kind::ExtendsKeyword || token == Kind::ImplementsKeyword;
    case PCArgumentExpressions:
      // Tokens other than ')' are here for better error recovery
      return token == Kind::CloseParenToken || token == Kind::SemicolonToken;
    case PCArrayLiteralMembers:
    case PCTupleElementTypes:
    case PCArrayBindingElements:
      return token == Kind::CloseBracketToken;
    case PCJSDocParameters:
    case PCParameters:
    case PCRestProperties:
      // Tokens other than ')' and ']' (the latter for index signatures) are here for better error recovery
      return token == Kind::CloseParenToken || token == Kind::CloseBracketToken;
    case PCTypeArguments:
      // All other tokens should cause the type-argument to terminate except comma token
      return token != Kind::CommaToken;
    case PCHeritageClauses:
      return token == Kind::OpenBraceToken || token == Kind::CloseBraceToken;
    case PCJsxAttributes:
      return token == Kind::GreaterThanToken || token == Kind::SlashToken;
    case PCJsxChildren:
      return token == Kind::LessThanToken && lookAhead(&Parser::nextTokenIsSlash);
    default:
      break;
  }
  return false;
}

bool Parser::parseExpectedJSDoc(Kind kind) {
  if (token == kind) {
    nextTokenJSDoc();
    return true;
  }
  TSPP_ASSERT(isKeywordOrPunctuation(kind), "Invalid JSDoc kind: expected keyword or punctuation");
  parseErrorAtCurrentToken(diag::X_0_expected, scanner::tokenToString(kind));
  return false;
}

void Parser::parseExpectedMatchingBrackets(Kind openKind, Kind closeKind, bool openParsed, int32_t openPosition) {
  if (token == closeKind) {
    nextToken();
    return;
  }
  ast::DiagnosticPtr lastError = parseErrorAtCurrentToken(diag::X_0_expected, scanner::tokenToString(closeKind));
  if (!openParsed) {
    return;
  }
  if (lastError != nullptr) {
    ast::DiagnosticPtr related = ast::newDiagnostic(
        nullptr, core::newTextRange(openPosition, openPosition),
        diag::The_parser_expected_to_find_a_1_to_match_the_0_token_here,
        {std::string(scanner::tokenToString(openKind)), std::string(scanner::tokenToString(closeKind))});
    lastError->addRelatedInfo(related);
  }
}

bool Parser::parseOptional(Kind t) {
  if (token == t) {
    nextToken();
    return true;
  }
  return false;
}

bool Parser::parseExpected(Kind kind) { return parseExpectedWithDiagnostic(kind, nullptr, true); }

}  // namespace tspp::parser

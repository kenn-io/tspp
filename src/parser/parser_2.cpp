// Port of tsc/internal/parser/parser.go, part 2: tokens and statements.
//
// C++ leaves the evaluation order of function arguments unspecified, while Go evaluates them left to right. Every
// call whose arguments have side effects (parsing) is therefore sequenced through locals first.

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "scanner/scanner.hpp"

namespace tspp::parser {

namespace diag = diagnostics;
using ast::NodeFlags;

bool Parser::parseExpectedWithoutAdvancing(Kind kind) { return parseExpectedWithDiagnostic(kind, nullptr, false); }

bool Parser::parseExpectedWithDiagnostic(Kind kind, const diag::Message* message, bool shouldAdvance) {
  if (token == kind) {
    if (shouldAdvance) {
      nextToken();
    }
    return true;
  }
  // Report specific message if provided with one. Otherwise, report generic fallback message.
  if (message != nullptr) {
    parseErrorAtCurrentToken(*message);
  } else {
    parseErrorAtCurrentToken(diag::X_0_expected, scanner::tokenToString(kind));
  }
  return false;
}

Node* Parser::parseTokenNode() {
  int32_t pos = nodePos();
  Kind kind = token;
  nextToken();
  return finishNode(factory->newToken(kind), pos);
}

Node* Parser::parseExpectedToken(Kind kind) {
  Node* result = parseOptionalToken(kind);
  if (result == nullptr) {
    parseErrorAtCurrentToken(diag::X_0_expected, scanner::tokenToString(kind));
    result = finishNode(factory->newToken(kind), nodePos());
  }
  return result;
}

Node* Parser::parseOptionalToken(Kind kind) {
  if (token == kind) {
    return parseTokenNode();
  }
  return nullptr;
}

Node* Parser::parseExpectedTokenJSDoc(Kind kind) {
  Node* optional = parseOptionalTokenJSDoc(kind);
  if (optional == nullptr) {
    TSPP_ASSERT(isKeywordOrPunctuation(kind), "expected keyword or punctuation");
    parseErrorAtCurrentToken(diag::X_0_expected, scanner::tokenToString(kind));
    optional = finishNode(factory->newToken(kind), nodePos());
  }
  return optional;
}

Node* Parser::parseOptionalTokenJSDoc(Kind kind) {
  if (token == kind) {
    return parseTokenNode();
  }
  return nullptr;
}

Node* Parser::parseStatement() {
  switch (token) {
    case Kind::SemicolonToken:
      return parseEmptyStatement();
    case Kind::OpenBraceToken:
      return parseBlock(false /*ignoreMissingOpenBrace*/, nullptr);
    case Kind::VarKeyword: {
      int32_t pos = nodePos();
      return parseVariableStatement(pos, jsdocScannerInfo(), nullptr /*modifiers*/);
    }
    case Kind::LetKeyword:
      if (isLetDeclaration()) {
        int32_t pos = nodePos();
        return parseVariableStatement(pos, jsdocScannerInfo(), nullptr /*modifiers*/);
      }
      break;
    case Kind::AwaitKeyword:
      if (isAwaitUsingDeclaration()) {
        int32_t pos = nodePos();
        return parseVariableStatement(pos, jsdocScannerInfo(), nullptr /*modifiers*/);
      }
      break;
    case Kind::UsingKeyword:
      if (isUsingDeclaration()) {
        int32_t pos = nodePos();
        return parseVariableStatement(pos, jsdocScannerInfo(), nullptr /*modifiers*/);
      }
      break;
    case Kind::FunctionKeyword: {
      int32_t pos = nodePos();
      return parseFunctionDeclaration(pos, jsdocScannerInfo(), nullptr /*modifiers*/);
    }
    case Kind::ClassKeyword: {
      int32_t pos = nodePos();
      return parseClassDeclaration(pos, jsdocScannerInfo(), nullptr /*modifiers*/);
    }
    case Kind::IfKeyword:
      return parseIfStatement();
    case Kind::DoKeyword:
      return parseDoStatement();
    case Kind::WhileKeyword:
      return parseWhileStatement();
    case Kind::ForKeyword:
      return parseForOrForInOrForOfStatement();
    case Kind::ContinueKeyword:
      return parseContinueStatement();
    case Kind::BreakKeyword:
      return parseBreakStatement();
    case Kind::ReturnKeyword:
      return parseReturnStatement();
    case Kind::WithKeyword:
      return parseWithStatement();
    case Kind::SwitchKeyword:
      return parseSwitchStatement();
    case Kind::ThrowKeyword:
      return parseThrowStatement();
    case Kind::TryKeyword:
    case Kind::CatchKeyword:
    case Kind::FinallyKeyword:
      return parseTryStatement();
    case Kind::DebuggerKeyword:
      return parseDebuggerStatement();
    case Kind::AtToken:
      return parseDeclaration();
    case Kind::AsyncKeyword:
    case Kind::InterfaceKeyword:
    case Kind::TypeKeyword:
    case Kind::ModuleKeyword:
    case Kind::NamespaceKeyword:
    case Kind::DeclareKeyword:
    case Kind::ConstKeyword:
    case Kind::EnumKeyword:
    case Kind::ExportKeyword:
    case Kind::ImportKeyword:
    case Kind::PrivateKeyword:
    case Kind::ProtectedKeyword:
    case Kind::PublicKeyword:
    case Kind::AbstractKeyword:
    case Kind::AccessorKeyword:
    case Kind::StaticKeyword:
    case Kind::ReadonlyKeyword:
    case Kind::GlobalKeyword:
      if (isStartOfDeclaration()) {
        return parseDeclaration();
      }
      break;
    default:
      break;
  }
  return parseExpressionOrLabeledStatement();
}

Node* Parser::parseDeclaration() {
  // `parseListElement` attempted to get the reused node at this position, but the ambient context flag was not yet
  // set, so the node appeared not reusable in that context.
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  ast::ModifierList* modifiers = parseModifiersEx(true /*allowDecorators*/, false /*permitConstAsModifier*/,
                                                  false /*stopOnStartOfClassStaticBlock*/);
  bool isAmbient =
      modifiers != nullptr && std::any_of(modifiers->nodes.begin(), modifiers->nodes.end(), isDeclareModifier);
  if (isAmbient) {
    // !!! incremental parsing
    for (Node* m : modifiers->nodes) {
      m->flags |= NodeFlags::Ambient;
    }
    NodeFlags saveContextFlags = contextFlags;
    setContextFlags(NodeFlags::Ambient, true);
    Node* result = parseDeclarationWorker(pos, jsdoc, modifiers);
    contextFlags = saveContextFlags;
    return result;
  }
  return parseDeclarationWorker(pos, jsdoc, modifiers);
}

Node* Parser::parseDeclarationWorker(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  switch (token) {
    case Kind::VarKeyword:
    case Kind::LetKeyword:
    case Kind::ConstKeyword:
    case Kind::UsingKeyword:
      return parseVariableStatement(pos, jsdoc, modifiers);
    case Kind::AwaitKeyword:
      if (isAwaitUsingDeclaration()) {
        return parseVariableStatement(pos, jsdoc, modifiers);
      }
      break;
    case Kind::FunctionKeyword:
      return parseFunctionDeclaration(pos, jsdoc, modifiers);
    case Kind::ClassKeyword:
      return parseClassDeclaration(pos, jsdoc, modifiers);
    case Kind::InterfaceKeyword:
      return parseInterfaceDeclaration(pos, jsdoc, modifiers);
    case Kind::TypeKeyword:
      return parseTypeAliasDeclaration(pos, jsdoc, modifiers);
    case Kind::EnumKeyword:
      return parseEnumDeclaration(pos, jsdoc, modifiers);
    case Kind::GlobalKeyword:
    case Kind::ModuleKeyword:
    case Kind::NamespaceKeyword:
      return parseModuleDeclaration(pos, jsdoc, modifiers);
    case Kind::ImportKeyword:
      return parseImportDeclarationOrImportEqualsDeclaration(pos, jsdoc, modifiers);
    case Kind::ExportKeyword:
      nextToken();
      switch (token) {
        case Kind::DefaultKeyword:
        case Kind::EqualsToken:
          return parseExportAssignment(pos, jsdoc, modifiers);
        case Kind::AsKeyword:
          return parseNamespaceExportDeclaration(pos, jsdoc, modifiers);
        default:
          return parseExportDeclaration(pos, jsdoc, modifiers);
      }
    default:
      break;
  }
  if (modifiers != nullptr) {
    // We reached this point because we encountered decorators and/or modifiers and assumed a declaration would
    // follow. For recovery and error reporting purposes, return an incomplete declaration.
    parseErrorAt(nodePos(), nodePos(), diag::Declaration_expected);
    return finishNode(factory->newMissingDeclaration(modifiers), pos);
  }
  core::fatal("Unhandled case in parseDeclarationWorker");
}

bool isDeclareModifier(Node* modifier) { return modifier->kind == Kind::DeclareKeyword; }

bool Parser::isLetDeclaration() {
  // In ES6 'let' always starts a lexical declaration if followed by an identifier or { or [.
  return lookAhead(&Parser::nextTokenIsBindingIdentifierOrStartOfDestructuring);
}

bool Parser::nextTokenIsBindingIdentifierOrStartOfDestructuring() {
  nextToken();
  return isBindingIdentifier() || token == Kind::OpenBraceToken || token == Kind::OpenBracketToken;
}

Node* Parser::parseBlock(bool ignoreMissingOpenBrace, const diag::Message* diagnosticMessage) {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  int32_t openBracePosition = scanner->tokenStart();
  bool openBraceParsed = parseExpectedWithDiagnostic(Kind::OpenBraceToken, diagnosticMessage, true /*shouldAdvance*/);
  bool multiline = false;
  if (openBraceParsed || ignoreMissingOpenBrace) {
    multiline = hasPrecedingLineBreak();
    NodeList* statements = parseList(PCBlockStatements, [this] { return parseStatement(); });
    parseExpectedMatchingBrackets(Kind::OpenBraceToken, Kind::CloseBraceToken, openBraceParsed, openBracePosition);
    Node* result = finishNode(factory->newBlock(statements, multiline), pos);
    withJSDoc(result, jsdoc);
    if (token == Kind::EqualsToken) {
      parseErrorAtCurrentToken(
          diag::
              Declaration_or_statement_expected_This_follows_a_block_of_statements_so_if_you_intended_to_write_a_destructuring_assignment_you_might_need_to_wrap_the_whole_assignment_in_parentheses);
      nextToken();
    }
    return result;
  }
  Node* result = finishNode(factory->newBlock(createMissingList(), multiline), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseEmptyStatement() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::SemicolonToken);
  Node* result = finishNode(factory->newEmptyStatement(), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseIfStatement() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::IfKeyword);
  int32_t openParenPosition = scanner->tokenStart();
  bool openParenParsed = parseExpected(Kind::OpenParenToken);
  Node* expression = parseExpressionAllowIn();
  parseExpectedMatchingBrackets(Kind::OpenParenToken, Kind::CloseParenToken, openParenParsed, openParenPosition);
  Node* thenStatement = parseStatement();
  Node* elseStatement = nullptr;
  if (parseOptional(Kind::ElseKeyword)) {
    elseStatement = parseStatement();
  }
  Node* result = finishNode(factory->newIfStatement(expression, thenStatement, elseStatement), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseDoStatement() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::DoKeyword);
  Node* statement = parseStatement();
  parseExpected(Kind::WhileKeyword);
  int32_t openParenPosition = scanner->tokenStart();
  bool openParenParsed = parseExpected(Kind::OpenParenToken);
  Node* expression = parseExpressionAllowIn();
  parseExpectedMatchingBrackets(Kind::OpenParenToken, Kind::CloseParenToken, openParenParsed, openParenPosition);
  // From: https://mail.mozilla.org/pipermail/es-discuss/2011-August/016188.html
  // 157 min --- All allen at wirfs-brock.com CONF --- "do{;}while(false)false" prohibited in spec but allowed in
  // consensus reality. Approved -- this is the de-facto standard whereby do;while(0)x will have a semicolon inserted
  // before x.
  parseOptional(Kind::SemicolonToken);
  Node* result = finishNode(factory->newDoStatement(statement, expression), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseWhileStatement() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::WhileKeyword);
  int32_t openParenPosition = scanner->tokenStart();
  bool openParenParsed = parseExpected(Kind::OpenParenToken);
  Node* expression = parseExpressionAllowIn();
  parseExpectedMatchingBrackets(Kind::OpenParenToken, Kind::CloseParenToken, openParenParsed, openParenPosition);
  Node* statement = parseStatement();
  Node* result = finishNode(factory->newWhileStatement(expression, statement), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseForOrForInOrForOfStatement() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::ForKeyword);
  Node* awaitToken = parseOptionalToken(Kind::AwaitKeyword);
  parseExpected(Kind::OpenParenToken);
  Node* initializer = nullptr;
  if (token != Kind::SemicolonToken) {
    if (token == Kind::VarKeyword || token == Kind::LetKeyword || token == Kind::ConstKeyword ||
        (token == Kind::UsingKeyword &&
         lookAhead(&Parser::nextTokenIsBindingIdentifierOrStartOfDestructuringOnSameLineDisallowOf)) ||
        // this one is meant to allow of
        (token == Kind::AwaitKeyword &&
         lookAhead(&Parser::nextIsUsingKeywordThenBindingIdentifierOrStartOfObjectDestructuringOnSameLine))) {
      initializer = parseVariableDeclarationList(true /*inForStatementInitializer*/);
    } else {
      initializer = doInContext(NodeFlags::DisallowInContext, true, [this] { return parseExpression(); });
    }
  }
  Node* result;
  if ((awaitToken != nullptr && parseExpected(Kind::OfKeyword)) ||
      (awaitToken == nullptr && parseOptional(Kind::OfKeyword))) {
    Node* expression =
        doInContext(NodeFlags::DisallowInContext, false, [this] { return parseAssignmentExpressionOrHigher(); });
    parseExpected(Kind::CloseParenToken);
    Node* statement = parseStatement();
    result = factory->newForInOrOfStatement(Kind::ForOfStatement, awaitToken, initializer, expression, statement);
  } else if (parseOptional(Kind::InKeyword)) {
    Node* expression = parseExpressionAllowIn();
    parseExpected(Kind::CloseParenToken);
    Node* statement = parseStatement();
    result = factory->newForInOrOfStatement(Kind::ForInStatement, nullptr /*awaitToken*/, initializer, expression,
                                            statement);
  } else {
    parseExpected(Kind::SemicolonToken);
    Node* condition = nullptr;
    if (token != Kind::SemicolonToken && token != Kind::CloseParenToken) {
      condition = parseExpressionAllowIn();
    }
    parseExpected(Kind::SemicolonToken);
    Node* incrementor = nullptr;
    if (token != Kind::CloseParenToken) {
      incrementor = parseExpressionAllowIn();
    }
    parseExpected(Kind::CloseParenToken);
    Node* statement = parseStatement();
    result = factory->newForStatement(initializer, condition, incrementor, statement);
  }
  finishNode(result, pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseBreakStatement() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::BreakKeyword);
  Node* label = parseIdentifierUnlessAtSemicolon();
  parseSemicolon();
  Node* result = finishNode(factory->newBreakStatement(label), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseContinueStatement() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::ContinueKeyword);
  Node* label = parseIdentifierUnlessAtSemicolon();
  parseSemicolon();
  Node* result = finishNode(factory->newContinueStatement(label), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseIdentifierUnlessAtSemicolon() {
  if (!canParseSemicolon()) {
    return parseIdentifier();
  }
  return nullptr;
}

Node* Parser::parseReturnStatement() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::ReturnKeyword);
  Node* expression = nullptr;
  if (!canParseSemicolon()) {
    expression = parseExpressionAllowIn();
  }
  parseSemicolon();
  Node* result = finishNode(factory->newReturnStatement(expression), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseWithStatement() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::WithKeyword);
  int32_t openParenPosition = scanner->tokenStart();
  bool openParenParsed = parseExpected(Kind::OpenParenToken);
  Node* expression = parseExpressionAllowIn();
  parseExpectedMatchingBrackets(Kind::OpenParenToken, Kind::CloseParenToken, openParenParsed, openParenPosition);
  Node* statement = doInContext(NodeFlags::InWithStatement, true, [this] { return parseStatement(); });
  Node* result = finishNode(factory->newWithStatement(expression, statement), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseCaseClause() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::CaseKeyword);
  Node* expression = parseExpressionAllowIn();
  parseExpected(Kind::ColonToken);
  NodeList* statements = parseList(PCSwitchClauseStatements, [this] { return parseStatement(); });
  Node* result = finishNode(factory->newCaseClause(expression, statements), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseDefaultClause() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::DefaultKeyword);
  parseExpected(Kind::ColonToken);
  NodeList* statements = parseList(PCSwitchClauseStatements, [this] { return parseStatement(); });
  Node* result = finishNode(factory->newDefaultClause(statements), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseCaseOrDefaultClause() {
  if (token == Kind::CaseKeyword) {
    return parseCaseClause();
  }
  return parseDefaultClause();
}

Node* Parser::parseCaseBlock() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::OpenBraceToken);
  NodeList* clauses = parseList(PCSwitchClauses, [this] { return parseCaseOrDefaultClause(); });
  parseExpected(Kind::CloseBraceToken);
  Node* result = finishNode(factory->newCaseBlock(clauses), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseSwitchStatement() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::SwitchKeyword);
  parseExpected(Kind::OpenParenToken);
  Node* expression = parseExpressionAllowIn();
  parseExpected(Kind::CloseParenToken);
  Node* caseBlock = parseCaseBlock();
  Node* result = finishNode(factory->newSwitchStatement(expression, caseBlock), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseThrowStatement() {
  // ThrowStatement[Yield] :
  //      throw [no LineTerminator here]Expression[In, ?Yield];
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::ThrowKeyword);
  // Because of automatic semicolon insertion, we need to report error if this throw could be terminated with a
  // semicolon. Note: we can't call 'parseExpression' directly as that might consume an expression on the following
  // line. Instead, we create a "missing" identifier, but don't report an error. The actual error will be reported in
  // the grammar walker.
  Node* expression;
  if (!hasPrecedingLineBreak()) {
    expression = parseExpressionAllowIn();
  } else {
    expression = createMissingIdentifier();
  }
  if (!tryParseSemicolon()) {
    parseErrorForMissingSemicolonAfter(expression);
  }
  Node* result = finishNode(factory->newThrowStatement(expression), pos);
  withJSDoc(result, jsdoc);
  return result;
}

// TODO: Review for error recovery
Node* Parser::parseTryStatement() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::TryKeyword);
  Node* tryBlock = parseBlock(false /*ignoreMissingOpenBrace*/, nullptr);
  Node* catchClause = nullptr;
  if (token == Kind::CatchKeyword) {
    catchClause = parseCatchClause();
  }
  // If we don't have a catch clause, then we must have a finally clause. Try to parse one out no matter what.
  Node* finallyBlock = nullptr;
  if (catchClause == nullptr || token == Kind::FinallyKeyword) {
    parseExpectedWithDiagnostic(Kind::FinallyKeyword, &diag::X_catch_or_finally_expected, true /*shouldAdvance*/);
    finallyBlock = parseBlock(false /*ignoreMissingOpenBrace*/, nullptr);
  }
  Node* result = finishNode(factory->newTryStatement(tryBlock, catchClause, finallyBlock), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseCatchClause() {
  int32_t pos = nodePos();
  parseExpected(Kind::CatchKeyword);
  Node* variableDeclaration = nullptr;
  if (parseOptional(Kind::OpenParenToken)) {
    variableDeclaration = parseVariableDeclaration();
    parseExpected(Kind::CloseParenToken);
  }
  Node* block = parseBlock(false /*ignoreMissingOpenBrace*/, nullptr);
  return finishNode(factory->newCatchClause(variableDeclaration, block), pos);
}

Node* Parser::parseDebuggerStatement() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::DebuggerKeyword);
  parseSemicolon();
  Node* result = finishNode(factory->newDebuggerStatement(), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseExpressionOrLabeledStatement() {
  // Avoiding having to do the lookahead for a labeled statement by just trying to parse out an expression, seeing if
  // it is identifier and then seeing if it is followed by a colon.
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  bool hasParen = token == Kind::OpenParenToken;
  Node* expression = parseExpression();

  if (expression->kind == Kind::Identifier && parseOptional(Kind::ColonToken)) {
    Node* statement = parseStatement();
    Node* result = finishNode(factory->newLabeledStatement(expression, statement), pos);
    withJSDoc(result, jsdoc);
    return result;
  }

  if (!tryParseSemicolon()) {
    parseErrorForMissingSemicolonAfter(expression);
  }
  Node* result = finishNode(factory->newExpressionStatement(expression), pos);
  if (hasParen) {
    jsdoc &= static_cast<JsdocScannerInfo>(~jsdocScannerInfoHasJSDoc);
  }
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseVariableStatement(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  Node* declarationList = parseVariableDeclarationList(false /*inForStatementInitializer*/);
  parseSemicolon();
  Node* result = finishNode(factory->newVariableStatement(modifiers, declarationList), pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  return result;
}

Node* Parser::parseVariableDeclarationList(bool inForStatementInitializer) {
  int32_t pos = nodePos();
  NodeFlags flags = NodeFlags::None;
  switch (token) {
    case Kind::VarKeyword:
      flags = NodeFlags::None;
      break;
    case Kind::LetKeyword:
      flags = NodeFlags::Let;
      break;
    case Kind::ConstKeyword:
      flags = NodeFlags::Const;
      break;
    case Kind::UsingKeyword:
      flags = NodeFlags::Using;
      break;
    case Kind::AwaitKeyword:
      if (!isAwaitUsingDeclaration()) {
        break;
      }
      flags = NodeFlags::AwaitUsing;
      nextToken();
      break;
    default:
      core::fatal("Unhandled case in parseVariableDeclarationList");
  }
  nextToken();
  // The user may have written the following:
  //
  //    for (let of X) { }
  //
  // In this case, we want to parse an empty declaration list, and then parse 'of' as a keyword. The reason this is
  // not automatic is that 'of' is a valid identifier. So we need to look ahead to determine if 'of' should be
  // treated as a keyword in this context. The checker will then give an error that there is an empty declaration
  // list.
  NodeList* declarations;
  if (token == Kind::OfKeyword && lookAhead(&Parser::nextIsIdentifierAndCloseParen)) {
    declarations = createMissingList();
  } else {
    NodeFlags saveContextFlags = contextFlags;
    setContextFlags(NodeFlags::DisallowInContext, inForStatementInitializer);
    if (inForStatementInitializer) {
      declarations = parseDelimitedList(PCVariableDeclarations, [this] { return parseVariableDeclaration(); });
    } else {
      declarations =
          parseDelimitedList(PCVariableDeclarations, [this] { return parseVariableDeclarationAllowExclamation(); });
    }
    contextFlags = saveContextFlags;
  }
  return finishNode(factory->newVariableDeclarationList(declarations, flags), pos);
}

bool Parser::nextIsIdentifierAndCloseParen() { return nextTokenIsIdentifier() && nextToken() == Kind::CloseParenToken; }

bool Parser::nextTokenIsIdentifier() {
  nextToken();
  return isIdentifier();
}

Node* Parser::parseVariableDeclaration() { return parseVariableDeclarationWorker(false /*allowExclamation*/); }

Node* Parser::parseVariableDeclarationAllowExclamation() {
  return parseVariableDeclarationWorker(true /*allowExclamation*/);
}

Node* Parser::parseVariableDeclarationWorker(bool allowExclamation) {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  Node* name =
      parseIdentifierOrPatternWithDiagnostic(&diag::Private_identifiers_are_not_allowed_in_variable_declarations);
  Node* exclamationToken = nullptr;
  if (allowExclamation && name->kind == Kind::Identifier && token == Kind::ExclamationToken &&
      !hasPrecedingLineBreak()) {
    exclamationToken = parseTokenNode();
  }
  Node* typeNode = parseTypeAnnotation();
  Node* initializer = nullptr;
  if (token != Kind::InKeyword && token != Kind::OfKeyword) {
    initializer = parseInitializer();
  }
  Node* result = finishNode(factory->newVariableDeclaration(name, exclamationToken, typeNode, initializer), pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  return result;
}

Node* Parser::parseIdentifierOrPattern() { return parseIdentifierOrPatternWithDiagnostic(nullptr); }

Node* Parser::parseIdentifierOrPatternWithDiagnostic(const diag::Message* privateIdentifierDiagnosticMessage) {
  if (token == Kind::OpenBracketToken) {
    return parseArrayBindingPattern();
  }
  if (token == Kind::OpenBraceToken) {
    return parseObjectBindingPattern();
  }
  return parseBindingIdentifierWithDiagnostic(privateIdentifierDiagnosticMessage);
}

Node* Parser::parseArrayBindingPattern() {
  int32_t pos = nodePos();
  parseExpected(Kind::OpenBracketToken);
  NodeFlags saveContextFlags = contextFlags;
  setContextFlags(NodeFlags::DisallowInContext, false);
  NodeList* elements = parseDelimitedList(PCArrayBindingElements, [this] { return parseArrayBindingElement(); });
  contextFlags = saveContextFlags;
  parseExpected(Kind::CloseBracketToken);
  return finishNode(factory->newBindingPattern(Kind::ArrayBindingPattern, elements), pos);
}

Node* Parser::parseArrayBindingElement() {
  int32_t pos = nodePos();
  Node* dotDotDotToken = nullptr;
  Node* name = nullptr;
  Node* initializer = nullptr;
  if (token != Kind::CommaToken) {
    // These are all null for a missing element
    dotDotDotToken = parseOptionalToken(Kind::DotDotDotToken);
    name = parseIdentifierOrPattern();
    initializer = parseInitializer();
  }
  return finishNode(factory->newBindingElement(dotDotDotToken, nullptr /*propertyName*/, name, initializer), pos);
}

Node* Parser::parseObjectBindingPattern() {
  int32_t pos = nodePos();
  parseExpected(Kind::OpenBraceToken);
  NodeFlags saveContextFlags = contextFlags;
  setContextFlags(NodeFlags::DisallowInContext, false);
  NodeList* elements = parseDelimitedList(PCObjectBindingElements, [this] { return parseObjectBindingElement(); });
  contextFlags = saveContextFlags;
  parseExpected(Kind::CloseBraceToken);
  return finishNode(factory->newBindingPattern(Kind::ObjectBindingPattern, elements), pos);
}

Node* Parser::parseObjectBindingElement() {
  int32_t pos = nodePos();
  Node* dotDotDotToken = parseOptionalToken(Kind::DotDotDotToken);
  bool tokenIsIdentifier = isBindingIdentifier();
  Node* propertyName = parsePropertyName();
  Node* name;
  if (tokenIsIdentifier && token != Kind::ColonToken) {
    name = propertyName;
    propertyName = nullptr;
  } else {
    parseExpected(Kind::ColonToken);
    name = parseIdentifierOrPattern();
  }
  Node* initializer = parseInitializer();
  return finishNode(factory->newBindingElement(dotDotDotToken, propertyName, name, initializer), pos);
}

Node* Parser::parseInitializer() {
  if (parseOptional(Kind::EqualsToken)) {
    return parseAssignmentExpressionOrHigher();
  }
  return nullptr;
}

Node* Parser::parseTypeAnnotation() {
  if (parseOptional(Kind::ColonToken)) {
    return parseType();
  }
  return nullptr;
}

}  // namespace tspp::parser

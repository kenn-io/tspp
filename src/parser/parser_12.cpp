// Port of tsc/internal/parser/parser.go, part 12: primary expressions, identifiers, node finishing and the
// start-of-construct predicates.

#include <vector>

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "scanner/scanner.hpp"
#include "scanner/utilities.hpp"

namespace tspp::parser {

namespace diag = diagnostics;
using ast::NodeFlags;

Node* Parser::parsePrimaryExpression() {
  switch (token) {
    case Kind::NoSubstitutionTemplateLiteral:
      if (core::hasFlag(scanner->tokenFlags(), ast::TokenFlags::IsInvalid)) {
        reScanTemplateToken(false /*isTaggedTemplate*/);
      }
      [[fallthrough]];
    case Kind::NumericLiteral:
    case Kind::BigIntLiteral:
    case Kind::StringLiteral:
      return parseLiteralExpression();
    case Kind::ThisKeyword:
    case Kind::SuperKeyword:
    case Kind::NullKeyword:
    case Kind::TrueKeyword:
    case Kind::FalseKeyword:
      return parseKeywordExpression();
    case Kind::OpenParenToken:
      return parseParenthesizedExpression();
    case Kind::OpenBracketToken:
      return parseArrayLiteralExpression();
    case Kind::OpenBraceToken:
      return parseObjectLiteralExpression();
    case Kind::AsyncKeyword:
      // Async arrow functions are parsed earlier in parseAssignmentExpressionOrHigher. If we encounter
      // `async [no LineTerminator here] function` then this is an async function; otherwise, its an identifier.
      if (!lookAhead(&Parser::nextTokenIsFunctionKeywordOnSameLine)) {
        break;
      }
      return parseFunctionExpression();
    case Kind::AtToken:
      return parseDecoratedExpression();
    case Kind::ClassKeyword:
      return parseClassExpression();
    case Kind::FunctionKeyword:
      return parseFunctionExpression();
    case Kind::NewKeyword:
      return parseNewExpressionOrNewDotTarget();
    case Kind::SlashToken:
    case Kind::SlashEqualsToken:
      if (reScanSlashToken() == Kind::RegularExpressionLiteral) {
        return parseLiteralExpression();
      }
      break;
    case Kind::TemplateHead:
      return parseTemplateExpression(false /*isTaggedTemplate*/);
    case Kind::PrivateIdentifier:
      return parsePrivateIdentifier();
    default:
      break;
  }
  return parseIdentifierWithDiagnostic(&diag::Expression_expected, nullptr);
}

Node* Parser::parseParenthesizedExpression() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  parseExpected(Kind::OpenParenToken);
  Node* expression = parseExpressionAllowIn();
  parseExpected(Kind::CloseParenToken);
  Node* result = finishNode(factory->newParenthesizedExpression(expression), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseArrayLiteralExpression() {
  int32_t pos = nodePos();
  int32_t openBracketPosition = scanner->tokenStart();
  bool openBracketParsed = parseExpected(Kind::OpenBracketToken);
  bool multiLine = hasPrecedingLineBreak();
  NodeList* elements =
      parseDelimitedList(PCArrayLiteralMembers, [this] { return parseArgumentOrArrayLiteralElement(); });
  parseExpectedMatchingBrackets(Kind::OpenBracketToken, Kind::CloseBracketToken, openBracketParsed,
                                openBracketPosition);
  return finishNode(factory->newArrayLiteralExpression(elements, multiLine), pos);
}

Node* Parser::parseObjectLiteralExpression() {
  int32_t pos = nodePos();
  int32_t openBracePosition = scanner->tokenStart();
  bool openBraceParsed = parseExpected(Kind::OpenBraceToken);
  bool multiLine = hasPrecedingLineBreak();
  NodeList* properties = parseDelimitedList(PCObjectLiteralMembers, [this] { return parseObjectLiteralElement(); });
  parseExpectedMatchingBrackets(Kind::OpenBraceToken, Kind::CloseBraceToken, openBraceParsed, openBracePosition);
  return finishNode(factory->newObjectLiteralExpression(properties, multiLine), pos);
}

Node* Parser::parseObjectLiteralElement() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  if (parseOptional(Kind::DotDotDotToken)) {
    Node* expression = parseAssignmentExpressionOrHigher();
    Node* result = finishNode(factory->newSpreadAssignment(expression), pos);
    withJSDoc(result, jsdoc);
    return result;
  }
  ast::ModifierList* modifiers = parseModifiersEx(true /*allowDecorators*/, false /*permitConstAsModifier*/,
                                                  false /*stopOnStartOfClassStaticBlock*/);
  if (parseContextualModifier(Kind::GetKeyword)) {
    return parseAccessorDeclaration(pos, jsdoc, modifiers, Kind::GetAccessor, ParseFlags::None);
  }
  if (parseContextualModifier(Kind::SetKeyword)) {
    return parseAccessorDeclaration(pos, jsdoc, modifiers, Kind::SetAccessor, ParseFlags::None);
  }
  Node* asteriskToken = parseOptionalToken(Kind::AsteriskToken);
  bool tokenIsIdentifier = isIdentifier();
  Node* name = parsePropertyName();
  // Disallowing of optional property assignments and definite assignment assertion happens in the grammar checker.
  Node* postfixToken = parseOptionalToken(Kind::QuestionToken);
  // Decorators, Modifiers, questionToken, and exclamationToken are not supported by property assignments and are
  // reported in the grammar checker
  if (postfixToken == nullptr) {
    postfixToken = parseOptionalToken(Kind::ExclamationToken);
  }
  if (asteriskToken != nullptr || token == Kind::OpenParenToken || token == Kind::LessThanToken) {
    return parseMethodDeclaration(pos, jsdoc, modifiers, asteriskToken, name, postfixToken,
                                  nullptr /*diagnosticMessage*/);
  }
  // check if it is short-hand property assignment or normal property assignment
  // NOTE: if token is EqualsToken it is interpreted as CoverInitializedName production
  // CoverInitializedName[Yield] :
  //     IdentifierReference[?Yield] Initializer[In, ?Yield]
  // this is necessary because ObjectLiteral productions are also used to cover grammar for ObjectAssignmentPattern
  Node* node;
  bool isShorthandPropertyAssignment = tokenIsIdentifier && token != Kind::ColonToken;
  if (isShorthandPropertyAssignment) {
    Node* equalsToken = parseOptionalToken(Kind::EqualsToken);
    Node* initializer = nullptr;
    if (equalsToken != nullptr) {
      initializer =
          doInContext(NodeFlags::DisallowInContext, false, [this] { return parseAssignmentExpressionOrHigher(); });
    }
    node = factory->newShorthandPropertyAssignment(modifiers, name, postfixToken, nullptr /*typeNode*/, equalsToken,
                                                   initializer);
  } else {
    parseExpected(Kind::ColonToken);
    Node* initializer =
        doInContext(NodeFlags::DisallowInContext, false, [this] { return parseAssignmentExpressionOrHigher(); });
    node = factory->newPropertyAssignment(modifiers, name, postfixToken, nullptr /*typeNode*/, initializer);
  }
  finishNode(node, pos);
  withJSDoc(node, jsdoc);
  return node;
}

Node* Parser::parseFunctionExpression() {
  // GeneratorExpression:
  //      function* BindingIdentifier [Yield][opt](FormalParameters[Yield]){ GeneratorBody }
  //
  // FunctionExpression:
  //      function BindingIdentifier[opt](FormalParameters){ FunctionBody }
  NodeFlags saveContexFlags = contextFlags;
  setContextFlags(NodeFlags::DecoratorContext, false);
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  ast::ModifierList* modifiers = parseModifiers();
  parseExpected(Kind::FunctionKeyword);
  Node* asteriskToken = parseOptionalToken(Kind::AsteriskToken);
  bool isGenerator = asteriskToken != nullptr;
  bool isAsync = modifierListHasAsync(modifiers);
  ParseFlags signatureFlags =
      (isGenerator ? ParseFlags::Yield : ParseFlags::None) | (isAsync ? ParseFlags::Await : ParseFlags::None);
  Node* name;
  if (isGenerator && isAsync) {
    name = doInContext(NodeFlags::YieldContext | NodeFlags::AwaitContext, true,
                       [this] { return parseOptionalBindingIdentifier(); });
  } else if (isGenerator) {
    name = doInContext(NodeFlags::YieldContext, true, [this] { return parseOptionalBindingIdentifier(); });
  } else if (isAsync) {
    name = doInContext(NodeFlags::AwaitContext, true, [this] { return parseOptionalBindingIdentifier(); });
  } else {
    name = parseOptionalBindingIdentifier();
  }
  NodeList* typeParameters = parseTypeParameters();
  NodeList* parameters = parseParameters(signatureFlags);
  Node* returnType = parseReturnType(Kind::ColonToken, false /*isType*/);
  Node* body = parseFunctionBlock(signatureFlags, nullptr /*diagnosticMessage*/);
  contextFlags = saveContexFlags;
  Node* result = factory->newFunctionExpression(modifiers, asteriskToken, name, typeParameters, parameters, returnType,
                                                nullptr /*fullSignature*/, body);
  finishNode(result, pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  return result;
}

Node* Parser::parseOptionalBindingIdentifier() {
  if (isBindingIdentifier()) {
    return parseBindingIdentifier();
  }
  return nullptr;
}

Node* Parser::parseDecoratedExpression() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  ast::ModifierList* modifiers = parseModifiersEx(true /*allowDecorators*/, false /*permitConstAsModifier*/,
                                                  false /*stopOnStartOfClassStaticBlock*/);
  if (token == Kind::ClassKeyword) {
    return parseClassDeclarationOrExpression(pos, jsdoc, modifiers, Kind::ClassExpression);
  }
  parseErrorAt(nodePos(), nodePos(), diag::Expression_expected);
  return createMissingIdentifier();
}

void Parser::unparseExpressionWithTypeArguments(Node* expression, NodeList* typeArguments, Node* result) {
  // force overwrite the `.Parent` of the expression and type arguments to erase the fact that they may have
  // originally been parsed as an ExpressionWithTypeArguments and be parented to such
  if (expression != nullptr) {
    expression->parent = result;
  }
  if (typeArguments != nullptr) {
    for (Node* a : typeArguments->nodes) {
      a->parent = result;
    }
  }
}

Node* Parser::parseNewExpressionOrNewDotTarget() {
  int32_t pos = nodePos();
  parseExpected(Kind::NewKeyword);
  if (parseOptional(Kind::DotToken)) {
    Node* name = parseIdentifierName();
    return finishNode(factory->newMetaProperty(Kind::NewKeyword, name), pos);
  }
  int32_t expressionPos = nodePos();
  Node* primary = parsePrimaryExpression();
  Node* expression = parseMemberExpressionRest(expressionPos, primary, false /*allowOptionalChain*/);
  NodeList* typeArguments = nullptr;
  // Absorb type arguments into NewExpression when preceding expression is ExpressionWithTypeArguments
  if (expression->kind == Kind::ExpressionWithTypeArguments) {
    typeArguments = expression->typeArgumentList();
    expression = expression->asExpressionWithTypeArguments()->expression;
  }
  if (token == Kind::QuestionDotToken) {
    parseErrorAtCurrentToken(diag::Invalid_optional_chain_from_new_expression_Did_you_mean_to_call_0,
                             scanner::getTextOfNodeFromSourceText(sourceText, expression, false /*includeTrivia*/));
  }
  NodeList* argumentList = nullptr;
  if (token == Kind::OpenParenToken) {
    argumentList = parseArgumentList();
  }
  Node* result = checkJSSyntax(finishNode(factory->newNewExpression(expression, typeArguments, argumentList), pos));
  unparseExpressionWithTypeArguments(expression, typeArguments, result);
  return result;
}

Node* Parser::parseKeywordExpression() {
  int32_t pos = nodePos();
  Node* result = factory->newKeywordExpression(token);
  nextToken();
  return finishNode(result, pos);
}

Node* Parser::parseLiteralExpression() {
  int32_t pos = nodePos();
  std::string_view text = scanner->tokenValue();
  ast::TokenFlags tokenFlags = scanner->tokenFlags();
  Node* result;
  switch (token) {
    case Kind::StringLiteral:
      result = factory->newStringLiteral(text, tokenFlags);
      break;
    case Kind::NumericLiteral:
      result = factory->newNumericLiteral(text, tokenFlags);
      break;
    case Kind::BigIntLiteral:
      result = factory->newBigIntLiteral(text, tokenFlags);
      break;
    case Kind::RegularExpressionLiteral:
      result = factory->newRegularExpressionLiteral(text, tokenFlags);
      break;
    case Kind::NoSubstitutionTemplateLiteral:
      result = factory->newNoSubstitutionTemplateLiteral(text, tokenFlags);
      break;
    default:
      core::fatal("Unhandled case in parseLiteralExpression");
  }
  nextToken();
  return finishNode(result, pos);
}

Node* Parser::parseIdentifierNameErrorOnUnicodeEscapeSequence() {
  if (scanner->hasUnicodeEscape() || scanner->hasExtendedUnicodeEscape()) {
    parseErrorAtCurrentToken(diag::Unicode_escape_sequence_cannot_appear_here);
  }
  return createIdentifier(tokenIsIdentifierOrKeyword(token));
}

Node* Parser::parseBindingIdentifier() { return parseBindingIdentifierWithDiagnostic(nullptr); }

Node* Parser::parseBindingIdentifierWithDiagnostic(const diag::Message* privateIdentifierDiagnosticMessage) {
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
  Node* id = createIdentifierWithDiagnostic(isBindingIdentifier(), nullptr /*diagnosticMessage*/,
                                            privateIdentifierDiagnosticMessage);
  statementHasAwaitIdentifier = saveHasAwaitIdentifier;
  return id;
}

Node* Parser::parseIdentifierName() { return parseIdentifierNameWithDiagnostic(nullptr); }

Node* Parser::parseIdentifierNameWithDiagnostic(const diag::Message* diagnosticMessage) {
  return createIdentifierWithDiagnostic(tokenIsIdentifierOrKeyword(token), diagnosticMessage, nullptr);
}

Node* Parser::parseIdentifier() { return parseIdentifierWithDiagnostic(nullptr, nullptr); }

Node* Parser::parseIdentifierWithDiagnostic(const diag::Message* diagnosticMessage,
                                            const diag::Message* privateIdentifierDiagnosticMessage) {
  return createIdentifierWithDiagnostic(isIdentifier(), diagnosticMessage, privateIdentifierDiagnosticMessage);
}

Node* Parser::createIdentifier(bool isIdentifier) {
  return createIdentifierWithDiagnostic(isIdentifier, nullptr, nullptr);
}

Node* Parser::createIdentifierWithDiagnostic(bool isIdentifier, const diag::Message* diagnosticMessage,
                                             const diag::Message* privateIdentifierDiagnosticMessage) {
  if (isIdentifier) {
    int32_t pos;
    if (scanner->hasPrecedingJSDocLeadingAsterisks()) {
      pos = scanner->tokenStart();
    } else {
      pos = nodePos();
    }
    std::string_view text = scanner->tokenValue();
    // newIdentifier interns the text before the scanner moves on.
    Node* identifier = newIdentifier(text);
    nextTokenWithoutCheck();
    return finishNode(identifier, pos);
  }
  if (token == Kind::PrivateIdentifier) {
    if (privateIdentifierDiagnosticMessage != nullptr) {
      parseErrorAtCurrentToken(*privateIdentifierDiagnosticMessage);
    } else {
      parseErrorAtCurrentToken(diag::Private_identifiers_are_not_allowed_outside_class_bodies);
    }
    return createIdentifier(true /*isIdentifier*/);
  }
  // Only for end of file because the error gets reported incorrectly on embedded script tags.
  bool reportAtCurrentPosition = token == Kind::EndOfFile;
  if (diagnosticMessage != nullptr) {
    if (reportAtCurrentPosition) {
      int32_t pos = scanner->tokenFullStart();
      parseErrorAt(pos, pos, *diagnosticMessage);
    } else {
      parseErrorAtCurrentToken(*diagnosticMessage);
    }
  } else if (isReservedWord(token)) {
    if (reportAtCurrentPosition) {
      int32_t pos = scanner->tokenFullStart();
      parseErrorAt(pos, pos, diag::Identifier_expected_0_is_a_reserved_word_that_cannot_be_used_here,
                   scanner->tokenText());
    } else {
      parseErrorAtCurrentToken(diag::Identifier_expected_0_is_a_reserved_word_that_cannot_be_used_here,
                               scanner->tokenText());
    }
  } else {
    if (reportAtCurrentPosition) {
      int32_t pos = scanner->tokenFullStart();
      parseErrorAt(pos, pos, diag::Identifier_expected);
    } else {
      parseErrorAtCurrentToken(diag::Identifier_expected);
    }
  }
  return createMissingIdentifier();
}

NodeList* Parser::newNodeList(core::TextRange loc, std::span<Node* const> nodes) {
  NodeList* list = factory->newNodeList(nodes);
  list->loc = loc;
  return list;
}

ast::ModifierList* Parser::newModifierList(core::TextRange loc, std::span<Node* const> nodes) {
  ast::ModifierList* list = factory->newModifierList(nodes);
  list->loc = loc;
  return list;
}

Node* Parser::finishNode(Node* node, int32_t pos) { return finishNodeWithEnd(node, pos, nodePos()); }

Node* Parser::finishNodeWithEnd(Node* node, int32_t pos, int32_t end) {
  node->loc = core::newTextRange(pos, end);
  node->flags |= contextFlags;
  if (hasParseError) {
    node->flags |= NodeFlags::ThisNodeHasError;
    hasParseError = false;
  }
  overrideParentInImmediateChildren(node);
  return node;
}

void Parser::overrideParentInImmediateChildren(Node* node) {
  currentParent = node;
  node->forEachChild([this](Node* n) {
    n->parent = currentParent;
    return false;
  });
  currentParent = nullptr;
}

bool Parser::nextTokenIsSlash() { return nextToken() == Kind::SlashToken; }

bool Parser::scanTypeMemberStart() {
  // Return true if we have the start of a signature member
  if (token == Kind::OpenParenToken || token == Kind::LessThanToken || token == Kind::GetKeyword ||
      token == Kind::SetKeyword) {
    return true;
  }
  bool idToken = false;
  // Eat up all modifiers, but hold on to the last one in case it is actually an identifier
  while (ast::isModifierKind(token)) {
    idToken = true;
    nextToken();
  }
  // Index signatures and computed property names are type members
  if (token == Kind::OpenBracketToken) {
    return true;
  }
  // Try to get the first property-like token following all modifiers
  if (isLiteralPropertyName()) {
    idToken = true;
    nextToken();
  }
  // If we were able to get any potential identifier, check that it is the start of a member declaration
  if (idToken) {
    return token == Kind::OpenParenToken || token == Kind::LessThanToken || token == Kind::QuestionToken ||
           token == Kind::ColonToken || token == Kind::CommaToken || canParseSemicolon();
  }
  return false;
}

bool Parser::scanClassMemberStart() {
  Kind idToken = Kind::Unknown;
  if (token == Kind::AtToken) {
    return true;
  }
  // Eat up all modifiers, but hold on to the last one in case it is actually an identifier.
  while (ast::isModifierKind(token)) {
    idToken = token;
    // If the idToken is a class modifier (protected, private, public, and static), it is certain that we are
    // starting to parse class member. This allows better error recovery
    // Example:
    //      public foo() ...     // true
    //      public @dec blah ... // true; we will then report an error later
    //      export public ...    // true; we will then report an error later
    if (ast::isClassMemberModifier(idToken)) {
      return true;
    }
    nextToken();
  }
  if (token == Kind::AsteriskToken) {
    return true;
  }
  // Try to get the first property-like token following all modifiers. This can either be an identifier or the 'get'
  // or 'set' keywords.
  if (isLiteralPropertyName()) {
    idToken = token;
    nextToken();
  }
  // Index signatures and computed properties are class members; we can parse.
  if (token == Kind::OpenBracketToken) {
    return true;
  }
  // If we were able to get any potential identifier...
  if (idToken != Kind::Unknown) {
    // If we have a non-keyword identifier, or if we have an accessor, then it's safe to parse.
    if (!ast::isKeyword(idToken) || idToken == Kind::SetKeyword || idToken == Kind::GetKeyword) {
      return true;
    }
    // If it *is* a keyword, but not an accessor, check a little farther along to see if it should actually be
    // parsed as a class member.
    switch (token) {
      case Kind::OpenParenToken:    // Method declaration
      case Kind::LessThanToken:     // Generic Method declaration
      case Kind::ExclamationToken:  // Non-null assertion on property name
      case Kind::ColonToken:        // Type Annotation for declaration
      case Kind::EqualsToken:       // Initializer for declaration
      case Kind::QuestionToken:     // Not valid, but permitted so that it gets caught later on.
        return true;
      default:
        break;
    }
    // Covers
    //  - Semicolons     (declaration termination)
    //  - Closing braces (end-of-class, must be declaration)
    //  - End-of-files   (not valid, but permitted so that it gets caught later on)
    //  - Line-breaks    (enabling *automatic semicolon insertion*)
    return canParseSemicolon();
  }
  return false;
}

bool Parser::canParseSemicolon() {
  // If there's a real semicolon, then we can always parse it out. We can parse out an optional semicolon in ASI
  // cases in the following cases.
  return token == Kind::SemicolonToken || token == Kind::CloseBraceToken || token == Kind::EndOfFile ||
         hasPrecedingLineBreak();
}

bool Parser::tryParseSemicolon() {
  if (!canParseSemicolon()) {
    return false;
  }
  if (token == Kind::SemicolonToken) {
    // consume the semicolon if it was explicitly provided.
    nextToken();
  }
  return true;
}

bool Parser::parseSemicolon() { return tryParseSemicolon() || parseExpected(Kind::SemicolonToken); }

bool Parser::isLiteralPropertyName() {
  return tokenIsIdentifierOrKeyword(token) || token == Kind::StringLiteral || token == Kind::NumericLiteral ||
         token == Kind::BigIntLiteral;
}

bool Parser::isStartOfStatement() {
  switch (token) {
    // 'catch' and 'finally' do not actually indicate that the code is part of a statement, however, we say they are
    // here so that we may gracefully parse them and error later.
    case Kind::AtToken:
    case Kind::SemicolonToken:
    case Kind::OpenBraceToken:
    case Kind::VarKeyword:
    case Kind::LetKeyword:
    case Kind::UsingKeyword:
    case Kind::FunctionKeyword:
    case Kind::ClassKeyword:
    case Kind::EnumKeyword:
    case Kind::IfKeyword:
    case Kind::DoKeyword:
    case Kind::WhileKeyword:
    case Kind::ForKeyword:
    case Kind::ContinueKeyword:
    case Kind::BreakKeyword:
    case Kind::ReturnKeyword:
    case Kind::WithKeyword:
    case Kind::SwitchKeyword:
    case Kind::ThrowKeyword:
    case Kind::TryKeyword:
    case Kind::DebuggerKeyword:
    case Kind::CatchKeyword:
    case Kind::FinallyKeyword:
      return true;
    case Kind::ImportKeyword:
      return isStartOfDeclaration() || isNextTokenOpenParenOrLessThanOrDot();
    case Kind::ConstKeyword:
    case Kind::ExportKeyword:
      return isStartOfDeclaration();
    case Kind::AsyncKeyword:
    case Kind::DeclareKeyword:
    case Kind::InterfaceKeyword:
    case Kind::ModuleKeyword:
    case Kind::NamespaceKeyword:
    case Kind::TypeKeyword:
    case Kind::GlobalKeyword:
    case Kind::DeferKeyword:
    case Kind::SourceKeyword:
      // When these don't start a declaration, they're an identifier in an expression statement
      return true;
    case Kind::AccessorKeyword:
    case Kind::PublicKeyword:
    case Kind::PrivateKeyword:
    case Kind::ProtectedKeyword:
    case Kind::StaticKeyword:
    case Kind::ReadonlyKeyword:
      // When these don't start a declaration, they may be the start of a class member if an identifier immediately
      // follows. Otherwise they're an identifier in an expression statement.
      return isStartOfDeclaration() || !lookAhead(&Parser::nextTokenIsIdentifierOrKeywordOnSameLine);
    default:
      return isStartOfExpression();
  }
}

bool Parser::isStartOfDeclaration() { return lookAhead(&Parser::scanStartOfDeclaration); }

bool Parser::scanStartOfDeclaration() {
  for (;;) {
    switch (token) {
      case Kind::VarKeyword:
      case Kind::LetKeyword:
      case Kind::ConstKeyword:
      case Kind::FunctionKeyword:
      case Kind::ClassKeyword:
      case Kind::EnumKeyword:
        return true;
      case Kind::UsingKeyword:
        return isUsingDeclaration();
      case Kind::AwaitKeyword:
        return isAwaitUsingDeclaration();
      // 'declare', 'module', 'namespace', 'interface'* and 'type' are all legal JavaScript identifiers; however, an
      // identifier cannot be followed by another identifier on the same line. This is what we count on to parse out
      // the respective declarations. For instance, we exploit this to say that
      //
      //    namespace n
      //
      // can be none other than the beginning of a namespace declaration, but need to respect that JavaScript sees
      //
      //    namespace
      //    n
      //
      // as the identifier 'namespace' on one line followed by the identifier 'n' on another. We need to look one
      // token ahead to see if it permissible to try parsing a declaration.
      //
      // *Note*: 'interface' is actually a strict mode reserved word. So while
      //
      //   "use strict"
      //   interface
      //   I {}
      //
      // could be legal, it would add complexity for very little gain.
      case Kind::InterfaceKeyword:
      case Kind::TypeKeyword:
      case Kind::DeferKeyword:
      case Kind::SourceKeyword:
        return nextTokenIsIdentifierOnSameLine();
      case Kind::ModuleKeyword:
      case Kind::NamespaceKeyword:
        return nextTokenIsIdentifierOrStringLiteralOnSameLine();
      case Kind::AbstractKeyword:
      case Kind::AccessorKeyword:
      case Kind::AsyncKeyword:
      case Kind::DeclareKeyword:
      case Kind::PrivateKeyword:
      case Kind::ProtectedKeyword:
      case Kind::PublicKeyword:
      case Kind::ReadonlyKeyword: {
        Kind previousToken = token;
        nextToken();
        // ASI takes effect for this modifier.
        if (hasPrecedingLineBreak()) {
          return false;
        }
        if (previousToken == Kind::DeclareKeyword && token == Kind::TypeKeyword) {
          // If we see 'declare type', then commit to parsing a type alias. parseTypeAliasDeclaration will report
          // Line_break_not_permitted_here if needed.
          return true;
        }
        continue;
      }
      case Kind::GlobalKeyword:
        nextToken();
        return token == Kind::OpenBraceToken || token == Kind::Identifier || token == Kind::ExportKeyword;
      case Kind::ImportKeyword:
        nextToken();
        return token == Kind::DeferKeyword || token == Kind::SourceKeyword || token == Kind::StringLiteral ||
               token == Kind::AsteriskToken || token == Kind::OpenBraceToken || tokenIsIdentifierOrKeyword(token);
      case Kind::ExportKeyword:
        nextToken();
        if (token == Kind::EqualsToken || token == Kind::AsteriskToken || token == Kind::OpenBraceToken ||
            token == Kind::DefaultKeyword || token == Kind::AsKeyword || token == Kind::AtToken) {
          return true;
        }
        if (token == Kind::TypeKeyword) {
          nextToken();
          return token == Kind::AsteriskToken || token == Kind::OpenBraceToken ||
                 (isIdentifier() && !hasPrecedingLineBreak());
        }
        continue;
      case Kind::StaticKeyword:
        nextToken();
        continue;
      default:
        break;
    }
    return false;
  }
}

bool Parser::isStartOfExpression() {
  if (isStartOfLeftHandSideExpression()) {
    return true;
  }
  switch (token) {
    case Kind::PlusToken:
    case Kind::MinusToken:
    case Kind::TildeToken:
    case Kind::ExclamationToken:
    case Kind::DeleteKeyword:
    case Kind::TypeOfKeyword:
    case Kind::VoidKeyword:
    case Kind::PlusPlusToken:
    case Kind::MinusMinusToken:
    case Kind::LessThanToken:
    case Kind::AwaitKeyword:
    case Kind::YieldKeyword:
    case Kind::PrivateIdentifier:
    case Kind::AtToken:
      // Yield/await always starts an expression. Either it is an identifier (in which case it is definitely an
      // expression). Or it's a keyword (either because we're in a generator or async function, or in strict mode
      // (or both)) and it started a yield or await expression.
      return true;
    default:
      break;
  }
  // Error tolerance. If we see the start of some binary operator, we consider that the start of an expression. That
  // way we'll parse out a missing identifier, give a good message about an identifier being missing, and then
  // consume the rest of the binary expression.
  if (isBinaryOperator()) {
    return true;
  }
  return isIdentifier();
}

bool Parser::isStartOfLeftHandSideExpression() {
  switch (token) {
    case Kind::ThisKeyword:
    case Kind::SuperKeyword:
    case Kind::NullKeyword:
    case Kind::TrueKeyword:
    case Kind::FalseKeyword:
    case Kind::NumericLiteral:
    case Kind::BigIntLiteral:
    case Kind::StringLiteral:
    case Kind::NoSubstitutionTemplateLiteral:
    case Kind::TemplateHead:
    case Kind::OpenParenToken:
    case Kind::OpenBracketToken:
    case Kind::OpenBraceToken:
    case Kind::FunctionKeyword:
    case Kind::ClassKeyword:
    case Kind::NewKeyword:
    case Kind::SlashToken:
    case Kind::SlashEqualsToken:
    case Kind::Identifier:
      return true;
    case Kind::ImportKeyword:
      return isNextTokenOpenParenOrLessThanOrDot();
    default:
      return isIdentifier();
  }
}

bool Parser::isStartOfType(bool inStartOfParameter) {
  switch (token) {
    case Kind::AnyKeyword:
    case Kind::UnknownKeyword:
    case Kind::StringKeyword:
    case Kind::NumberKeyword:
    case Kind::BigIntKeyword:
    case Kind::BooleanKeyword:
    case Kind::ReadonlyKeyword:
    case Kind::SymbolKeyword:
    case Kind::UniqueKeyword:
    case Kind::VoidKeyword:
    case Kind::UndefinedKeyword:
    case Kind::NullKeyword:
    case Kind::ThisKeyword:
    case Kind::TypeOfKeyword:
    case Kind::NeverKeyword:
    case Kind::OpenBraceToken:
    case Kind::OpenBracketToken:
    case Kind::LessThanToken:
    case Kind::BarToken:
    case Kind::AmpersandToken:
    case Kind::NewKeyword:
    case Kind::StringLiteral:
    case Kind::NumericLiteral:
    case Kind::BigIntLiteral:
    case Kind::TrueKeyword:
    case Kind::FalseKeyword:
    case Kind::ObjectKeyword:
    case Kind::AsteriskToken:
    case Kind::QuestionToken:
    case Kind::ExclamationToken:
    case Kind::DotDotDotToken:
    case Kind::InferKeyword:
    case Kind::ImportKeyword:
    case Kind::AssertsKeyword:
    case Kind::NoSubstitutionTemplateLiteral:
    case Kind::TemplateHead:
      return true;
    case Kind::FunctionKeyword:
      return !inStartOfParameter;
    case Kind::MinusToken:
      return !inStartOfParameter && lookAhead(&Parser::nextTokenIsNumericOrBigIntLiteral);
    case Kind::OpenParenToken:
      // Only consider '(' the start of a type if followed by ')', '...', an identifier, a modifier, or something
      // that starts a type. We don't want to consider things like '(1)' a type.
      return !inStartOfParameter && lookAhead(&Parser::nextIsParenthesizedOrFunctionType);
    default:
      return isIdentifier();
  }
}

bool Parser::nextTokenIsNumericOrBigIntLiteral() {
  nextToken();
  return token == Kind::NumericLiteral || token == Kind::BigIntLiteral;
}

bool Parser::nextIsParenthesizedOrFunctionType() {
  nextToken();
  return token == Kind::CloseParenToken || isStartOfParameter(false /*isJSDocParameter*/) ||
         isStartOfType(false /*inStartOfParameter*/);
}

bool Parser::isStartOfParameter(bool isJSDocParameter) {
  return token == Kind::DotDotDotToken || isBindingIdentifierOrPrivateIdentifierOrPattern() ||
         ast::isModifierKind(token) || token == Kind::AtToken ||
         isStartOfType(!isJSDocParameter /*inStartOfParameter*/);
}

bool Parser::isBindingIdentifierOrPrivateIdentifierOrPattern() {
  return token == Kind::OpenBraceToken || token == Kind::OpenBracketToken || token == Kind::PrivateIdentifier ||
         isBindingIdentifier();
}

bool Parser::isNextTokenOpenParenOrLessThanOrDot() { return lookAhead(&Parser::nextTokenIsOpenParenOrLessThanOrDot); }

bool Parser::nextTokenIsOpenParenOrLessThanOrDot() {
  switch (nextToken()) {
    case Kind::OpenParenToken:
    case Kind::LessThanToken:
    case Kind::DotToken:
      return true;
    default:
      return false;
  }
}

bool Parser::nextTokenIsIdentifierOnSameLine() {
  nextToken();
  return isIdentifier() && !hasPrecedingLineBreak();
}

bool Parser::nextTokenIsIdentifierOrStringLiteralOnSameLine() {
  nextToken();
  return (isIdentifier() || token == Kind::StringLiteral) && !hasPrecedingLineBreak();
}

// Ignore strict mode flag because we will report an error in type checker instead.
bool Parser::isIdentifier() {
  if (token == Kind::Identifier) {
    return true;
  }
  // If we have a 'yield' keyword, and we're in the [yield] context, then 'yield' is considered a keyword and is not
  // an identifier. If we have a 'await' keyword, and we're in the [Await] context, then 'await' is considered a
  // keyword and is not an identifier.
  if ((token == Kind::YieldKeyword && inYieldContext()) || (token == Kind::AwaitKeyword && inAwaitContext())) {
    return false;
  }
  return token > ast::LastReservedWord;
}

bool Parser::isBindingIdentifier() {
  // `let await`/`let yield` in [Yield] or [Await] are allowed here and disallowed in the binder.
  return token == Kind::Identifier || token > ast::LastReservedWord;
}

bool Parser::isImportAttributeName() { return tokenIsIdentifierOrKeyword(token) || token == Kind::StringLiteral; }

bool Parser::isBinaryOperator() {
  if (inDisallowInContext() && token == Kind::InKeyword) {
    return false;
  }
  return ast::getBinaryOperatorPrecedence(token) != ast::OperatorPrecedence::Invalid;
}

bool Parser::isValidHeritageClauseObjectLiteral() { return lookAhead(&Parser::nextIsValidHeritageClauseObjectLiteral); }

bool Parser::nextIsValidHeritageClauseObjectLiteral() {
  if (nextToken() == Kind::CloseBraceToken) {
    // if we see "extends {}" then only treat the {} as what we're extending (and not the class body) if we have:
    //
    //      extends {} {
    //      extends {},
    //      extends {} extends
    //      extends {} implements
    Kind next = nextToken();
    return next == Kind::CommaToken || next == Kind::OpenBraceToken || next == Kind::ExtendsKeyword ||
           next == Kind::ImplementsKeyword;
  }
  return true;
}

bool Parser::isHeritageClause() { return token == Kind::ExtendsKeyword || token == Kind::ImplementsKeyword; }

bool Parser::isHeritageClauseExtendsOrImplementsKeyword() {
  return isHeritageClause() && lookAhead(&Parser::nextIsStartOfExpression);
}

bool Parser::nextIsStartOfExpression() {
  nextToken();
  return isStartOfExpression();
}

bool Parser::isUsingDeclaration() {
  // 'using' always starts a lexical declaration if followed by an identifier. We also eagerly parse
  // |ObjectBindingPattern| so that we can report a grammar error during check. We don't parse out
  // |ArrayBindingPattern| since it potentially conflicts with element access (i.e., `using[x]`).
  return lookAhead(
      [this] { return nextTokenIsBindingIdentifierOrStartOfDestructuringOnSameLine(false /*disallowOf*/); });
}

bool Parser::nextTokenIsEqualsOrSemicolonOrColonToken() {
  nextToken();
  return token == Kind::EqualsToken || token == Kind::SemicolonToken || token == Kind::ColonToken;
}

bool Parser::nextTokenIsBindingIdentifierOrStartOfDestructuringOnSameLine(bool disallowOf) {
  nextToken();
  if (disallowOf && token == Kind::OfKeyword) {
    return lookAhead(&Parser::nextTokenIsEqualsOrSemicolonOrColonToken);
  }
  return (isBindingIdentifier() || token == Kind::OpenBraceToken) && !hasPrecedingLineBreak();
}

bool Parser::nextTokenIsBindingIdentifierOrStartOfDestructuringOnSameLineDisallowOf() {
  return nextTokenIsBindingIdentifierOrStartOfDestructuringOnSameLine(true /*disallowOf*/);
}

bool Parser::isAwaitUsingDeclaration() {
  return lookAhead(&Parser::nextIsUsingKeywordThenBindingIdentifierOrStartOfObjectDestructuringOnSameLine);
}

bool Parser::nextIsUsingKeywordThenBindingIdentifierOrStartOfObjectDestructuringOnSameLine() {
  return nextToken() == Kind::UsingKeyword &&
         nextTokenIsBindingIdentifierOrStartOfDestructuringOnSameLine(false /*disallowOf*/);
}

bool Parser::nextTokenIsTokenStringLiteral() { return nextToken() == Kind::StringLiteral; }

void Parser::setContextFlags(NodeFlags flags, bool value) {
  if (value) {
    contextFlags |= flags;
  } else {
    contextFlags &= ~flags;
  }
}

// doInContext is a template in parser.hpp.

bool Parser::inYieldContext() { return core::hasFlag(contextFlags, NodeFlags::YieldContext); }

bool Parser::inDisallowInContext() { return core::hasFlag(contextFlags, NodeFlags::DisallowInContext); }

bool Parser::inDisallowConditionalTypesContext() {
  return core::hasFlag(contextFlags, NodeFlags::DisallowConditionalTypesContext);
}

bool Parser::inDecoratorContext() { return core::hasFlag(contextFlags, NodeFlags::DecoratorContext); }

bool Parser::inAwaitContext() { return core::hasFlag(contextFlags, NodeFlags::AwaitContext); }

core::TextRange Parser::skipRangeTrivia(core::TextRange textRange) {
  return core::newTextRange(scanner::skipTrivia(sourceText, textRange.pos()), textRange.end());
}

bool isReservedWord(Kind token) { return ast::FirstReservedWord <= token && token <= ast::LastReservedWord; }

std::vector<ast::DiagnosticPtr> attachFileToDiagnostics(const std::vector<ast::DiagnosticPtr>& diagnostics,
                                                        ast::SourceFile* file) {
  for (const ast::DiagnosticPtr& d : diagnostics) {
    d->setFile(file);
    for (const ast::DiagnosticPtr& r : d->relatedInformation()) {
      r->setFile(file);
    }
  }
  return diagnostics;
}

}  // namespace tspp::parser

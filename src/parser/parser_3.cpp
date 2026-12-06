// Port of tsc/internal/parser/parser.go, part 3: functions, classes and class members.

#include <algorithm>

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "scanner/scanner.hpp"

namespace tspp::parser {

namespace diag = diagnostics;
using ast::ModifierFlags;
using ast::NodeFlags;

Node* Parser::parseFunctionDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  parseExpected(Kind::FunctionKeyword);
  Node* asteriskToken = parseOptionalToken(Kind::AsteriskToken);
  // We don't parse the name here in await context, instead we will report a grammar error in the checker.
  Node* name = nullptr;
  if (modifiers == nullptr || !core::hasFlag(modifiers->modifierFlags, ModifierFlags::Default) ||
      isBindingIdentifier()) {
    name = parseBindingIdentifier();
  }
  ParseFlags signatureFlags =
      (asteriskToken != nullptr ? ParseFlags::Yield : ParseFlags::None) |
      (modifiers != nullptr && core::hasFlag(modifiers->modifierFlags, ModifierFlags::Async) ? ParseFlags::Await
                                                                                             : ParseFlags::None);
  NodeList* typeParameters = parseTypeParameters();
  NodeFlags saveContextFlags = contextFlags;
  if (modifiers != nullptr && core::hasFlag(modifiers->modifierFlags, ModifierFlags::Export)) {
    setContextFlags(NodeFlags::AwaitContext, true);
  }
  NodeList* parameters = parseParameters(signatureFlags);
  Node* returnType = parseReturnType(Kind::ColonToken, false /*isType*/);
  Node* body = parseFunctionBlockOrSemicolon(signatureFlags, &diag::X_or_expected);
  contextFlags = saveContextFlags;
  Node* result = finishNode(factory->newFunctionDeclaration(modifiers, asteriskToken, name, typeParameters, parameters,
                                                            returnType, nullptr /*fullSignature*/, body),
                            pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  return result;
}

Node* Parser::parseClassDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  return parseClassDeclarationOrExpression(pos, jsdoc, modifiers, Kind::ClassDeclaration);
}

Node* Parser::parseClassExpression() {
  int32_t pos = nodePos();
  return parseClassDeclarationOrExpression(pos, jsdocScannerInfo(), nullptr /*modifiers*/, Kind::ClassExpression);
}

Node* Parser::parseClassDeclarationOrExpression(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers,
                                                Kind kind) {
  NodeFlags saveContextFlags = contextFlags;
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
  parseExpected(Kind::ClassKeyword);
  // We don't parse the name here in await context, instead we will report a grammar error in the checker.
  Node* name = parseNameOfClassDeclarationOrExpression();
  NodeList* typeParameters = parseTypeParameters();
  if (modifiers != nullptr && (parsingContexts & (1 << PCSourceElements)) != 0 &&
      (parsingContexts & ((1 << PCBlockStatements) | (1 << PCSwitchClauseStatements))) == 0 &&
      std::any_of(modifiers->nodes.begin(), modifiers->nodes.end(), isExportModifier)) {
    setContextFlags(NodeFlags::AwaitContext, true /*value*/);
  }
  NodeList* heritageClauses = parseHeritageClauses(false /*isInterface*/);
  NodeList* members;
  if (parseExpected(Kind::OpenBraceToken)) {
    // ClassTail[Yield,Await] : (Modified) See 14.5
    //      ClassHeritage[?Yield,?Await]opt { ClassBody[?Yield,?Await]opt }
    members = parseList(PCClassMembers, [this] { return parseClassElement(); });
    parseExpected(Kind::CloseBraceToken);
  } else {
    members = createMissingList();
  }
  contextFlags = saveContextFlags;
  Node* result;
  if (modifiers != nullptr && core::hasFlag(ast::modifiersToFlags(modifiers->nodes), ModifierFlags::Ambient)) {
    statementHasAwaitIdentifier = saveHasAwaitIdentifier;
  }
  if (kind == Kind::ClassDeclaration) {
    result = factory->newClassDeclaration(modifiers, name, typeParameters, heritageClauses, members);
  } else {
    result = factory->newClassExpression(modifiers, name, typeParameters, heritageClauses, members);
  }
  finishNode(result, pos);
  withJSDoc(result, jsdoc);
  if (core::hasFlag(result->flags, NodeFlags::JavaScriptFile)) {
    checkJSSyntax(result);
    if (heritageClauses != nullptr) {
      for (Node* clause : heritageClauses->nodes) {
        if (clause->asHeritageClause()->token == Kind::ExtendsKeyword) {
          for (Node* expr : clause->asHeritageClause()->types->nodes) {
            checkJSSyntax(expr);
          }
        }
      }
    }
  }
  return result;
}

Node* Parser::parseNameOfClassDeclarationOrExpression() {
  // implements is a future reserved word so 'class implements' might mean either
  // - class expression with omitted name, 'implements' starts heritage clause
  // - class with name 'implements'
  // 'isImplementsClause' helps to disambiguate between these two cases
  if (isBindingIdentifier() && !isImplementsClause()) {
    bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
    Node* id = createIdentifier(isBindingIdentifier());
    statementHasAwaitIdentifier = saveHasAwaitIdentifier;
    return id;
  }
  return nullptr;
}

bool Parser::isImplementsClause() {
  return token == Kind::ImplementsKeyword && lookAhead(&Parser::nextTokenIsIdentifierOrKeyword);
}

bool isExportModifier(Node* modifier) { return modifier->kind == Kind::ExportKeyword; }

bool isAsyncModifier(Node* modifier) { return modifier->kind == Kind::AsyncKeyword; }

NodeList* Parser::parseHeritageClauses(bool isInterface) {
  // ClassTail[Yield,Await] : (Modified) See 14.5
  //      ClassHeritage[?Yield,?Await]opt { ClassBody[?Yield,?Await]opt }
  if (isHeritageClause()) {
    return parseList(PCHeritageClauses, [this, isInterface] { return parseHeritageClause(isInterface); });
  }
  return nullptr;
}

Node* Parser::parseHeritageClause(bool isInterface) {
  int32_t pos = nodePos();
  Kind kind = token;
  nextToken();
  NodeList* types;
  if (isTypeHeritageClause(isInterface, kind)) {
    types = parseDelimitedList(PCHeritageClauseElement, [this] { return parseTypeHeritageClauseElement(); });
  } else {
    types = parseDelimitedList(PCHeritageClauseElement, [this] { return parseExpressionWithTypeArguments(); });
  }
  return checkJSSyntax(finishNode(factory->newHeritageClause(kind, types), pos));
}

bool isTypeHeritageClause(bool isInterface, Kind token) {
  return (isInterface && token == Kind::ExtendsKeyword) || (!isInterface && token == Kind::ImplementsKeyword);
}

Node* Parser::parseTypeHeritageClauseElement() {
  int32_t pos = nodePos();
  ast::ExpressionWithTypeArguments* expressionWithTypeArguments =
      parseExpressionWithTypeArguments()->asExpressionWithTypeArguments();
  if (!isValidHeritageTypeReferenceExpression(expressionWithTypeArguments->expression)) {
    return expressionWithTypeArguments;
  }
  Node* typeName = convertEntityNameExpressionToEntityName(expressionWithTypeArguments->expression);
  return finishNode(factory->newTypeReferenceNode(typeName, expressionWithTypeArguments->typeArguments), pos);
}

bool isValidHeritageTypeReferenceExpression(Node* node) {
  if (ast::isIdentifier(node)) {
    return ast::nodeIsPresent(node);
  }
  return ast::isPropertyAccessExpression(node) && !ast::isOptionalChain(node) && ast::nodeIsPresent(node->name()) &&
         isValidHeritageTypeReferenceExpression(node->expression());
}

Node* Parser::convertEntityNameExpressionToEntityName(Node* node) {
  if (ast::isIdentifier(node)) {
    return node;
  }
  ast::PropertyAccessExpression* propertyAccess = node->asPropertyAccessExpression();
  Node* left = convertEntityNameExpressionToEntityName(propertyAccess->expression);
  Node* result = factory->newQualifiedName(left, propertyAccess->name());
  return finishNodeWithEnd(result, node->pos(), node->end());
}

Node* Parser::parseExpressionWithTypeArguments() {
  int32_t pos = nodePos();
  Node* expression = parseLeftHandSideExpressionOrHigher();
  if (ast::isExpressionWithTypeArguments(expression)) {
    return expression;
  }
  NodeList* typeArguments = parseTypeArguments();
  return finishNode(factory->newExpressionWithTypeArguments(expression, typeArguments), pos);
}

Node* Parser::parseClassElement() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  if (token == Kind::SemicolonToken) {
    nextToken();
    Node* result = finishNode(factory->newSemicolonClassElement(), pos);
    withJSDoc(result, jsdoc);
    return result;
  }
  ast::ModifierList* modifiers = parseModifiersEx(true /*allowDecorators*/, true /*permitConstAsModifier*/,
                                                  true /*stopOnStartOfClassStaticBlock*/);
  if (token == Kind::StaticKeyword && lookAhead(&Parser::nextTokenIsOpenBrace)) {
    return parseClassStaticBlockDeclaration(pos, jsdoc, modifiers);
  }
  if (parseContextualModifier(Kind::GetKeyword)) {
    return parseAccessorDeclaration(pos, jsdoc, modifiers, Kind::GetAccessor, ParseFlags::None);
  }
  if (parseContextualModifier(Kind::SetKeyword)) {
    return parseAccessorDeclaration(pos, jsdoc, modifiers, Kind::SetAccessor, ParseFlags::None);
  }
  if (token == Kind::ConstructorKeyword || token == Kind::StringLiteral) {
    Node* constructorDeclaration = tryParseConstructorDeclaration(pos, jsdoc, modifiers);
    if (constructorDeclaration != nullptr) {
      return constructorDeclaration;
    }
  }
  if (isIndexSignature()) {
    return checkJSSyntax(parseIndexSignatureDeclaration(pos, jsdoc, modifiers));
  }
  // It is very important that we check this *after* checking indexers because the [ token can start an index
  // signature or a computed property name
  if (tokenIsIdentifierOrKeyword(token) || token == Kind::StringLiteral || token == Kind::NumericLiteral ||
      token == Kind::BigIntLiteral || token == Kind::AsteriskToken || token == Kind::OpenBracketToken) {
    bool isAmbient =
        modifiers != nullptr && std::any_of(modifiers->nodes.begin(), modifiers->nodes.end(), isDeclareModifier);
    if (isAmbient) {
      for (Node* m : modifiers->nodes) {
        m->flags |= NodeFlags::Ambient;
      }
      NodeFlags saveContextFlags = contextFlags;
      setContextFlags(NodeFlags::Ambient, true);
      Node* result = parsePropertyOrMethodDeclaration(pos, jsdoc, modifiers);
      contextFlags = saveContextFlags;
      return result;
    }
    return parsePropertyOrMethodDeclaration(pos, jsdoc, modifiers);
  }
  if (modifiers != nullptr) {
    // treat this as a property declaration with a missing name.
    parseErrorAt(nodePos(), nodePos(), diag::Declaration_expected);
    Node* name = createMissingIdentifier();
    return parsePropertyDeclaration(pos, jsdoc, modifiers, name, nullptr /*questionToken*/);
  }
  // 'isClassMemberStart' should have hinted not to attempt parsing.
  core::fatal("Should not have attempted to parse class member declaration.");
}

Node* Parser::parseClassStaticBlockDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  parseExpectedToken(Kind::StaticKeyword);
  Node* body = parseClassStaticBlockBody();
  Node* result = finishNode(factory->newClassStaticBlockDeclaration(modifiers, body), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseClassStaticBlockBody() {
  NodeFlags saveContextFlags = contextFlags;
  setContextFlags(NodeFlags::YieldContext, false);
  setContextFlags(NodeFlags::AwaitContext, true);
  Node* body = parseBlock(false /*ignoreMissingOpenBrace*/, nullptr /*diagnosticMessage*/);
  contextFlags = saveContextFlags;
  return body;
}

Node* Parser::tryParseConstructorDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  ParserState state = mark();
  if (token == Kind::ConstructorKeyword || (token == Kind::StringLiteral && scanner->tokenValue() == "constructor" &&
                                            lookAhead(&Parser::nextTokenIsOpenParen))) {
    nextToken();
    NodeList* typeParameters = parseTypeParameters();
    NodeList* parameters = parseParameters(ParseFlags::None);
    Node* returnType = parseReturnType(Kind::ColonToken, false /*isType*/);
    Node* body = parseFunctionBlockOrSemicolon(ParseFlags::None, &diag::X_or_expected);
    Node* result = finishNode(factory->newConstructorDeclaration(modifiers, typeParameters, parameters, returnType,
                                                                 nullptr /*fullSignature*/, body),
                              pos);
    withJSDoc(result, jsdoc);
    checkJSSyntax(result);
    return result;
  }
  rewind(std::move(state));
  return nullptr;
}

bool Parser::nextTokenIsOpenParen() { return nextToken() == Kind::OpenParenToken; }

Node* Parser::parsePropertyOrMethodDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  Node* asteriskToken = parseOptionalToken(Kind::AsteriskToken);
  Node* name = parsePropertyName();
  // Note: this is not legal as per the grammar. But we allow it in the parser and report an error in the grammar
  // checker.
  Node* questionToken = parseOptionalToken(Kind::QuestionToken);
  if (asteriskToken != nullptr || token == Kind::OpenParenToken || token == Kind::LessThanToken) {
    return parseMethodDeclaration(pos, jsdoc, modifiers, asteriskToken, name, questionToken, &diag::X_or_expected);
  }
  return parsePropertyDeclaration(pos, jsdoc, modifiers, name, questionToken);
}

Node* Parser::parseMethodDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers,
                                     Node* asteriskToken, Node* name, Node* questionToken,
                                     const diag::Message* diagnosticMessage) {
  ParseFlags signatureFlags = (asteriskToken != nullptr ? ParseFlags::Yield : ParseFlags::None) |
                              (modifierListHasAsync(modifiers) ? ParseFlags::Await : ParseFlags::None);
  NodeList* typeParameters = parseTypeParameters();
  NodeList* parameters = parseParameters(signatureFlags);
  Node* typeNode = parseReturnType(Kind::ColonToken, false /*isType*/);
  Node* body = parseFunctionBlockOrSemicolon(signatureFlags, diagnosticMessage);
  Node* result = finishNode(factory->newMethodDeclaration(modifiers, asteriskToken, name, questionToken, typeParameters,
                                                          parameters, typeNode, nullptr /*fullSignature*/, body),
                            pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  return result;
}

bool modifierListHasAsync(ast::ModifierList* modifiers) {
  return modifiers != nullptr && std::any_of(modifiers->nodes.begin(), modifiers->nodes.end(), isAsyncModifier);
}

Node* Parser::parsePropertyDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers, Node* name,
                                       Node* questionToken) {
  Node* postfixToken = questionToken;
  if (postfixToken == nullptr && !hasPrecedingLineBreak()) {
    postfixToken = parseOptionalToken(Kind::ExclamationToken);
  }
  Node* typeNode = parseTypeAnnotation();
  Node* initializer = doInContext(NodeFlags::YieldContext | NodeFlags::AwaitContext | NodeFlags::DisallowInContext,
                                  false, [this] { return parseInitializer(); });
  parseSemicolonAfterPropertyName(name, typeNode, initializer);
  Node* result = finishNode(factory->newPropertyDeclaration(modifiers, name, postfixToken, typeNode, initializer), pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  return result;
}

void Parser::parseSemicolonAfterPropertyName(Node* name, Node* typeNode, Node* initializer) {
  if (token == Kind::AtToken && !hasPrecedingLineBreak()) {
    parseErrorAtCurrentToken(diag::Decorators_must_precede_the_name_and_all_keywords_of_property_declarations);
    return;
  }
  if (token == Kind::OpenParenToken) {
    parseErrorAtCurrentToken(diag::Cannot_start_a_function_call_in_a_type_annotation);
    nextToken();
    return;
  }
  if (typeNode != nullptr && !canParseSemicolon()) {
    if (initializer != nullptr) {
      parseErrorAtCurrentToken(diag::X_0_expected, scanner::tokenToString(Kind::SemicolonToken));
    } else {
      parseErrorAtCurrentToken(diag::Expected_for_property_initializer);
    }
    return;
  }
  if (tryParseSemicolon()) {
    return;
  }
  if (initializer != nullptr) {
    parseErrorAtCurrentToken(diag::X_0_expected, scanner::tokenToString(Kind::SemicolonToken));
    return;
  }
  parseErrorForMissingSemicolonAfter(name);
}

}  // namespace tspp::parser

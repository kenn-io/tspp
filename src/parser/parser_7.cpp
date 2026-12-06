// Port of tsc/internal/parser/parser.go, part 7: import attributes, type queries, mapped types, type members,
// type parameters, parameters, return types and accessors.

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "scanner/scanner.hpp"

namespace tspp::parser {

namespace diag = diagnostics;
using ast::NodeFlags;

Node* Parser::parseImportAttribute() {
  int32_t pos = nodePos();
  Node* name = nullptr;
  if (tokenIsIdentifierOrKeyword(token)) {
    name = parseIdentifierName();
  } else if (token == Kind::StringLiteral) {
    name = parseLiteralExpression();
  }
  if (name != nullptr) {
    parseExpected(Kind::ColonToken);
  } else {
    parseErrorAtCurrentToken(diag::Identifier_or_string_literal_expected);
  }
  Node* value = parseAssignmentExpressionOrHigher();
  return finishNode(factory->newImportAttribute(name, value), pos);
}

Node* Parser::parseImportAttributes(Kind attributesToken, bool skipKeyword) {
  int32_t pos = nodePos();
  if (!skipKeyword) {
    parseExpected(attributesToken);
  }
  NodeList* elements;
  bool multiLine = false;
  int32_t openBracePosition = scanner->tokenStart();
  if (parseExpected(Kind::OpenBraceToken)) {
    multiLine = hasPrecedingLineBreak();
    elements = parseDelimitedList(PCImportAttributes, [this] { return parseImportAttribute(); });
    if (!parseExpected(Kind::CloseBraceToken)) {
      if (!diagnostics.empty()) {
        const ast::DiagnosticPtr& lastDiagnostic = diagnostics.back();
        if (lastDiagnostic->code() == diag::X_0_expected.code) {
          ast::DiagnosticPtr related =
              ast::newDiagnostic(nullptr, core::newTextRange(openBracePosition, openBracePosition),
                                 diag::The_parser_expected_to_find_a_1_to_match_the_0_token_here, {"{", "}"});
          lastDiagnostic->addRelatedInfo(related);
        }
      }
    }
  } else {
    elements = parseEmptyNodeList();
  }
  return finishNode(factory->newImportAttributes(attributesToken, elements, multiLine), pos);
}

Node* Parser::parseTypeQuery() {
  int32_t pos = nodePos();
  parseExpected(Kind::TypeOfKeyword);
  Node* entityName = parseEntityName(true /*allowReservedWords*/, true /*allowPrivateName*/, nullptr);
  // Make sure we perform ASI to prevent parsing the next line's type arguments as part of an instantiation
  // expression
  NodeList* typeArguments = nullptr;
  if (!hasPrecedingLineBreak()) {
    typeArguments = parseTypeArguments();
  }
  return finishNode(factory->newTypeQueryNode(entityName, typeArguments), pos);
}

bool Parser::nextIsStartOfMappedType() {
  nextToken();
  if (token == Kind::PlusToken || token == Kind::MinusToken) {
    return nextToken() == Kind::ReadonlyKeyword;
  }
  if (token == Kind::ReadonlyKeyword) {
    nextToken();
  }
  return token == Kind::OpenBracketToken && nextTokenIsIdentifier() && nextToken() == Kind::InKeyword;
}

Node* Parser::parseMappedType() {
  int32_t pos = nodePos();
  parseExpected(Kind::OpenBraceToken);
  Node* readonlyToken = nullptr;  // ReadonlyKeyword | PlusToken | MinusToken
  if (token == Kind::ReadonlyKeyword || token == Kind::PlusToken || token == Kind::MinusToken) {
    readonlyToken = parseTokenNode();
    if (readonlyToken->kind != Kind::ReadonlyKeyword) {
      parseExpected(Kind::ReadonlyKeyword);
    }
  }
  parseExpected(Kind::OpenBracketToken);
  Node* typeParameter = parseMappedTypeParameter();
  Node* nameType = nullptr;
  if (parseOptional(Kind::AsKeyword)) {
    nameType = parseType();
  }
  parseExpected(Kind::CloseBracketToken);
  Node* questionToken = nullptr;  // QuestionToken | PlusToken | MinusToken
  if (token == Kind::QuestionToken || token == Kind::PlusToken || token == Kind::MinusToken) {
    questionToken = parseTokenNode();
    if (questionToken->kind != Kind::QuestionToken) {
      parseExpected(Kind::QuestionToken);
    }
  }
  Node* typeNode = parseTypeAnnotation();
  parseSemicolon();
  NodeList* members = parseList(PCTypeMembers, [this] { return parseTypeMember(); });
  parseExpected(Kind::CloseBraceToken);
  return finishNode(
      factory->newMappedTypeNode(readonlyToken, typeParameter, nameType, questionToken, typeNode, members), pos);
}

Node* Parser::parseMappedTypeParameter() {
  int32_t pos = nodePos();
  Node* name = parseIdentifierName();
  parseExpected(Kind::InKeyword);
  Node* typeNode = parseType();
  return finishNode(factory->newTypeParameterDeclaration(nullptr /*modifiers*/, name, typeNode, nullptr /*expression*/,
                                                         nullptr /*defaultType*/),
                    pos);
}

Node* Parser::parseTypeMember() {
  if (token == Kind::OpenParenToken || token == Kind::LessThanToken) {
    return parseSignatureMember(Kind::CallSignature);
  }
  if (token == Kind::NewKeyword && lookAhead(&Parser::nextTokenIsOpenParenOrLessThan)) {
    return parseSignatureMember(Kind::ConstructSignature);
  }
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  ast::ModifierList* modifiers = parseModifiers();
  if (parseContextualModifier(Kind::GetKeyword)) {
    return parseAccessorDeclaration(pos, jsdoc, modifiers, Kind::GetAccessor, ParseFlags::Type);
  }
  if (parseContextualModifier(Kind::SetKeyword)) {
    return parseAccessorDeclaration(pos, jsdoc, modifiers, Kind::SetAccessor, ParseFlags::Type);
  }
  if (isIndexSignature()) {
    return parseIndexSignatureDeclaration(pos, jsdoc, modifiers);
  }
  return parsePropertyOrMethodSignature(pos, jsdoc, modifiers);
}

bool Parser::nextTokenIsOpenParenOrLessThan() {
  nextToken();
  return token == Kind::OpenParenToken || token == Kind::LessThanToken;
}

Node* Parser::parseSignatureMember(Kind kind) {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  if (kind == Kind::ConstructSignature) {
    parseExpected(Kind::NewKeyword);
  }
  NodeList* typeParameters = parseTypeParameters();
  NodeList* parameters = parseParameters(ParseFlags::Type);
  Node* typeNode = parseReturnType(Kind::ColonToken /*isType*/, true);
  parseTypeMemberSemicolon();
  Node* result;
  if (kind == Kind::CallSignature) {
    result = factory->newCallSignatureDeclaration(typeParameters, parameters, typeNode);
  } else {
    result = factory->newConstructSignatureDeclaration(typeParameters, parameters, typeNode);
  }
  finishNode(result, pos);
  withJSDoc(result, jsdoc);
  return result;
}

NodeList* Parser::parseTypeParameters() {
  if (token == Kind::LessThanToken) {
    return parseBracketedList(
        PCTypeParameters, [this] { return parseTypeParameter(); }, Kind::LessThanToken, Kind::GreaterThanToken);
  }
  return nullptr;
}

Node* Parser::parseTypeParameter() {
  int32_t pos = nodePos();
  ast::ModifierList* modifiers = parseModifiersEx(false /*allowDecorators*/, true /*permitConstAsModifier*/,
                                                  false /*stopOnStartOfClassStaticBlock*/);
  Node* name = parseIdentifier();
  Node* constraint = nullptr;
  Node* expression = nullptr;
  if (parseOptional(Kind::ExtendsKeyword)) {
    // It's not uncommon for people to write improper constraints to a generic. If the user writes a constraint that
    // is an expression and not an actual type, then parse it out as an expression (so we can recover well), but
    // report that a type is needed instead.
    if (isStartOfType(false /*inStartOfParameter*/) || !isStartOfExpression()) {
      constraint = parseType();
    } else {
      // It was not a type, and it looked like an expression. Parse out an expression here so we recover well. Note:
      // it is important that we call parseUnaryExpression and not parseExpression here. If the user has:
      //
      //      <T extends "">
      //
      // We do *not* want to consume the `>` as we're consuming the expression for "".
      expression = parseUnaryExpressionOrHigher();
    }
  }
  Node* defaultType = nullptr;
  if (parseOptional(Kind::EqualsToken)) {
    defaultType = parseType();
  }
  Node* result = factory->newTypeParameterDeclaration(modifiers, name, constraint, expression, defaultType);
  return finishNode(result, pos);
}

NodeList* Parser::parseParameters(ParseFlags flags) {
  // FormalParameters [Yield,Await]: (modified)
  //      [empty]
  //      FormalParameterList[?Yield,Await]
  //
  // FormalParameter[Yield,Await]: (modified)
  //      BindingElement[?Yield,Await]
  //
  // BindingElement [Yield,Await]: (modified)
  //      SingleNameBinding[?Yield,?Await]
  //      BindingPattern[?Yield,?Await]Initializer [In, ?Yield,?Await] opt
  //
  // SingleNameBinding [Yield,Await]:
  //      BindingIdentifier[?Yield,?Await]Initializer [In, ?Yield,?Await] opt
  if (parseExpected(Kind::OpenParenToken)) {
    NodeList* parameters = parseParametersWorker(flags, true /*allowAmbiguity*/);
    parseExpected(Kind::CloseParenToken);
    return parameters;
  }
  return createMissingList();
}

NodeList* Parser::parseParametersWorker(ParseFlags flags, bool allowAmbiguity) {
  // See parseParameters for the grammar.
  bool inAwaitContext = core::hasFlag(contextFlags, NodeFlags::AwaitContext);
  NodeFlags saveContextFlags = contextFlags;
  setContextFlags(NodeFlags::YieldContext, core::hasFlag(flags, ParseFlags::Yield));
  setContextFlags(NodeFlags::AwaitContext, core::hasFlag(flags, ParseFlags::Await));
  NodeList* parameters = parseDelimitedList(PCParameters, [this, inAwaitContext, allowAmbiguity, flags]() -> Node* {
    Node* parameter = parseParameterEx(inAwaitContext, allowAmbiguity);
    if (parameter != nullptr && !core::hasFlag(flags, ParseFlags::Type)) {
      checkJSSyntax(parameter);
    }
    return parameter;
  });
  contextFlags = saveContextFlags;
  return parameters;
}

Node* Parser::parseParameter() { return parseParameterEx(false /*inOuterAwaitContext*/, true /*allowAmbiguity*/); }

Node* Parser::parseParameterEx(bool inOuterAwaitContext, bool allowAmbiguity) {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  // FormalParameter [Yield,Await]:
  //      BindingElement[?Yield,?Await]
  // Decorators are parsed in the outer [Await] context, the rest of the parameter is parsed in the function's
  // [Await] context.
  NodeFlags saveContextFlags = contextFlags;
  setContextFlags(NodeFlags::AwaitContext, inOuterAwaitContext);
  ast::ModifierList* modifiers = parseModifiersEx(true /*allowDecorators*/, false /*permitConstAsModifier*/,
                                                  false /*stopOnStartOfClassStaticBlock*/);
  contextFlags = saveContextFlags;
  if (token == Kind::ThisKeyword) {
    Node* name = createIdentifier(true /*isIdentifier*/);
    Node* type = parseTypeAnnotation();
    Node* result = factory->newParameterDeclaration(modifiers, nullptr /*dotDotDotToken*/, name,
                                                    nullptr /*questionToken*/, type, nullptr /*initializer*/);
    if (modifiers != nullptr) {
      parseErrorAtRange(modifiers->nodes[0]->loc,
                        diag::Neither_decorators_nor_modifiers_may_be_applied_to_this_parameters, {});
    }
    withJSDoc(finishNode(result, pos), jsdoc);
    return result;
  }
  Node* dotDotDotToken = parseOptionalToken(Kind::DotDotDotToken);
  if (!allowAmbiguity && !isParameterNameStart()) {
    return nullptr;
  }
  Node* name = parseNameOfParameter(modifiers);
  Node* questionToken = parseOptionalToken(Kind::QuestionToken);
  Node* type = parseTypeAnnotation();
  Node* initializer = parseInitializer();
  Node* result = factory->newParameterDeclaration(modifiers, dotDotDotToken, name, questionToken, type, initializer);
  withJSDoc(finishNode(result, pos), jsdoc);
  return result;
}

bool Parser::isParameterNameStart() {
  // Be permissive about await and yield by calling isBindingIdentifier instead of isIdentifier; disallowing them
  // during a speculative parse leads to many more follow-on errors than allowing the function to parse then later
  // complaining about the use of the keywords.
  return isBindingIdentifier() || token == Kind::OpenBracketToken || token == Kind::OpenBraceToken;
}

Node* Parser::parseNameOfParameter(ast::ModifierList* modifiers) {
  // FormalParameter [Yield,Await]:
  //      BindingElement[?Yield,?Await]
  Node* name = parseIdentifierOrPatternWithDiagnostic(&diag::Private_identifiers_cannot_be_used_as_parameters);
  if (name->loc.len() == 0 && modifiers == nullptr && ast::isModifierKind(token)) {
    // in cases like
    // 'use strict'
    // function foo(static)
    // isParameter('static') == true, because of isModifier('static') however 'static' is not a legal identifier in
    // a strict mode. so result of this function will be Parameter (flags = 0, name = missing, type = undefined,
    // initializer = undefined) and current token will not change => parsing of the enclosing parameter list will
    // last till the end of time (or OOM) to avoid this we'll advance cursor to the next token.
    nextToken();
  }
  return name;
}

Node* Parser::parseReturnType(Kind returnToken, bool isType) {
  if (shouldParseReturnType(returnToken, isType)) {
    return doInContext(NodeFlags::DisallowConditionalTypesContext, false,
                       [this] { return parseTypeOrTypePredicate(); });
  }
  return nullptr;
}

bool Parser::shouldParseReturnType(Kind returnToken, bool isType) {
  if (returnToken == Kind::EqualsGreaterThanToken) {
    parseExpected(returnToken);
    return true;
  }
  if (parseOptional(Kind::ColonToken)) {
    return true;
  }
  if (isType && token == Kind::EqualsGreaterThanToken) {
    // This is easy to get backward, especially in type contexts, so parse the type anyway
    parseErrorAtCurrentToken(diag::X_0_expected, scanner::tokenToString(Kind::ColonToken));
    nextToken();
    return true;
  }
  return false;
}

Node* Parser::parseTypeOrTypePredicate() {
  if (isIdentifier()) {
    ParserState state = mark();
    int32_t pos = nodePos();
    Node* id = parseIdentifier();
    if (token == Kind::IsKeyword && !hasPrecedingLineBreak()) {
      nextToken();
      Node* type = parseType();
      return finishNode(factory->newTypePredicateNode(nullptr /*assertsModifier*/, id, type), pos);
    }
    rewind(std::move(state));
  }
  return parseType();
}

void Parser::parseTypeMemberSemicolon() {
  // We allow type members to be separated by commas or (possibly ASI) semicolons. First check if it was a comma. If
  // so, we're done with the member.
  if (parseOptional(Kind::CommaToken)) {
    return;
  }
  // Didn't have a comma. We must have a (possible ASI) semicolon.
  parseSemicolon();
}

Node* Parser::parseAccessorDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers, Kind kind,
                                       ParseFlags flags) {
  Node* name = parsePropertyName();
  NodeList* typeParameters = parseTypeParameters();
  NodeList* parameters = parseParameters(ParseFlags::None);
  Node* returnType = parseReturnType(Kind::ColonToken, false /*isType*/);
  Node* body = parseFunctionBlockOrSemicolon(flags, nullptr /*diagnosticMessage*/);
  Node* result;
  // Keep track of `typeParameters` (for both) and `type` (for setters) if they were parsed those indicate grammar
  // errors
  if (kind == Kind::GetAccessor) {
    result = factory->newGetAccessorDeclaration(modifiers, name, typeParameters, parameters, returnType,
                                                nullptr /*fullSignature*/, body);
  } else {
    result = factory->newSetAccessorDeclaration(modifiers, name, typeParameters, parameters, returnType,
                                                nullptr /*fullSignature*/, body);
  }
  withJSDoc(finishNode(result, pos), jsdoc);
  if (!core::hasFlag(flags, ParseFlags::Type)) {
    checkJSSyntax(result);
  }
  return result;
}

Node* Parser::parsePropertyName() {
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
  Node* prop = parsePropertyNameWorker(true /*allowComputedPropertyNames*/);
  statementHasAwaitIdentifier = saveHasAwaitIdentifier;
  return prop;
}

Node* Parser::parsePropertyNameWorker(bool allowComputedPropertyNames) {
  if (token == Kind::StringLiteral || token == Kind::NumericLiteral || token == Kind::BigIntLiteral) {
    return parseLiteralExpression();
  }
  if (allowComputedPropertyNames && token == Kind::OpenBracketToken) {
    return parseComputedPropertyName();
  }
  if (token == Kind::PrivateIdentifier) {
    return parsePrivateIdentifier();
  }
  return parseIdentifierName();
}

Node* Parser::parseComputedPropertyName() {
  // PropertyName [Yield]:
  //      LiteralPropertyName
  //      ComputedPropertyName[?Yield]
  int32_t pos = nodePos();
  parseExpected(Kind::OpenBracketToken);
  // We parse any expression (including a comma expression). But the grammar says that only an assignment expression
  // is allowed, so the grammar checker will error if it sees a comma expression.
  Node* expression = parseExpressionAllowIn();
  parseExpected(Kind::CloseBracketToken);
  return finishNode(factory->newComputedPropertyName(expression), pos);
}

}  // namespace tspp::parser

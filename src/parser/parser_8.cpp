// Port of tsc/internal/parser/parser.go, part 8: function bodies, index signatures, type literals, tuples,
// template literal types and function or constructor types.

#include <vector>

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "scanner/scanner.hpp"

namespace tspp::parser {

namespace diag = diagnostics;
using ast::NodeFlags;

Node* Parser::parseFunctionBlockOrSemicolon(ParseFlags flags, const diag::Message* diagnosticMessage) {
  if (token != Kind::OpenBraceToken) {
    if (core::hasFlag(flags, ParseFlags::Type)) {
      parseTypeMemberSemicolon();
      return nullptr;
    }
    if (canParseSemicolon()) {
      parseSemicolon();
      return nullptr;
    }
  }
  return parseFunctionBlock(flags, diagnosticMessage);
}

Node* Parser::parseFunctionBlock(ParseFlags flags, const diag::Message* diagnosticMessage) {
  NodeFlags saveContextFlags = contextFlags;
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
  setContextFlags(NodeFlags::YieldContext, core::hasFlag(flags, ParseFlags::Yield));
  setContextFlags(NodeFlags::AwaitContext, core::hasFlag(flags, ParseFlags::Await));
  // We may be in a [Decorator] context when parsing a function expression or arrow function. The body of the
  // function is not in [Decorator] context.
  setContextFlags(NodeFlags::DecoratorContext, false);
  Node* block = parseBlock(core::hasFlag(flags, ParseFlags::IgnoreMissingOpenBrace), diagnosticMessage);
  contextFlags = saveContextFlags;
  statementHasAwaitIdentifier = saveHasAwaitIdentifier;
  return block;
}

bool Parser::isIndexSignature() {
  return token == Kind::OpenBracketToken && lookAhead(&Parser::nextIsUnambiguouslyIndexSignature);
}

bool Parser::nextIsUnambiguouslyIndexSignature() {
  // The only allowed sequence is:
  //
  //   [id:
  //
  // However, for error recovery, we also check the following cases:
  //
  //   [...
  //   [id,
  //   [id?,
  //   [id?:
  //   [id?]
  //   [public id
  //   [private id
  //   [protected id
  //   []
  //
  nextToken();
  if (token == Kind::DotDotDotToken || token == Kind::CloseBracketToken) {
    return true;
  }
  if (ast::isModifierKind(token)) {
    nextToken();
    if (isIdentifier()) {
      return true;
    }
  } else if (!isIdentifier()) {
    return false;
  } else {
    // Skip the identifier
    nextToken();
  }
  // A colon signifies a well formed indexer. A comma should be a badly formed indexer because comma expressions are
  // not allowed in computed properties.
  if (token == Kind::ColonToken || token == Kind::CommaToken) {
    return true;
  }
  // Question mark could be an indexer with an optional property, or it could be a conditional expression in a
  // computed property.
  if (token != Kind::QuestionToken) {
    return false;
  }
  // If any of the following tokens are after the question mark, it cannot be a conditional expression, so treat it
  // as an indexer.
  nextToken();
  return token == Kind::ColonToken || token == Kind::CommaToken || token == Kind::CloseBracketToken;
}

Node* Parser::parseIndexSignatureDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  NodeList* parameters = parseBracketedList(
      PCParameters, [this] { return parseParameter(); }, Kind::OpenBracketToken, Kind::CloseBracketToken);
  Node* typeNode = parseTypeAnnotation();
  parseTypeMemberSemicolon();
  Node* result = finishNode(factory->newIndexSignatureDeclaration(modifiers, parameters, typeNode), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parsePropertyOrMethodSignature(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  Node* name = parsePropertyName();
  Node* questionToken = parseOptionalToken(Kind::QuestionToken);
  Node* result;
  if (token == Kind::OpenParenToken || token == Kind::LessThanToken) {
    // Method signatures don't exist in expression contexts. So they have neither [Yield] nor [Await]
    NodeList* typeParameters = parseTypeParameters();
    NodeList* parameters = parseParameters(ParseFlags::Type);
    Node* returnType = parseReturnType(Kind::ColonToken /*isType*/, true);
    result =
        factory->newMethodSignatureDeclaration(modifiers, name, questionToken, typeParameters, parameters, returnType);
  } else {
    Node* typeNode = parseTypeAnnotation();
    // Although type literal properties cannot not have initializers, we attempt to parse an initializer so we can
    // report in the checker that an interface property or type literal property cannot have an initializer.
    Node* initializer = nullptr;
    if (token == Kind::EqualsToken) {
      initializer = parseInitializer();
    }
    result = factory->newPropertySignatureDeclaration(modifiers, name, questionToken, typeNode, initializer);
  }
  parseTypeMemberSemicolon();
  withJSDoc(finishNode(result, pos), jsdoc);
  return result;
}

Node* Parser::parseTypeLiteral() {
  int32_t pos = nodePos();
  NodeList* members = parseObjectTypeMembers();
  return finishNode(factory->newTypeLiteralNode(members), pos);
}

NodeList* Parser::parseObjectTypeMembers() {
  if (parseExpected(Kind::OpenBraceToken)) {
    NodeList* members = parseList(PCTypeMembers, [this] { return parseTypeMember(); });
    parseExpected(Kind::CloseBraceToken);
    return members;
  }
  return createMissingList();
}

Node* Parser::parseTupleType() {
  int32_t pos = nodePos();
  NodeList* elements = parseBracketedList(
      PCTupleElementTypes, [this] { return parseTupleElementNameOrTupleElementType(); }, Kind::OpenBracketToken,
      Kind::CloseBracketToken);
  return finishNode(factory->newTupleTypeNode(elements), pos);
}

Node* Parser::parseTupleElementNameOrTupleElementType() {
  if (lookAhead(&Parser::scanStartOfNamedTupleElement)) {
    int32_t pos = nodePos();
    JsdocScannerInfo jsdoc = jsdocScannerInfo();
    Node* dotDotDotToken = parseOptionalToken(Kind::DotDotDotToken);
    Node* name = parseIdentifierName();
    Node* questionToken = parseOptionalToken(Kind::QuestionToken);
    parseExpected(Kind::ColonToken);
    Node* typeNode = parseTupleElementType();
    Node* result = finishNode(factory->newNamedTupleMember(dotDotDotToken, name, questionToken, typeNode), pos);
    withJSDoc(result, jsdoc);
    return result;
  }
  return parseTupleElementType();
}

bool Parser::scanStartOfNamedTupleElement() {
  if (token == Kind::DotDotDotToken) {
    return tokenIsIdentifierOrKeyword(nextToken()) && nextTokenIsColonOrQuestionColon();
  }
  return tokenIsIdentifierOrKeyword(token) && nextTokenIsColonOrQuestionColon();
}

bool Parser::nextTokenIsColonOrQuestionColon() {
  return nextToken() == Kind::ColonToken || (token == Kind::QuestionToken && nextToken() == Kind::ColonToken);
}

Node* Parser::parseTupleElementType() {
  int32_t pos = nodePos();
  if (parseOptional(Kind::DotDotDotToken)) {
    Node* type = parseType();
    return finishNode(factory->newRestTypeNode(type), pos);
  }
  Node* typeNode = parseType();
  if (ast::isJSDocNullableType(typeNode) && typeNode->pos() == typeNode->type()->pos()) {
    Node* node = factory->newOptionalTypeNode(typeNode->type());
    node->flags = typeNode->flags;
    node->loc = typeNode->loc;
    typeNode->type()->parent = node;
    return node;
  }
  return typeNode;
}

Node* Parser::parseParenthesizedType() {
  int32_t pos = nodePos();
  parseExpected(Kind::OpenParenToken);
  Node* typeNode = parseType();
  parseExpected(Kind::CloseParenToken);
  return finishNode(factory->newParenthesizedTypeNode(typeNode), pos);
}

Node* Parser::parseAssertsTypePredicate() {
  int32_t pos = nodePos();
  Node* assertsModifier = parseExpectedToken(Kind::AssertsKeyword);
  Node* parameterName;
  if (token == Kind::ThisKeyword) {
    parameterName = parseThisTypeNode();
  } else {
    parameterName = parseIdentifier();
  }
  Node* typeNode = nullptr;
  if (parseOptional(Kind::IsKeyword)) {
    typeNode = parseType();
  }
  return finishNode(factory->newTypePredicateNode(assertsModifier, parameterName, typeNode), pos);
}

Node* Parser::parseTemplateType() {
  int32_t pos = nodePos();
  Node* head = parseTemplateHead(false /*isTaggedTemplate*/);
  NodeList* spans = parseTemplateTypeSpans();
  return finishNode(factory->newTemplateLiteralTypeNode(head, spans), pos);
}

Node* Parser::parseTemplateHead(bool isTaggedTemplate) {
  if (!isTaggedTemplate && core::hasFlag(scanner->tokenFlags(), ast::TokenFlags::IsInvalid)) {
    reScanTemplateToken(false /*isTaggedTemplate*/);
  }
  int32_t pos = nodePos();
  Node* result = factory->newTemplateHead(scanner->tokenValue(), getTemplateLiteralRawText(2 /*endLength*/),
                                          scanner->tokenFlags());
  nextToken();
  return finishNode(result, pos);
}

std::string_view Parser::getTemplateLiteralRawText(int32_t endLength) {
  std::string_view tokenText = scanner->tokenText();
  if (core::hasFlag(scanner->tokenFlags(), ast::TokenFlags::Unterminated)) {
    endLength = 0;
  }
  return tokenText.substr(1, tokenText.size() - 1 - static_cast<size_t>(endLength));
}

NodeList* Parser::parseTemplateTypeSpans() {
  int32_t pos = nodePos();
  NodeListBuilder list(listStack);
  for (;;) {
    Node* span = parseTemplateTypeSpan();
    list.push_back(span);
    if (span->asTemplateLiteralTypeSpan()->literal->kind != Kind::TemplateMiddle) {
      break;
    }
  }
  return newNodeList(core::newTextRange(pos, nodePos()), list.nodes());
}

Node* Parser::parseTemplateTypeSpan() {
  int32_t pos = nodePos();
  Node* type = parseType();
  Node* literal = parseLiteralOfTemplateSpan(false /*isTaggedTemplate*/);
  return finishNode(factory->newTemplateLiteralTypeSpan(type, literal), pos);
}

Node* Parser::parseLiteralOfTemplateSpan(bool isTaggedTemplate) {
  if (token == Kind::CloseBraceToken) {
    reScanTemplateToken(isTaggedTemplate);
    return parseTemplateMiddleOrTail();
  }
  parseErrorAtCurrentToken(diag::X_0_expected, scanner::tokenToString(Kind::CloseBraceToken));
  return finishNode(factory->newTemplateTail("", "", ast::TokenFlags::None), nodePos());
}

Node* Parser::parseTemplateMiddleOrTail() {
  int32_t pos = nodePos();
  Node* result;
  if (token == Kind::TemplateMiddle) {
    result = factory->newTemplateMiddle(scanner->tokenValue(), getTemplateLiteralRawText(2 /*endLength*/),
                                        scanner->tokenFlags());
  } else {
    result = factory->newTemplateTail(scanner->tokenValue(), getTemplateLiteralRawText(1 /*endLength*/),
                                      scanner->tokenFlags());
  }
  nextToken();
  return finishNode(result, pos);
}

Node* Parser::parseFunctionOrConstructorTypeToError(bool isInUnionType, ParseElement parseConstituentType) {
  // the function type and constructor type shorthand notation are not allowed directly in unions and
  // intersections, but we'll try to parse them gracefully and issue a helpful message.
  if (isStartOfFunctionTypeOrConstructorType()) {
    Node* typeNode = parseFunctionOrConstructorType();
    const diag::Message* diagnostic;
    if (typeNode->kind == Kind::FunctionType) {
      diagnostic = isInUnionType
                       ? &diag::Function_type_notation_must_be_parenthesized_when_used_in_a_union_type
                       : &diag::Function_type_notation_must_be_parenthesized_when_used_in_an_intersection_type;
    } else {
      diagnostic = isInUnionType
                       ? &diag::Constructor_type_notation_must_be_parenthesized_when_used_in_a_union_type
                       : &diag::Constructor_type_notation_must_be_parenthesized_when_used_in_an_intersection_type;
    }
    parseErrorAtRange(typeNode->loc, *diagnostic, {});
    return typeNode;
  }
  return parseConstituentType();
}

bool Parser::isStartOfFunctionTypeOrConstructorType() {
  return token == Kind::LessThanToken ||
         (token == Kind::OpenParenToken && lookAhead(&Parser::nextIsUnambiguouslyStartOfFunctionType)) ||
         token == Kind::NewKeyword || (token == Kind::AbstractKeyword && lookAhead(&Parser::nextTokenIsNewKeyword));
}

Node* Parser::parseFunctionOrConstructorType() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  ast::ModifierList* modifiers = parseModifiersForConstructorType();
  bool isConstructorType = parseOptional(Kind::NewKeyword);
  TSPP_ASSERT(modifiers == nullptr || isConstructorType,
              "Per isStartOfFunctionOrConstructorType, a function type cannot have modifiers.");
  NodeList* typeParameters = parseTypeParameters();
  NodeList* parameters = parseParameters(ParseFlags::Type);
  Node* returnType = parseReturnType(Kind::EqualsGreaterThanToken, false /*isType*/);
  Node* result;
  if (isConstructorType) {
    result = factory->newConstructorTypeNode(modifiers, typeParameters, parameters, returnType);
  } else {
    result = factory->newFunctionTypeNode(typeParameters, parameters, returnType);
  }
  finishNode(result, pos);
  withJSDoc(result, jsdoc);
  return result;
}

ast::ModifierList* Parser::parseModifiersForConstructorType() {
  if (token == Kind::AbstractKeyword) {
    int32_t pos = nodePos();
    Node* modifier = factory->newModifier(token);
    nextToken();
    finishNode(modifier, pos);
    Node* nodes[] = {modifier};
    return newModifierList(modifier->loc, nodes);
  }
  return nullptr;
}

bool Parser::nextTokenIsNewKeyword() { return nextToken() == Kind::NewKeyword; }

bool Parser::nextIsUnambiguouslyStartOfFunctionType() {
  nextToken();
  if (token == Kind::CloseParenToken || token == Kind::DotDotDotToken) {
    // ( )
    // ( ...
    return true;
  }
  if (skipParameterStart()) {
    // We successfully skipped modifiers (if any) and an identifier or binding pattern, now see if we have something
    // that indicates a parameter declaration
    if (token == Kind::ColonToken || token == Kind::CommaToken || token == Kind::QuestionToken ||
        token == Kind::EqualsToken) {
      // ( xxx :
      // ( xxx ,
      // ( xxx ?
      // ( xxx =
      return true;
    }
    if (token == Kind::CloseParenToken && nextToken() == Kind::EqualsGreaterThanToken) {
      // ( xxx ) =>
      return true;
    }
  }
  return false;
}

}  // namespace tspp::parser

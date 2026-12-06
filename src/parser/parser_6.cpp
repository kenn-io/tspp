// Port of tsc/internal/parser/parser.go, part 6: non-array types, entity names, identifiers and import types.

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "scanner/scanner.hpp"

namespace tspp::parser {

namespace diag = diagnostics;
using ast::NodeFlags;

Node* Parser::parseNonArrayType() {
  switch (token) {
    case Kind::AnyKeyword:
    case Kind::UnknownKeyword:
    case Kind::StringKeyword:
    case Kind::NumberKeyword:
    case Kind::BigIntKeyword:
    case Kind::SymbolKeyword:
    case Kind::BooleanKeyword:
    case Kind::UndefinedKeyword:
    case Kind::NeverKeyword:
    case Kind::ObjectKeyword: {
      ParserState state = mark();
      Node* keywordTypeNode = parseKeywordTypeNode();
      // If these are followed by a dot then parse these out as a dotted type reference instead
      if (token != Kind::DotToken) {
        return keywordTypeNode;
      }
      rewind(std::move(state));
      return parseTypeReference();
    }
    case Kind::AsteriskEqualsToken:
      // If there is '*=', treat it as * followed by postfix =
      scanner->reScanAsteriskEqualsToken();
      [[fallthrough]];
    case Kind::AsteriskToken:
      return parseJSDocAllType();
    case Kind::QuestionQuestionToken:
      // If there is '??', treat it as prefix-'?' in JSDoc type.
      scanner->reScanQuestionToken();
      [[fallthrough]];
    case Kind::QuestionToken:
      return parseJSDocNullableType();
    case Kind::ExclamationToken:
      return parseJSDocNonNullableType();
    case Kind::NoSubstitutionTemplateLiteral:
    case Kind::StringLiteral:
    case Kind::NumericLiteral:
    case Kind::BigIntLiteral:
    case Kind::TrueKeyword:
    case Kind::FalseKeyword:
    case Kind::NullKeyword:
      return parseLiteralTypeNode(false /*negative*/);
    case Kind::MinusToken:
      if (lookAhead(&Parser::nextTokenIsNumericOrBigIntLiteral)) {
        return parseLiteralTypeNode(true /*negative*/);
      }
      return parseTypeReference();
    case Kind::VoidKeyword:
      return parseKeywordTypeNode();
    case Kind::ThisKeyword: {
      Node* thisKeyword = parseThisTypeNode();
      if (token == Kind::IsKeyword && !hasPrecedingLineBreak()) {
        return parseThisTypePredicate(thisKeyword);
      }
      return thisKeyword;
    }
    case Kind::TypeOfKeyword:
      if (lookAhead(&Parser::nextIsStartOfTypeOfImportType)) {
        return parseImportType();
      }
      return parseTypeQuery();
    case Kind::OpenBraceToken:
      if (lookAhead(&Parser::nextIsStartOfMappedType)) {
        return parseMappedType();
      }
      return parseTypeLiteral();
    case Kind::OpenBracketToken:
      return parseTupleType();
    case Kind::OpenParenToken:
      return parseParenthesizedType();
    case Kind::ImportKeyword:
      return parseImportType();
    case Kind::AssertsKeyword:
      if (lookAhead(&Parser::nextTokenIsIdentifierOrKeywordOnSameLine)) {
        return parseAssertsTypePredicate();
      }
      return parseTypeReference();
    case Kind::TemplateHead:
      return parseTemplateType();
    default:
      return parseTypeReference();
  }
}

Node* Parser::parseKeywordTypeNode() {
  int32_t pos = nodePos();
  Node* result = factory->newKeywordTypeNode(token);
  nextToken();
  return finishNode(result, pos);
}

Node* Parser::parseThisTypeNode() {
  int32_t pos = nodePos();
  nextToken();
  return finishNode(factory->newThisTypeNode(), pos);
}

Node* Parser::parseThisTypePredicate(Node* lhs) {
  nextToken();
  Node* type = parseType();
  return finishNode(factory->newTypePredicateNode(nullptr /*assertsModifier*/, lhs, type), lhs->pos());
}

Node* Parser::parseJSDocAllType() {
  int32_t pos = nodePos();
  nextToken();
  return finishNode(factory->newJSDocAllType(), pos);
}

Node* Parser::parseJSDocNonNullableType() {
  int32_t pos = nodePos();
  nextToken();
  Node* type = parseTypeOperatorOrHigher();
  return finishNode(factory->newJSDocNonNullableType(type), pos);
}

Node* Parser::parseJSDocNullableType() {
  int32_t pos = nodePos();
  // skip the ?
  nextToken();
  Node* type = parseTypeOperatorOrHigher();
  return finishNode(factory->newJSDocNullableType(type), pos);
}

Node* Parser::parseJSDocType() {
  scanner->setSkipJSDocLeadingAsterisks(true);
  int32_t pos = nodePos();

  bool hasDotDotDot = parseOptional(Kind::DotDotDotToken);
  Node* t = parseTypeOrTypePredicate();
  scanner->setSkipJSDocLeadingAsterisks(false);
  if (hasDotDotDot) {
    t = finishNode(factory->newJSDocVariadicType(t), pos);
  }
  if (token == Kind::EqualsToken) {
    nextToken();
    return finishNode(factory->newJSDocOptionalType(t), pos);
  }
  return t;
}

Node* Parser::parseLiteralTypeNode(bool negative) {
  int32_t pos = nodePos();
  if (negative) {
    nextToken();
  }
  Node* expression;
  if (token == Kind::TrueKeyword || token == Kind::FalseKeyword || token == Kind::NullKeyword) {
    expression = parseKeywordExpression();
  } else {
    expression = parseLiteralExpression();
  }
  if (negative) {
    expression = finishNode(factory->newPrefixUnaryExpression(Kind::MinusToken, expression), pos);
  }
  return finishNode(factory->newLiteralTypeNode(expression), pos);
}

Node* Parser::parseTypeReference() {
  int32_t pos = nodePos();
  Node* typeName = parseEntityNameOfTypeReference();
  NodeList* typeArguments = parseTypeArgumentsOfTypeReference();
  return finishNode(factory->newTypeReferenceNode(typeName, typeArguments), pos);
}

Node* Parser::parseEntityNameOfTypeReference() {
  return parseEntityName(true /*allowReservedWords*/, false /*allowPrivateName*/, &diag::Type_expected);
}

Node* Parser::parseEntityName(bool allowReservedWords, bool allowPrivateName, const diag::Message* diagnosticMessage) {
  int32_t pos = nodePos();
  Node* entity;
  if (allowReservedWords) {
    entity = parseIdentifierNameWithDiagnostic(diagnosticMessage);
  } else {
    entity = parseIdentifierWithDiagnostic(diagnosticMessage, nullptr);
  }
  while (parseOptional(Kind::DotToken)) {
    if (token == Kind::LessThanToken) {
      // The entity is part of a JSDoc-style generic. We will use the gap between `typeName` and `typeArguments` to
      // report it as a grammar error in the checker.
      break;
    }
    Node* right =
        parseRightSideOfDot(allowReservedWords, allowPrivateName, true /*allowUnicodeEscapeSequenceInIdentifierName*/);
    entity = finishNode(factory->newQualifiedName(entity, right), pos);
  }
  return entity;
}

Node* Parser::parseRightSideOfDot(bool allowIdentifierNames, bool allowPrivateIdentifiers,
                                  bool allowUnicodeEscapeSequenceInIdentifierName) {
  // Technically a keyword is valid here as all identifiers and keywords are identifier names. However, often we'll
  // encounter this in error situations when the identifier or keyword is actually starting another valid construct.
  //
  // So, we check for the following specific case:
  //
  //      name.
  //      identifierOrKeyword identifierNameOrKeyword
  //
  // Note: the newlines are important here. For example, if that above code were rewritten into:
  //
  //      name.identifierOrKeyword
  //      identifierNameOrKeyword
  //
  // Then we would consider it valid. That's because ASI would take effect and the code would be implicitly:
  // "name.identifierOrKeyword; identifierNameOrKeyword". In the first case though, ASI will not take effect because
  // there is not a line terminator after the identifier or keyword.
  if (hasPrecedingLineBreak() && tokenIsIdentifierOrKeyword(token) &&
      lookAhead(&Parser::nextTokenIsIdentifierOrKeywordOnSameLine)) {
    // Report that we need an identifier. However, report it right after the dot, and not on the next token. This is
    // because the next token might actually be an identifier and the error would be quite confusing.
    parseErrorAt(nodePos(), nodePos(), diag::Identifier_expected);
    return createMissingIdentifier();
  }
  if (token == Kind::PrivateIdentifier) {
    Node* node = parsePrivateIdentifier();
    if (allowPrivateIdentifiers) {
      return node;
    }
    parseErrorAt(nodePos(), nodePos(), diag::Identifier_expected);
    return createMissingIdentifier();
  }
  if (allowIdentifierNames) {
    if (allowUnicodeEscapeSequenceInIdentifierName) {
      return parseIdentifierName();
    }
    return parseIdentifierNameErrorOnUnicodeEscapeSequence();
  }
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
  Node* id = parseIdentifier();
  statementHasAwaitIdentifier = saveHasAwaitIdentifier;
  return id;
}

Node* Parser::newIdentifier(std::string_view text) {
  identifierCount++;
  Node* id = factory->newIdentifier(text);
  if (text == "await") {
    statementHasAwaitIdentifier = true;
  }
  return id;
}

Node* Parser::createMissingIdentifier() { return createMissingIdentifierAt(nodePos()); }

Node* Parser::createMissingIdentifierAt(int32_t pos) { return finishNodeWithEnd(newIdentifier(""), pos, pos); }

Node* Parser::parsePrivateIdentifier() {
  int32_t pos = nodePos();
  std::string text(scanner->tokenValue());
  nextToken();
  return finishNode(factory->newPrivateIdentifier(text), pos);
}

Kind Parser::reScanLessThanToken() {
  token = scanner->reScanLessThanToken();
  return token;
}

Kind Parser::reScanGreaterThanToken() {
  token = scanner->reScanGreaterThanToken();
  return token;
}

Kind Parser::reScanSlashToken() {
  token = scanner->reScanSlashToken();
  return token;
}

Kind Parser::reScanTemplateToken(bool isTaggedTemplate) {
  token = scanner->reScanTemplateToken(isTaggedTemplate);
  return token;
}

NodeList* Parser::parseTypeArgumentsOfTypeReference() {
  if (!hasPrecedingLineBreak() && reScanLessThanToken() == Kind::LessThanToken) {
    return parseTypeArguments();
  }
  return nullptr;
}

NodeList* Parser::parseTypeArguments() {
  if (token == Kind::LessThanToken) {
    return parseBracketedList(
        PCTypeArguments, [this] { return parseType(); }, Kind::LessThanToken, Kind::GreaterThanToken);
  }
  return nullptr;
}

bool Parser::nextIsStartOfTypeOfImportType() {
  nextToken();
  return token == Kind::ImportKeyword;
}

Node* Parser::parseImportType() {
  sourceFlags |= NodeFlags::PossiblyContainsDynamicImport;
  int32_t pos = nodePos();
  bool isTypeOf = parseOptional(Kind::TypeOfKeyword);
  parseExpected(Kind::ImportKeyword);
  parseExpected(Kind::OpenParenToken);
  Node* typeNode = parseType();
  Node* attributes = nullptr;
  if (parseOptional(Kind::CommaToken)) {
    int32_t openBracePosition = scanner->tokenStart();
    parseExpected(Kind::OpenBraceToken);
    Kind currentToken = token;
    if (currentToken == Kind::WithKeyword || currentToken == Kind::AssertKeyword) {
      if (currentToken == Kind::AssertKeyword) {
        parseErrorAtCurrentToken(
            diag::Import_assertions_have_been_replaced_by_import_attributes_Use_with_instead_of_assert);
      }
      nextToken();
    } else {
      parseErrorAtCurrentToken(diag::X_0_expected, scanner::tokenToString(Kind::WithKeyword));
    }
    parseExpected(Kind::ColonToken);
    attributes = parseImportAttributes(currentToken, true /*skipKeyword*/);
    parseOptional(Kind::CommaToken);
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
  }
  parseExpected(Kind::CloseParenToken);
  Node* qualifier = nullptr;
  if (parseOptional(Kind::DotToken)) {
    qualifier = parseEntityNameOfTypeReference();
  }
  NodeList* typeArguments = parseTypeArgumentsOfTypeReference();
  return finishNode(factory->newImportTypeNode(isTypeOf, typeNode, attributes, qualifier, typeArguments), pos);
}

}  // namespace tspp::parser

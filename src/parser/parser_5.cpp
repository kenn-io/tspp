// Port of tsc/internal/parser/parser.go, part 5: import and export specifiers, exports, and the start of types.

#include <vector>

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "scanner/scanner.hpp"

namespace tspp::parser {

namespace diag = diagnostics;
using ast::NodeFlags;

Node* Parser::parseNamedImports() {
  int32_t pos = nodePos();
  // NamedImports:
  //  { }
  //  { ImportsList }
  //  { ImportsList, }
  NodeList* imports = parseBracketedList(
      PCImportOrExportSpecifiers, [this] { return parseImportSpecifier(); }, Kind::OpenBraceToken,
      Kind::CloseBraceToken);
  return finishNode(factory->newNamedImports(imports), pos);
}

Node* Parser::parseImportSpecifier() {
  int32_t pos = nodePos();
  ImportOrExportSpecifierParts parts = parseImportOrExportSpecifier(Kind::ImportSpecifier);
  Node* identifierName;
  if (parts.name->kind == Kind::Identifier) {
    identifierName = parts.name;
  } else {
    parseErrorAtRange(skipRangeTrivia(parts.name->loc), diag::Identifier_expected, {});
    identifierName = newIdentifier("");
    finishNode(identifierName, parts.name->pos());
  }
  return checkJSSyntax(
      finishNode(factory->newImportSpecifier(parts.isTypeOnly, parts.propertyName, identifierName), pos));
}

ImportOrExportSpecifierParts Parser::parseImportOrExportSpecifier(Kind kind) {
  // ImportSpecifier:
  //   BindingIdentifier
  //   ModuleExportName as BindingIdentifier
  // ExportSpecifier:
  //   ModuleExportName
  //   ModuleExportName as ModuleExportName
  bool isTypeOnly = false;
  Node* propertyName = nullptr;
  bool canParseAsKeyword = true;
  bool disallowKeywords = kind == Kind::ImportSpecifier;
  auto [name, nameOk] = parseModuleExportName(disallowKeywords);
  if (name->kind == Kind::Identifier && name->text() == "type") {
    // If the first token of an import specifier is 'type', there are a lot of possibilities, especially if we see
    // 'as' afterwards:
    //
    // import { type } from "mod";          - isTypeOnly: false,   name: type
    // import { type as } from "mod";       - isTypeOnly: true,    name: as
    // import { type as as } from "mod";    - isTypeOnly: false,   name: as,    propertyName: type
    // import { type as as as } from "mod"; - isTypeOnly: true,    name: as,    propertyName: as
    if (token == Kind::AsKeyword) {
      // { type as ...? }
      Node* firstAs = parseIdentifierName();
      if (token == Kind::AsKeyword) {
        // { type as as ...? }
        Node* secondAs = parseIdentifierName();
        if (canParseModuleExportName()) {
          // { type as as something }
          // { type as as "something" }
          isTypeOnly = true;
          propertyName = firstAs;
          std::tie(name, nameOk) = parseModuleExportName(disallowKeywords);
          canParseAsKeyword = false;
        } else {
          // { type as as }
          propertyName = name;
          name = secondAs;
          canParseAsKeyword = false;
        }
      } else if (canParseModuleExportName()) {
        // { type as something }
        // { type as "something" }
        propertyName = name;
        canParseAsKeyword = false;
        std::tie(name, nameOk) = parseModuleExportName(disallowKeywords);
      } else {
        // { type as }
        isTypeOnly = true;
        name = firstAs;
      }
    } else if (canParseModuleExportName()) {
      // { type something ...? }
      // { type "something" ...? }
      isTypeOnly = true;
      std::tie(name, nameOk) = parseModuleExportName(disallowKeywords);
    }
  }
  if (canParseAsKeyword && token == Kind::AsKeyword) {
    propertyName = name;
    parseExpected(Kind::AsKeyword);
    std::tie(name, nameOk) = parseModuleExportName(disallowKeywords);
  }

  if (!nameOk) {
    parseErrorAtRange(skipRangeTrivia(name->loc), diag::Identifier_expected, {});
  }

  return ImportOrExportSpecifierParts{isTypeOnly, propertyName, name};
}

bool Parser::canParseModuleExportName() { return tokenIsIdentifierOrKeyword(token) || token == Kind::StringLiteral; }

std::pair<Node*, bool> Parser::parseModuleExportName(bool disallowKeywords) {
  bool nameOk = true;
  if (token == Kind::StringLiteral) {
    return {parseLiteralExpression(), nameOk};
  }
  if (disallowKeywords && ast::isKeyword(token) && !isIdentifier()) {
    nameOk = false;
  }
  return {parseIdentifierName(), nameOk};
}

Node* Parser::tryParseImportAttributes() {
  if (token == Kind::WithKeyword || (token == Kind::AssertKeyword && !hasPrecedingLineBreak())) {
    if (token == Kind::AssertKeyword) {
      parseErrorAtCurrentToken(
          diag::Import_assertions_have_been_replaced_by_import_attributes_Use_with_instead_of_assert);
    }
    return parseImportAttributes(token, false /*skipKeyword*/);
  }
  return nullptr;
}

Node* Parser::parseExportAssignment(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  NodeFlags saveContextFlags = contextFlags;
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
  setContextFlags(NodeFlags::AwaitContext, true);
  bool isExportEquals = false;
  if (parseOptional(Kind::EqualsToken)) {
    isExportEquals = true;
  } else {
    parseExpected(Kind::DefaultKeyword);
  }
  Node* expression = parseAssignmentExpressionOrHigher();
  parseSemicolon();
  contextFlags = saveContextFlags;
  statementHasAwaitIdentifier = saveHasAwaitIdentifier;
  Node* result =
      finishNode(factory->newExportAssignment(modifiers, isExportEquals, nullptr /*typeNode*/, expression), pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  return result;
}

Node* Parser::parseNamespaceExportDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  parseExpected(Kind::AsKeyword);
  parseExpected(Kind::NamespaceKeyword);
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
  Node* name = parseIdentifier();
  statementHasAwaitIdentifier = saveHasAwaitIdentifier;
  parseSemicolon();
  // NamespaceExportDeclaration nodes cannot have decorators or modifiers, we attach them here so we can report them
  // in the grammar checker
  Node* result = finishNode(factory->newNamespaceExportDeclaration(modifiers, name), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseExportDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  NodeFlags saveContextFlags = contextFlags;
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
  setContextFlags(NodeFlags::AwaitContext, true);
  Node* exportClause = nullptr;
  Node* moduleSpecifier = nullptr;
  Node* attributes = nullptr;
  bool isTypeOnly = parseOptional(Kind::TypeKeyword);
  int32_t namespaceExportPos = nodePos();
  if (parseOptional(Kind::AsteriskToken)) {
    if (parseOptional(Kind::AsKeyword)) {
      exportClause = parseNamespaceExport(namespaceExportPos);
    }
    parseExpected(Kind::FromKeyword);
    moduleSpecifier = parseModuleSpecifier();
  } else {
    exportClause = parseNamedExports();
    // It is not uncommon to accidentally omit the 'from' keyword. Additionally, in editing scenarios, the 'from'
    // keyword can be parsed as a named export when the export clause is unterminated (i.e.
    // `export { from "moduleName";`) If we don't have a 'from' keyword, see if we have a string literal such that
    // ASI won't take effect.
    if (token == Kind::FromKeyword || (token == Kind::StringLiteral && !hasPrecedingLineBreak())) {
      parseExpected(Kind::FromKeyword);
      moduleSpecifier = parseModuleSpecifier();
    }
  }
  if (moduleSpecifier != nullptr && (token == Kind::WithKeyword || token == Kind::AssertKeyword) &&
      !hasPrecedingLineBreak()) {
    if (token == Kind::AssertKeyword) {
      parseErrorAtCurrentToken(
          diag::Import_assertions_have_been_replaced_by_import_attributes_Use_with_instead_of_assert);
    }
    attributes = parseImportAttributes(token, false /*skipKeyword*/);
  }
  parseSemicolon();
  contextFlags = saveContextFlags;
  statementHasAwaitIdentifier = saveHasAwaitIdentifier;
  Node* result =
      finishNode(factory->newExportDeclaration(modifiers, isTypeOnly, exportClause, moduleSpecifier, attributes), pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  return result;
}

Node* Parser::parseNamespaceExport(int32_t pos) {
  Node* exportName = parseModuleExportName(false /*disallowKeywords*/).first;
  return finishNode(factory->newNamespaceExport(exportName), pos);
}

Node* Parser::parseNamedExports() {
  int32_t pos = nodePos();
  // NamedImports:
  //  { }
  //  { ImportsList }
  //  { ImportsList, }
  NodeList* exports = parseBracketedList(
      PCImportOrExportSpecifiers, [this] { return parseExportSpecifier(); }, Kind::OpenBraceToken,
      Kind::CloseBraceToken);
  return finishNode(factory->newNamedExports(exports), pos);
}

Node* Parser::parseExportSpecifier() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  ImportOrExportSpecifierParts parts = parseImportOrExportSpecifier(Kind::ExportSpecifier);
  Node* result = finishNode(factory->newExportSpecifier(parts.isTypeOnly, parts.propertyName, parts.name), pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  return result;
}

// TYPES

Node* Parser::parseType() {
  NodeFlags saveContextFlags = contextFlags;
  setContextFlags(NodeFlags::TypeExcludesFlags, false);
  Node* typeNode;
  if (isStartOfFunctionTypeOrConstructorType()) {
    typeNode = parseFunctionOrConstructorType();
  } else {
    int32_t pos = nodePos();
    typeNode = parseUnionTypeOrHigher();
    if (!inDisallowConditionalTypesContext() && !hasPrecedingLineBreak() && parseOptional(Kind::ExtendsKeyword)) {
      // The type following 'extends' is not permitted to be another conditional type
      Node* extendsType = doInContext(NodeFlags::DisallowConditionalTypesContext, true, [this] { return parseType(); });
      parseExpected(Kind::QuestionToken);
      Node* trueType = doInContext(NodeFlags::DisallowConditionalTypesContext, false, [this] { return parseType(); });
      parseExpected(Kind::ColonToken);
      Node* falseType = doInContext(NodeFlags::DisallowConditionalTypesContext, false, [this] { return parseType(); });
      Node* conditionalType = factory->newConditionalTypeNode(typeNode, extendsType, trueType, falseType);
      finishNode(conditionalType, pos);
      typeNode = conditionalType;
    }
  }
  contextFlags = saveContextFlags;
  return typeNode;
}

Node* Parser::parseUnionTypeOrHigher() {
  return parseUnionOrIntersectionType(Kind::BarToken, [this] { return parseIntersectionTypeOrHigher(); });
}

Node* Parser::parseIntersectionTypeOrHigher() {
  return parseUnionOrIntersectionType(Kind::AmpersandToken, [this] { return parseTypeOperatorOrHigher(); });
}

Node* Parser::parseUnionOrIntersectionType(Kind operator_, ParseElement parseConstituentType) {
  int32_t pos = nodePos();
  bool isUnionType = operator_ == Kind::BarToken;
  bool hasLeadingOperator = parseOptional(operator_);
  Node* typeNode;
  if (hasLeadingOperator) {
    typeNode = parseFunctionOrConstructorTypeToError(isUnionType, parseConstituentType);
  } else {
    typeNode = parseConstituentType();
  }
  if (token == operator_ || hasLeadingOperator) {
    NodeListBuilder types(listStack);
    types.push_back(typeNode);
    while (parseOptional(operator_)) {
      types.push_back(parseFunctionOrConstructorTypeToError(isUnionType, parseConstituentType));
    }
    typeNode =
        createUnionOrIntersectionTypeNode(operator_, newNodeList(core::newTextRange(pos, nodePos()), types.nodes()));
    finishNode(typeNode, pos);
  }
  return typeNode;
}

Node* Parser::createUnionOrIntersectionTypeNode(Kind operator_, NodeList* types) {
  switch (operator_) {
    case Kind::BarToken:
      return factory->newUnionTypeNode(types);
    case Kind::AmpersandToken:
      return factory->newIntersectionTypeNode(types);
    default:
      core::fatal("Unhandled case in createUnionOrIntersectionType");
  }
}

bool isContextualTypePrefixKeyword(Kind token) {
  switch (token) {
    case Kind::KeyOfKeyword:
    case Kind::UniqueKeyword:
    case Kind::ReadonlyKeyword:
    case Kind::InferKeyword:
      return true;
    default:
      return false;
  }
}

Node* Parser::parseTypeOperatorOrHigher() {
  // A dot after a contextual type prefix starts a qualified name.
  if (isContextualTypePrefixKeyword(token) && lookAhead(&Parser::nextTokenIsDot)) {
    return doInContext(NodeFlags::DisallowConditionalTypesContext, false,
                       [this] { return parsePostfixTypeOrHigher(); });
  }

  Kind operator_ = token;
  switch (operator_) {
    case Kind::KeyOfKeyword:
    case Kind::UniqueKeyword:
    case Kind::ReadonlyKeyword:
      return parseTypeOperator(operator_);
    case Kind::InferKeyword:
      return parseInferType();
    default:
      break;
  }
  return doInContext(NodeFlags::DisallowConditionalTypesContext, false, [this] { return parsePostfixTypeOrHigher(); });
}

Node* Parser::parseTypeOperator(Kind operator_) {
  int32_t pos = nodePos();
  parseExpected(operator_);
  Node* type = parseTypeOperatorOrHigher();
  return finishNode(factory->newTypeOperatorNode(operator_, type), pos);
}

Node* Parser::parseInferType() {
  int32_t pos = nodePos();
  parseExpected(Kind::InferKeyword);
  Node* typeParameter = parseTypeParameterOfInferType();
  return finishNode(factory->newInferTypeNode(typeParameter), pos);
}

Node* Parser::parseTypeParameterOfInferType() {
  int32_t pos = nodePos();
  Node* name = parseIdentifier();
  Node* constraint = tryParseConstraintOfInferType();
  return finishNode(factory->newTypeParameterDeclaration(nullptr /*modifiers*/, name, constraint,
                                                         nullptr /*expression*/, nullptr /*defaultType*/),
                    pos);
}

Node* Parser::tryParseConstraintOfInferType() {
  ParserState state = mark();
  if (parseOptional(Kind::ExtendsKeyword)) {
    Node* constraint = doInContext(NodeFlags::DisallowConditionalTypesContext, true, [this] { return parseType(); });
    if (inDisallowConditionalTypesContext() || token != Kind::QuestionToken) {
      return constraint;
    }
  }
  rewind(std::move(state));
  return nullptr;
}

Node* Parser::parsePostfixTypeOrHigher() {
  int32_t pos = nodePos();
  Node* typeNode = parseNonArrayType();
  while (!hasPrecedingLineBreak()) {
    switch (token) {
      case Kind::ExclamationToken:
        nextToken();
        typeNode = finishNode(factory->newJSDocNonNullableType(typeNode), pos);
        break;
      case Kind::QuestionToken:
        // If next token is start of a type we have a conditional type
        if (lookAhead(&Parser::nextIsStartOfType)) {
          return typeNode;
        }
        nextToken();
        typeNode = finishNode(factory->newJSDocNullableType(typeNode), pos);
        break;
      case Kind::OpenBracketToken:
        parseExpected(Kind::OpenBracketToken);
        if (isStartOfType(false /*isStartOfParameter*/)) {
          Node* indexType = parseType();
          parseExpected(Kind::CloseBracketToken);
          typeNode = finishNode(factory->newIndexedAccessTypeNode(typeNode, indexType), pos);
        } else {
          parseExpected(Kind::CloseBracketToken);
          typeNode = finishNode(factory->newArrayTypeNode(typeNode), pos);
        }
        break;
      default:
        return typeNode;
    }
  }
  return typeNode;
}

bool Parser::nextIsStartOfType() {
  nextToken();
  return isStartOfType(false /*inStartOfParameter*/);
}

}  // namespace tspp::parser

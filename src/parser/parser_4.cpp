// Port of tsc/internal/parser/parser.go, part 4: missing-semicolon errors, interfaces, type aliases, enums, modules
// and imports.

#include <string>
#include <vector>

#include "core/assert.hpp"
#include "core/core.hpp"
#include "diagnostics/messages.gen.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "scanner/scanner.hpp"

namespace tspp::parser {

namespace diag = diagnostics;
using ast::NodeFlags;

namespace {

// Go builds this from a map, so its order is unspecified there; tspp uses the keyword table's order.
const std::vector<std::string>& viableKeywordSuggestions() {
  static const std::vector<std::string> suggestions = scanner::getViableKeywordSuggestions();
  return suggestions;
}

}  // namespace

void Parser::parseErrorForMissingSemicolonAfter(Node* node) {
  // Tagged template literals are sometimes used in places where only simple strings are allowed, i.e.:
  //   module `M1` {
  //   ^^^^^^^^^^^ This block is parsed as a template literal like module`M1`.
  if (node->kind == Kind::TaggedTemplateExpression) {
    parseErrorAtRange(skipRangeTrivia(node->asTaggedTemplateExpression()->template_->loc),
                      diag::Module_declaration_names_may_only_use_or_quoted_strings, {});
    return;
  }
  // Otherwise, if this isn't a well-known keyword-like identifier, give the generic fallback message.
  std::string_view expressionText;
  if (node->kind == Kind::Identifier) {
    expressionText = node->text();
  }
  if (expressionText.empty()) {
    parseErrorAtCurrentToken(diag::X_0_expected, scanner::tokenToString(Kind::SemicolonToken));
    return;
  }
  int32_t pos = scanner::skipTrivia(sourceText, node->pos());
  // Some known keywords are likely signs of syntax being used improperly.
  if (expressionText == "const" || expressionText == "let" || expressionText == "var") {
    parseErrorAt(pos, node->end(), diag::Variable_declaration_not_allowed_at_this_location);
    return;
  }
  if (expressionText == "declare") {
    // If a declared node failed to parse, it would have emitted a diagnostic already.
    return;
  }
  if (expressionText == "interface") {
    parseErrorForInvalidName(diag::Interface_name_cannot_be_0, diag::Interface_must_be_given_a_name,
                             Kind::OpenBraceToken);
    return;
  }
  if (expressionText == "is") {
    parseErrorAt(pos, scanner->tokenStart(),
                 diag::A_type_predicate_is_only_allowed_in_return_type_position_for_functions_and_methods);
    return;
  }
  if (expressionText == "module" || expressionText == "namespace") {
    parseErrorForInvalidName(diag::Namespace_name_cannot_be_0, diag::Namespace_must_be_given_a_name,
                             Kind::OpenBraceToken);
    return;
  }
  if (expressionText == "type") {
    parseErrorForInvalidName(diag::Type_alias_name_cannot_be_0, diag::Type_alias_must_be_given_a_name,
                             Kind::EqualsToken);
    return;
  }
  // The user alternatively might have misspelled or forgotten to add a space after a common keyword.
  std::string suggestion = core::getSpellingSuggestionForStrings(expressionText, viableKeywordSuggestions());
  if (suggestion.empty()) {
    suggestion = getSpaceSuggestion(expressionText);
  }
  if (!suggestion.empty()) {
    parseErrorAt(pos, node->end(), diag::Unknown_keyword_or_identifier_Did_you_mean_0, suggestion);
    return;
  }
  // Unknown tokens are handled with their own errors in the scanner
  if (token == Kind::Unknown) {
    return;
  }
  // Otherwise, we know this some kind of unknown word, not just a missing expected semicolon.
  parseErrorAt(pos, node->end(), diag::Unexpected_keyword_or_identifier);
}

std::string getSpaceSuggestion(std::string_view expressionText) {
  for (const std::string& keyword : viableKeywordSuggestions()) {
    if (expressionText.size() > keyword.size() + 2 && expressionText.starts_with(keyword)) {
      return keyword + " " + std::string(expressionText.substr(keyword.size()));
    }
  }
  return "";
}

void Parser::parseErrorForInvalidName(const diag::Message& nameDiagnostic, const diag::Message& blankDiagnostic,
                                      Kind tokenIfBlankName) {
  if (token == tokenIfBlankName) {
    parseErrorAtCurrentToken(blankDiagnostic);
  } else {
    parseErrorAtCurrentToken(nameDiagnostic, scanner->tokenValue());
  }
}

Node* Parser::parseInterfaceDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  parseExpected(Kind::InterfaceKeyword);
  Node* name = parseIdentifier();
  NodeList* typeParameters = parseTypeParameters();
  NodeList* heritageClauses = parseHeritageClauses(true /*isInterface*/);
  NodeList* members = parseObjectTypeMembers();
  Node* result =
      finishNode(factory->newInterfaceDeclaration(modifiers, name, typeParameters, heritageClauses, members), pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  return result;
}

Node* Parser::parseTypeAliasDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  parseExpected(Kind::TypeKeyword);
  if (hasPrecedingLineBreak()) {
    parseErrorAtCurrentToken(diag::Line_break_not_permitted_here);
  }
  Node* name = parseIdentifier();
  NodeList* typeParameters = parseTypeParameters();
  parseExpected(Kind::EqualsToken);
  Node* typeNode;
  if (token == Kind::IntrinsicKeyword && lookAhead(&Parser::nextIsNotDot)) {
    typeNode = parseKeywordTypeNode();
  } else {
    typeNode = parseType();
  }
  parseSemicolon();
  Node* result = finishNode(factory->newTypeAliasDeclaration(modifiers, name, typeParameters, typeNode), pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  return result;
}

bool Parser::nextIsNotDot() { return nextToken() != Kind::DotToken; }

// In an ambient declaration, the grammar only allows integer literals as initializers. In a non-ambient
// declaration, the grammar allows uninitialized members only in a ConstantEnumMemberSection, which starts at the
// beginning of an enum declaration or any time an integer literal initializer is encountered.
Node* Parser::parseEnumMember() {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  Node* name = parsePropertyName();
  Node* initializer = doInContext(NodeFlags::DisallowInContext, false, [this] { return parseInitializer(); });
  Node* result = finishNode(factory->newEnumMember(name, initializer), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseEnumDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
  parseExpected(Kind::EnumKeyword);
  Node* name = parseIdentifier();
  NodeList* members;
  if (parseExpected(Kind::OpenBraceToken)) {
    NodeFlags saveContextFlags = contextFlags;
    setContextFlags(NodeFlags::YieldContext | NodeFlags::AwaitContext, false);
    members = parseDelimitedList(PCEnumMembers, [this] { return parseEnumMember(); });
    contextFlags = saveContextFlags;
    parseExpected(Kind::CloseBraceToken);
  } else {
    members = createMissingList();
  }
  Node* result = finishNode(factory->newEnumDeclaration(modifiers, name, members), pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  statementHasAwaitIdentifier = saveHasAwaitIdentifier;
  return result;
}

Node* Parser::parseModuleDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  Kind keyword = Kind::ModuleKeyword;
  if (token == Kind::GlobalKeyword) {
    // global augmentation
    return parseAmbientExternalModuleDeclaration(pos, jsdoc, modifiers);
  }
  if (parseOptional(Kind::NamespaceKeyword)) {
    keyword = Kind::NamespaceKeyword;
  } else {
    parseExpected(Kind::ModuleKeyword);
    if (token == Kind::StringLiteral) {
      return parseAmbientExternalModuleDeclaration(pos, jsdoc, modifiers);
    }
  }
  return parseModuleOrNamespaceDeclaration(pos, jsdoc, modifiers, false /*nested*/, keyword);
}

Node* Parser::parseAmbientExternalModuleDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers) {
  Node* name;
  Kind keyword = Kind::ModuleKeyword;
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
  if (token == Kind::GlobalKeyword) {
    // parse 'global' as name of global scope augmentation
    name = parseIdentifier();
    keyword = Kind::GlobalKeyword;
  } else {
    // parse string literal
    name = parseLiteralExpression();
  }
  Node* attributes = nullptr;
  if (keyword == Kind::ModuleKeyword && parseOptional(Kind::WithKeyword)) {
    attributes = parseTypeLiteral();
  }
  Node* body = nullptr;
  if (token == Kind::OpenBraceToken) {
    body = parseModuleBlock();
  } else {
    parseSemicolon();
  }
  Node* result = finishNode(factory->newModuleDeclaration(modifiers, keyword, name, attributes, body), pos);
  withJSDoc(result, jsdoc);
  statementHasAwaitIdentifier = saveHasAwaitIdentifier;
  return result;
}

Node* Parser::parseModuleBlock() {
  int32_t pos = nodePos();
  NodeList* statements;
  if (parseExpected(Kind::OpenBraceToken)) {
    statements = parseList(PCBlockStatements, [this] { return parseStatement(); });
    parseExpected(Kind::CloseBraceToken);
  } else {
    statements = createMissingList();
  }
  return finishNode(factory->newModuleBlock(statements), pos);
}

Node* Parser::parseModuleOrNamespaceDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers,
                                                bool nested, Kind keyword) {
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
  Node* name;
  if (nested) {
    name = parseIdentifierName();
  } else {
    name = parseIdentifier();
  }
  Node* body;
  if (parseOptional(Kind::DotToken)) {
    Node* implicitExport = factory->newModifier(Kind::ExportKeyword);
    implicitExport->loc = core::newTextRange(nodePos(), nodePos());
    implicitExport->flags = NodeFlags::Reparsed;
    Node* exports[] = {implicitExport};
    ast::ModifierList* implicitModifiers = newModifierList(implicitExport->loc, exports);
    body = parseModuleOrNamespaceDeclaration(nodePos(), 0 /*jsdoc*/, implicitModifiers, true /*nested*/, keyword);
  } else {
    body = parseModuleBlock();
  }
  Node* result = finishNode(factory->newModuleDeclaration(modifiers, keyword, name, nullptr, body), pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  statementHasAwaitIdentifier = saveHasAwaitIdentifier;
  return result;
}

Node* Parser::parseImportDeclarationOrImportEqualsDeclaration(int32_t pos, JsdocScannerInfo jsdoc,
                                                              ast::ModifierList* modifiers) {
  parseExpected(Kind::ImportKeyword);
  int32_t afterImportPos = nodePos();
  // We don't parse the identifier here in await context, instead we will report a grammar error in the checker.
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
  Kind phaseModifierCandidate = currentImportPhaseModifier();
  Node* identifier = nullptr;
  if (isIdentifier()) {
    identifier = parseIdentifier();
  }
  Kind phaseModifier = Kind::Unknown;
  if (identifier != nullptr && identifier->text() == "type" &&
      (token != Kind::FromKeyword || (isIdentifier() && lookAhead(&Parser::nextTokenIsFromKeywordOrEqualsToken))) &&
      (isIdentifier() || tokenAfterImportDefinitelyProducesImportDeclaration())) {
    phaseModifier = Kind::TypeKeyword;
    identifier = nullptr;
    if (isIdentifier()) {
      identifier = parseIdentifier();
    }
  } else if (identifier != nullptr && phaseModifierCandidate != Kind::Unknown && shouldParseImportPhaseModifier()) {
    phaseModifier = phaseModifierCandidate;
    identifier = nullptr;
    if (isIdentifier()) {
      identifier = parseIdentifier();
    }
  }
  if (identifier != nullptr && tokenAfterImportedIdentifierAllowsImportEqualsDeclaration() &&
      phaseModifier != Kind::DeferKeyword && phaseModifier != Kind::SourceKeyword) {
    Node* importEquals = checkJSSyntax(
        parseImportEqualsDeclaration(pos, jsdoc, modifiers, identifier, phaseModifier == Kind::TypeKeyword));
    // Import= declaration is always parsed in an Await context, no need to reparse
    statementHasAwaitIdentifier = saveHasAwaitIdentifier;
    return importEquals;
  }
  Node* importClause =
      tryParseImportClause(identifier, afterImportPos, phaseModifier, false /*skipJSDocLeadingAsterisks*/);
  statementHasAwaitIdentifier = saveHasAwaitIdentifier;  // import clause is always parsed in an Await context
  Node* moduleSpecifier = parseModuleSpecifier();
  Node* attributes = tryParseImportAttributes();
  parseSemicolon();
  Node* result = finishNode(factory->newImportDeclaration(modifiers, importClause, moduleSpecifier, attributes), pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  return result;
}

bool Parser::nextTokenIsFromKeywordOrEqualsToken() {
  nextToken();
  return token == Kind::FromKeyword || token == Kind::EqualsToken;
}

bool Parser::shouldParseImportPhaseModifier() {
  switch (token) {
    case Kind::CommaToken:
    case Kind::EqualsToken:
      return false;
    case Kind::FromKeyword:
      if (lookAhead(&Parser::nextTokenIsTokenStringLiteral)) {
        return false;
      }
      break;
    default:
      break;
  }
  return true;
}

Kind Parser::currentImportPhaseModifier() {
  std::string_view text = scanner->tokenText();
  if (text == "defer") {
    return Kind::DeferKeyword;
  }
  if (text == "source") {
    return Kind::SourceKeyword;
  }
  return Kind::Unknown;
}

bool Parser::tokenAfterImportDefinitelyProducesImportDeclaration() {
  return token == Kind::AsteriskToken || token == Kind::OpenBraceToken;
}

bool Parser::tokenAfterImportedIdentifierAllowsImportEqualsDeclaration() {
  switch (token) {
    case Kind::CommaToken:
    case Kind::FromKeyword:
      return false;
    default:
      return true;
  }
}

Node* Parser::parseImportEqualsDeclaration(int32_t pos, JsdocScannerInfo jsdoc, ast::ModifierList* modifiers,
                                           Node* identifier, bool isTypeOnly) {
  parseExpected(Kind::EqualsToken);
  Node* moduleReference = parseModuleReference();
  parseSemicolon();
  Node* result =
      finishNode(factory->newImportEqualsDeclaration(modifiers, isTypeOnly, identifier, moduleReference), pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseModuleReference() {
  if (token == Kind::RequireKeyword && lookAhead(&Parser::nextTokenIsOpenParen)) {
    return parseExternalModuleReference();
  }
  return parseEntityName(false /*allowReservedWords*/, false /*allowPrivateName*/, nullptr /*diagnosticMessage*/);
}

Node* Parser::parseExternalModuleReference() {
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
  int32_t pos = nodePos();
  parseExpected(Kind::RequireKeyword);
  parseExpected(Kind::OpenParenToken);
  Node* expression = parseModuleSpecifier();
  parseExpected(Kind::CloseParenToken);
  Node* result = finishNode(factory->newExternalModuleReference(expression), pos);
  statementHasAwaitIdentifier = saveHasAwaitIdentifier;
  return result;
}

Node* Parser::parseModuleSpecifier() {
  if (token == Kind::StringLiteral) {
    return parseLiteralExpression();
  }
  // We allow arbitrary expressions here, even though the grammar only allows string literals. We check to ensure
  // that it is only a string literal later in the grammar check pass.
  return parseExpression();
}

Node* Parser::tryParseImportClause(Node* identifier, int32_t pos, Kind phaseModifier, bool skipJSDocLeadingAsterisks) {
  // ImportDeclaration:
  //  import ImportClause from ModuleSpecifier ;
  //  import ModuleSpecifier;
  if (identifier != nullptr || token == Kind::AsteriskToken || token == Kind::OpenBraceToken) {
    Node* importClause = parseImportClause(identifier, pos, phaseModifier, skipJSDocLeadingAsterisks);
    parseExpected(Kind::FromKeyword);
    return importClause;
  }
  if (phaseModifier == Kind::DeferKeyword || phaseModifier == Kind::SourceKeyword) {
    return finishNode(factory->newImportClause(phaseModifier, nullptr /*name*/, nullptr /*namedBindings*/), pos);
  }
  return nullptr;
}

Node* Parser::parseImportClause(Node* identifier, int32_t pos, Kind phaseModifier, bool skipJSDocLeadingAsterisks) {
  // ImportClause:
  //  ImportedDefaultBinding
  //  NameSpaceImport
  //  NamedImports
  //  ImportedDefaultBinding, NameSpaceImport
  //  ImportedDefaultBinding, NamedImports
  // If there was no default import or if there is comma token after default import parse namespace or named imports
  Node* namedBindings = nullptr;
  bool saveHasAwaitIdentifier = statementHasAwaitIdentifier;
  if (identifier == nullptr || parseOptional(Kind::CommaToken)) {
    if (skipJSDocLeadingAsterisks) {
      scanner->setSkipJSDocLeadingAsterisks(true);
    }
    if (token == Kind::AsteriskToken) {
      namedBindings = parseNamespaceImport();
    } else {
      namedBindings = parseNamedImports();
    }
    if (skipJSDocLeadingAsterisks) {
      scanner->setSkipJSDocLeadingAsterisks(false);
    }
  }
  Node* result = finishNode(factory->newImportClause(phaseModifier, identifier, namedBindings), pos);
  statementHasAwaitIdentifier = saveHasAwaitIdentifier;
  return result;
}

Node* Parser::parseNamespaceImport() {
  // NameSpaceImport:
  //  * as ImportedBinding
  int32_t pos = nodePos();
  parseExpected(Kind::AsteriskToken);
  parseExpected(Kind::AsKeyword);
  Node* name = parseIdentifier();
  return finishNode(factory->newNamespaceImport(name), pos);
}

}  // namespace tspp::parser

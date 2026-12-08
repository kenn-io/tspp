// Port of tsc/internal/parser/parser.go, part 11: JSX, unary expressions, left-hand-side, member and call
// expressions, tagged templates.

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

Node* Parser::parseJsxElementOrSelfClosingElementOrFragment(bool inExpressionContext, int32_t topInvalidNodePosition,
                                                            Node* openingTag, bool mustBeUnary) {
  int32_t pos = nodePos();
  Node* opening = parseJsxOpeningOrSelfClosingElementOrOpeningFragment(inExpressionContext);
  Node* result;
  switch (opening->kind) {
    case Kind::JsxOpeningElement: {
      NodeList* children = parseJsxChildren(opening);
      Node* closingElement;
      Node* lastChild = children->nodes.empty() ? nullptr : children->nodes.back();
      if (lastChild != nullptr && lastChild->kind == Kind::JsxElement &&
          !ast::tagNamesAreEquivalent(lastChild->asJsxElement()->openingElement->tagName(),
                                      lastChild->asJsxElement()->closingElement->tagName()) &&
          ast::tagNamesAreEquivalent(opening->tagName(), lastChild->asJsxElement()->closingElement->tagName())) {
        // when an unclosed JsxOpeningElement incorrectly parses its parent's JsxClosingElement, restructure
        // (<div>(...<span>...</div>)) --> (<div>(...<span>...</>)</div>) (no need to error; the parent will error)
        ast::JsxElement* last = lastChild->asJsxElement();
        int32_t end = last->children->end();
        Node* missingIdentifier = finishNodeWithEnd(newIdentifier(""), end, end);
        Node* newClosingElement = finishNodeWithEnd(factory->newJsxClosingElement(missingIdentifier), end, end);
        Node* newLast =
            finishNodeWithEnd(factory->newJsxElement(last->openingElement, last->children, newClosingElement),
                              last->openingElement->pos(), end);
        // force reset parent pointers from discarded parse result
        if (last->openingElement != nullptr) {
          last->openingElement->parent = newLast;
        }
        if (last->children != nullptr) {
          for (Node* c : last->children->nodes) {
            c->parent = newLast;
          }
        }
        newClosingElement->parent = newLast;
        std::vector<Node*> nodes(children->nodes.begin(), children->nodes.end() - 1);
        nodes.push_back(newLast);
        children = newNodeList(core::newTextRange(children->pos(), newLast->end()), nodes);
        closingElement = last->closingElement;
      } else {
        closingElement = parseJsxClosingElement(opening, inExpressionContext);
        if (!ast::tagNamesAreEquivalent(opening->tagName(), closingElement->tagName())) {
          if (openingTag != nullptr && ast::isJsxOpeningElement(openingTag) &&
              ast::tagNamesAreEquivalent(closingElement->tagName(), openingTag->tagName())) {
            // opening incorrectly matched with its parent's closing -- put error on opening
            parseErrorAtRange(opening->tagName()->loc, diag::JSX_element_0_has_no_corresponding_closing_tag,
                              {std::string(scanner::getTextOfNodeFromSourceText(sourceText, opening->tagName(),
                                                                                false /*includeTrivia*/))});
          } else {
            // other opening/closing mismatches -- put error on closing
            parseErrorAtRange(closingElement->tagName()->loc, diag::Expected_corresponding_JSX_closing_tag_for_0,
                              {std::string(scanner::getTextOfNodeFromSourceText(sourceText, opening->tagName(),
                                                                                false /*includeTrivia*/))});
          }
        }
      }
      result = finishNode(factory->newJsxElement(opening, children, closingElement), pos);
      closingElement->parent = result;  // force reset parent pointers from possibly discarded parse result
      break;
    }
    case Kind::JsxOpeningFragment: {
      NodeList* children = parseJsxChildren(opening);
      Node* closingFragment = parseJsxClosingFragment(inExpressionContext);
      result = finishNode(factory->newJsxFragment(opening, children, closingFragment), pos);
      break;
    }
    case Kind::JsxSelfClosingElement:
      // Nothing else to do for self-closing elements
      result = opening;
      break;
    default:
      core::fatal("Unhandled case in parseJsxElementOrSelfClosingElementOrFragment");
  }
  // If the user writes the invalid code '<div></div><div></div>' in an expression context (i.e. not wrapped in an
  // enclosing tag), we'll naively try to parse ^ this as a 'less than' operator and the remainder of the tag as
  // garbage, which will cause the formatter to badly mangle the JSX. Perform a speculative parse of a JSX element if
  // we see a < token so that we can wrap it in a synthetic binary expression so the formatter does less damage and
  // we can report a better error. Since JSX elements are invalid < operands anyway, this lookahead parse will only
  // occur in error scenarios of one sort or another. If we are in a unary context, we can't do this recovery; the
  // binary expression we return here is not a valid UnaryExpression and will cause problems later.
  if (!mustBeUnary && inExpressionContext && token == Kind::LessThanToken) {
    int32_t topBadPos = topInvalidNodePosition;
    if (topBadPos < 0) {
      topBadPos = result->pos();
    }
    Node* invalidElement =
        parseJsxElementOrSelfClosingElementOrFragment(true /*inExpressionContext*/, topBadPos, nullptr, false);
    Node* operatorToken = factory->newToken(Kind::CommaToken);
    operatorToken->loc = core::newTextRange(invalidElement->pos(), invalidElement->pos());
    parseErrorAt(scanner::skipTrivia(sourceText, topBadPos), invalidElement->end(),
                 diag::JSX_expressions_must_have_one_parent_element);
    result = finishNode(factory->newBinaryExpression(nullptr /*modifiers*/, result, nullptr /*typeNode*/, operatorToken,
                                                     invalidElement),
                        pos);
  }
  return result;
}

NodeList* Parser::parseJsxChildren(Node* openingTag) {
  int32_t pos = nodePos();
  ParsingContexts saveParsingContexts = parsingContexts;
  parsingContexts |= 1 << PCJsxChildren;
  NodeListBuilder list(listStack);
  for (;;) {
    Kind currentToken = scanner->reScanJsxToken(true /*allowMultilineJsxText*/);
    Node* child = parseJsxChild(openingTag, currentToken);
    if (child == nullptr) {
      break;
    }
    list.push_back(child);
    if (ast::isJsxOpeningElement(openingTag) && child->kind == Kind::JsxElement &&
        !ast::tagNamesAreEquivalent(child->asJsxElement()->openingElement->tagName(),
                                    child->asJsxElement()->closingElement->tagName()) &&
        ast::tagNamesAreEquivalent(openingTag->tagName(), child->asJsxElement()->closingElement->tagName())) {
      // stop after parsing a mismatched child like <div>...(<span></div>) in order to reattach the </div> higher
      break;
    }
  }
  parsingContexts = saveParsingContexts;
  return newNodeList(core::newTextRange(pos, nodePos()), list.nodes());
}

// Go names the second parameter token, which would shadow Parser::token here.
Node* Parser::parseJsxChild(Node* openingTag, Kind tok) {
  switch (tok) {
    case Kind::EndOfFile:
      // If we hit EOF, issue the error at the tag that lacks the closing element rather than at the end of the
      // file (which is useless)
      if (ast::isJsxOpeningFragment(openingTag)) {
        parseErrorAtRange(openingTag->loc, diag::JSX_fragment_has_no_corresponding_closing_tag, {});
      } else {
        // We want the error span to cover only 'Foo.Bar' in < Foo.Bar > or to cover only 'Foo' in < Foo >
        Node* tag = openingTag->tagName();
        int32_t start = std::min(scanner::skipTrivia(sourceText, tag->pos()), tag->end());
        parseErrorAt(start, tag->end(), diag::JSX_element_0_has_no_corresponding_closing_tag,
                     scanner::getTextOfNodeFromSourceText(sourceText, openingTag->tagName(), false /*includeTrivia*/));
      }
      return nullptr;
    case Kind::LessThanSlashToken:
    case Kind::ConflictMarkerTrivia:
      return nullptr;
    case Kind::JsxText:
    case Kind::JsxTextAllWhiteSpaces:
      return parseJsxText();
    case Kind::OpenBraceToken:
      return parseJsxExpression(false /*inExpressionContext*/);
    case Kind::LessThanToken:
      return parseJsxElementOrSelfClosingElementOrFragment(false /*inExpressionContext*/, -1 /*topInvalidNodePosition*/,
                                                           openingTag, false);
    default:
      core::fatal("Unhandled case in parseJsxChild");
  }
}

Node* Parser::parseJsxText() {
  int32_t pos = nodePos();
  Node* result = factory->newJsxText(scanner->tokenValue(), token == Kind::JsxTextAllWhiteSpaces);
  scanJsxText();
  return finishNode(result, pos);
}

Node* Parser::parseJsxExpression(bool inExpressionContext) {
  int32_t pos = nodePos();
  if (!parseExpected(Kind::OpenBraceToken)) {
    return nullptr;
  }
  Node* dotDotDotToken = nullptr;
  Node* expression = nullptr;
  if (token != Kind::CloseBraceToken) {
    if (!inExpressionContext) {
      dotDotDotToken = parseOptionalToken(Kind::DotDotDotToken);
    }
    // Only an AssignmentExpression is valid here per the JSX spec, but we can unambiguously parse a comma sequence
    // and provide a better error message in grammar checking.
    expression = parseExpression();
  }
  if (inExpressionContext) {
    parseExpected(Kind::CloseBraceToken);
  } else if (parseExpectedWithoutAdvancing(Kind::CloseBraceToken)) {
    scanJsxText();
  }
  return finishNode(factory->newJsxExpression(dotDotDotToken, expression), pos);
}

Kind Parser::scanJsxText() {
  token = scanner->scanJsxToken();
  return token;
}

Kind Parser::scanJsxIdentifier() {
  token = scanner->scanJsxIdentifier();
  return token;
}

Kind Parser::scanJsxAttributeValue() {
  token = scanner->scanJsxAttributeValue();
  return token;
}

Node* Parser::parseJsxClosingElement(Node* open, bool inExpressionContext) {
  int32_t pos = nodePos();
  parseExpected(Kind::LessThanSlashToken);
  Node* tagName = parseJsxElementName();
  if (parseExpectedWithDiagnostic(Kind::GreaterThanToken, nullptr /*diagnosticMessage*/, false /*shouldAdvance*/)) {
    // manually advance the scanner in order to look for jsx text inside jsx
    if (inExpressionContext || !ast::tagNamesAreEquivalent(open->tagName(), tagName)) {
      nextToken();
    } else {
      scanJsxText();
    }
  }
  return finishNode(factory->newJsxClosingElement(tagName), pos);
}

Node* Parser::parseJsxOpeningOrSelfClosingElementOrOpeningFragment(bool inExpressionContext) {
  int32_t pos = nodePos();
  parseExpected(Kind::LessThanToken);
  if (token == Kind::GreaterThanToken) {
    // See below for explanation of scanJsxText
    scanJsxText();
    return finishNode(factory->newJsxOpeningFragment(), pos);
  }
  Node* tagName = parseJsxElementName();
  NodeList* typeArguments = nullptr;
  if (!core::hasFlag(contextFlags, NodeFlags::JavaScriptFile)) {
    typeArguments = parseTypeArguments();
  }
  Node* attributes = parseJsxAttributes();
  Node* result;
  if (token == Kind::GreaterThanToken) {
    // Closing tag, so scan the immediately-following text with the JSX scanning instead of regular scanning to
    // avoid treating illegal characters (e.g. '#') as immediate scanning errors
    scanJsxText();
    result = factory->newJsxOpeningElement(tagName, typeArguments, attributes);
  } else {
    parseExpected(Kind::SlashToken);
    if (parseExpectedWithoutAdvancing(Kind::GreaterThanToken)) {
      if (inExpressionContext) {
        nextToken();
      } else {
        scanJsxText();
      }
    }
    result = factory->newJsxSelfClosingElement(tagName, typeArguments, attributes);
  }
  return finishNode(result, pos);
}

Node* Parser::parseJsxElementName() {
  int32_t pos = nodePos();
  // JsxElement can have name in the form of
  //      propertyAccessExpression
  //      primaryExpression in the form of an identifier and "this" keyword
  // We can't just simply use parseLeftHandSideExpressionOrHigher because then we will start consider class,function
  // etc as a keyword. We only want to consider "this" as a primaryExpression
  Node* initialExpression = parseJsxTagName();
  if (ast::isJsxNamespacedName(initialExpression)) {
    // `a:b.c` is invalid syntax, don't even look for the `.` if we parse `a:b`, and let `parseAttribute` report
    // "unexpected :" instead.
    return initialExpression;
  }
  Node* expression = initialExpression;
  while (parseOptional(Kind::DotToken)) {
    Node* name = parseRightSideOfDot(true /*allowIdentifierNames*/, false /*allowPrivateIdentifiers*/,
                                     false /*allowUnicodeEscapeSequenceInIdentifierName*/);
    expression = finishNode(factory->newPropertyAccessExpression(expression, nullptr, name, NodeFlags::None), pos);
  }
  return expression;
}

Node* Parser::parseJsxTagName() {
  int32_t pos = nodePos();
  scanJsxIdentifier();
  bool isThis = token == Kind::ThisKeyword;
  Node* tagName = parseJsxIdentifierName();
  if (parseOptional(Kind::ColonToken)) {
    scanJsxIdentifier();
    Node* name = parseJsxIdentifierName();
    return finishNode(factory->newJsxNamespacedName(tagName, name), pos);
  }
  if (isThis) {
    Node* result = factory->newKeywordExpression(Kind::ThisKeyword);
    return finishNode(result, pos);
  }
  return tagName;
}

Node* Parser::parseJsxIdentifierName() {
  if (token == Kind::PrivateIdentifier) {
    // '#' is not a valid JSX identifier character. Consume the private identifier and produce a missing identifier,
    // as parseRightSideOfDot does for `<a.#b />`.
    parseErrorAtCurrentToken(diag::Identifier_expected);
    nextToken();
    return createMissingIdentifier();
  }
  return parseIdentifierNameErrorOnUnicodeEscapeSequence();
}

Node* Parser::parseJsxAttributes() {
  int32_t pos = nodePos();
  NodeList* properties = parseList(PCJsxAttributes, [this] { return parseJsxAttribute(); });
  return finishNode(factory->newJsxAttributes(properties), pos);
}

Node* Parser::parseJsxAttribute() {
  if (token == Kind::OpenBraceToken) {
    return parseJsxSpreadAttribute();
  }
  int32_t pos = nodePos();
  Node* name = parseJsxAttributeName();
  Node* initializer = parseJsxAttributeValue();
  return finishNode(factory->newJsxAttribute(name, initializer), pos);
}

Node* Parser::parseJsxSpreadAttribute() {
  int32_t pos = nodePos();
  parseExpected(Kind::OpenBraceToken);
  parseExpected(Kind::DotDotDotToken);
  Node* expression = parseExpression();
  parseExpected(Kind::CloseBraceToken);
  return finishNode(factory->newJsxSpreadAttribute(expression), pos);
}

Node* Parser::parseJsxAttributeName() {
  int32_t pos = nodePos();
  scanJsxIdentifier();
  Node* attrName = parseJsxIdentifierName();
  if (parseOptional(Kind::ColonToken)) {
    scanJsxIdentifier();
    Node* name = parseJsxIdentifierName();
    return finishNode(factory->newJsxNamespacedName(attrName, name), pos);
  }
  return attrName;
}

Node* Parser::parseJsxAttributeValue() {
  if (token == Kind::EqualsToken) {
    if (scanJsxAttributeValue() == Kind::StringLiteral) {
      return parseLiteralExpression();
    }
    if (token == Kind::OpenBraceToken) {
      return parseJsxExpression(true /*inExpressionContext*/);
    }
    if (token == Kind::LessThanToken) {
      // An attribute value must be a single JsxAttributeValue, so don't allow the sibling-element recovery to wrap
      // it in a synthetic binary expression.
      return parseJsxElementOrSelfClosingElementOrFragment(true /*inExpressionContext*/, -1 /*topInvalidNodePosition*/,
                                                           nullptr /*openingTag*/, true /*mustBeUnary*/);
    }
    parseErrorAtCurrentToken(diag::X_or_JSX_element_expected);
  }
  return nullptr;
}

Node* Parser::parseJsxClosingFragment(bool inExpressionContext) {
  int32_t pos = nodePos();
  parseExpected(Kind::LessThanSlashToken);
  if (parseExpectedWithDiagnostic(Kind::GreaterThanToken, &diag::Expected_corresponding_closing_tag_for_JSX_fragment,
                                  false /*shouldAdvance*/)) {
    // manually advance the scanner in order to look for jsx text inside jsx
    if (inExpressionContext) {
      nextToken();
    } else {
      scanJsxText();
    }
  }
  return finishNode(factory->newJsxClosingFragment(), pos);
}

Node* Parser::parseSimpleUnaryExpression() {
  switch (token) {
    case Kind::PlusToken:
    case Kind::MinusToken:
    case Kind::TildeToken:
    case Kind::ExclamationToken:
      return parsePrefixUnaryExpression();
    case Kind::DeleteKeyword:
      return parseDeleteExpression();
    case Kind::TypeOfKeyword:
      return parseTypeOfExpression();
    case Kind::VoidKeyword:
      return parseVoidExpression();
    case Kind::LessThanToken:
      // Just like in parseUpdateExpression, we need to avoid parsing type assertions when in JSX and we see an
      // expression like "+ <foo> bar".
      if (languageVariant == core::LanguageVariant::JSX) {
        return parseJsxElementOrSelfClosingElementOrFragment(
            true /*inExpressionContext*/, -1 /*topInvalidNodePosition*/, nullptr /*openingTag*/, true /*mustBeUnary*/);
      }
      // This is modified UnaryExpression grammar in TypeScript
      //  UnaryExpression (modified):
      //      < type > UnaryExpression
      return parseTypeAssertion();
    case Kind::AwaitKeyword:
      if (isAwaitExpression()) {
        return parseAwaitExpression();
      }
      [[fallthrough]];
    default:
      return parseUpdateExpression();
  }
}

Node* Parser::parsePrefixUnaryExpression() {
  int32_t pos = nodePos();
  Kind operator_ = token;
  nextToken();
  return finishNode(factory->newPrefixUnaryExpression(operator_, parseSimpleUnaryExpression()), pos);
}

Node* Parser::parseDeleteExpression() {
  int32_t pos = nodePos();
  nextToken();
  return finishNode(factory->newDeleteExpression(parseSimpleUnaryExpression()), pos);
}

Node* Parser::parseTypeOfExpression() {
  int32_t pos = nodePos();
  nextToken();
  return finishNode(factory->newTypeOfExpression(parseSimpleUnaryExpression()), pos);
}

Node* Parser::parseVoidExpression() {
  int32_t pos = nodePos();
  nextToken();
  return finishNode(factory->newVoidExpression(parseSimpleUnaryExpression()), pos);
}

bool Parser::isAwaitExpression() {
  if (token == Kind::AwaitKeyword) {
    if (inAwaitContext()) {
      return true;
    }
    // here we are using similar heuristics as 'isYieldExpression'
    return lookAhead(&Parser::nextTokenIsIdentifierOrKeywordOrLiteralOnSameLine);
  }
  return false;
}

Node* Parser::parseAwaitExpression() {
  int32_t pos = nodePos();
  nextToken();
  return finishNode(factory->newAwaitExpression(parseSimpleUnaryExpression()), pos);
}

Node* Parser::parseTypeAssertion() {
  TSPP_ASSERT(languageVariant != core::LanguageVariant::JSX,
              "Type assertions should never be parsed in JSX; they should be parsed as comparisons or JSX "
              "elements/fragments.");
  int32_t pos = nodePos();
  parseExpected(Kind::LessThanToken);
  Node* typeNode = parseType();
  parseExpected(Kind::GreaterThanToken);
  Node* expression = parseSimpleUnaryExpression();
  return finishNode(factory->newTypeAssertion(typeNode, expression), pos);
}

Node* Parser::parseLeftHandSideExpressionOrHigher() {
  // Original Ecma:
  // LeftHandSideExpression: See 11.2
  //      NewExpression
  //      CallExpression
  //
  // Our simplification:
  //
  // LeftHandSideExpression: See 11.2
  //      MemberExpression
  //      CallExpression
  //
  // See comment in parseMemberExpressionOrHigher on how we replaced NewExpression with MemberExpression to make our
  // lives easier.
  //
  // to best understand the below code, it's important to see how CallExpression expands out into its own
  // productions:
  //
  // CallExpression:
  //      MemberExpression Arguments
  //      CallExpression Arguments
  //      CallExpression[Expression]
  //      CallExpression.IdentifierName
  //      import (AssignmentExpression)
  //      super Arguments
  //      super.IdentifierName
  //
  // Because of the recursion in these calls, we need to bottom out first. There are three bottom out states we can
  // run into: 1) We see 'super' which must start either of the last two CallExpression productions. 2) We see
  // 'import' which must start import call. 3)we have a MemberExpression which either completes the
  // LeftHandSideExpression, or starts the beginning of the first four CallExpression productions.
  int32_t pos = nodePos();
  Node* expression;
  if (token == Kind::ImportKeyword) {
    if (lookAhead(&Parser::nextTokenIsOpenParenOrLessThan)) {
      // We don't want to eagerly consume all import keyword as import call expression so we look ahead to find "("
      // For example:
      //      var foo3 = require("subfolder
      //      import * as foo1 from "module-from-node
      // We want this import to be a statement rather than import call expression
      sourceFlags |= NodeFlags::PossiblyContainsDynamicImport;
      expression = parseKeywordExpression();
    } else if (lookAhead(&Parser::nextTokenIsDot)) {
      // This is an 'import.*' metaproperty (i.e. 'import.meta')
      nextToken();  // advance past the 'import'
      nextToken();  // advance past the dot
      Node* name = parseImportMetaPropertyName();
      expression = finishNode(factory->newMetaProperty(Kind::ImportKeyword, name), pos);
      if (ast::isImportPhaseMetaProperty(expression)) {
        if (token == Kind::OpenParenToken || token == Kind::LessThanToken) {
          sourceFlags |= NodeFlags::PossiblyContainsDynamicImport;
        }
      } else {
        sourceFlags |= NodeFlags::PossiblyContainsImportMeta;
      }
    } else {
      expression = parseMemberExpressionOrHigher();
    }
  } else if (token == Kind::SuperKeyword) {
    expression = parseSuperExpression();
  } else {
    expression = parseMemberExpressionOrHigher();
  }
  // Now, we *may* be complete. However, we might have consumed the start of a CallExpression or OptionalExpression.
  // As such, we need to consume the rest of it here to be complete.
  return parseCallExpressionRest(pos, expression);
}

bool Parser::nextTokenIsDot() { return nextToken() == Kind::DotToken; }

Node* Parser::parseImportMetaPropertyName() {
  switch (token) {
    case Kind::DeferKeyword:
    case Kind::SourceKeyword:
      if (currentImportPhaseModifier() == Kind::Unknown) {
        parseErrorAtCurrentToken(diag::Keywords_cannot_contain_escape_characters);
      }
      break;
    default:
      break;
  }
  return parseIdentifierName();
}

Node* Parser::parseSuperExpression() {
  int32_t pos = nodePos();
  Node* expression = parseKeywordExpression();
  if (token == Kind::LessThanToken) {
    int32_t startPos = nodePos();
    NodeList* typeArguments = tryParseTypeArgumentsInExpression();
    if (typeArguments != nullptr) {
      if (isTemplateStartOfTaggedTemplate()) {
        // A template following `super<...>` parses as a tagged template whose tag is a recovered `super.` property
        // access. End the property access at `super` with a missing identifier at `startPos`, and place the type
        // arguments on the tagged template so they stay inside the AST with non-overlapping ranges. Only the
        // missing member access is reported, as for `super` followed by a template without type arguments.
        parseErrorAtCurrentToken(diag::X_super_must_be_followed_by_an_argument_list_or_member_access);
        Node* name = createMissingIdentifierAt(startPos);
        Node* access = finishNodeWithEnd(
            factory->newPropertyAccessExpression(expression, nullptr /*questionDotToken*/, name, NodeFlags::None), pos,
            startPos);
        return parseTaggedTemplateRest(pos, access, nullptr /*questionDotToken*/, typeArguments);
      }
      parseErrorAt(startPos, nodePos(), diag::X_super_may_not_use_type_arguments);
      expression = finishNode(factory->newExpressionWithTypeArguments(expression, typeArguments), pos);
    }
  }
  if (token == Kind::OpenParenToken || token == Kind::DotToken || token == Kind::OpenBracketToken) {
    return expression;
  }
  // If we have seen "super" it must be followed by '(' or '.'. If it wasn't then just try to parse out a '.' and
  // report an error.
  parseErrorAtCurrentToken(diag::X_super_must_be_followed_by_an_argument_list_or_member_access);
  // private names will never work with `super` (`super.#foo`), but that's a semantic error, not syntactic
  Node* name = parseRightSideOfDot(true /*allowIdentifierNames*/, true /*allowPrivateIdentifiers*/,
                                   true /*allowUnicodeEscapeSequenceInIdentifierName*/);
  return finishNode(
      factory->newPropertyAccessExpression(expression, nullptr /*questionDotToken*/, name, NodeFlags::None), pos);
}

bool Parser::isTemplateStartOfTaggedTemplate() {
  return token == Kind::NoSubstitutionTemplateLiteral || token == Kind::TemplateHead;
}

NodeList* Parser::tryParseTypeArgumentsInExpression() {
  // TypeArguments must not be parsed in JavaScript files to avoid ambiguity with binary operators. Check the cheap
  // preconditions before saving the parser state: unless the current token is `<` (or `<<`, which
  // reScanLessThanToken would split), there is nothing to speculatively parse and the mark/rewind would be a no-op.
  if (core::hasFlag(contextFlags, NodeFlags::JavaScriptFile) ||
      (token != Kind::LessThanToken && token != Kind::LessThanLessThanToken)) {
    return nullptr;
  }
  ParserState state = mark();
  if (reScanLessThanToken() == Kind::LessThanToken) {
    nextToken();
    NodeList* typeArguments = parseDelimitedList(PCTypeArguments, [this] { return parseType(); });
    // If it doesn't have the closing `>` then it's definitely not an type argument list.
    if (reScanGreaterThanToken() == Kind::GreaterThanToken) {
      nextToken();
      // We successfully parsed a type argument list. The next token determines whether we want to treat it as
      // such. If the type argument list is followed by `(` or a template literal, as in `f<number>(42)`, we favor
      // the type argument interpretation even though JavaScript would view it as a relational expression.
      if (canFollowTypeArgumentsInExpression()) {
        return typeArguments;
      }
    }
  }
  rewind(std::move(state));
  return nullptr;
}

bool Parser::canFollowTypeArgumentsInExpression() {
  switch (token) {
    // These tokens can follow a type argument list in a call expression:
    // foo<x>(
    // foo<T> `...`
    // foo<T> `...${100}...`
    case Kind::OpenParenToken:
    case Kind::NoSubstitutionTemplateLiteral:
    case Kind::TemplateHead:
      return true;
    // A type argument list followed by `<` never makes sense, and a type argument list followed by `>` is ambiguous
    // with a (re-scanned) `>>` operator, so we disqualify both. Also, in this context, `+` and `-` are unary
    // operators, not binary operators.
    case Kind::LessThanToken:
    case Kind::GreaterThanToken:
    case Kind::PlusToken:
    case Kind::MinusToken:
      return false;
    default:
      break;
  }
  // We favor the type argument list interpretation when it is immediately followed by a line break, a binary
  // operator, or something that can't start an expression.
  return hasPrecedingLineBreak() || isBinaryOperator() || !isStartOfExpression();
}

Node* Parser::parseMemberExpressionOrHigher() {
  // Note: to make our lives simpler, we decompose the NewExpression productions and place ObjectCreationExpression
  // and FunctionExpression into PrimaryExpression. like so:
  //
  //   PrimaryExpression : See 11.1
  //      this
  //      Identifier
  //      Literal
  //      ArrayLiteral
  //      ObjectLiteral
  //      (Expression)
  //      FunctionExpression
  //      new MemberExpression Arguments?
  //
  //   MemberExpression : See 11.2
  //      PrimaryExpression
  //      MemberExpression[Expression]
  //      MemberExpression.IdentifierName
  //
  //   CallExpression : See 11.2
  //      MemberExpression
  //      CallExpression Arguments
  //      CallExpression[Expression]
  //      CallExpression.IdentifierName
  //
  // Technically this is ambiguous. i.e. CallExpression defines:
  //
  //   CallExpression:
  //      CallExpression Arguments
  //
  // If you see: "new Foo()"
  //
  // Then that could be treated as a single ObjectCreationExpression, or it could be treated as the invocation of
  // "new Foo". We disambiguate that in code (to match the original grammar) by making sure that if we see an
  // ObjectCreationExpression we always consume arguments if they are there. So we treat "new Foo()" as an object
  // creation only, and not at all as an invocation. Another way to think about this is that for every "new" that we
  // see, we will consume an argument list if it is there as part of the *associated* object creation node. Any
  // additional argument lists we see, will become invocation expressions.
  //
  // Because there are no other places in the grammar now that refer to FunctionExpression or
  // ObjectCreationExpression, it is safe to push down into the PrimaryExpression production.
  //
  // Because CallExpression and MemberExpression are left recursive, we need to bottom out of the recursion
  // immediately. So we parse out a primary expression to start with.
  int32_t pos = nodePos();
  Node* expression = parsePrimaryExpression();
  return parseMemberExpressionRest(pos, expression, true /*allowOptionalChain*/);
}

Node* Parser::parseMemberExpressionRest(int32_t pos, Node* expression, bool allowOptionalChain) {
  for (;;) {
    Node* questionDotToken = nullptr;
    bool isPropertyAccess = false;
    if (allowOptionalChain && isStartOfOptionalPropertyOrElementAccessChain()) {
      questionDotToken = parseExpectedToken(Kind::QuestionDotToken);
      isPropertyAccess = tokenIsIdentifierOrKeyword(token);
    } else {
      isPropertyAccess = parseOptional(Kind::DotToken);
    }
    if (isPropertyAccess) {
      expression = parsePropertyAccessExpressionRest(pos, expression, questionDotToken);
      continue;
    }
    // when in the [Decorator] context, we do not parse ElementAccess as it could be part of a ComputedPropertyName
    if ((questionDotToken != nullptr || !inDecoratorContext()) && parseOptional(Kind::OpenBracketToken)) {
      expression = parseElementAccessExpressionRest(pos, expression, questionDotToken);
      continue;
    }
    if (isTemplateStartOfTaggedTemplate()) {
      // Absorb type arguments into TemplateExpression when preceding expression is ExpressionWithTypeArguments
      if (questionDotToken == nullptr && ast::isExpressionWithTypeArguments(expression)) {
        ast::ExpressionWithTypeArguments* original = expression->asExpressionWithTypeArguments();
        expression = parseTaggedTemplateRest(pos, original->expression, questionDotToken, original->typeArguments);
        unparseExpressionWithTypeArguments(original->expression, original->typeArguments, expression);
      } else {
        expression = parseTaggedTemplateRest(pos, expression, questionDotToken, nullptr /*typeArguments*/);
      }
      continue;
    }
    if (questionDotToken == nullptr) {
      if (token == Kind::ExclamationToken && !hasPrecedingLineBreak()) {
        nextToken();
        expression = checkJSSyntax(finishNode(factory->newNonNullExpression(expression, NodeFlags::None), pos));
        continue;
      }
      NodeList* typeArguments = tryParseTypeArgumentsInExpression();
      if (typeArguments != nullptr) {
        expression = finishNode(factory->newExpressionWithTypeArguments(expression, typeArguments), pos);
        continue;
      }
    }
    return expression;
  }
}

bool Parser::isStartOfOptionalPropertyOrElementAccessChain() {
  return token == Kind::QuestionDotToken && lookAhead(&Parser::nextTokenIsIdentifierOrKeywordOrOpenBracketOrTemplate);
}

bool Parser::nextTokenIsIdentifierOrKeywordOrOpenBracketOrTemplate() {
  nextToken();
  return tokenIsIdentifierOrKeyword(token) || token == Kind::OpenBracketToken || isTemplateStartOfTaggedTemplate();
}

Node* Parser::parsePropertyAccessExpressionRest(int32_t pos, Node* expression, Node* questionDotToken) {
  Node* name = parseRightSideOfDot(true /*allowIdentifierNames*/, true /*allowPrivateIdentifiers*/,
                                   true /*allowUnicodeEscapeSequenceInIdentifierName*/);
  bool isOptionalChain = questionDotToken != nullptr || tryReparseOptionalChain(expression);
  Node* propertyAccess = factory->newPropertyAccessExpression(
      expression, questionDotToken, name, isOptionalChain ? NodeFlags::OptionalChain : NodeFlags::None);
  if (isOptionalChain && ast::isPrivateIdentifier(name)) {
    parseErrorAtRange(skipRangeTrivia(name->loc), diag::An_optional_chain_cannot_contain_private_identifiers, {});
  }
  if (ast::isExpressionWithTypeArguments(expression)) {
    NodeList* typeArguments = expression->typeArgumentList();
    if (typeArguments != nullptr) {
      core::TextRange loc =
          core::newTextRange(typeArguments->pos() - 1, scanner::skipTrivia(sourceText, typeArguments->end()) + 1);
      parseErrorAtRange(loc, diag::An_instantiation_expression_cannot_be_followed_by_a_property_access, {});
    }
  }
  return finishNode(propertyAccess, pos);
}

bool Parser::tryReparseOptionalChain(Node* node) {
  if (core::hasFlag(node->flags, NodeFlags::OptionalChain)) {
    return true;
  }
  // check for an optional chain in a non-null expression
  if (ast::isNonNullExpression(node)) {
    Node* expr = node->expression();
    while (ast::isNonNullExpression(expr) && !core::hasFlag(expr->flags, NodeFlags::OptionalChain)) {
      expr = expr->expression();
    }
    if (core::hasFlag(expr->flags, NodeFlags::OptionalChain)) {
      // this is part of an optional chain. Walk down from `node` to `expression` and set the flag.
      while (ast::isNonNullExpression(node)) {
        node->flags |= NodeFlags::OptionalChain;
        node = node->expression();
      }
      return true;
    }
  }
  return false;
}

Node* Parser::parseElementAccessExpressionRest(int32_t pos, Node* expression, Node* questionDotToken) {
  Node* argumentExpression = createMissingIdentifier();
  if (token == Kind::CloseBracketToken) {
    parseErrorAt(nodePos(), nodePos(), diag::An_element_access_expression_should_take_an_argument);
  } else {
    argumentExpression = parseExpressionAllowIn();
  }
  parseExpected(Kind::CloseBracketToken);
  bool isOptionalChain = questionDotToken != nullptr || tryReparseOptionalChain(expression);
  return finishNode(factory->newElementAccessExpression(expression, questionDotToken, argumentExpression,
                                                        isOptionalChain ? NodeFlags::OptionalChain : NodeFlags::None),
                    pos);
}

Node* Parser::parseCallExpressionRest(int32_t pos, Node* expression) {
  for (;;) {
    expression = parseMemberExpressionRest(pos, expression, true /*allowOptionalChain*/);
    NodeList* typeArguments = nullptr;
    Node* questionDotToken = parseOptionalToken(Kind::QuestionDotToken);
    if (questionDotToken != nullptr) {
      typeArguments = tryParseTypeArgumentsInExpression();
      if (isTemplateStartOfTaggedTemplate()) {
        expression = parseTaggedTemplateRest(pos, expression, questionDotToken, typeArguments);
        continue;
      }
    }
    if (typeArguments != nullptr || token == Kind::OpenParenToken) {
      // Absorb type arguments into CallExpression when preceding expression is ExpressionWithTypeArguments
      if (questionDotToken == nullptr && expression->kind == Kind::ExpressionWithTypeArguments) {
        typeArguments = expression->typeArgumentList();
        expression = expression->asExpressionWithTypeArguments()->expression;
      }
      Node* inner = expression;
      NodeList* argumentList = parseArgumentList();
      bool isOptionalChain = questionDotToken != nullptr || tryReparseOptionalChain(expression);
      expression = checkCommonJSModuleIndicator(checkJSSyntax(
          finishNode(factory->newCallExpression(expression, questionDotToken, typeArguments, argumentList,
                                                isOptionalChain ? NodeFlags::OptionalChain : NodeFlags::None),
                     pos)));
      unparseExpressionWithTypeArguments(inner, typeArguments, expression);
      continue;
    }
    if (questionDotToken != nullptr) {
      // We parsed `?.` but then failed to parse anything, so report a missing identifier here.
      parseErrorAtCurrentToken(diag::Identifier_expected);
      Node* name = createMissingIdentifier();
      expression = finishNode(
          factory->newPropertyAccessExpression(expression, questionDotToken, name, NodeFlags::OptionalChain), pos);
    }
    break;
  }
  return expression;
}

NodeList* Parser::parseArgumentList() {
  parseExpected(Kind::OpenParenToken);
  NodeList* result = parseDelimitedList(PCArgumentExpressions, [this] { return parseArgumentExpression(); });
  parseExpected(Kind::CloseParenToken);
  return result;
}

Node* Parser::parseArgumentExpression() {
  return doInContext(NodeFlags::DisallowInContext | NodeFlags::DecoratorContext, false,
                     [this] { return parseArgumentOrArrayLiteralElement(); });
}

Node* Parser::parseArgumentOrArrayLiteralElement() {
  switch (token) {
    case Kind::DotDotDotToken:
      return parseSpreadElement();
    case Kind::CommaToken:
      return finishNode(factory->newOmittedExpression(), nodePos());
    default:
      return parseAssignmentExpressionOrHigher();
  }
}

Node* Parser::parseSpreadElement() {
  int32_t pos = nodePos();
  parseExpected(Kind::DotDotDotToken);
  Node* expression = parseAssignmentExpressionOrHigher();
  return finishNode(factory->newSpreadElement(expression), pos);
}

Node* Parser::parseTaggedTemplateRest(int32_t pos, Node* tag, Node* questionDotToken, NodeList* typeArguments) {
  Node* template_;
  if (token == Kind::NoSubstitutionTemplateLiteral) {
    reScanTemplateToken(true /*isTaggedTemplate*/);
    template_ = parseLiteralExpression();
  } else {
    template_ = parseTemplateExpression(true /*isTaggedTemplate*/);
  }
  bool isOptionalChain = questionDotToken != nullptr || core::hasFlag(tag->flags, NodeFlags::OptionalChain);
  return checkJSSyntax(
      finishNode(factory->newTaggedTemplateExpression(tag, questionDotToken, typeArguments, template_,
                                                      isOptionalChain ? NodeFlags::OptionalChain : NodeFlags::None),
                 pos));
}

Node* Parser::parseTemplateExpression(bool isTaggedTemplate) {
  int32_t pos = nodePos();
  Node* head = parseTemplateHead(isTaggedTemplate);
  NodeList* templateSpans = parseTemplateSpans(isTaggedTemplate);
  return finishNode(factory->newTemplateExpression(head, templateSpans), pos);
}

NodeList* Parser::parseTemplateSpans(bool isTaggedTemplate) {
  int32_t pos = nodePos();
  NodeListBuilder list(listStack);
  for (;;) {
    Node* span = parseTemplateSpan(isTaggedTemplate);
    list.push_back(span);
    if (span->asTemplateSpan()->literal->kind != Kind::TemplateMiddle) {
      break;
    }
  }
  return newNodeList(core::newTextRange(pos, nodePos()), list.nodes());
}

Node* Parser::parseTemplateSpan(bool isTaggedTemplate) {
  int32_t pos = nodePos();
  Node* expression = parseExpressionAllowIn();
  Node* literal = parseLiteralOfTemplateSpan(isTaggedTemplate);
  return finishNode(factory->newTemplateSpan(expression, literal), pos);
}

}  // namespace tspp::parser

// Port of tsc/internal/parser/parser.go, part 10: arrow functions, conditional, binary, unary and update
// expressions.

#include <vector>

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "scanner/scanner.hpp"

namespace tspp::parser {

namespace diag = diagnostics;
using ast::NodeFlags;
using ast::OperatorPrecedence;

core::Tristate Parser::nextIsParenthesizedArrowFunctionExpression() {
  if (token == Kind::AsyncKeyword) {
    nextToken();
    if (hasPrecedingLineBreak()) {
      return core::Tristate::False;
    }
    if (token != Kind::OpenParenToken && token != Kind::LessThanToken) {
      return core::Tristate::False;
    }
  }
  Kind first = token;
  Kind second = nextToken();
  if (first == Kind::OpenParenToken) {
    if (second == Kind::CloseParenToken) {
      // Simple cases: "() =>", "(): ", and "() {". This is an arrow function with no parameters. The last one is not
      // actually an arrow function, but this is probably what the user intended.
      Kind third = nextToken();
      switch (third) {
        case Kind::EqualsGreaterThanToken:
        case Kind::ColonToken:
        case Kind::OpenBraceToken:
          return core::Tristate::True;
        default:
          break;
      }
      return core::Tristate::False;
    }
    // If encounter "([" or "({", this could be the start of a binding pattern.
    // Examples:
    //      ([ x ]) => { }
    //      ({ x }) => { }
    //      ([ x ])
    //      ({ x })
    if (second == Kind::OpenBracketToken || second == Kind::OpenBraceToken) {
      return core::Tristate::Unknown;
    }
    // Simple case: "(..." This is an arrow function with a rest parameter.
    if (second == Kind::DotDotDotToken) {
      return core::Tristate::True;
    }
    // Check for "(xxx yyy", where xxx is a modifier and yyy is an identifier. This isn't actually allowed, but we
    // want to treat it as a lambda so we can provide a good error message.
    if (ast::isModifierKind(second) && second != Kind::AsyncKeyword && lookAhead(&Parser::nextTokenIsIdentifier)) {
      if (nextToken() == Kind::AsKeyword) {
        // https://github.com/microsoft/TypeScript/issues/44466
        return core::Tristate::False;
      }
      return core::Tristate::True;
    }
    // If we had "(" followed by something that's not an identifier, then this definitely doesn't look like a
    // lambda. "this" is not valid, but we want to parse it and then give a semantic error.
    if (!isIdentifier() && second != Kind::ThisKeyword) {
      return core::Tristate::False;
    }
    switch (nextToken()) {
      case Kind::ColonToken:
        // If we have something like "(a:", then we must have a type-annotated parameter in an arrow function
        // expression.
        return core::Tristate::True;
      case Kind::QuestionToken:
        nextToken();
        // If we have "(a?:" or "(a?," or "(a?=" or "(a?)" then it is definitely a lambda.
        if (token == Kind::ColonToken || token == Kind::CommaToken || token == Kind::EqualsToken ||
            token == Kind::CloseParenToken) {
          return core::Tristate::True;
        }
        // Otherwise it is definitely not a lambda.
        return core::Tristate::False;
      case Kind::CommaToken:
      case Kind::EqualsToken:
      case Kind::CloseParenToken:
        // If we have "(a," or "(a=" or "(a)" this *could* be an arrow function
        return core::Tristate::Unknown;
      default:
        break;
    }
    // It is definitely not an arrow function
    return core::Tristate::False;
  }
  TSPP_ASSERT(first == Kind::LessThanToken, "expected ( or < before a parenthesized arrow function");
  // If we have "<" not followed by an identifier, then this definitely is not an arrow function.
  if (!isIdentifier() && token != Kind::ConstKeyword) {
    return core::Tristate::False;
  }
  // JSX overrides
  if (languageVariant == core::LanguageVariant::JSX) {
    bool isArrowFunctionInJsx = lookAhead([this] {
      parseOptional(Kind::ConstKeyword);
      Kind third = nextToken();
      if (third == Kind::ExtendsKeyword) {
        Kind fourth = nextToken();
        switch (fourth) {
          case Kind::EqualsToken:
          case Kind::GreaterThanToken:
          case Kind::SlashToken:
            return false;
          default:
            break;
        }
        return true;
      }
      if (third == Kind::CommaToken || third == Kind::EqualsToken) {
        return true;
      }
      return false;
    });
    if (isArrowFunctionInJsx) {
      return core::Tristate::True;
    }
    return core::Tristate::False;
  }
  // This *could* be a parenthesized arrow function.
  return core::Tristate::Unknown;
}

Node* Parser::tryParseParenthesizedArrowFunctionExpression(bool allowReturnTypeInArrowFunction) {
  core::Tristate tristate = isParenthesizedArrowFunctionExpression();
  if (tristate == core::Tristate::False) {
    // It's definitely not a parenthesized arrow function expression.
    return nullptr;
  }
  // If we definitely have an arrow function, then we can just parse one, not requiring a following => or { token.
  // Otherwise, we *might* have an arrow function. Try to parse it out, but don't allow any ambiguity, and return
  // 'undefined' if this could be an expression instead.
  if (tristate == core::Tristate::True) {
    return parseParenthesizedArrowFunctionExpression(true /*allowAmbiguity*/, true /*allowReturnTypeInArrowFunction*/);
  }
  ParserState state = mark();
  Node* result = parsePossibleParenthesizedArrowFunctionExpression(allowReturnTypeInArrowFunction);
  if (result == nullptr) {
    rewind(std::move(state));
  }
  return result;
}

Node* Parser::parseParenthesizedArrowFunctionExpression(bool allowAmbiguity, bool allowReturnTypeInArrowFunction) {
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  ast::ModifierList* modifiers = parseModifiersForArrowFunction();
  bool isAsync = modifierListHasAsync(modifiers);
  ParseFlags signatureFlags = isAsync ? ParseFlags::Await : ParseFlags::None;
  // Arrow functions are never generators.
  //
  // If we're speculatively parsing a signature for a parenthesized arrow function, then we have to have a complete
  // parameter list. Otherwise we might see something like
  //   a => (b => c)
  // And think that "(b =>" was actually a parenthesized arrow function with a missing close paren.
  NodeList* typeParameters = parseTypeParameters();
  NodeList* parameters;
  if (!parseExpected(Kind::OpenParenToken)) {
    if (!allowAmbiguity) {
      return nullptr;
    }
    parameters = createMissingList();
  } else {
    if (!allowAmbiguity) {
      NodeList* maybeParameters = parseParametersWorker(signatureFlags, allowAmbiguity);
      if (maybeParameters == nullptr) {
        return nullptr;
      }
      parameters = maybeParameters;
    } else {
      parameters = parseParametersWorker(signatureFlags, allowAmbiguity);
    }
    if (!parseExpected(Kind::CloseParenToken) && !allowAmbiguity) {
      return nullptr;
    }
  }
  bool hasReturnColon = token == Kind::ColonToken;
  Node* returnType = parseReturnType(Kind::ColonToken, false /*isType*/);
  if (returnType != nullptr && !allowAmbiguity && typeHasArrowFunctionBlockingParseError(returnType)) {
    return nullptr;
  }
  // Parsing a signature isn't enough. Parenthesized arrow signatures often look like other valid expressions. For
  // instance:
  //  - "(x = 10)" is an assignment expression parsed as a signature with a default parameter value.
  //  - "(x,y)" is a comma expression parsed as a signature with two parameters.
  //  - "a ? (b): c" will have "(b):" parsed as a signature with a return type annotation.
  //  - "a ? (b): function() {}" will too, since function() is a valid JSDoc function type.
  //  - "a ? (b): (function() {})" as well, but inside of a parenthesized type with an arbitrary amount of nesting.
  //
  // So we need just a bit of lookahead to ensure that it can only be a signature.
  Node* unwrappedType = returnType;
  while (unwrappedType != nullptr && unwrappedType->kind == Kind::ParenthesizedType) {
    unwrappedType = unwrappedType->type();  // Skip parens if need be
  }
  if (!allowAmbiguity && token != Kind::EqualsGreaterThanToken && token != Kind::OpenBraceToken) {
    // Returning undefined here will cause our caller to rewind to where we started from.
    return nullptr;
  }
  // If we have an arrow, then try to parse the body. Even if not, try to parse if we have an opening brace, just in
  // case we're in an error state.
  Kind lastToken = token;
  Node* equalsGreaterThanToken = parseExpectedToken(Kind::EqualsGreaterThanToken);
  Node* body;
  if (lastToken == Kind::EqualsGreaterThanToken || lastToken == Kind::OpenBraceToken) {
    body = parseArrowFunctionExpressionBody(isAsync, allowReturnTypeInArrowFunction);
  } else {
    body = parseIdentifier();
  }
  // Given:
  //     x ? y => ({ y }) : z => ({ z })
  // We try to parse the body of the first arrow function by looking at:
  //     ({ y }) : z => ({ z })
  // This is a valid arrow function with "z" as the return type.
  //
  // But, if we're in the true side of a conditional expression, this colon terminates the expression, so we cannot
  // allow a return type if we aren't certain whether or not the preceding text was parsed as a parameter list.
  //
  // For example,
  //     a() ? (b: number, c?: string): void => d() : e
  // is determined by isParenthesizedArrowFunctionExpression to unambiguously be an arrow expression, so we allow a
  // return type.
  if (!allowReturnTypeInArrowFunction && hasReturnColon) {
    // However, if the arrow function we were able to parse is followed by another colon as in:
    //     a ? (x): string => x : null
    // Then allow the arrow function, and treat the second colon as terminating the conditional expression. It's
    // okay to do this because this code would be a syntax error in JavaScript (as the second colon shouldn't be
    // there).
    if (token != Kind::ColonToken) {
      return nullptr;
    }
  }
  Node* result = finishNode(factory->newArrowFunction(modifiers, typeParameters, parameters, returnType,
                                                      nullptr /*fullSignature*/, equalsGreaterThanToken, body),
                            pos);
  withJSDoc(result, jsdoc);
  checkJSSyntax(result);
  return result;
}

ast::ModifierList* Parser::parseModifiersForArrowFunction() {
  if (token == Kind::AsyncKeyword) {
    int32_t pos = nodePos();
    nextToken();
    Node* modifier = finishNode(factory->newModifier(Kind::AsyncKeyword), pos);
    Node* nodes[] = {modifier};
    return newModifierList(modifier->loc, nodes);
  }
  return nullptr;
}

// If true, we should abort parsing an error function.
bool typeHasArrowFunctionBlockingParseError(Node* node) {
  switch (node->kind) {
    case Kind::TypeReference:
      return ast::nodeIsMissing(node->asTypeReferenceNode()->typeName);
    case Kind::FunctionType:
    case Kind::ConstructorType:
      return isMissingNodeList(node->functionLikeData()->parameters) ||
             typeHasArrowFunctionBlockingParseError(node->type());
    case Kind::ParenthesizedType:
      return typeHasArrowFunctionBlockingParseError(node->type());
    default:
      return false;
  }
}

Node* Parser::parseArrowFunctionExpressionBody(bool isAsync, bool allowReturnTypeInArrowFunction) {
  if (token == Kind::OpenBraceToken) {
    return parseFunctionBlock(isAsync ? ParseFlags::Await : ParseFlags::None, nullptr /*diagnosticMessage*/);
  }
  if (token != Kind::SemicolonToken && token != Kind::FunctionKeyword && token != Kind::ClassKeyword &&
      isStartOfStatement() && !isStartOfExpressionStatement()) {
    // Check if we got a plain statement (i.e. no expression-statements, no function/class expressions/declarations)
    //
    // Here we try to recover from a potential error situation in the case where the user meant to supply a block.
    // For example, if the user wrote:
    //
    //  a =>
    //      let v = 0;
    //  }
    //
    // they may be missing an open brace. Check to see if that's the case so we can try to recover better. If we
    // don't do this, then the next close curly we see may end up preemptively closing the containing construct.
    //
    // Note: even when 'IgnoreMissingOpenBrace' is passed, parseBody will still error.
    return parseFunctionBlock(ParseFlags::IgnoreMissingOpenBrace | (isAsync ? ParseFlags::Await : ParseFlags::None),
                              nullptr /*diagnosticMessage*/);
  }
  NodeFlags saveContextFlags = contextFlags;
  setContextFlags(NodeFlags::AwaitContext, isAsync);
  setContextFlags(NodeFlags::YieldContext, false);
  Node* node = parseAssignmentExpressionOrHigherWorker(allowReturnTypeInArrowFunction);
  contextFlags = saveContextFlags;
  return node;
}

bool Parser::isStartOfExpressionStatement() {
  // As per the grammar, none of '{' or 'function' or 'class' can start an expression statement.
  return token != Kind::OpenBraceToken && token != Kind::FunctionKeyword && token != Kind::ClassKeyword &&
         token != Kind::AtToken && isStartOfExpression();
}

Node* Parser::parsePossibleParenthesizedArrowFunctionExpression(bool allowReturnTypeInArrowFunction) {
  int32_t tokenPos = scanner->tokenStart();
  if (notParenthesizedArrow.contains(tokenPos)) {
    return nullptr;
  }
  Node* result = parseParenthesizedArrowFunctionExpression(false /*allowAmbiguity*/, allowReturnTypeInArrowFunction);
  if (result == nullptr) {
    notParenthesizedArrow.insert(tokenPos);
  }
  return result;
}

Node* Parser::tryParseAsyncSimpleArrowFunctionExpression(bool allowReturnTypeInArrowFunction) {
  // We do a check here so that we won't be doing unnecessarily call to "lookAhead"
  if (token == Kind::AsyncKeyword && lookAhead(&Parser::nextIsUnParenthesizedAsyncArrowFunction)) {
    int32_t pos = nodePos();
    JsdocScannerInfo jsdoc = jsdocScannerInfo();
    ast::ModifierList* asyncModifier = parseModifiersForArrowFunction();
    Node* expr = parseBinaryExpressionOrHigher(OperatorPrecedence::Lowest);
    return parseSimpleArrowFunctionExpression(pos, expr, allowReturnTypeInArrowFunction, jsdoc, asyncModifier);
  }
  return nullptr;
}

bool Parser::nextIsUnParenthesizedAsyncArrowFunction() {
  // AsyncArrowFunctionExpression:
  //      1) async[no LineTerminator here]AsyncArrowBindingIdentifier[?Yield][no LineTerminator
  //      here]=>AsyncConciseBody[?In] 2) CoverCallExpressionAndAsyncArrowHead[?Yield, ?Await][no LineTerminator
  //      here]=>AsyncConciseBody[?In]
  if (token == Kind::AsyncKeyword) {
    nextToken();
    // If the "async" is followed by "=>" token then it is not a beginning of an async arrow-function but instead a
    // simple arrow-function which will be parsed inside "parseAssignmentExpressionOrHigher"
    if (hasPrecedingLineBreak() || token == Kind::EqualsGreaterThanToken) {
      return false;
    }
    // Check for un-parenthesized AsyncArrowFunction
    if (!isIdentifier()) {
      return false;
    }
    nextTokenWithoutCheck();
    return !hasPrecedingLineBreak() && token == Kind::EqualsGreaterThanToken;
  }
  return false;
}

Node* Parser::parseSimpleArrowFunctionExpression(int32_t pos, Node* identifier, bool allowReturnTypeInArrowFunction,
                                                 JsdocScannerInfo jsdoc, ast::ModifierList* asyncModifier) {
  TSPP_ASSERT(token == Kind::EqualsGreaterThanToken,
              "parseSimpleArrowFunctionExpression should only have been called if we had a =>");
  Node* parameter = finishNode(
      factory->newParameterDeclaration(nullptr /*modifiers*/, nullptr /*dotDotDotToken*/, identifier,
                                       nullptr /*questionToken*/, nullptr /*typeNode*/, nullptr /*initializer*/),
      identifier->pos());
  Node* parameterNodes[] = {parameter};
  NodeList* parameters = newNodeList(parameter->loc, parameterNodes);
  Node* equalsGreaterThanToken = parseExpectedToken(Kind::EqualsGreaterThanToken);
  Node* body = parseArrowFunctionExpressionBody(asyncModifier != nullptr /*isAsync*/, allowReturnTypeInArrowFunction);
  Node* result = finishNode(
      factory->newArrowFunction(asyncModifier, nullptr /*typeParameters*/, parameters, nullptr /*returnType*/,
                                nullptr /*fullSignature*/, equalsGreaterThanToken, body),
      pos);
  withJSDoc(result, jsdoc);
  return result;
}

Node* Parser::parseConditionalExpressionRest(Node* leftOperand, int32_t pos, bool allowReturnTypeInArrowFunction) {
  // Note: we are passed in an expression which was produced from parseBinaryExpressionOrHigher.
  Node* questionToken = parseOptionalToken(Kind::QuestionToken);
  if (questionToken == nullptr) {
    return leftOperand;
  }
  // Note: we explicitly 'allowIn' in the whenTrue part of the condition expression, and we do not that for the
  // 'whenFalse' part.
  NodeFlags saveContextFlags = contextFlags;
  setContextFlags(NodeFlags::DisallowInContext, false);
  Node* trueExpression = parseAssignmentExpressionOrHigherWorker(false /*allowReturnTypeInArrowFunction*/);
  contextFlags = saveContextFlags;
  Node* colonToken = parseExpectedToken(Kind::ColonToken);
  Node* falseExpression;
  if (ast::nodeIsPresent(colonToken)) {
    falseExpression = parseAssignmentExpressionOrHigherWorker(allowReturnTypeInArrowFunction);
  } else {
    falseExpression = createMissingIdentifier();
  }
  return finishNode(
      factory->newConditionalExpression(leftOperand, questionToken, trueExpression, colonToken, falseExpression), pos);
}

Node* Parser::parseBinaryExpressionOrHigher(OperatorPrecedence precedence) {
  int32_t pos = nodePos();
  Node* leftOperand = parseUnaryExpressionOrHigher();
  return parseBinaryExpressionRest(precedence, leftOperand, pos);
}

// shouldConsumeBinaryOperator reports whether an operator binds before the operator represented by
// currentPrecedence. At equal precedence, only the right-associative exponentiation operator binds first.
bool shouldConsumeBinaryOperator(Kind operator_, OperatorPrecedence operatorPrecedence,
                                 OperatorPrecedence currentPrecedence) {
  if (operatorPrecedence > currentPrecedence) {
    return true;
  }
  return operatorPrecedence == currentPrecedence && operator_ == Kind::AsteriskAsteriskToken;
}

Node* Parser::parseBinaryExpressionRest(OperatorPrecedence precedence, Node* leftOperand, int32_t pos) {
  Node* lastOperand = leftOperand;
  for (;;) {
    // We either have a binary operator here, or we're finished. We call reScanGreaterToken so that we merge token
    // sequences like > and = into >=
    Kind operator_ = reScanGreaterThanToken();
    OperatorPrecedence newPrecedence = ast::getBinaryOperatorPrecedence(operator_);
    // Check the precedence to see if we should "take" this operator
    // - For left associative operator (all operator but **), consume the operator, recursively call the function
    //   below, and parse binaryExpression as a rightOperand of the caller if the new precedence of the operator is
    //   greater then or equal to the current precedence.
    //   For example:
    //      a - b - c;
    //            ^token; leftOperand = b. Return b to the caller as a rightOperand
    //      a * b - c
    //            ^token; leftOperand = b. Return b to the caller as a rightOperand
    //      a - b * c;
    //            ^token; leftOperand = b. Return b * c to the caller as a rightOperand
    // - For right associative operator (**), consume the operator, recursively call the function and parse
    //   binaryExpression as a rightOperand of the caller if the new precedence of the operator is strictly grater
    //   than the current precedence
    //   For example:
    //      a ** b ** c;
    //             ^^token; leftOperand = b. Return b ** c to the caller as a rightOperand
    //      a - b ** c;
    //            ^^token; leftOperand = b. Return b ** c to the caller as a rightOperand
    //      a ** b - c
    //             ^token; leftOperand = b. Return b to the caller as a rightOperand
    if (!shouldConsumeBinaryOperator(operator_, newPrecedence, precedence)) {
      break;
    }
    if (hasPrecedingLineBreak() && (scanner->hasUnicodeEscape() || scanner->hasExtendedUnicodeEscape()) &&
        ast::nodeIsPresent(leftOperand)) {
      break;
    }
    if (operator_ == Kind::InKeyword && inDisallowInContext()) {
      break;
    }
    if (operator_ == Kind::AsKeyword || operator_ == Kind::SatisfiesKeyword) {
      // Make sure we *do* perform ASI for constructs like this:
      //    var x = foo
      //    as (Bar)
      // This should be parsed as an initialized variable, followed by a function call to 'as' with the argument
      // 'Bar'
      if (hasPrecedingLineBreak()) {
        break;
      }
      nextToken();
      // When we have 'a ## b as SomeType $$ c' or 'a ## b satisfies SomeType $$ c', where ## and $$ are binary
      // operators, we want to stop parsing when $$ would bind before ## after erasing the assertion. See
      // https://github.com/microsoft/TypeScript/issues/63527.
      OperatorPrecedence lastPrecedence = OperatorPrecedence::Highest;
      Kind unaryOperator = Kind::Unknown;
      // Unary expressions cannot be exposed on the left of '**', but update expressions can.
      switch (lastOperand->kind) {
        case Kind::BinaryExpression:
          lastPrecedence = ast::getBinaryOperatorPrecedence(lastOperand->asBinaryExpression()->operatorToken->kind);
          break;
        case Kind::PrefixUnaryExpression: {
          Kind op = lastOperand->asPrefixUnaryExpression()->operator_;
          if (op != Kind::PlusPlusToken && op != Kind::MinusMinusToken) {
            unaryOperator = op;
          }
          break;
        }
        case Kind::DeleteExpression:
          unaryOperator = Kind::DeleteKeyword;
          break;
        case Kind::TypeOfExpression:
          unaryOperator = Kind::TypeOfKeyword;
          break;
        case Kind::VoidExpression:
          unaryOperator = Kind::VoidKeyword;
          break;
        case Kind::AwaitExpression:
          unaryOperator = Kind::AwaitKeyword;
          break;
        case Kind::TypeAssertionExpression:
          unaryOperator = Kind::LessThanToken;
          break;
        default:
          break;
      }
      if (operator_ == Kind::SatisfiesKeyword) {
        leftOperand = makeSatisfiesExpression(leftOperand, parseType());
      } else {
        leftOperand = makeAsExpression(leftOperand, parseType());
      }
      // Stop if the next operator would bind before the last operator when the assertion is erased.
      Kind nextOperator = reScanGreaterThanToken();
      OperatorPrecedence nextPrecedence = ast::getBinaryOperatorPrecedence(nextOperator);
      if (nextOperator == Kind::AsteriskAsteriskToken && unaryOperator != Kind::Unknown) {
        reportInvalidExponentiationLeftOperand(lastOperand, unaryOperator);
      }
      if (shouldConsumeBinaryOperator(nextOperator, nextPrecedence, lastPrecedence)) {
        break;
      }
    } else {
      Node* operatorToken = parseTokenNode();
      Node* right = parseBinaryExpressionOrHigher(newPrecedence);
      leftOperand = makeBinaryExpression(leftOperand, operatorToken, right, pos);
      lastOperand = leftOperand;
    }
  }
  return leftOperand;
}

Node* Parser::makeSatisfiesExpression(Node* expression, Node* typeNode) {
  return checkJSSyntax(finishNode(factory->newSatisfiesExpression(expression, typeNode), expression->pos()));
}

Node* Parser::makeAsExpression(Node* left, Node* right) {
  return checkJSSyntax(finishNode(factory->newAsExpression(left, right), left->pos()));
}

Node* Parser::makeBinaryExpression(Node* left, Node* operatorToken, Node* right, int32_t pos) {
  return checkCommonJSModuleIndicator(finishNode(
      factory->newBinaryExpression(nullptr /*modifiers*/, left, nullptr /*typeNode*/, operatorToken, right), pos));
}

Node* Parser::parseUnaryExpressionOrHigher() {
  // ES7 UpdateExpression:
  //      1) LeftHandSideExpression[?Yield]
  //      2) LeftHandSideExpression[?Yield][no LineTerminator here]++
  //      3) LeftHandSideExpression[?Yield][no LineTerminator here]--
  //      4) ++UnaryExpression[?Yield]
  //      5) --UnaryExpression[?Yield]
  if (isUpdateExpression()) {
    int32_t pos = nodePos();
    Node* updateExpression = parseUpdateExpression();
    if (token == Kind::AsteriskAsteriskToken) {
      return parseBinaryExpressionRest(ast::getBinaryOperatorPrecedence(token), updateExpression, pos);
    }
    return updateExpression;
  }
  // ES7 UnaryExpression:
  //      1) UpdateExpression[?yield]
  //      2) delete UpdateExpression[?yield]
  //      3) void UpdateExpression[?yield]
  //      4) typeof UpdateExpression[?yield]
  //      5) + UpdateExpression[?yield]
  //      6) - UpdateExpression[?yield]
  //      7) ~ UpdateExpression[?yield]
  //      8) ! UpdateExpression[?yield]
  Kind unaryOperator = token;
  Node* simpleUnaryExpression = parseSimpleUnaryExpression();
  if (token == Kind::AsteriskAsteriskToken) {
    reportInvalidExponentiationLeftOperand(simpleUnaryExpression, unaryOperator);
  }
  return simpleUnaryExpression;
}

void Parser::reportInvalidExponentiationLeftOperand(Node* expression, Kind unaryOperator) {
  int32_t pos = scanner::skipTrivia(sourceText, expression->pos());
  int32_t end = expression->end();
  if (expression->kind == Kind::TypeAssertionExpression) {
    parseErrorAt(
        pos, end,
        diag::
            A_type_assertion_expression_is_not_allowed_in_the_left_hand_side_of_an_exponentiation_expression_Consider_enclosing_the_expression_in_parentheses);
  } else {
    TSPP_ASSERT(isKeywordOrPunctuation(unaryOperator), "unary operator must be a keyword or punctuation");
    parseErrorAt(
        pos, end,
        diag::
            An_unary_expression_with_the_0_operator_is_not_allowed_in_the_left_hand_side_of_an_exponentiation_expression_Consider_enclosing_the_expression_in_parentheses,
        scanner::tokenToString(unaryOperator));
  }
}

bool Parser::isUpdateExpression() {
  switch (token) {
    case Kind::PlusToken:
    case Kind::MinusToken:
    case Kind::TildeToken:
    case Kind::ExclamationToken:
    case Kind::DeleteKeyword:
    case Kind::TypeOfKeyword:
    case Kind::VoidKeyword:
    case Kind::AwaitKeyword:
      return false;
    case Kind::LessThanToken:
      return languageVariant == core::LanguageVariant::JSX;
    default:
      return true;
  }
}

Node* Parser::parseUpdateExpression() {
  int32_t pos = nodePos();
  if (token == Kind::PlusPlusToken || token == Kind::MinusMinusToken) {
    Kind operator_ = token;
    nextToken();
    return finishNode(factory->newPrefixUnaryExpression(operator_, parseLeftHandSideExpressionOrHigher()), pos);
  }
  if (languageVariant == core::LanguageVariant::JSX && token == Kind::LessThanToken &&
      lookAhead(&Parser::nextTokenIsIdentifierOrKeywordOrGreaterThan)) {
    // JSXElement is part of primaryExpression
    return parseJsxElementOrSelfClosingElementOrFragment(true /*inExpressionContext*/, -1 /*topInvalidNodePosition*/,
                                                         nullptr /*openingTag*/, false /*mustBeUnary*/);
  }
  Node* expression = parseLeftHandSideExpressionOrHigher();
  if ((token == Kind::PlusPlusToken || token == Kind::MinusMinusToken) && !hasPrecedingLineBreak()) {
    Kind operator_ = token;
    nextToken();
    return finishNode(factory->newPostfixUnaryExpression(expression, operator_), pos);
  }
  return expression;
}

}  // namespace tspp::parser

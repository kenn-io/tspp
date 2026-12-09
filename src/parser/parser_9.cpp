// Port of tsc/internal/parser/parser.go, part 9: modifiers and decorators, expressions, assignment and yield.

#include <vector>

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "parser/parser.hpp"
#include "parser/utilities.hpp"
#include "scanner/scanner.hpp"

namespace tspp::parser {

namespace diag = diagnostics;
using ast::NodeFlags;

bool Parser::skipParameterStart() {
  if (ast::isModifierKind(token)) {
    // Skip modifiers
    parseModifiers();
  }
  parseOptional(Kind::DotDotDotToken);
  if (isIdentifier() || token == Kind::ThisKeyword) {
    nextToken();
    return true;
  }
  if (token == Kind::OpenBracketToken || token == Kind::OpenBraceToken) {
    // Return true if we can parse an array or object binding pattern with no errors
    size_t previousErrorCount = diagnostics.size();
    parseIdentifierOrPattern();
    return previousErrorCount == diagnostics.size();
  }
  return false;
}

ast::ModifierList* Parser::parseModifiers() { return parseModifiersEx(false, false, false); }

ast::ModifierList* Parser::parseModifiersEx(bool allowDecorators, bool permitConstAsModifier,
                                            bool stopOnStartOfClassStaticBlock) {
  bool hasLeadingModifier = false;
  bool hasTrailingDecorator = false;
  bool hasTrailingModifier = false;
  bool hasStaticModifier = false;
  // Decorators should be contiguous in a list of modifiers but can potentially appear in two places (i.e.,
  // `[...leadingDecorators, ...leadingModifiers, ...trailingDecorators, ...trailingModifiers]`). The leading
  // modifiers *should* only contain `export` and `default` when trailingDecorators are present, but we'll handle
  // errors for any other leading modifiers in the checker. It is illegal to have both leadingDecorators and
  // trailingDecorators, but we will report that as a grammar check in the checker. parse leading decorators
  int32_t pos = nodePos();
  NodeListBuilder list(listStack);
  for (;;) {
    if (allowDecorators && token == Kind::AtToken && !hasTrailingModifier) {
      Node* decorator = parseDecorator();
      list.push_back(decorator);
      if (hasLeadingModifier) {
        hasTrailingDecorator = true;
      }
    } else {
      Node* modifier = tryParseModifier(hasStaticModifier, permitConstAsModifier, stopOnStartOfClassStaticBlock);
      if (modifier == nullptr) {
        break;
      }
      if (modifier->kind == Kind::StaticKeyword) {
        hasStaticModifier = true;
      }
      list.push_back(modifier);
      if (hasTrailingDecorator) {
        hasTrailingModifier = true;
      } else {
        hasLeadingModifier = true;
      }
    }
  }
  if (!list.empty()) {
    return newModifierList(core::newTextRange(pos, nodePos()), list.nodes());
  }
  return nullptr;
}

Node* Parser::parseDecorator() {
  int32_t pos = nodePos();
  parseExpected(Kind::AtToken);
  Node* expression = doInContext(NodeFlags::DecoratorContext, true, [this] { return parseDecoratorExpression(); });
  return finishNode(factory->newDecorator(expression), pos);
}

Node* Parser::parseDecoratorExpression() {
  if (inAwaitContext() && token == Kind::AwaitKeyword) {
    // `@await` is disallowed in an [Await] context, but can cause parsing to go off the rails. This simply parses
    // the missing identifier and moves on.
    int32_t pos = nodePos();
    Node* awaitExpression = parseIdentifierWithDiagnostic(&diag::Expression_expected, nullptr);
    nextToken();
    Node* memberExpression = parseMemberExpressionRest(pos, awaitExpression, true /*allowOptionalChain*/);
    return parseCallExpressionRest(pos, memberExpression);
  }
  return parseLeftHandSideExpressionOrHigher();
}

Node* Parser::tryParseModifier(bool hasSeenStaticModifier, bool permitConstAsModifier,
                               bool stopOnStartOfClassStaticBlock) {
  int32_t pos = nodePos();
  Kind kind = token;
  if (token == Kind::ConstKeyword && permitConstAsModifier) {
    // We need to ensure that any subsequent modifiers appear on the same line so that when 'const' is a standalone
    // declaration, we don't issue an error.
    if (!lookAhead(&Parser::nextTokenIsOnSameLineAndCanFollowModifier)) {
      return nullptr;
    }
    nextToken();
  } else if (stopOnStartOfClassStaticBlock && token == Kind::StaticKeyword &&
             lookAhead(&Parser::nextTokenIsOpenBrace)) {
    return nullptr;
  } else if (hasSeenStaticModifier && token == Kind::StaticKeyword) {
    return nullptr;
  } else {
    if (!parseAnyContextualModifier()) {
      return nullptr;
    }
  }
  return finishNode(factory->newModifier(kind), pos);
}

bool Parser::parseContextualModifier(Kind t) {
  ParserState state = mark();
  if (token == t && nextTokenCanFollowModifier()) {
    return true;
  }
  rewind(std::move(state));
  return false;
}

bool Parser::parseAnyContextualModifier() {
  ParserState state = mark();
  if (ast::isModifierKind(token) && nextTokenCanFollowModifier()) {
    return true;
  }
  rewind(std::move(state));
  return false;
}

bool Parser::nextTokenCanFollowModifier() {
  switch (token) {
    case Kind::ConstKeyword:
      // 'const' is only a modifier if followed by 'enum'.
      return nextToken() == Kind::EnumKeyword;
    case Kind::ExportKeyword:
      nextToken();
      if (token == Kind::DefaultKeyword) {
        return lookAhead(&Parser::nextTokenCanFollowDefaultKeyword);
      }
      if (token == Kind::TypeKeyword) {
        return lookAhead(&Parser::nextTokenCanFollowExportModifier);
      }
      return canFollowExportModifier();
    case Kind::DefaultKeyword:
      return nextTokenCanFollowDefaultKeyword();
    case Kind::StaticKeyword:
      nextToken();
      return canFollowModifier();
    case Kind::GetKeyword:
    case Kind::SetKeyword:
      nextToken();
      return canFollowGetOrSetKeyword();
    default:
      return nextTokenIsOnSameLineAndCanFollowModifier();
  }
}

bool Parser::nextTokenCanFollowDefaultKeyword() {
  switch (nextToken()) {
    case Kind::ClassKeyword:
    case Kind::FunctionKeyword:
    case Kind::InterfaceKeyword:
    case Kind::AtToken:
      return true;
    case Kind::AbstractKeyword:
      return lookAhead(&Parser::nextTokenIsClassKeywordOnSameLine);
    case Kind::AsyncKeyword:
      return lookAhead(&Parser::nextTokenIsFunctionKeywordOnSameLine);
    default:
      return false;
  }
}

bool Parser::nextTokenIsIdentifierOrKeyword() { return tokenIsIdentifierOrKeyword(nextToken()); }

bool Parser::nextTokenIsIdentifierOrKeywordOrGreaterThan() {
  return tokenIsIdentifierOrKeywordOrGreaterThan(nextToken());
}

bool Parser::nextTokenIsIdentifierOrKeywordOnSameLine() {
  return nextTokenIsIdentifierOrKeyword() && !hasPrecedingLineBreak();
}

bool Parser::nextTokenIsIdentifierOrKeywordOrLiteralOnSameLine() {
  return (nextTokenIsIdentifierOrKeyword() || token == Kind::NumericLiteral || token == Kind::BigIntLiteral ||
          token == Kind::StringLiteral) &&
         !hasPrecedingLineBreak();
}

bool Parser::nextTokenIsClassKeywordOnSameLine() {
  return nextToken() == Kind::ClassKeyword && !hasPrecedingLineBreak();
}

bool Parser::nextTokenIsFunctionKeywordOnSameLine() {
  return nextToken() == Kind::FunctionKeyword && !hasPrecedingLineBreak();
}

bool Parser::nextTokenCanFollowExportModifier() {
  nextToken();
  return canFollowExportModifier();
}

bool Parser::canFollowExportModifier() {
  return token == Kind::AtToken || (token != Kind::AsteriskToken && token != Kind::AsKeyword &&
                                    token != Kind::OpenBraceToken && canFollowModifier());
}

bool Parser::canFollowModifier() {
  return token == Kind::OpenBracketToken || token == Kind::OpenBraceToken || token == Kind::AsteriskToken ||
         token == Kind::DotDotDotToken || isLiteralPropertyName();
}

bool Parser::canFollowGetOrSetKeyword() { return token == Kind::OpenBracketToken || isLiteralPropertyName(); }

bool Parser::nextTokenIsOnSameLineAndCanFollowModifier() {
  nextToken();
  if (hasPrecedingLineBreak()) {
    return false;
  }
  return canFollowModifier();
}

bool Parser::nextTokenIsOpenBrace() { return nextToken() == Kind::OpenBraceToken; }

Node* Parser::parseExpression() {
  // Expression[in]:
  //      AssignmentExpression[in]
  //      Expression[in] , AssignmentExpression[in]

  // clear the decorator context when parsing Expression, as it should be unambiguous when parsing a decorator
  NodeFlags saveContextFlags = contextFlags;
  contextFlags &= ~NodeFlags::DecoratorContext;
  int32_t pos = nodePos();
  Node* expr = parseAssignmentExpressionOrHigher();
  for (;;) {
    Node* operatorToken = parseOptionalToken(Kind::CommaToken);
    if (operatorToken == nullptr) {
      break;
    }
    Node* right = parseAssignmentExpressionOrHigher();
    expr = makeBinaryExpression(expr, operatorToken, right, pos);
  }
  contextFlags = saveContextFlags;
  return expr;
}

Node* Parser::parseExpressionAllowIn() {
  return doInContext(NodeFlags::DisallowInContext, false, [this] { return parseExpression(); });
}

Node* Parser::parseAssignmentExpressionOrHigher() {
  return parseAssignmentExpressionOrHigherWorker(true /*allowReturnTypeInArrowFunction*/);
}

Node* Parser::parseAssignmentExpressionOrHigherWorker(bool allowReturnTypeInArrowFunction) {
  //  AssignmentExpression[in,yield]:
  //      1) ConditionalExpression[?in,?yield]
  //      2) LeftHandSideExpression = AssignmentExpression[?in,?yield]
  //      3) LeftHandSideExpression AssignmentOperator AssignmentExpression[?in,?yield]
  //      4) ArrowFunctionExpression[?in,?yield]
  //      5) AsyncArrowFunctionExpression[in,yield,await]
  //      6) [+Yield] YieldExpression[?In]
  //
  // Note: for ease of implementation we treat productions '2' and '3' as the same thing. (i.e. they're both
  // BinaryExpressions with an assignment operator in it). First, do the simple check if we have a YieldExpression
  // (production '6').
  if (isYieldExpression()) {
    return parseYieldExpression();
  }
  // Then, check if we have an arrow function (production '4' and '5') that starts with a parenthesized parameter
  // list or is an async arrow function. Production (1) of AsyncArrowFunctionExpression is parsed in
  // "tryParseAsyncSimpleArrowFunctionExpression". And production (2) is parsed in
  // "tryParseParenthesizedArrowFunctionExpression".
  //
  // If we do successfully parse arrow-function, we must *not* recurse for productions 1, 2 or 3. An ArrowFunction
  // is not a LeftHandSideExpression, nor does it start a ConditionalExpression. So we are done with
  // AssignmentExpression if we see one.
  Node* arrowExpression = tryParseParenthesizedArrowFunctionExpression(allowReturnTypeInArrowFunction);
  if (arrowExpression != nullptr) {
    return arrowExpression;
  }
  arrowExpression = tryParseAsyncSimpleArrowFunctionExpression(allowReturnTypeInArrowFunction);
  if (arrowExpression != nullptr) {
    return arrowExpression;
  }
  // Now try to see if we're in production '1', '2' or '3'. A conditional expression can start with a
  // LogicalOrExpression, while the assignment productions can only start with LeftHandSideExpressions.
  //
  // So, first, we try to just parse out a BinaryExpression. If we get something that is a LeftHandSide or higher,
  // then we can try to parse out the assignment expression part. Otherwise, we try to parse out the conditional
  // expression bit. We want to allow any binary expression here, so we pass in the 'lowest' precedence here so that
  // it matches and consumes anything.
  int32_t pos = nodePos();
  JsdocScannerInfo jsdoc = jsdocScannerInfo();
  Node* expr = parseBinaryExpressionOrHigher(ast::OperatorPrecedence::Lowest);
  // To avoid a look-ahead, we did not handle the case of an arrow function with a single un-parenthesized parameter
  // ('x => ...') above. We handle it here by checking if the parsed expression was a single identifier and the
  // current token is an arrow.
  if (expr->kind == Kind::Identifier && token == Kind::EqualsGreaterThanToken) {
    return parseSimpleArrowFunctionExpression(pos, expr, allowReturnTypeInArrowFunction, jsdoc,
                                              nullptr /*asyncModifier*/);
  }
  // Now see if we might be in cases '2' or '3'. If the expression was a LHS expression, and we have an assignment
  // operator, then we're in '2' or '3'. Consume the assignment and return.
  //
  // Note: we call reScanGreaterToken so that we get an appropriately merged token for cases like `> > =` becoming
  // `>>=`
  if (ast::isLeftHandSideExpression(expr) && ast::isAssignmentOperator(reScanGreaterThanToken())) {
    Node* operatorToken = parseTokenNode();
    Node* right = parseAssignmentExpressionOrHigherWorker(allowReturnTypeInArrowFunction);
    return makeBinaryExpression(expr, operatorToken, right, pos);
  }
  // It wasn't an assignment or a lambda. This is a conditional expression:
  return parseConditionalExpressionRest(expr, pos, allowReturnTypeInArrowFunction);
}

bool Parser::isYieldExpression() {
  if (token == Kind::YieldKeyword) {
    // If we have a 'yield' keyword, and this is a context where yield expressions are allowed, then definitely
    // parse out a yield expression.
    if (inYieldContext()) {
      return true;
    }
    // We're in a context where 'yield expr' is not allowed. However, if we can definitely tell that the user was
    // trying to parse a 'yield expr' and not just a normal expr that start with a 'yield' identifier, then parse
    // out a 'yield expr'. We can then report an error later that they are only allowed in generator expressions.
    //
    // for example, if we see 'yield(foo)', then we'll have to treat that as an invocation expression of something
    // called 'yield'. However, if we have 'yield foo' then that is not legal as a normal expression, so we can
    // definitely recognize this as a yield expression.
    //
    // for now we just check if the next token is an identifier. More heuristics can be added here later as
    // necessary. We just need to make sure that we don't accidentally consume something legal.
    return lookAhead(&Parser::nextTokenIsIdentifierOrKeywordOrLiteralOnSameLine);
  }
  return false;
}

Node* Parser::parseYieldExpression() {
  int32_t pos = nodePos();
  // YieldExpression[In] :
  //      yield
  //      yield [no LineTerminator here] [Lexical goal InputElementRegExp]AssignmentExpression[?In, Yield]
  //      yield [no LineTerminator here] * [Lexical goal InputElementRegExp]AssignmentExpression[?In, Yield]
  nextToken();
  Node* result;
  if (!hasPrecedingLineBreak() && (token == Kind::AsteriskToken || isStartOfExpression())) {
    Node* asteriskToken = parseOptionalToken(Kind::AsteriskToken);
    Node* expression = parseAssignmentExpressionOrHigher();
    result = factory->newYieldExpression(asteriskToken, expression);
  } else {
    // if the next token is not on the same line as yield. or we don't have an '*' or the start of an expression,
    // then this is just a simple "yield" expression.
    result = factory->newYieldExpression(nullptr /*asteriskToken*/, nullptr /*expression*/);
  }
  return finishNode(result, pos);
}

core::Tristate Parser::isParenthesizedArrowFunctionExpression() {
  if (token == Kind::OpenParenToken || token == Kind::LessThanToken || token == Kind::AsyncKeyword) {
    ParserState state = mark();
    core::Tristate result = nextIsParenthesizedArrowFunctionExpression();
    rewind(std::move(state));
    return result;
  }
  if (token == Kind::EqualsGreaterThanToken) {
    // ERROR RECOVERY TWEAK: If we see a standalone => try to parse it as an arrow function expression as that's
    // likely what the user intended to write.
    return core::Tristate::True;
  }
  // Definitely not a parenthesized arrow function.
  return core::Tristate::False;
}

}  // namespace tspp::parser

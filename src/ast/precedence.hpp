#pragma once

// Port of tsc/internal/ast/precedence.go (the parts ported so far).

#include <cstdint>

#include "ast/kind.gen.hpp"
#include "ast/node.hpp"

namespace tspp::ast {

enum class OperatorPrecedence : int32_t {
  // Expression:
  //     AssignmentExpression
  //     Expression `,` AssignmentExpression
  Comma,
  // NOTE: `Spread` is higher than `Comma` due to how it is parsed in |ElementList|
  // SpreadElement:
  //     `...` AssignmentExpression
  Spread,
  // AssignmentExpression: YieldExpression
  Yield,
  // AssignmentExpression: LeftHandSideExpression (AssignmentOperator) AssignmentExpression
  Assignment,
  // NOTE: `Conditional` is considered higher than `Assignment` here, but in reality they have the same precedence.
  Conditional,
  LogicalOR,
  LogicalAND,
  BitwiseOR,
  BitwiseXOR,
  BitwiseAND,
  Equality,
  Relational,
  Shift,
  Additive,
  Multiplicative,
  Exponentiation,
  Unary,
  Update,
  LeftHandSide,
  OptionalChain,
  Member,
  Primary,
  Parentheses,
  Lowest = Comma,
  Highest = Parentheses,
  DisallowComma = Yield,
  // ShortCircuitExpression: LogicalORExpression | CoalesceExpression
  Coalesce = LogicalOR,
  // -1 is lower than all other precedences. Returning it will cause binary expression parsing to stop.
  Invalid = -1,
};

OperatorPrecedence getBinaryOperatorPrecedence(Kind operatorKind);
Node* getLeftmostExpression(Node* node, bool stopAtCallExpressions);

}  // namespace tspp::ast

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

OperatorPrecedence getExpressionPrecedence(Node* expression);

enum class OperatorPrecedenceFlags : uint8_t {
  None = 0,
  NewWithoutArguments = 1 << 0,
  OptionalChain = 1 << 1,
};

OperatorPrecedence getOperatorPrecedence(Kind nodeKind, Kind operatorKind, OperatorPrecedenceFlags flags);
OperatorPrecedence getBinaryOperatorPrecedence(Kind operatorKind);
Node* getLeftmostExpression(Node* node, bool stopAtCallExpressions);

enum class TypePrecedence : int32_t {
  // Conditional precedence (lowest)
  Conditional,
  // JSDoc precedence (optional and variadic types)
  JSDoc,
  // Function precedence
  Function,
  // Union precedence
  Union,
  // Intersection precedence
  Intersection,
  // TypeOperator precedence
  TypeOperator,
  // Postfix precedence
  Postfix,
  // NonArray precedence (highest)
  NonArray,
  Lowest = Conditional,
  Highest = NonArray,
};

// Gets the precedence of a TypeNode
TypePrecedence getTypeNodePrecedence(Node* n);

}  // namespace tspp::ast

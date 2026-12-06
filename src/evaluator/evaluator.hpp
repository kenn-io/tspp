#pragma once

// Port of tsc/internal/evaluator/evaluator.go.

#include <functional>
#include <string>
#include <variant>

#include "ast/ast.hpp"
#include "ast/utilities.hpp"
#include "jsnum/jsnum.hpp"
#include "jsnum/pseudobigint.hpp"

namespace tspp::evaluator {

using Value = std::variant<std::monostate, std::string, jsnum::Number, bool, jsnum::PseudoBigInt>;

inline bool isNilValue(const Value& v) { return std::holds_alternative<std::monostate>(v); }

struct Result {
  Value value;
  bool isSyntacticallyString = false;
  bool resolvedOtherFiles = false;
  bool hasExternalReferences = false;
};

inline Result newResult(Value value, bool isSyntacticallyString, bool resolvedOtherFiles, bool hasExternalReferences) {
  return Result{std::move(value), isSyntacticallyString, resolvedOtherFiles, hasExternalReferences};
}

using Evaluator = std::function<Result(ast::Node*, ast::Node*)>;

Evaluator newEvaluator(Evaluator evaluateEntity, ast::OuterExpressionKinds outerExpressionsToSkip);

std::string anyToString(const Value& v);
bool isTruthy(const Value& v);

}  // namespace tspp::evaluator

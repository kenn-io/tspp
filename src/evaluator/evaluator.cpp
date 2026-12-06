#include "evaluator/evaluator.hpp"

#include "core/assert.hpp"
#include "jsnum/string.hpp"

namespace tspp::evaluator {
namespace {

struct EvaluatorImpl {
  Evaluator evaluateEntity;
  ast::OuterExpressionKinds skip;

  Result evaluateTemplateExpression(ast::Node* expr, ast::Node* location) const {
    auto* tmpl = expr->asTemplateExpression();
    std::string out(tmpl->head->text());
    bool resolvedOtherFiles = false;
    bool hasExternalReferences = false;
    if (tmpl->templateSpans != nullptr) {
      for (ast::Node* span : tmpl->templateSpans->nodes) {
        Result spanResult = (*this)(span->expression(), location);
        if (isNilValue(spanResult.value)) {
          return Result{std::monostate{}, true /*isSyntacticallyString*/, false, false};
        }
        out += anyToString(spanResult.value);
        out += span->asTemplateSpan()->literal->text();
        resolvedOtherFiles = resolvedOtherFiles || spanResult.resolvedOtherFiles;
        hasExternalReferences = hasExternalReferences || spanResult.hasExternalReferences;
      }
    }
    return Result{std::move(out), true, resolvedOtherFiles, hasExternalReferences};
  }

  Result operator()(ast::Node* expr, ast::Node* location) const {
    bool isSyntacticallyString = false;
    bool resolvedOtherFiles = false;
    bool hasExternalReferences = false;
    expr = ast::skipOuterExpressions(expr, skip | ast::OuterExpressionKinds::Parentheses);
    switch (expr->kind) {
      case ast::Kind::PrefixUnaryExpression: {
        auto* unary = expr->asPrefixUnaryExpression();
        Result result = (*this)(unary->operand, location);
        resolvedOtherFiles = result.resolvedOtherFiles;
        hasExternalReferences = result.hasExternalReferences;
        if (const auto* value = std::get_if<jsnum::Number>(&result.value)) {
          switch (unary->operator_) {
            case ast::Kind::PlusToken:
              return Result{*value, isSyntacticallyString, resolvedOtherFiles, hasExternalReferences};
            case ast::Kind::MinusToken:
              return Result{-(*value), isSyntacticallyString, resolvedOtherFiles, hasExternalReferences};
            case ast::Kind::TildeToken:
              return Result{value->bitwiseNot(), isSyntacticallyString, resolvedOtherFiles, hasExternalReferences};
            default:
              break;
          }
        }
        break;
      }
      case ast::Kind::BinaryExpression: {
        auto* bin = expr->asBinaryExpression();
        Result left = (*this)(bin->left, location);
        Result right = (*this)(bin->right, location);
        ast::Kind op = bin->operatorToken->kind;
        isSyntacticallyString =
            (left.isSyntacticallyString || right.isSyntacticallyString) && op == ast::Kind::PlusToken;
        resolvedOtherFiles = left.resolvedOtherFiles || right.resolvedOtherFiles;
        hasExternalReferences = left.hasExternalReferences || right.hasExternalReferences;
        const auto* leftNum = std::get_if<jsnum::Number>(&left.value);
        const auto* rightNum = std::get_if<jsnum::Number>(&right.value);
        if (leftNum != nullptr && rightNum != nullptr) {
          switch (op) {
            case ast::Kind::BarToken:
              return Result{leftNum->bitwiseOr(*rightNum), isSyntacticallyString, resolvedOtherFiles,
                            hasExternalReferences};
            case ast::Kind::AmpersandToken:
              return Result{leftNum->bitwiseAnd(*rightNum), isSyntacticallyString, resolvedOtherFiles,
                            hasExternalReferences};
            case ast::Kind::GreaterThanGreaterThanToken:
              return Result{leftNum->signedRightShift(*rightNum), isSyntacticallyString, resolvedOtherFiles,
                            hasExternalReferences};
            case ast::Kind::GreaterThanGreaterThanGreaterThanToken:
              return Result{leftNum->unsignedRightShift(*rightNum), isSyntacticallyString, resolvedOtherFiles,
                            hasExternalReferences};
            case ast::Kind::LessThanLessThanToken:
              return Result{leftNum->leftShift(*rightNum), isSyntacticallyString, resolvedOtherFiles,
                            hasExternalReferences};
            case ast::Kind::CaretToken:
              return Result{leftNum->bitwiseXor(*rightNum), isSyntacticallyString, resolvedOtherFiles,
                            hasExternalReferences};
            case ast::Kind::AsteriskToken:
              return Result{(*leftNum) * (*rightNum), isSyntacticallyString, resolvedOtherFiles, hasExternalReferences};
            case ast::Kind::SlashToken:
              return Result{(*leftNum) / (*rightNum), isSyntacticallyString, resolvedOtherFiles, hasExternalReferences};
            case ast::Kind::PlusToken:
              return Result{(*leftNum) + (*rightNum), isSyntacticallyString, resolvedOtherFiles, hasExternalReferences};
            case ast::Kind::MinusToken:
              return Result{(*leftNum) - (*rightNum), isSyntacticallyString, resolvedOtherFiles, hasExternalReferences};
            case ast::Kind::PercentToken:
              return Result{leftNum->remainder(*rightNum), isSyntacticallyString, resolvedOtherFiles,
                            hasExternalReferences};
            case ast::Kind::AsteriskAsteriskToken:
              return Result{leftNum->exponentiate(*rightNum), isSyntacticallyString, resolvedOtherFiles,
                            hasExternalReferences};
            default:
              break;
          }
        }
        const auto* leftStr = std::get_if<std::string>(&left.value);
        const auto* rightStr = std::get_if<std::string>(&right.value);
        if ((leftStr != nullptr || leftNum != nullptr) && (rightStr != nullptr || rightNum != nullptr) &&
            op == ast::Kind::PlusToken) {
          std::string lhs = leftStr != nullptr ? *leftStr : leftNum->toString();
          std::string rhs = rightStr != nullptr ? *rightStr : rightNum->toString();
          return Result{lhs + rhs, isSyntacticallyString, resolvedOtherFiles, hasExternalReferences};
        }
        break;
      }
      case ast::Kind::StringLiteral:
      case ast::Kind::NoSubstitutionTemplateLiteral:
        return Result{std::string(expr->text()), true /*isSyntacticallyString*/, false, false};
      case ast::Kind::TemplateExpression:
        return evaluateTemplateExpression(expr, location);
      case ast::Kind::NumericLiteral:
        return Result{jsnum::fromString(expr->text()), false, false, false};
      case ast::Kind::Identifier:
        return evaluateEntity(expr, location);
      case ast::Kind::ElementAccessExpression:
      case ast::Kind::PropertyAccessExpression:
        if (ast::isEntityNameExpression(expr->expression())) {
          return evaluateEntity(expr, location);
        }
        break;
      default:
        break;
    }
    return Result{std::monostate{}, isSyntacticallyString, resolvedOtherFiles, hasExternalReferences};
  }
};

}  // namespace

Evaluator newEvaluator(Evaluator evaluateEntity, ast::OuterExpressionKinds outerExpressionsToSkip) {
  return EvaluatorImpl{std::move(evaluateEntity), outerExpressionsToSkip};
}

std::string anyToString(const Value& v) {
  if (const auto* s = std::get_if<std::string>(&v)) {
    return *s;
  }
  if (const auto* n = std::get_if<jsnum::Number>(&v)) {
    return n->toString();
  }
  if (const auto* b = std::get_if<bool>(&v)) {
    return *b ? "true" : "false";
  }
  if (const auto* bi = std::get_if<jsnum::PseudoBigInt>(&v)) {
    return bi->toString();
  }
  core::fatal("Unhandled case in anyToString");
}

bool isTruthy(const Value& v) {
  if (const auto* s = std::get_if<std::string>(&v)) {
    return !s->empty();
  }
  if (const auto* n = std::get_if<jsnum::Number>(&v)) {
    return n->value != 0.0 && !n->isNaN();
  }
  if (const auto* b = std::get_if<bool>(&v)) {
    return *b;
  }
  if (const auto* bi = std::get_if<jsnum::PseudoBigInt>(&v)) {
    return !bi->base10Value.empty();
  }
  core::fatal("Unhandled case in isTruthy");
}

}  // namespace tspp::evaluator

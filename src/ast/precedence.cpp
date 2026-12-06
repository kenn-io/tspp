// Port of tsc/internal/ast/precedence.go (the parts ported so far).

#include "ast/precedence.hpp"

namespace tspp::ast {

OperatorPrecedence getBinaryOperatorPrecedence(Kind operatorKind) {
  switch (operatorKind) {
    case Kind::QuestionQuestionToken:
      return OperatorPrecedence::Coalesce;
    case Kind::BarBarToken:
      return OperatorPrecedence::LogicalOR;
    case Kind::AmpersandAmpersandToken:
      return OperatorPrecedence::LogicalAND;
    case Kind::BarToken:
      return OperatorPrecedence::BitwiseOR;
    case Kind::CaretToken:
      return OperatorPrecedence::BitwiseXOR;
    case Kind::AmpersandToken:
      return OperatorPrecedence::BitwiseAND;
    case Kind::EqualsEqualsToken:
    case Kind::ExclamationEqualsToken:
    case Kind::EqualsEqualsEqualsToken:
    case Kind::ExclamationEqualsEqualsToken:
      return OperatorPrecedence::Equality;
    case Kind::LessThanToken:
    case Kind::GreaterThanToken:
    case Kind::LessThanEqualsToken:
    case Kind::GreaterThanEqualsToken:
    case Kind::InstanceOfKeyword:
    case Kind::InKeyword:
    case Kind::AsKeyword:
    case Kind::SatisfiesKeyword:
      return OperatorPrecedence::Relational;
    case Kind::LessThanLessThanToken:
    case Kind::GreaterThanGreaterThanToken:
    case Kind::GreaterThanGreaterThanGreaterThanToken:
      return OperatorPrecedence::Shift;
    case Kind::PlusToken:
    case Kind::MinusToken:
      return OperatorPrecedence::Additive;
    case Kind::AsteriskToken:
    case Kind::SlashToken:
    case Kind::PercentToken:
      return OperatorPrecedence::Multiplicative;
    case Kind::AsteriskAsteriskToken:
      return OperatorPrecedence::Exponentiation;
    default:
      // -1 is lower than all other precedences. Returning it will cause binary expression parsing to stop.
      return OperatorPrecedence::Invalid;
  }
}

}  // namespace tspp::ast

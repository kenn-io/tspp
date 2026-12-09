// Port of tsc/internal/ast/precedence.go (the parts ported so far).

#include "ast/precedence.hpp"

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "core/assert.hpp"

namespace tspp::ast {

namespace {

Kind getOperator(Node* expression) {
  switch (expression->kind) {
    case Kind::BinaryExpression:
      return expression->asBinaryExpression()->operatorToken->kind;
    case Kind::PrefixUnaryExpression:
      return expression->asPrefixUnaryExpression()->operator_;
    case Kind::PostfixUnaryExpression:
      return expression->asPostfixUnaryExpression()->operator_;
    default:
      return expression->kind;
  }
}

}  // namespace

// Gets the precedence of an expression
OperatorPrecedence getExpressionPrecedence(Node* expression) {
  Kind op = getOperator(expression);
  OperatorPrecedenceFlags flags = OperatorPrecedenceFlags::None;
  if (expression->kind == Kind::NewExpression && expression->argumentList() == nullptr) {
    flags = OperatorPrecedenceFlags::NewWithoutArguments;
  } else if (isOptionalChain(expression)) {
    flags = OperatorPrecedenceFlags::OptionalChain;
  }
  return getOperatorPrecedence(expression->kind, op, flags);
}

// Gets the precedence of an operator
OperatorPrecedence getOperatorPrecedence(Kind nodeKind, Kind operatorKind, OperatorPrecedenceFlags flags) {
  switch (nodeKind) {
    case Kind::SpreadElement:
      return OperatorPrecedence::Spread;
    case Kind::YieldExpression:
      return OperatorPrecedence::Yield;
    case Kind::ArrowFunction:
      return OperatorPrecedence::Assignment;
    case Kind::ConditionalExpression:
      return OperatorPrecedence::Conditional;
    case Kind::BinaryExpression:
      switch (operatorKind) {
        case Kind::CommaToken:
          return OperatorPrecedence::Comma;
        case Kind::EqualsToken:
        case Kind::PlusEqualsToken:
        case Kind::MinusEqualsToken:
        case Kind::AsteriskAsteriskEqualsToken:
        case Kind::AsteriskEqualsToken:
        case Kind::SlashEqualsToken:
        case Kind::PercentEqualsToken:
        case Kind::LessThanLessThanEqualsToken:
        case Kind::GreaterThanGreaterThanEqualsToken:
        case Kind::GreaterThanGreaterThanGreaterThanEqualsToken:
        case Kind::AmpersandEqualsToken:
        case Kind::CaretEqualsToken:
        case Kind::BarEqualsToken:
        case Kind::BarBarEqualsToken:
        case Kind::AmpersandAmpersandEqualsToken:
        case Kind::QuestionQuestionEqualsToken:
          return OperatorPrecedence::Assignment;
        default:
          return getBinaryOperatorPrecedence(operatorKind);
      }
    case Kind::TypeAssertionExpression:
    case Kind::NonNullExpression:
    case Kind::PrefixUnaryExpression:
    case Kind::TypeOfExpression:
    case Kind::VoidExpression:
    case Kind::DeleteExpression:
    case Kind::AwaitExpression:
      return OperatorPrecedence::Unary;
    case Kind::PostfixUnaryExpression:
      return OperatorPrecedence::Update;
    case Kind::PropertyAccessExpression:
    case Kind::ElementAccessExpression:
    case Kind::CallExpression:
      if ((static_cast<uint8_t>(flags) & static_cast<uint8_t>(OperatorPrecedenceFlags::OptionalChain)) != 0) {
        return OperatorPrecedence::OptionalChain;
      }
      return OperatorPrecedence::Member;
    case Kind::NewExpression:
      if ((static_cast<uint8_t>(flags) & static_cast<uint8_t>(OperatorPrecedenceFlags::NewWithoutArguments)) != 0) {
        return OperatorPrecedence::LeftHandSide;
      }
      return OperatorPrecedence::Member;
    case Kind::TaggedTemplateExpression:
    case Kind::MetaProperty:
    case Kind::ExpressionWithTypeArguments:
      return OperatorPrecedence::Member;
    case Kind::AsExpression:
    case Kind::SatisfiesExpression:
      return OperatorPrecedence::Relational;
    case Kind::ThisKeyword:
    case Kind::SuperKeyword:
    case Kind::ImportKeyword:
    case Kind::Identifier:
    case Kind::PrivateIdentifier:
    case Kind::NullKeyword:
    case Kind::TrueKeyword:
    case Kind::FalseKeyword:
    case Kind::NumericLiteral:
    case Kind::BigIntLiteral:
    case Kind::StringLiteral:
    case Kind::ArrayLiteralExpression:
    case Kind::ObjectLiteralExpression:
    case Kind::FunctionExpression:
    case Kind::ClassExpression:
    case Kind::RegularExpressionLiteral:
    case Kind::NoSubstitutionTemplateLiteral:
    case Kind::TemplateExpression:
    case Kind::OmittedExpression:
    case Kind::JsxElement:
    case Kind::JsxSelfClosingElement:
    case Kind::JsxFragment:
      return OperatorPrecedence::Primary;
    case Kind::ParenthesizedExpression:
      return OperatorPrecedence::Parentheses;
    default:
      return OperatorPrecedence::Invalid;
  }
}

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

Node* getLeftmostExpression(Node* node, bool stopAtCallExpressions) {
  for (;;) {
    switch (node->kind) {
      case Kind::PostfixUnaryExpression:
        node = node->asPostfixUnaryExpression()->operand;
        continue;
      case Kind::BinaryExpression:
        node = node->asBinaryExpression()->left;
        continue;
      case Kind::ConditionalExpression:
        node = node->asConditionalExpression()->condition;
        continue;
      case Kind::TaggedTemplateExpression:
        node = node->asTaggedTemplateExpression()->tag;
        continue;
      case Kind::CallExpression:
        if (stopAtCallExpressions) {
          return node;
        }
        [[fallthrough]];
      case Kind::AsExpression:
      case Kind::ElementAccessExpression:
      case Kind::PropertyAccessExpression:
      case Kind::NonNullExpression:
      case Kind::PartiallyEmittedExpression:
      case Kind::SatisfiesExpression:
        node = node->expression();
        continue;
      default:
        return node;
    }
  }
}

// Gets the precedence of a TypeNode
TypePrecedence getTypeNodePrecedence(Node* n) {
  switch (n->kind) {
    case Kind::ConditionalType:
      return TypePrecedence::Conditional;
    case Kind::JSDocOptionalType:
    case Kind::JSDocVariadicType:
      return TypePrecedence::JSDoc;
    case Kind::FunctionType:
    case Kind::ConstructorType:
      return TypePrecedence::Function;
    case Kind::UnionType:
      return TypePrecedence::Union;
    case Kind::IntersectionType:
      return TypePrecedence::Intersection;
    case Kind::TypeOperator:
      return TypePrecedence::TypeOperator;
    case Kind::InferType:
      if (n->asInferTypeNode()->typeParameter->asTypeParameterDeclaration()->constraint != nullptr) {
        // `infer T extends U` must be treated as FunctionTypeNode precedence as the `extends` clause eagerly consumes
        // TypeNode
        return TypePrecedence::Function;
      }
      return TypePrecedence::TypeOperator;
    case Kind::IndexedAccessType:
    case Kind::ArrayType:
    case Kind::OptionalType:
      return TypePrecedence::Postfix;
    case Kind::TypeQuery:
      // TypeQueryNode is actually a NonArrayType, but we treat it as TypeOperatorNode precedence so that it is
      // parenthesized when used in a PostfixType context (e.g., `(typeof C)[]` instead of `typeof C[]`)
      return TypePrecedence::TypeOperator;
    case Kind::AnyKeyword:
    case Kind::UnknownKeyword:
    case Kind::StringKeyword:
    case Kind::NumberKeyword:
    case Kind::BigIntKeyword:
    case Kind::SymbolKeyword:
    case Kind::BooleanKeyword:
    case Kind::UndefinedKeyword:
    case Kind::NeverKeyword:
    case Kind::ObjectKeyword:
    case Kind::IntrinsicKeyword:
    case Kind::VoidKeyword:
    case Kind::JSDocAllType:
    case Kind::JSDocNullableType:
    case Kind::JSDocNonNullableType:
    case Kind::LiteralType:
    case Kind::TypePredicate:
    case Kind::TypeReference:
    case Kind::TypeLiteral:
    case Kind::TupleType:
    case Kind::RestType:
    case Kind::ParenthesizedType:
    case Kind::ThisType:
    case Kind::MappedType:
    case Kind::NamedTupleMember:
    case Kind::TemplateLiteralType:
    case Kind::ImportType:
      return TypePrecedence::NonArray;
    default:
      core::fatal("unhandled TypeNode");
  }
}

}  // namespace tspp::ast

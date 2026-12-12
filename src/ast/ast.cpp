#include "ast/ast.hpp"

#include <algorithm>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <utility>

namespace tspp::ast {

namespace {

ParseJSDocForNode parseJSDocForNode = nullptr;

}  // namespace

// SetParseJSDocForNode registers the lazy JSDoc parse function. Called from the parser's static initialization.
void setParseJSDocForNode(ParseJSDocForNode fn) { parseJSDocForNode = fn; }

bool visit(Visitor v, Node* node) {
  if (node != nullptr) {
    return v(node);
  }
  return false;
}

bool visitNodes(Visitor v, std::span<Node* const> nodes) {
  return std::any_of(nodes.begin(), nodes.end(), [&v](Node* node) { return v(node); });
}

bool visitNodeList(Visitor v, NodeList* nodeList) {
  if (nodeList != nullptr) {
    return visitNodes(v, nodeList->nodes);
  }
  return false;
}

bool visitModifiers(Visitor v, ModifierList* modifiers) {
  if (modifiers != nullptr) {
    return visitNodes(v, modifiers->nodes);
  }
  return false;
}

// Shared node accessors (ast.go)

NodeList* Node::parameterList() { return functionLikeData()->parameters; }

std::span<Node* const> Node::parameters() { return parameterList()->nodes; }

Node* Node::body() {
  auto* data = bodyData();
  if (data != nullptr) {
    return data->body;
  }
  return nullptr;
}

std::string_view Node::text() {
  switch (kind) {
    case Kind::Identifier:
      return asIdentifier()->text;
    case Kind::PrivateIdentifier:
      return asPrivateIdentifier()->text;
    case Kind::StringLiteral:
      return asStringLiteral()->text;
    case Kind::NumericLiteral:
      return asNumericLiteral()->text;
    case Kind::BigIntLiteral:
      return asBigIntLiteral()->text;
    case Kind::MetaProperty:
      return asMetaProperty()->name()->text();
    case Kind::NoSubstitutionTemplateLiteral:
      return asNoSubstitutionTemplateLiteral()->text;
    case Kind::TemplateHead:
      return asTemplateHead()->text;
    case Kind::TemplateMiddle:
      return asTemplateMiddle()->text;
    case Kind::TemplateTail:
      return asTemplateTail()->text;
    case Kind::RegularExpressionLiteral:
      return asRegularExpressionLiteral()->text;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.Text (JsxNamespacedName and JSDoc text kinds need textString)");
}

// Go's Node.Text for every kind, including those whose text Go builds by concatenation.
std::string Node::textString() {
  auto join = [](std::span<const std::string_view> parts) {
    std::string result;
    for (std::string_view part : parts) {
      result += part;
    }
    return result;
  };
  switch (kind) {
    case Kind::JsxNamespacedName:
      return std::string(asJsxNamespacedName()->namespace_->text()) + ":" +
             std::string(asJsxNamespacedName()->name_->text());
    case Kind::JSDocText:
      return join(asJSDocText()->text_);
    case Kind::JSDocLink:
      return join(asJSDocLink()->text_);
    case Kind::JSDocLinkCode:
      return join(asJSDocLinkCode()->text_);
    case Kind::JSDocLinkPlain:
      return join(asJSDocLinkPlain()->text_);
    default:
      return std::string(text());
  }
}

Node* Node::expression() {
  switch (kind) {
    case Kind::PropertyAccessExpression:
      return asPropertyAccessExpression()->expression;
    case Kind::ElementAccessExpression:
      return asElementAccessExpression()->expression;
    case Kind::ParenthesizedExpression:
      return asParenthesizedExpression()->expression;
    case Kind::CallExpression:
      return asCallExpression()->expression;
    case Kind::NewExpression:
      return asNewExpression()->expression;
    case Kind::ExpressionWithTypeArguments:
      return asExpressionWithTypeArguments()->expression;
    case Kind::ComputedPropertyName:
      return asComputedPropertyName()->expression;
    case Kind::NonNullExpression:
      return asNonNullExpression()->expression;
    case Kind::TypeAssertionExpression:
      return asTypeAssertion()->expression;
    case Kind::AsExpression:
      return asAsExpression()->expression;
    case Kind::SatisfiesExpression:
      return asSatisfiesExpression()->expression;
    case Kind::TypeOfExpression:
      return asTypeOfExpression()->expression;
    case Kind::SpreadAssignment:
      return asSpreadAssignment()->expression;
    case Kind::SpreadElement:
      return asSpreadElement()->expression;
    case Kind::TemplateSpan:
      return asTemplateSpan()->expression;
    case Kind::DeleteExpression:
      return asDeleteExpression()->expression;
    case Kind::VoidExpression:
      return asVoidExpression()->expression;
    case Kind::AwaitExpression:
      return asAwaitExpression()->expression;
    case Kind::YieldExpression:
      return asYieldExpression()->expression;
    case Kind::PartiallyEmittedExpression:
      return asPartiallyEmittedExpression()->expression;
    case Kind::IfStatement:
      return asIfStatement()->expression;
    case Kind::DoStatement:
      return asDoStatement()->expression;
    case Kind::WhileStatement:
      return asWhileStatement()->expression;
    case Kind::WithStatement:
      return asWithStatement()->expression;
    case Kind::ForInStatement:
    case Kind::ForOfStatement:
      return asForInOrOfStatement()->expression;
    case Kind::SwitchStatement:
      return asSwitchStatement()->expression;
    case Kind::CaseClause:
      return asCaseClause()->expression;
    case Kind::ExpressionStatement:
      return asExpressionStatement()->expression;
    case Kind::ReturnStatement:
      return asReturnStatement()->expression;
    case Kind::ThrowStatement:
      return asThrowStatement()->expression;
    case Kind::ExternalModuleReference:
      return asExternalModuleReference()->expression;
    case Kind::ExportAssignment:
      return asExportAssignment()->expression;
    case Kind::Decorator:
      return asDecorator()->expression;
    case Kind::JsxExpression:
      return asJsxExpression()->expression;
    case Kind::JsxSpreadAttribute:
      return asJsxSpreadAttribute()->expression;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.Expression: ");
}

std::string_view Node::rawText() {
  switch (kind) {
    case Kind::TemplateHead:
      return asTemplateHead()->rawText;
    case Kind::TemplateMiddle:
      return asTemplateMiddle()->rawText;
    case Kind::TemplateTail:
      return asTemplateTail()->rawText;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.RawText: ");
}

void Node::setExpression(Node* expr) {
  switch (kind) {
    case Kind::PropertyAccessExpression:
      asPropertyAccessExpression()->expression = expr;
      break;
    case Kind::ElementAccessExpression:
      asElementAccessExpression()->expression = expr;
      break;
    case Kind::ParenthesizedExpression:
      asParenthesizedExpression()->expression = expr;
      break;
    case Kind::CallExpression:
      asCallExpression()->expression = expr;
      break;
    case Kind::NewExpression:
      asNewExpression()->expression = expr;
      break;
    case Kind::ExpressionWithTypeArguments:
      asExpressionWithTypeArguments()->expression = expr;
      break;
    case Kind::ComputedPropertyName:
      asComputedPropertyName()->expression = expr;
      break;
    case Kind::NonNullExpression:
      asNonNullExpression()->expression = expr;
      break;
    case Kind::TypeAssertionExpression:
      asTypeAssertion()->expression = expr;
      break;
    case Kind::AsExpression:
      asAsExpression()->expression = expr;
      break;
    case Kind::SatisfiesExpression:
      asSatisfiesExpression()->expression = expr;
      break;
    case Kind::TypeOfExpression:
      asTypeOfExpression()->expression = expr;
      break;
    case Kind::SpreadAssignment:
      asSpreadAssignment()->expression = expr;
      break;
    case Kind::SpreadElement:
      asSpreadElement()->expression = expr;
      break;
    case Kind::TemplateSpan:
      asTemplateSpan()->expression = expr;
      break;
    case Kind::DeleteExpression:
      asDeleteExpression()->expression = expr;
      break;
    case Kind::VoidExpression:
      asVoidExpression()->expression = expr;
      break;
    case Kind::AwaitExpression:
      asAwaitExpression()->expression = expr;
      break;
    case Kind::YieldExpression:
      asYieldExpression()->expression = expr;
      break;
    case Kind::PartiallyEmittedExpression:
      asPartiallyEmittedExpression()->expression = expr;
      break;
    case Kind::IfStatement:
      asIfStatement()->expression = expr;
      break;
    case Kind::DoStatement:
      asDoStatement()->expression = expr;
      break;
    case Kind::WhileStatement:
      asWhileStatement()->expression = expr;
      break;
    case Kind::WithStatement:
      asWithStatement()->expression = expr;
      break;
    case Kind::ForInStatement:
    case Kind::ForOfStatement:
      asForInOrOfStatement()->expression = expr;
      break;
    case Kind::SwitchStatement:
      asSwitchStatement()->expression = expr;
      break;
    case Kind::CaseClause:
      asCaseClause()->expression = expr;
      break;
    case Kind::ExpressionStatement:
      asExpressionStatement()->expression = expr;
      break;
    case Kind::ReturnStatement:
      asReturnStatement()->expression = expr;
      break;
    case Kind::ThrowStatement:
      asThrowStatement()->expression = expr;
      break;
    case Kind::ExternalModuleReference:
      asExternalModuleReference()->expression = expr;
      break;
    case Kind::ExportAssignment:
      asExportAssignment()->expression = expr;
      break;
    case Kind::Decorator:
      asDecorator()->expression = expr;
      break;
    case Kind::JsxExpression:
      asJsxExpression()->expression = expr;
      break;
    case Kind::JsxSpreadAttribute:
      asJsxSpreadAttribute()->expression = expr;
      break;
    default:
      core::fatal("Unhandled case in mutableNode.SetExpression: ");
  }
}

NodeList* Node::argumentList() {
  switch (kind) {
    case Kind::CallExpression:
      return asCallExpression()->arguments;
    case Kind::NewExpression:
      return asNewExpression()->arguments;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.Arguments: ");
}

std::span<Node* const> Node::arguments() {
  auto* list = argumentList();
  if (list != nullptr) {
    return list->nodes;
  }
  return {};
}

NodeList* Node::typeArgumentList() {
  switch (kind) {
    case Kind::CallExpression:
      return asCallExpression()->typeArguments;
    case Kind::NewExpression:
      return asNewExpression()->typeArguments;
    case Kind::TaggedTemplateExpression:
      return asTaggedTemplateExpression()->typeArguments;
    case Kind::TypeReference:
      return asTypeReferenceNode()->typeArguments;
    case Kind::ExpressionWithTypeArguments:
      return asExpressionWithTypeArguments()->typeArguments;
    case Kind::ImportType:
      return asImportTypeNode()->typeArguments;
    case Kind::TypeQuery:
      return asTypeQueryNode()->typeArguments;
    case Kind::JsxOpeningElement:
      return asJsxOpeningElement()->typeArguments;
    case Kind::JsxSelfClosingElement:
      return asJsxSelfClosingElement()->typeArguments;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.TypeArguments");
}

std::span<Node* const> Node::typeArguments() {
  auto* list = typeArgumentList();
  if (list != nullptr) {
    return list->nodes;
  }
  return {};
}

NodeList* Node::typeParameterList() {
  switch (kind) {
    case Kind::ClassDeclaration:
      return asClassDeclaration()->typeParameters;
    case Kind::ClassExpression:
      return asClassExpression()->typeParameters;
    case Kind::InterfaceDeclaration:
      return asInterfaceDeclaration()->typeParameters;
    case Kind::TypeAliasDeclaration:
    case Kind::JSTypeAliasDeclaration:
      return asTypeAliasDeclaration()->typeParameters;
    case Kind::JSDocTemplateTag:
      return asJSDocTemplateTag()->typeParameters;
    default:
      auto* funcLike = functionLikeData();
      if (funcLike != nullptr) {
        return funcLike->typeParameters;
      }
  }
  core::fatal("Unhandled case in Node.TypeParameterList");
}

std::span<Node* const> Node::typeParameters() {
  auto* list = typeParameterList();
  if (list != nullptr) {
    return list->nodes;
  }
  return {};
}

NodeList* Node::memberList() {
  switch (kind) {
    case Kind::ClassDeclaration:
      return asClassDeclaration()->members;
    case Kind::ClassExpression:
      return asClassExpression()->members;
    case Kind::InterfaceDeclaration:
      return asInterfaceDeclaration()->members;
    case Kind::EnumDeclaration:
      return asEnumDeclaration()->members;
    case Kind::TypeLiteral:
      return asTypeLiteralNode()->members;
    case Kind::MappedType:
      return asMappedTypeNode()->members;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.MemberList: ");
}

std::span<Node* const> Node::members() {
  auto* list = memberList();
  if (list != nullptr) {
    return list->nodes;
  }
  return {};
}

NodeList* Node::statementList() {
  switch (kind) {
    case Kind::SourceFile:
      return asSourceFile()->statements;
    case Kind::Block:
      return asBlock()->statements;
    case Kind::ModuleBlock:
      return asModuleBlock()->statements;
    case Kind::CaseClause:
    case Kind::DefaultClause:
      return caseOrDefaultClauseData()->statements;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.StatementList: ");
}

std::span<Node* const> Node::statements() {
  auto* list = statementList();
  if (list != nullptr) {
    return list->nodes;
  }
  return {};
}

bool Node::canHaveStatements() {
  switch (kind) {
    case Kind::SourceFile:
    case Kind::Block:
    case Kind::ModuleBlock:
    case Kind::CaseClause:
    case Kind::DefaultClause:
      return true;
    default:
      return false;
  }
}

ModifierFlags Node::modifierFlags() {
  ModifierList* list = modifiers();
  if (list != nullptr) {
    return list->modifierFlags;
  }
  return ModifierFlags::None;
}

std::span<Node* const> Node::modifierNodes() {
  ModifierList* list = modifiers();
  if (list != nullptr) {
    return list->nodes;
  }
  return {};
}

Node* Node::type() {
  switch (kind) {
    case Kind::VariableDeclaration:
      return asVariableDeclaration()->type;
    case Kind::Parameter:
      return asParameterDeclaration()->type;
    case Kind::PropertySignature:
      return asPropertySignatureDeclaration()->type;
    case Kind::PropertyDeclaration:
      return asPropertyDeclaration()->type;
    case Kind::PropertyAssignment:
      return asPropertyAssignment()->type;
    case Kind::ShorthandPropertyAssignment:
      return asShorthandPropertyAssignment()->type;
    case Kind::TypePredicate:
      return asTypePredicateNode()->type;
    case Kind::ParenthesizedType:
      return asParenthesizedTypeNode()->type;
    case Kind::TypeOperator:
      return asTypeOperatorNode()->type;
    case Kind::MappedType:
      return asMappedTypeNode()->type;
    case Kind::TypeAssertionExpression:
      return asTypeAssertion()->type;
    case Kind::AsExpression:
      return asAsExpression()->type;
    case Kind::SatisfiesExpression:
      return asSatisfiesExpression()->type;
    case Kind::TypeAliasDeclaration:
    case Kind::JSTypeAliasDeclaration:
      return asTypeAliasDeclaration()->type;
    case Kind::NamedTupleMember:
      return asNamedTupleMember()->type;
    case Kind::OptionalType:
      return asOptionalTypeNode()->type;
    case Kind::RestType:
      return asRestTypeNode()->type;
    case Kind::TemplateLiteralTypeSpan:
      return asTemplateLiteralTypeSpan()->type;
    case Kind::JSDocTypeExpression:
      return asJSDocTypeExpression()->type;
    case Kind::JSDocParameterTag:
    case Kind::JSDocPropertyTag:
      return asJSDocParameterOrPropertyTag()->typeExpression;
    case Kind::JSDocNullableType:
      return asJSDocNullableType()->type;
    case Kind::JSDocNonNullableType:
      return asJSDocNonNullableType()->type;
    case Kind::JSDocOptionalType:
      return asJSDocOptionalType()->type;
    case Kind::ExportAssignment:
      return asExportAssignment()->type;
    case Kind::BinaryExpression:
      return asBinaryExpression()->type;
    default:
      if (auto* funcLike = functionLikeData(); funcLike != nullptr) {
        return funcLike->type;
      }
  }
  return nullptr;
}

void Node::setType(Node* t) {
  switch (kind) {
    case Kind::VariableDeclaration:
      asVariableDeclaration()->type = t;
      break;
    case Kind::Parameter:
      asParameterDeclaration()->type = t;
      break;
    case Kind::PropertySignature:
      asPropertySignatureDeclaration()->type = t;
      break;
    case Kind::PropertyDeclaration:
      asPropertyDeclaration()->type = t;
      break;
    case Kind::PropertyAssignment:
      asPropertyAssignment()->type = t;
      break;
    case Kind::ShorthandPropertyAssignment:
      asShorthandPropertyAssignment()->type = t;
      break;
    case Kind::TypePredicate:
      asTypePredicateNode()->type = t;
      break;
    case Kind::ParenthesizedType:
      asParenthesizedTypeNode()->type = t;
      break;
    case Kind::TypeOperator:
      asTypeOperatorNode()->type = t;
      break;
    case Kind::MappedType:
      asMappedTypeNode()->type = t;
      break;
    case Kind::TypeAssertionExpression:
      asTypeAssertion()->type = t;
      break;
    case Kind::AsExpression:
      asAsExpression()->type = t;
      break;
    case Kind::SatisfiesExpression:
      asSatisfiesExpression()->type = t;
      break;
    case Kind::TypeAliasDeclaration:
    case Kind::JSTypeAliasDeclaration:
      asTypeAliasDeclaration()->type = t;
      break;
    case Kind::NamedTupleMember:
      asNamedTupleMember()->type = t;
      break;
    case Kind::OptionalType:
      asOptionalTypeNode()->type = t;
      break;
    case Kind::RestType:
      asRestTypeNode()->type = t;
      break;
    case Kind::TemplateLiteralTypeSpan:
      asTemplateLiteralTypeSpan()->type = t;
      break;
    case Kind::JSDocTypeExpression:
      asJSDocTypeExpression()->type = t;
      break;
    case Kind::JSDocParameterTag:
    case Kind::JSDocPropertyTag:
      asJSDocParameterOrPropertyTag()->typeExpression = t;
      break;
    case Kind::JSDocNullableType:
      asJSDocNullableType()->type = t;
      break;
    case Kind::JSDocNonNullableType:
      asJSDocNonNullableType()->type = t;
      break;
    case Kind::JSDocOptionalType:
      asJSDocOptionalType()->type = t;
      break;
    case Kind::ExportAssignment:
      asExportAssignment()->type = t;
      break;
    case Kind::BinaryExpression:
      asBinaryExpression()->type = t;
      break;
    default:
      if (auto* funcLike = functionLikeData(); funcLike != nullptr) {
        funcLike->type = t;
        break;
      } else {
        core::fatal("Unhandled case in mutableNode.SetType: ");
      }
  }
}

Node* Node::initializer() {
  switch (kind) {
    case Kind::VariableDeclaration:
      return asVariableDeclaration()->initializer;
    case Kind::Parameter:
      return asParameterDeclaration()->initializer;
    case Kind::BindingElement:
      return asBindingElement()->initializer;
    case Kind::PropertyDeclaration:
      return asPropertyDeclaration()->initializer;
    case Kind::PropertySignature:
      return asPropertySignatureDeclaration()->initializer;
    case Kind::PropertyAssignment:
      return asPropertyAssignment()->initializer;
    case Kind::EnumMember:
      return asEnumMember()->initializer;
    case Kind::ForStatement:
      return asForStatement()->initializer;
    case Kind::ForInStatement:
    case Kind::ForOfStatement:
      return asForInOrOfStatement()->initializer;
    case Kind::JsxAttribute:
      return asJsxAttribute()->initializer;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.Initializer");
}

void Node::setInitializer(Node* initializer) {
  switch (kind) {
    case Kind::VariableDeclaration:
      asVariableDeclaration()->initializer = initializer;
      break;
    case Kind::Parameter:
      asParameterDeclaration()->initializer = initializer;
      break;
    case Kind::BindingElement:
      asBindingElement()->initializer = initializer;
      break;
    case Kind::PropertyDeclaration:
      asPropertyDeclaration()->initializer = initializer;
      break;
    case Kind::PropertySignature:
      asPropertySignatureDeclaration()->initializer = initializer;
      break;
    case Kind::PropertyAssignment:
      asPropertyAssignment()->initializer = initializer;
      break;
    case Kind::EnumMember:
      asEnumMember()->initializer = initializer;
      break;
    case Kind::ForStatement:
      asForStatement()->initializer = initializer;
      break;
    case Kind::ForInStatement:
    case Kind::ForOfStatement:
      asForInOrOfStatement()->initializer = initializer;
      break;
    case Kind::JsxAttribute:
      asJsxAttribute()->initializer = initializer;
      break;
    default:
      core::fatal("Unhandled case in mutableNode.SetInitializer");
  }
}

Node* Node::tagName() {
  switch (kind) {
    case Kind::JsxOpeningElement:
      return asJsxOpeningElement()->tagName;
    case Kind::JsxClosingElement:
      return asJsxClosingElement()->tagName;
    case Kind::JsxSelfClosingElement:
      return asJsxSelfClosingElement()->tagName;
    case Kind::JSDocUnknownTag:
      return asJSDocUnknownTag()->tagName;
    case Kind::JSDocAugmentsTag:
      return asJSDocAugmentsTag()->tagName;
    case Kind::JSDocImplementsTag:
      return asJSDocImplementsTag()->tagName;
    case Kind::JSDocDeprecatedTag:
      return asJSDocDeprecatedTag()->tagName;
    case Kind::JSDocPublicTag:
      return asJSDocPublicTag()->tagName;
    case Kind::JSDocPrivateTag:
      return asJSDocPrivateTag()->tagName;
    case Kind::JSDocProtectedTag:
      return asJSDocProtectedTag()->tagName;
    case Kind::JSDocReadonlyTag:
      return asJSDocReadonlyTag()->tagName;
    case Kind::JSDocOverrideTag:
      return asJSDocOverrideTag()->tagName;
    case Kind::JSDocCallbackTag:
      return asJSDocCallbackTag()->tagName;
    case Kind::JSDocOverloadTag:
      return asJSDocOverloadTag()->tagName;
    case Kind::JSDocParameterTag:
    case Kind::JSDocPropertyTag:
      return asJSDocParameterOrPropertyTag()->tagName;
    case Kind::JSDocReturnTag:
      return asJSDocReturnTag()->tagName;
    case Kind::JSDocThisTag:
      return asJSDocThisTag()->tagName;
    case Kind::JSDocTypeTag:
      return asJSDocTypeTag()->tagName;
    case Kind::JSDocTemplateTag:
      return asJSDocTemplateTag()->tagName;
    case Kind::JSDocTypedefTag:
      return asJSDocTypedefTag()->tagName;
    case Kind::JSDocSeeTag:
      return asJSDocSeeTag()->tagName;
    case Kind::JSDocSatisfiesTag:
      return asJSDocSatisfiesTag()->tagName;
    case Kind::JSDocThrowsTag:
      return asJSDocThrowsTag()->tagName;
    case Kind::JSDocImportTag:
      return asJSDocImportTag()->tagName;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.TagName: ");
}

Node* Node::propertyName() {
  switch (kind) {
    case Kind::ImportSpecifier:
      return asImportSpecifier()->propertyName;
    case Kind::ExportSpecifier:
      return asExportSpecifier()->propertyName;
    case Kind::BindingElement:
      return asBindingElement()->propertyName;
    default:
      break;
  }
  return nullptr;
}

Node* Node::propertyNameOrName() {
  Node* name = propertyName();
  if (name == nullptr) {
    name = this->name();
  }
  return name;
}

bool Node::isTypeOnly() {
  switch (kind) {
    case Kind::ImportEqualsDeclaration:
      return asImportEqualsDeclaration()->isTypeOnly;
    case Kind::ImportSpecifier:
      return asImportSpecifier()->isTypeOnly;
    case Kind::ImportClause:
      return asImportClause()->phaseModifier == Kind::TypeKeyword;
    case Kind::ExportDeclaration:
      return asExportDeclaration()->isTypeOnly;
    case Kind::ExportSpecifier:
      return asExportSpecifier()->isTypeOnly;
    default:
      break;
  }
  return false;
}

// Go (*ImportAttributesNode).GetResolutionModeOverride without the grammar-error callback, which only the checker
// passes: the mode a resolution-mode attribute selects, if any.
std::optional<core::ModuleKind> getResolutionModeOverride(Node* node) {
  if (node == nullptr) {
    return std::nullopt;
  }
  NodeList* attributes = node->asImportAttributes()->attributes;
  auto it = std::find_if(attributes->nodes.begin(), attributes->nodes.end(),
                         [](Node* attribute) { return attribute->name()->text() == "resolution-mode"; });
  if (it == attributes->nodes.end()) {
    return std::nullopt;
  }
  ImportAttribute* elem = (*it)->asImportAttribute();
  if (!isStringLiteralLike(elem->value)) {
    return std::nullopt;
  }
  if (elem->value->text() != "import" && elem->value->text() != "require") {
    return std::nullopt;
  }
  if (elem->value->text() == "import") {
    return core::ModuleKind::ESNext;
  }
  return core::ModuleKind::CommonJS;
}

// If updating this function, also update `hasComment`.
NodeList* Node::commentList() {
  switch (kind) {
    case Kind::JSDoc:
      return asJSDoc()->comment;
    case Kind::JSDocUnknownTag:
      return asJSDocUnknownTag()->comment;
    case Kind::JSDocAugmentsTag:
      return asJSDocAugmentsTag()->comment;
    case Kind::JSDocImplementsTag:
      return asJSDocImplementsTag()->comment;
    case Kind::JSDocDeprecatedTag:
      return asJSDocDeprecatedTag()->comment;
    case Kind::JSDocPublicTag:
      return asJSDocPublicTag()->comment;
    case Kind::JSDocPrivateTag:
      return asJSDocPrivateTag()->comment;
    case Kind::JSDocProtectedTag:
      return asJSDocProtectedTag()->comment;
    case Kind::JSDocReadonlyTag:
      return asJSDocReadonlyTag()->comment;
    case Kind::JSDocOverrideTag:
      return asJSDocOverrideTag()->comment;
    case Kind::JSDocCallbackTag:
      return asJSDocCallbackTag()->comment;
    case Kind::JSDocOverloadTag:
      return asJSDocOverloadTag()->comment;
    case Kind::JSDocParameterTag:
    case Kind::JSDocPropertyTag:
      return asJSDocParameterOrPropertyTag()->comment;
    case Kind::JSDocReturnTag:
      return asJSDocReturnTag()->comment;
    case Kind::JSDocThisTag:
      return asJSDocThisTag()->comment;
    case Kind::JSDocTypeTag:
      return asJSDocTypeTag()->comment;
    case Kind::JSDocTemplateTag:
      return asJSDocTemplateTag()->comment;
    case Kind::JSDocTypedefTag:
      return asJSDocTypedefTag()->comment;
    case Kind::JSDocSeeTag:
      return asJSDocSeeTag()->comment;
    case Kind::JSDocSatisfiesTag:
      return asJSDocSatisfiesTag()->comment;
    case Kind::JSDocThrowsTag:
      return asJSDocThrowsTag()->comment;
    case Kind::JSDocImportTag:
      return asJSDocImportTag()->comment;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.CommentList: ");
}

std::span<Node* const> Node::comments() {
  auto* list = commentList();
  if (list != nullptr) {
    return list->nodes;
  }
  return {};
}

Node* Node::label() {
  switch (kind) {
    case Kind::LabeledStatement:
      return asLabeledStatement()->label;
    case Kind::BreakStatement:
      return asBreakStatement()->label;
    case Kind::ContinueStatement:
      return asContinueStatement()->label;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.Label: ");
}

Node* Node::attributes() {
  switch (kind) {
    case Kind::JsxOpeningElement:
      return asJsxOpeningElement()->attributes;
    case Kind::JsxSelfClosingElement:
      return asJsxSelfClosingElement()->attributes;
    case Kind::ModuleDeclaration:
      return asModuleDeclaration()->attributes;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.Attributes: ");
}

NodeList* Node::children() {
  switch (kind) {
    case Kind::JsxElement:
      return asJsxElement()->children;
    case Kind::JsxFragment:
      return asJsxFragment()->children;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.Children: ");
}

Node* Node::moduleSpecifier() {
  switch (kind) {
    case Kind::ImportDeclaration:
    case Kind::JSImportDeclaration:
      return asImportDeclaration()->moduleSpecifier;
    case Kind::ExportDeclaration:
      return asExportDeclaration()->moduleSpecifier;
    case Kind::JSDocImportTag:
      return asJSDocImportTag()->moduleSpecifier;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.ModuleSpecifier: ");
}

Node* Node::importClause() {
  switch (kind) {
    case Kind::ImportDeclaration:
    case Kind::JSImportDeclaration:
      return asImportDeclaration()->importClause;
    case Kind::JSDocImportTag:
      return asJSDocImportTag()->importClause;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.ImportClause: ");
}

Node* Node::statement() {
  switch (kind) {
    case Kind::DoStatement:
      return asDoStatement()->statement;
    case Kind::WhileStatement:
      return asWhileStatement()->statement;
    case Kind::ForStatement:
      return asForStatement()->statement;
    case Kind::ForInStatement:
    case Kind::ForOfStatement:
      return asForInOrOfStatement()->statement;
    case Kind::WithStatement:
      return asWithStatement()->statement;
    case Kind::LabeledStatement:
      return asLabeledStatement()->statement;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.Statement: ");
}

NodeList* Node::propertyList() {
  switch (kind) {
    case Kind::ObjectLiteralExpression:
      return asObjectLiteralExpression()->properties;
    case Kind::JsxAttributes:
      return asJsxAttributes()->properties;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.PropertyList: ");
}

std::span<Node* const> Node::properties() {
  auto* list = propertyList();
  if (list != nullptr) {
    return list->nodes;
  }
  return {};
}

NodeList* Node::elementList() {
  switch (kind) {
    case Kind::NamedImports:
      return asNamedImports()->elements;
    case Kind::NamedExports:
      return asNamedExports()->elements;
    case Kind::ObjectBindingPattern:
    case Kind::ArrayBindingPattern:
      return asBindingPattern()->elements;
    case Kind::ArrayLiteralExpression:
      return asArrayLiteralExpression()->elements;
    case Kind::TupleType:
      return asTupleTypeNode()->elements;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.ElementList: ");
}

std::span<Node* const> Node::elements() {
  auto* list = elementList();
  if (list != nullptr) {
    return list->nodes;
  }
  return {};
}

Node* Node::postfixToken() {
  switch (kind) {
    case Kind::MethodDeclaration:
      return asMethodDeclaration()->postfixToken;
    case Kind::ShorthandPropertyAssignment:
      return asShorthandPropertyAssignment()->postfixToken;
    case Kind::MethodSignature:
      return asMethodSignatureDeclaration()->postfixToken;
    case Kind::PropertySignature:
      return asPropertySignatureDeclaration()->postfixToken;
    case Kind::PropertyAssignment:
      return asPropertyAssignment()->postfixToken;
    case Kind::PropertyDeclaration:
      return asPropertyDeclaration()->postfixToken;
    case Kind::EnumMember:
      return asEnumMember()->postfixToken;
    case Kind::GetAccessor:
      return asGetAccessorDeclaration()->postfixToken;
    case Kind::SetAccessor:
      return asSetAccessorDeclaration()->postfixToken;
    default:
      break;
  }
  return nullptr;
}

Node* Node::questionToken() {
  switch (kind) {
    case Kind::Parameter:
      return asParameterDeclaration()->questionToken;
    case Kind::ConditionalExpression:
      return asConditionalExpression()->questionToken;
    case Kind::MappedType:
      return asMappedTypeNode()->questionToken;
    case Kind::NamedTupleMember:
      return asNamedTupleMember()->questionToken;
    default:
      break;
  }
  auto* postfix = postfixToken();
  if (postfix != nullptr && postfix->kind == Kind::QuestionToken) {
    return postfix;
  }
  return nullptr;
}

Node* Node::questionDotToken() {
  switch (kind) {
    case Kind::ElementAccessExpression:
      return asElementAccessExpression()->questionDotToken;
    case Kind::PropertyAccessExpression:
      return asPropertyAccessExpression()->questionDotToken;
    case Kind::CallExpression:
      return asCallExpression()->questionDotToken;
    case Kind::TaggedTemplateExpression:
      return asTaggedTemplateExpression()->questionDotToken;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.QuestionDotToken: ");
}

Node* Node::typeExpression() {
  switch (kind) {
    case Kind::JSDocParameterTag:
    case Kind::JSDocPropertyTag:
      return asJSDocParameterOrPropertyTag()->typeExpression;
    case Kind::JSDocReturnTag:
      return asJSDocReturnTag()->typeExpression;
    case Kind::JSDocTypeTag:
      return asJSDocTypeTag()->typeExpression;
    case Kind::JSDocTypedefTag:
      return asJSDocTypedefTag()->typeExpression;
    case Kind::JSDocCallbackTag:
      return asJSDocCallbackTag()->typeExpression;
    case Kind::JSDocSatisfiesTag:
      return asJSDocSatisfiesTag()->typeExpression;
    case Kind::JSDocThrowsTag:
      return asJSDocThrowsTag()->typeExpression;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.TypeExpression: ");
}

Node* Node::className() {
  switch (kind) {
    case Kind::JSDocAugmentsTag:
      return asJSDocAugmentsTag()->className;
    case Kind::JSDocImplementsTag:
      return asJSDocImplementsTag()->className;
    default:
      break;
  }
  core::fatal("Unhandled case in Node.ClassName: ");
}

// if you provide null for file, this code will walk to the root of the tree to find the file
std::span<Node* const> Node::jsDoc(SourceFile* file) {
  if (!core::hasFlag(flags, NodeFlags::HasJSDoc)) {
    return {};
  }
  if (file == nullptr) {
    file = getSourceFileOfNode(this);
    if (file == nullptr) {
      return {};
    }
  }
  if (file->hasLazyJSDoc) {
    return file->resolveJSDoc(this);
  }
  auto it = file->jsdocCache.find(this);
  return it == file->jsdocCache.end() ? std::span<Node* const>{} : it->second;
}

// EagerJSDoc returns JSDoc nodes that have already been parsed and cached,
// without triggering lazy JSDoc parsing.
std::span<Node* const> Node::eagerJSDoc(SourceFile* file) {
  if (!core::hasFlag(flags, NodeFlags::HasJSDoc)) {
    return {};
  }
  if (file == nullptr) {
    file = getSourceFileOfNode(this);
    if (file == nullptr) {
      return {};
    }
  }
  if (file->hasLazyJSDoc) {
    std::shared_lock lock(file->jsdocMu);
    auto it = file->jsdocCache.find(this);
    return it == file->jsdocCache.end() ? std::span<Node* const>{} : it->second;
  }
  auto it = file->jsdocCache.find(this);
  return it == file->jsdocCache.end() ? std::span<Node* const>{} : it->second;
}

// Determines if `n` contains `descendant` by walking up the `Parent` pointers from `descendant`. This method panics if
// `descendant` or one of its ancestors is not parented except when that node is a `SourceFile`.

// Each file keeps its last chunk for the life of the program. Bound the unused tail even in large files.
NodeFactory::NodeFactory(NodeFactoryHooks hooks) : arena_(4 * 1024, 16 * 1024), hooks_(std::move(hooks)) {}

NodeFactory::~NodeFactory() {
  if (denseFileUid_ != 0) {
    releaseDenseIds(denseFileUid_);
  }
}

void NodeFactory::setDenseFileUid(uint32_t fileUid) {
  TSPP_ASSERT(denseFileUid_ == 0 || denseFileUid_ == fileUid, "denseFileUid already assigned");
  denseFileUid_ = fileUid;
}

Node* NodeFactory::newSourceFile(const SourceFileParseOptions& opts, std::string_view text, NodeList* statements,
                                 Node* endOfFileToken) {
  auto data = std::make_unique<SourceFile>();
  data->parseOptions = opts;
  data->text = text;
  data->statements = statements;
  data->endOfFileToken = endOfFileToken;
  SourceFile* file = data.get();
  sourceFiles_.push_back(std::move(data));
  return newNode(Kind::SourceFile, file);
}

std::unique_ptr<SourceFile> NodeFactory::releaseSourceFile(SourceFile* file) {
  for (auto it = sourceFiles_.begin(); it != sourceFiles_.end(); ++it) {
    if (it->get() == file) {
      std::unique_ptr<SourceFile> owned = std::move(*it);
      sourceFiles_.erase(it);
      return owned;
    }
  }
  core::fatal("releaseSourceFile: the factory does not own this file");
}

std::span<Node* const> SourceFile::resolveJSDoc(Node* n) {
  if (parseJSDocForNode == nullptr) {
    core::fatal("resolveJSDoc called but parseJSDocForNode is not registered; ensure the parser is linked");
  }
  // Fast path: check cache under read lock
  {
    std::shared_lock lock(jsdocMu);
    if (auto it = jsdocCache.find(n); it != jsdocCache.end()) {
      return it->second;
    }
  }

  // Slow path: parse and cache under write lock
  std::unique_lock lock(jsdocMu);
  // Double-check after acquiring write lock
  if (auto it = jsdocCache.find(n); it != jsdocCache.end()) {
    return it->second;
  }
  std::vector<Node*> jsdocs = parseJSDocForNode(this, n);
  std::span<Node* const> result;
  if (!jsdocs.empty()) {
    result = lazyJSDocFactory->arena().copyArray<Node*>(jsdocs);
  }
  jsdocCache[n] = result;
  return result;
}

// `kind` should be a token kind.
static Node* createToken(Kind kind, NodeFactory& factory, std::string_view fileText, int32_t pos, int32_t end,
                         TokenFlags flags) {
  std::string_view text = fileText.substr(pos, end - pos);
  switch (kind) {
    case Kind::NumericLiteral:
      return factory.newNumericLiteral(text, flags);
    case Kind::BigIntLiteral:
      return factory.newBigIntLiteral(text, flags);
    case Kind::StringLiteral:
      return factory.newStringLiteral(text, flags);
    case Kind::JsxText:
    case Kind::JsxTextAllWhiteSpaces:
      return factory.newJsxText(text, kind == Kind::JsxTextAllWhiteSpaces);
    case Kind::RegularExpressionLiteral:
      return factory.newRegularExpressionLiteral(text, flags);
    case Kind::NoSubstitutionTemplateLiteral:
      return factory.newNoSubstitutionTemplateLiteral(text, flags);
    case Kind::TemplateHead:
      return factory.newTemplateHead(text, "" /*rawText*/, flags);
    case Kind::TemplateMiddle:
      return factory.newTemplateMiddle(text, "" /*rawText*/, flags);
    case Kind::TemplateTail:
      return factory.newTemplateTail(text, "" /*rawText*/, flags);
    case Kind::Identifier:
      return factory.newIdentifier(text);
    case Kind::PrivateIdentifier:
      return factory.newPrivateIdentifier(text);
    default:  // Punctuation and keywords
      return factory.newToken(kind);
  }
}

Node* SourceFile::getOrCreateToken(Kind tokenKind, int32_t pos, int32_t end, Node* tokenParent, TokenFlags tokenFlags) {
  std::lock_guard lock(tokenCacheMu_);
  TokenCacheKey key{tokenParent, pos, end};
  if (auto it = tokenCache_.find(key); it != tokenCache_.end()) {
    if (it->second->kind != tokenKind) {
      core::fatal("Token cache mismatch: " + std::string(kindName(it->second->kind)) +
                  " != " + std::string(kindName(tokenKind)));
    }
    return it->second;
  }
  if (core::hasFlag(tokenParent->flags, NodeFlags::Reparsed)) {
    core::fatal("Cannot create token from reparsed node of kind " + std::string(kindName(tokenParent->kind)));
  }
  if (tokenFactory_ == nullptr) {
    tokenFactory_ = std::make_unique<NodeFactory>();
  }
  Node* token = createToken(tokenKind, *tokenFactory_, text, pos, end, tokenFlags);
  token->loc = core::TextRange(pos, end);
  token->parent = tokenParent;
  tokenCache_[key] = token;
  return token;
}

std::string_view getDeclarationName(Node* declaration) {
  Node* name = getNonAssignedNameOfDeclaration(declaration);
  if (name != nullptr) {
    if (isComputedPropertyName(name)) {
      if (isStringOrNumericLiteralLike(name->expression())) {
        return name->expression()->text();
      }
      if (isPropertyAccessExpression(name->expression())) {
        return name->expression()->name()->text();
      }
    } else if (isPropertyName(name)) {
      return name->text();
    }
  }
  return "";
}

DenseNodeClass denseNodeClassForKind(Kind kind) {
  switch (kind) {
    case Kind::Identifier:
    case Kind::PrivateIdentifier:
    case Kind::QualifiedName:
    case Kind::PropertyAccessExpression:
    case Kind::ElementAccessExpression:
      return DenseNodeClass::SymbolNodes;
    case Kind::CallExpression:
    case Kind::NewExpression:
    case Kind::TaggedTemplateExpression:
    case Kind::JsxOpeningElement:
    case Kind::JsxSelfClosingElement:
    case Kind::Decorator:
    case Kind::FunctionDeclaration:
    case Kind::FunctionExpression:
    case Kind::ArrowFunction:
    case Kind::MethodDeclaration:
    case Kind::MethodSignature:
    case Kind::Constructor:
    case Kind::ConstructSignature:
    case Kind::CallSignature:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::FunctionType:
    case Kind::ConstructorType:
    case Kind::JSDocSignature:
      return DenseNodeClass::Signatures;
    case Kind::TypePredicate:
    case Kind::TypeReference:
    case Kind::TypeQuery:
    case Kind::TypeLiteral:
    case Kind::ArrayType:
    case Kind::TupleType:
    case Kind::OptionalType:
    case Kind::RestType:
    case Kind::UnionType:
    case Kind::IntersectionType:
    case Kind::ConditionalType:
    case Kind::InferType:
    case Kind::ParenthesizedType:
    case Kind::ThisType:
    case Kind::TypeOperator:
    case Kind::IndexedAccessType:
    case Kind::MappedType:
    case Kind::LiteralType:
    case Kind::NamedTupleMember:
    case Kind::TemplateLiteralType:
    case Kind::ImportType:
    case Kind::ExpressionWithTypeArguments:
    case Kind::JSDocTypeExpression:
    case Kind::JSDocAllType:
    case Kind::JSDocNullableType:
    case Kind::JSDocNonNullableType:
    case Kind::JSDocOptionalType:
    case Kind::JSDocVariadicType:
    case Kind::JSDocTypeLiteral:
      return DenseNodeClass::TypeNodes;
    default:
      return DenseNodeClass::None;
  }
}

Node* NodeFactory::newNode(Kind kind, Node* node) {
  nodeCount_++;
  if (denseFileUid_ != 0) {
    if (DenseNodeClass cls = denseNodeClassForKind(kind); cls != DenseNodeClass::None) {
      uint32_t& count = denseNodeCounts_[static_cast<size_t>(cls) - 1];
      if (count < kMaxDenseLocalIndex) {
        node->id.store(makeDenseKey(denseFileUid_, count++, static_cast<uint8_t>(cls)), std::memory_order_relaxed);
      }
    }
  }
  node->loc = core::undefinedTextRange();
  node->kind = kind;
  if (hooks_.onCreate) {
    hooks_.onCreate(node);
  }
  return node;
}

Node* NodeFactory::updateNode(Node* updated, Node* original) {
  if (updated != original) {
    updated->flags = original->flags;
    updated->loc = original->loc;
    if (hooks_.onUpdate) {
      hooks_.onUpdate(updated, original);
    }
  }
  return updated;
}

Node* NodeFactory::cloneNode(Node* updated, Node* original) {
  updateNode(updated, original);
  if (updated != original && hooks_.onClone) {
    hooks_.onClone(updated, original);
  }
  return updated;
}

std::string_view NodeFactory::internText(std::string_view text) {
  if (text.empty()) {
    return {};
  }
  const char* begin = sourceText_.data();
  const char* end = begin + sourceText_.size();
  if (text.data() >= begin && text.data() + text.size() <= end) {
    return text;
  }
  return arena_.copyString(text);
}

std::span<const std::string_view> NodeFactory::internTexts(std::span<const std::string_view> texts) {
  std::span<std::string_view> out = arena_.makeArray<std::string_view>(texts.size());
  for (size_t i = 0; i < texts.size(); ++i) {
    out[i] = internText(texts[i]);
  }
  return out;
}

NodeList* NodeFactory::newNodeList(std::span<Node* const> nodes) {
  auto* list = arena_.make<NodeList>();
  list->loc = core::undefinedTextRange();
  list->nodes = arena_.copyArray<Node*>(nodes);
  return list;
}

ModifierList* NodeFactory::newModifierList(std::span<Node* const> nodes) {
  auto* list = arena_.make<ModifierList>();
  list->loc = core::undefinedTextRange();
  list->nodes = arena_.copyArray<Node*>(nodes);
  list->modifierFlags = modifiersToFlags(nodes);
  return list;
}

Node* NodeFactory::newModifier(Kind kind) { return newToken(kind); }

bool NodeList::hasTrailingComma() const {
  if (nodes.empty()) {
    return false;
  }
  Node* last = nodes.back();
  return last->end() < end();
}

NodeList* NodeList::clone(NodeFactory& f) const {
  NodeList* result = f.newNodeList(nodes);
  result->loc = loc;
  return result;
}

ModifierList* ModifierList::clone(NodeFactory& f) const {
  ModifierList* result = f.newModifierList(nodes);
  result->loc = loc;
  result->modifierFlags = modifierFlags;
  return result;
}

bool forEachChildSourceFile(SourceFile* node, Visitor v) {
  return visitNodeList(v, node->statements) || visit(v, node->endOfFileToken);
}

bool forEachChildJSDocParameterOrPropertyTag(JSDocParameterOrPropertyTag* node, Visitor v) {
  return visit(v, node->tagName) || (node->isNameFirst && (visit(v, node->name_) || visit(v, node->typeExpression))) ||
         (!node->isNameFirst && (visit(v, node->typeExpression) || visit(v, node->name_))) ||
         visitNodeList(v, node->comment);
}

Node* visitEachChildSourceFile(SourceFile* node, NodeVisitor& v) {
  NodeList* statements = requiredChild(node->statements, v.visitTopLevelStatements(node->statements));
  Node* endOfFileToken = requiredChild(node->endOfFileToken, v.visitToken(node->endOfFileToken));
  // Go's UpdateSourceFile. Rebuilding a file is not ported: astnav, the only caller, visits without changing it.
  if (statements != node->statements || endOfFileToken != node->endOfFileToken) {
    core::fatal("UpdateSourceFile is not ported yet (no caller changes a source file)");
  }
  return node;
}

Node* visitEachChildJSDocParameterOrPropertyTag(JSDocParameterOrPropertyTag* node, NodeVisitor& v) {
  Node* tagName = v.visitNodeHooked(node->tagName);
  Node* name;
  Node* typeExpression;
  if (node->isNameFirst) {
    name = v.visitNodeHooked(node->name_);
    typeExpression = v.visitNodeHooked(node->typeExpression);
  } else {
    typeExpression = v.visitNodeHooked(node->typeExpression);
    name = v.visitNodeHooked(node->name_);
  }
  return v.factory->updateJSDocParameterOrPropertyTag(
      node, requiredChild(node->tagName, tagName), requiredChild(node->name_, name), node->isBracketed, typeExpression,
      node->isNameFirst, v.visitNodesHooked(node->comment));
}

Node* cloneSourceFile(SourceFile* /*node*/, NodeFactory& /*f*/) {
  core::fatal("SourceFile.Clone is not ported yet (no caller in the parser)");
}

}  // namespace tspp::ast

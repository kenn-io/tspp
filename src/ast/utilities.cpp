#include "ast/utilities.hpp"

#include <algorithm>
#include <tuple>
#include <utility>

#include "ast/ast.hpp"
#include "core/assert.hpp"
#include "core/flags.hpp"

namespace tspp::ast {

// Determines if a node is missing (either `nil` or empty)
bool nodeIsMissing(const Node* node) {
  return node == nullptr ||
         (node->loc.pos() == node->loc.end() && node->loc.pos() >= 0 && node->kind != Kind::EndOfFile);
}

// Determines if a node is present
bool nodeIsPresent(const Node* node) { return !nodeIsMissing(node); }

bool isModifier(const Node* node) { return isModifierKind(node->kind); }

bool isAssignmentExpression(Node* node, bool excludeCompoundAssignment) {
  if (node->kind == Kind::BinaryExpression) {
    BinaryExpression* expr = node->asBinaryExpression();
    return (expr->operatorToken->kind == Kind::EqualsToken ||
            (!excludeCompoundAssignment && isAssignmentOperator(expr->operatorToken->kind))) &&
           isLeftHandSideExpression(expr->left);
  }
  return false;
}

Node* getRightMostAssignedExpression(Node* node) {
  while (isAssignmentExpression(node, false /*excludeCompoundAssignment*/)) {
    node = node->asBinaryExpression()->right;
  }
  return node;
}

bool isStringLiteralLike(const Node* node) {
  switch (node->kind) {
    case Kind::StringLiteral:
    case Kind::NoSubstitutionTemplateLiteral:
      return true;
    default:
      return false;
  }
}

bool isStringOrNumericLiteralLike(const Node* node) { return isStringLiteralLike(node) || isNumericLiteral(node); }

// Determines if a node is part of an OptionalChain
bool isOptionalChain(const Node* node) {
  if (core::hasFlag(node->flags, NodeFlags::OptionalChain)) {
    switch (node->kind) {
      case Kind::PropertyAccessExpression:
      case Kind::ElementAccessExpression:
      case Kind::CallExpression:
      case Kind::NonNullExpression:
        return true;
      default:
        break;
    }
  }
  return false;
}

namespace {

bool isLeftHandSideExpressionKind(Kind kind) {
  switch (kind) {
    case Kind::PropertyAccessExpression:
    case Kind::ElementAccessExpression:
    case Kind::NewExpression:
    case Kind::CallExpression:
    case Kind::JsxElement:
    case Kind::JsxSelfClosingElement:
    case Kind::JsxFragment:
    case Kind::TaggedTemplateExpression:
    case Kind::ArrayLiteralExpression:
    case Kind::ParenthesizedExpression:
    case Kind::ObjectLiteralExpression:
    case Kind::ClassExpression:
    case Kind::FunctionExpression:
    case Kind::Identifier:
    case Kind::PrivateIdentifier:
    case Kind::RegularExpressionLiteral:
    case Kind::NumericLiteral:
    case Kind::BigIntLiteral:
    case Kind::StringLiteral:
    case Kind::NoSubstitutionTemplateLiteral:
    case Kind::TemplateExpression:
    case Kind::FalseKeyword:
    case Kind::NullKeyword:
    case Kind::ThisKeyword:
    case Kind::TrueKeyword:
    case Kind::SuperKeyword:
    case Kind::NonNullExpression:
    case Kind::ExpressionWithTypeArguments:
    case Kind::MetaProperty:
    case Kind::ImportKeyword:
      return true;
    default:
      return false;
  }
}

}  // namespace

// Determines whether a node is a LeftHandSideExpression based only on its kind.
bool isLeftHandSideExpression(Node* node) {
  return isLeftHandSideExpressionKind(skipPartiallyEmittedExpressions(node)->kind);
}

// Determines if a node is a property or element access expression
bool isAccessExpression(const Node* node) {
  return node->kind == Kind::PropertyAccessExpression || node->kind == Kind::ElementAccessExpression;
}

namespace {

bool isFunctionLikeDeclarationKind(Kind kind) {
  switch (kind) {
    case Kind::FunctionDeclaration:
    case Kind::MethodDeclaration:
    case Kind::Constructor:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::FunctionExpression:
    case Kind::ArrowFunction:
      return true;
    default:
      return false;
  }
}

}  // namespace

bool isFunctionLikeKind(Kind kind) {
  switch (kind) {
    case Kind::MethodSignature:
    case Kind::CallSignature:
    case Kind::ConstructSignature:
    case Kind::IndexSignature:
    case Kind::FunctionType:
    case Kind::ConstructorType:
      return true;
    default:
      return isFunctionLikeDeclarationKind(kind);
  }
}

// Determines if a node is function- or signature-like.
bool isFunctionLike(const Node* node) { return node != nullptr && isFunctionLikeKind(node->kind); }

bool isTypeNodeKind(Kind kind) {
  switch (kind) {
    case Kind::AnyKeyword:
    case Kind::UnknownKeyword:
    case Kind::NumberKeyword:
    case Kind::BigIntKeyword:
    case Kind::ObjectKeyword:
    case Kind::BooleanKeyword:
    case Kind::StringKeyword:
    case Kind::SymbolKeyword:
    case Kind::VoidKeyword:
    case Kind::UndefinedKeyword:
    case Kind::NeverKeyword:
    case Kind::IntrinsicKeyword:
    case Kind::JSDocAllType:
    case Kind::JSDocNullableType:
    case Kind::JSDocNonNullableType:
    case Kind::JSDocOptionalType:
    case Kind::JSDocVariadicType:
      return true;
    default:
      return kind >= FirstTypeNode && kind <= LastTypeNode;
  }
}

bool isTypeNode(const Node* node) { return isTypeNodeKind(node->kind); }

bool isJSDocTypeAssertion(Node* node) {
  if (node == nullptr || !isParenthesizedExpression(node) || !isInJSFile(node)) {
    return false;
  }
  Node* expr = node->expression();
  return isAsExpression(expr) && expr->type() != nullptr && core::hasFlag(expr->type()->flags, NodeFlags::Reparsed);
}

// Determines whether node is an "outer expression" of the provided kinds
bool isOuterExpression(Node* node, OuterExpressionKinds kinds) {
  switch (node->kind) {
    case Kind::ParenthesizedExpression:
      return core::hasFlag(kinds, OuterExpressionKinds::Parentheses) &&
             !(core::hasFlag(kinds, OuterExpressionKinds::ExcludeJSDocTypeAssertion) && isJSDocTypeAssertion(node));
    case Kind::TypeAssertionExpression:
    case Kind::AsExpression:
      return core::hasFlag(kinds, OuterExpressionKinds::TypeAssertions);
    case Kind::SatisfiesExpression:
      return core::hasFlag(kinds, OuterExpressionKinds::ExpressionsWithTypeArguments | OuterExpressionKinds::Satisfies);
    case Kind::ExpressionWithTypeArguments:
      return core::hasFlag(kinds, OuterExpressionKinds::ExpressionsWithTypeArguments);
    case Kind::NonNullExpression:
      return core::hasFlag(kinds, OuterExpressionKinds::NonNullAssertions);
    case Kind::PartiallyEmittedExpression:
      return core::hasFlag(kinds, OuterExpressionKinds::PartiallyEmittedExpressions);
    case Kind::BinaryExpression:
      switch (node->asBinaryExpression()->operatorToken->kind) {
        case Kind::EqualsToken:
          return core::hasFlag(kinds, OuterExpressionKinds::Assignments);
        case Kind::CommaToken:
          return core::hasFlag(kinds, OuterExpressionKinds::Comma);
        default:
          break;
      }
      break;
    default:
      break;
  }
  return false;
}

// Descends into an expression, skipping past "outer expressions" of the provided kinds
Node* skipOuterExpressions(Node* node, OuterExpressionKinds kinds) {
  while (isOuterExpression(node, kinds)) {
    if (isBinaryExpression(node)) {
      node = node->asBinaryExpression()->right;
    } else {
      node = node->expression();
    }
  }
  return node;
}

// Skips past the parentheses of an expression
Node* skipParentheses(Node* node) { return skipOuterExpressions(node, OuterExpressionKinds::Parentheses); }

Node* skipPartiallyEmittedExpressions(Node* node) {
  return skipOuterExpressions(node, OuterExpressionKinds::PartiallyEmittedExpressions);
}

// Go's newParentInChildrenSetter and its sync.Pool reduce to a recursive walk.
void setParentInChildren(Node* node) {
  Node* parent = nullptr;
  auto visit = [&parent](auto& self, Node* n) -> bool {
    if (parent != nullptr) {
      n->parent = parent;
    }
    Node* saveParent = parent;
    parent = n;
    n->forEachChild([&self](Node* child) { return self(self, child); });
    parent = saveParent;
    return false;
  };
  visit(visit, node);
}

ModifierFlags modifierToFlag(Kind token) {
  switch (token) {
    case Kind::StaticKeyword:
      return ModifierFlags::Static;
    case Kind::PublicKeyword:
      return ModifierFlags::Public;
    case Kind::ProtectedKeyword:
      return ModifierFlags::Protected;
    case Kind::PrivateKeyword:
      return ModifierFlags::Private;
    case Kind::AbstractKeyword:
      return ModifierFlags::Abstract;
    case Kind::AccessorKeyword:
      return ModifierFlags::Accessor;
    case Kind::ExportKeyword:
      return ModifierFlags::Export;
    case Kind::DeclareKeyword:
      return ModifierFlags::Ambient;
    case Kind::ConstKeyword:
      return ModifierFlags::Const;
    case Kind::DefaultKeyword:
      return ModifierFlags::Default;
    case Kind::AsyncKeyword:
      return ModifierFlags::Async;
    case Kind::ReadonlyKeyword:
      return ModifierFlags::Readonly;
    case Kind::OverrideKeyword:
      return ModifierFlags::Override;
    case Kind::InKeyword:
      return ModifierFlags::In;
    case Kind::OutKeyword:
      return ModifierFlags::Out;
    case Kind::Decorator:
      return ModifierFlags::Decorator;
    default:
      return ModifierFlags::None;
  }
}

ModifierFlags modifiersToFlags(std::span<Node* const> modifiers) {
  ModifierFlags flags = ModifierFlags::None;
  for (Node* modifier : modifiers) {
    flags |= modifierToFlag(modifier->kind);
  }
  return flags;
}

bool hasSyntacticModifier(Node* node, ModifierFlags flags) { return core::hasFlag(node->modifierFlags(), flags); }

bool canHaveIllegalDecorators(const Node* node) {
  switch (node->kind) {
    case Kind::PropertyAssignment:
    case Kind::ShorthandPropertyAssignment:
    case Kind::FunctionDeclaration:
    case Kind::Constructor:
    case Kind::IndexSignature:
    case Kind::ClassStaticBlockDeclaration:
    case Kind::MissingDeclaration:
    case Kind::VariableStatement:
    case Kind::InterfaceDeclaration:
    case Kind::TypeAliasDeclaration:
    case Kind::EnumDeclaration:
    case Kind::ModuleDeclaration:
    case Kind::ImportEqualsDeclaration:
    case Kind::ImportDeclaration:
    case Kind::JSImportDeclaration:
    case Kind::NamespaceExportDeclaration:
    case Kind::ExportDeclaration:
    case Kind::ExportAssignment:
      return true;
    default:
      return false;
  }
}

bool canHaveDecorators(const Node* node) {
  switch (node->kind) {
    case Kind::Parameter:
    case Kind::PropertyDeclaration:
    case Kind::MethodDeclaration:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::ClassExpression:
    case Kind::ClassDeclaration:
      return true;
    default:
      return false;
  }
}

bool isInJSFile(const Node* node) { return node != nullptr && core::hasFlag(node->flags, NodeFlags::JavaScriptFile); }

bool isLiteralImportTypeNode(Node* node) {
  return isImportTypeNode(node) && isLiteralTypeNode(node->asImportTypeNode()->argument) &&
         isStringLiteral(node->asImportTypeNode()->argument->asLiteralTypeNode()->literal);
}

bool isExportsIdentifier(Node* node) { return isIdentifier(node) && node->text() == "exports"; }

bool isModuleIdentifier(Node* node) { return isIdentifier(node) && node->text() == "module"; }

bool isThisIdentifier(Node* node) { return isIdentifier(node) && node->text() == "this"; }

bool isBindableStaticAccessExpression(Node* node, bool excludeThisKeyword) {
  return (isPropertyAccessExpression(node) &&
          ((!excludeThisKeyword && node->expression()->kind == Kind::ThisKeyword) ||
           (isIdentifier(node->name()) &&
            isBindableStaticNameExpression(node->expression(), true /*excludeThisKeyword*/)))) ||
         isBindableStaticElementAccessExpression(node, excludeThisKeyword);
}

bool isBindableStaticElementAccessExpression(Node* node, bool excludeThisKeyword) {
  return isLiteralLikeElementAccess(node) &&
         ((!excludeThisKeyword && node->expression()->kind == Kind::ThisKeyword) ||
          isEntityNameExpression(node->expression()) ||
          isBindableStaticAccessExpression(node->expression(), true /*excludeThisKeyword*/));
}

bool isLiteralLikeElementAccess(Node* node) {
  return isElementAccessExpression(node) &&
         isStringOrNumericLiteralLike(node->asElementAccessExpression()->argumentExpression);
}

bool isBindableStaticNameExpression(Node* node, bool excludeThisKeyword) {
  return isEntityNameExpression(node) || isBindableStaticAccessExpression(node, excludeThisKeyword);
}

Node* getElementOrPropertyAccessName(Node* node) {
  switch (node->kind) {
    case Kind::PropertyAccessExpression:
      if (isIdentifier(node->name())) {
        return node->name();
      }
      return nullptr;
    case Kind::ElementAccessExpression:
      if (Node* arg = skipParentheses(node->asElementAccessExpression()->argumentExpression);
          isStringOrNumericLiteralLike(arg)) {
        return arg;
      }
      return nullptr;
    default:
      core::fatal("Unhandled case in GetElementOrPropertyAccessName");
  }
}

JSDeclarationKind getAssignmentDeclarationKind(Node* node) {
  switch (node->kind) {
    case Kind::BinaryExpression: {
      BinaryExpression* bin = node->asBinaryExpression();
      if (bin->operatorToken->kind == Kind::EqualsToken && isAccessExpression(bin->left)) {
        if (isInJSFile(bin->left)) {
          if (isModuleExportsAccessExpression(bin->left) && !isExportsIdentifier(bin->right)) {
            return JSDeclarationKind::ModuleExports;
          }
          if ((isModuleExportsAccessExpression(bin->left->expression()) ||
               isExportsIdentifier(bin->left->expression())) &&
              getElementOrPropertyAccessName(bin->left) != nullptr) {
            return JSDeclarationKind::ExportsProperty;
          }
          if (bin->left->expression()->kind == Kind::ThisKeyword) {
            return JSDeclarationKind::ThisProperty;
          }
        }
        if ((bin->left->kind == Kind::PropertyAccessExpression &&
             isEntityNameExpressionEx(bin->left->expression(), isInJSFile(bin->left)) &&
             isIdentifier(bin->left->name())) ||
            (bin->left->kind == Kind::ElementAccessExpression &&
             isEntityNameExpressionEx(bin->left->expression(), isInJSFile(bin->left)))) {
          return JSDeclarationKind::Property;
        }
      }
      break;
    }
    case Kind::CallExpression:
      if (isInJSFile(node) && isBindableObjectDefinePropertyCall(node)) {
        Node* entityName = node->arguments()[0];
        if (isExportsIdentifier(entityName) || isModuleExportsAccessExpression(entityName)) {
          return JSDeclarationKind::ObjectDefinePropertyExports;
        }
        return JSDeclarationKind::ObjectDefinePropertyValue;
      }
      break;
    default:
      break;
  }
  return JSDeclarationKind::None;
}

bool isBindableObjectDefinePropertyCall(Node* node) {
  if (std::span<Node* const> args = node->arguments(); args.size() == 3) {
    if (Node* expr = node->expression();
        isPropertyAccessExpression(expr) && isIdentifier(expr->expression()) &&
        expr->expression()->text() == "Object" && expr->name()->text() == "defineProperty" &&
        isStringOrNumericLiteralLike(args[1]) && isBindableStaticNameExpression(args[0], true /*excludeThisKeyword*/)) {
      return true;
    }
  }
  return false;
}

bool isEntityNameExpression(Node* node) { return isEntityNameExpressionEx(node, false /*allowJS*/); }

bool isEntityNameExpressionEx(Node* node, bool allowJS) {
  return isIdentifier(node) || isPropertyAccessEntityNameExpression(node, allowJS) ||
         (allowJS && (node->kind == Kind::ThisKeyword || isElementAccessEntityNameExpression(node, allowJS)));
}

bool isPropertyAccessEntityNameExpression(Node* node, bool allowJS) {
  return isPropertyAccessExpression(node) && isIdentifier(node->name()) &&
         isEntityNameExpressionEx(node->expression(), allowJS);
}

bool isElementAccessEntityNameExpression(Node* node, bool allowJS) {
  return isElementAccessExpression(node) &&
         isStringOrNumericLiteralLike(node->asElementAccessExpression()->argumentExpression) &&
         isEntityNameExpressionEx(node->expression(), allowJS);
}

bool isAmbientModule(Node* node) {
  return isModuleDeclaration(node) &&
         (node->asModuleDeclaration()->name()->kind == Kind::StringLiteral || isGlobalScopeAugmentation(node));
}

bool isExternalModule(const SourceFile* file) { return file->externalModuleIndicator != nullptr; }

bool isGlobalScopeAugmentation(Node* node) {
  return isModuleDeclaration(node) && node->asModuleDeclaration()->keyword == Kind::GlobalKeyword;
}

bool isAnyImportOrReExport(Node* node) { return isImportNode(node) || isExportDeclaration(node); }

bool isImportNode(Node* node) { return isAnyImportSyntax(node) || node->kind == Kind::JSImportDeclaration; }

bool isAnyImportSyntax(Node* node) {
  return node->kind == Kind::ImportDeclaration || node->kind == Kind::ImportEqualsDeclaration;
}

Node* getExternalModuleName(Node* node) {
  switch (node->kind) {
    case Kind::ImportDeclaration:
    case Kind::JSImportDeclaration:
    case Kind::ExportDeclaration:
      return node->moduleSpecifier();
    case Kind::ImportEqualsDeclaration:
      if (node->asImportEqualsDeclaration()->moduleReference->kind == Kind::ExternalModuleReference) {
        return node->asImportEqualsDeclaration()->moduleReference->expression();
      }
      return nullptr;
    case Kind::ImportType:
      return getImportTypeNodeLiteral(node);
    case Kind::CallExpression: {
      std::span<Node* const> arguments = node->arguments();
      return arguments.empty() ? nullptr : arguments[0];
    }
    case Kind::ModuleDeclaration:
      if (isStringLiteral(node->asModuleDeclaration()->name())) {
        return node->asModuleDeclaration()->name();
      }
      return nullptr;
    default:
      core::fatal("Unhandled case in getExternalModuleName");
  }
}

Node* getImportTypeNodeLiteral(Node* node) {
  if (isImportTypeNode(node)) {
    ImportTypeNode* importTypeNode = node->asImportTypeNode();
    if (isLiteralTypeNode(importTypeNode->argument)) {
      LiteralTypeNode* literalTypeNode = importTypeNode->argument->asLiteralTypeNode();
      if (isStringLiteral(literalTypeNode->literal)) {
        return literalTypeNode->literal;
      }
    }
  }
  return nullptr;
}

bool isImportCall(Node* node) {
  if (!isCallExpression(node)) {
    return false;
  }
  Node* e = node->expression();
  return e->kind == Kind::ImportKeyword || isImportPhaseMetaProperty(e);
}

bool isImportPhaseMetaProperty(Node* node) {
  return isImportDeferMetaProperty(node) || isImportSourceMetaProperty(node);
}

bool isImportDeferMetaProperty(Node* node) { return isImportMetaProperty(node, "defer"); }

bool isImportSourceMetaProperty(Node* node) { return isImportMetaProperty(node, "source"); }

bool isImportMetaProperty(Node* node, std::string_view name) {
  return isMetaProperty(node) && node->asMetaProperty()->keywordToken == Kind::ImportKeyword &&
         node->asMetaProperty()->name()->text() == name;
}

bool isQuestionToken(const Node* node) { return node != nullptr && node->kind == Kind::QuestionToken; }

Node* getNodeAtPosition(SourceFile* file, int32_t position, bool includeJSDoc) {
  Node* current = file;
  for (;;) {
    Node* child = nullptr;
    if (includeJSDoc) {
      for (Node* jsdoc : current->jsDoc(file)) {
        if (nodeContainsPosition(jsdoc, position)) {
          child = jsdoc;
          break;
        }
      }
    }
    if (child == nullptr) {
      current->forEachChild([&child, position](Node* node) {
        if (nodeContainsPosition(node, position)) {
          child = node;
          return true;
        }
        return false;
      });
    }
    if (child == nullptr || isMetaProperty(child)) {
      return current;
    }
    current = child;
  }
}

bool nodeContainsPosition(const Node* node, int32_t position) {
  return node->kind >= FirstNode && node->pos() <= position &&
         (position < node->end() || (position == node->end() && node->kind == Kind::EndOfFile));
}

namespace {

// Go returns (index, size); index is -1 when there is no further match.
std::pair<int32_t, int32_t> findImportOrRequire(std::string_view text, int32_t start) {
  int32_t index = std::max(start, 0);
  auto n = static_cast<int32_t>(text.size());
  while (index < n) {
    size_t next = text.find_first_of("ir", static_cast<size_t>(index));
    if (next == std::string_view::npos) {
      break;
    }
    index = static_cast<int32_t>(next);
    int32_t size;
    std::string_view expected;
    if (text[index] == 'i') {
      size = 6;
      expected = "import";
    } else {
      size = 7;
      expected = "require";
    }
    if (index + size <= n && text.substr(index, size) == expected) {
      return {index, size};
    }
    index++;
  }
  return {-1, 0};
}

}  // namespace

bool forEachDynamicImportOrRequireCall(SourceFile* file, bool includeTypeSpaceImports,
                                       bool requireStringLiteralLikeArgument,
                                       core::FunctionRef<bool(Node* node, Node* argument)> cb) {
  bool isJavaScriptFile = isInJSFile(file);
  auto [lastIndex, size] = findImportOrRequire(file->text, 0);
  while (lastIndex >= 0) {
    Node* node = getNodeAtPosition(file, lastIndex, isJavaScriptFile && includeTypeSpaceImports);
    if (isJavaScriptFile && isRequireCall(node, requireStringLiteralLikeArgument)) {
      if (cb(node, node->arguments()[0])) {
        return true;
      }
    } else if (isImportCall(node) && !node->arguments().empty() &&
               (!requireStringLiteralLikeArgument || isStringLiteralLike(node->arguments()[0]))) {
      if (cb(node, node->arguments()[0])) {
        return true;
      }
    } else if (includeTypeSpaceImports && isLiteralImportTypeNode(node)) {
      if (cb(node, node->asImportTypeNode()->argument->asLiteralTypeNode()->literal)) {
        return true;
      }
    }
    // skip past import/require
    lastIndex += size;
    std::tie(lastIndex, size) = findImportOrRequire(file->text, lastIndex);
  }
  return false;
}

bool isRequireCall(Node* node, bool requireStringLiteralLikeArgument) {
  if (!isCallExpression(node)) {
    return false;
  }
  CallExpression* call = node->asCallExpression();
  if (!isIdentifier(call->expression) || call->expression->text() != "require") {
    return false;
  }
  if (call->arguments->nodes.size() != 1) {
    return false;
  }
  return !requireStringLiteralLikeArgument || isStringLiteralLike(call->arguments->nodes[0]);
}

bool isModuleExportsAccessExpression(Node* node) {
  if (isAccessExpression(node) && isModuleIdentifier(node->expression())) {
    if (Node* name = getElementOrPropertyAccessName(node); name != nullptr) {
      return name->text() == "exports";
    }
  }
  return false;
}

bool isClassMemberModifier(Kind token) {
  return isParameterPropertyModifier(token) || token == Kind::StaticKeyword || token == Kind::OverrideKeyword ||
         token == Kind::AccessorKeyword;
}

bool isParameterPropertyModifier(Kind kind) {
  return core::hasFlag(modifierToFlag(kind), ModifierFlags::ParameterPropertyModifier);
}

int compareNodePositions(const Node* n1, const Node* n2) { return core::compareTextRanges(n1->loc, n2->loc); }

bool isKeyword(Kind token) { return FirstKeyword <= token && token <= LastKeyword; }

bool tagNamesAreEquivalent(Node* lhs, Node* rhs) {
  if (lhs->kind != rhs->kind) {
    return false;
  }
  switch (lhs->kind) {
    case Kind::Identifier:
      return lhs->text() == rhs->text();
    case Kind::ThisKeyword:
      return true;
    case Kind::JsxNamespacedName:
      return lhs->asJsxNamespacedName()->namespace_->text() == rhs->asJsxNamespacedName()->namespace_->text() &&
             lhs->asJsxNamespacedName()->name()->text() == rhs->asJsxNamespacedName()->name()->text();
    case Kind::PropertyAccessExpression:
      return lhs->asPropertyAccessExpression()->name()->text() == rhs->asPropertyAccessExpression()->name()->text() &&
             tagNamesAreEquivalent(lhs->expression(), rhs->expression());
    default:
      core::fatal("Unhandled case in TagNamesAreEquivalent");
  }
}

bool isJsxOpeningLikeElement(const Node* node) { return isJsxOpeningElement(node) || isJsxSelfClosingElement(node); }

bool isImportMeta(Node* node) {
  if (node->kind == Kind::MetaProperty) {
    return node->asMetaProperty()->keywordToken == Kind::ImportKeyword &&
           node->asMetaProperty()->name()->text() == "meta";
  }
  return false;
}

}  // namespace tspp::ast

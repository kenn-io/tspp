#include "ast/utilities.hpp"

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ast/ast.hpp"
#include "core/assert.hpp"
#include "core/compileroptions.hpp"
#include "core/flags.hpp"

namespace tspp::ast {

// Determines if a node is missing (either `nil` or empty)
bool nodeIsMissing(const Node* node) {
  return node == nullptr ||
         (node->loc.pos() == node->loc.end() && node->loc.pos() >= 0 && node->kind != Kind::EndOfFile);
}

// Determines if a node is present
bool nodeIsPresent(const Node* node) { return !nodeIsMissing(node); }

bool nodeIsSynthesized(const Node* node) { return node->loc.pos() < 0 || node->loc.end() < 0; }

Node* findLastVisibleNode(std::span<Node* const> nodes) {
  size_t fromEnd = 1;
  while (fromEnd <= nodes.size() && core::hasFlag(nodes[nodes.size() - fromEnd]->flags, NodeFlags::Reparsed)) {
    fromEnd++;
  }
  if (fromEnd <= nodes.size()) {
    return nodes[nodes.size() - fromEnd];
  }
  return nullptr;
}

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

namespace {

bool isUnaryExpressionKind(Kind kind) {
  switch (kind) {
    case Kind::PrefixUnaryExpression:
    case Kind::PostfixUnaryExpression:
    case Kind::DeleteExpression:
    case Kind::TypeOfExpression:
    case Kind::VoidExpression:
    case Kind::AwaitExpression:
    case Kind::TypeAssertionExpression:
      return true;
    default:
      return isLeftHandSideExpressionKind(kind);
  }
}

bool isExpressionKind(Kind kind) {
  switch (kind) {
    case Kind::ConditionalExpression:
    case Kind::YieldExpression:
    case Kind::ArrowFunction:
    case Kind::BinaryExpression:
    case Kind::SpreadElement:
    case Kind::AsExpression:
    case Kind::OmittedExpression:
    case Kind::PartiallyEmittedExpression:
    case Kind::SatisfiesExpression:
      return true;
    default:
      return isUnaryExpressionKind(kind);
  }
}

}  // namespace

bool isExpression(Node* node) { return isExpressionKind(skipPartiallyEmittedExpressions(node)->kind); }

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

bool isFunctionOrSourceFile(const Node* node) { return isFunctionLike(node) || isSourceFile(node); }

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

bool isJSDocKind(Kind kind) { return FirstJSDocNode <= kind && kind <= LastJSDocNode; }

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

// Walks up the parents of a parenthesized expression to find the containing node
Node* walkUpParenthesizedExpressions(Node* node) {
  while (node != nullptr && node->kind == Kind::ParenthesizedExpression) {
    node = node->parent;
  }
  return node;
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

bool isSourcePhaseImport(Node* node) {
  if (isImportDeclaration(node)) {
    Node* clause = node->asImportDeclaration()->importClause;
    return clause != nullptr && clause->asImportClause()->phaseModifier == Kind::SourceKeyword;
  }
  return isSourcePhaseImportCall(node);
}

bool isSourcePhaseImportCall(Node* node) {
  return isCallExpression(node) && isImportSourceMetaProperty(node->expression());
}

bool isImportSourceMetaProperty(Node* node) { return isImportMetaProperty(node, "source"); }

bool isImportMetaProperty(Node* node, std::string_view name) {
  return isMetaProperty(node) && node->asMetaProperty()->keywordToken == Kind::ImportKeyword &&
         node->asMetaProperty()->name()->text() == name;
}

bool isComputedNonLiteralName(Node* name) {
  return isComputedPropertyName(name) && !isStringOrNumericLiteralLike(name->expression());
}

bool isQuestionToken(const Node* node) { return node != nullptr && node->kind == Kind::QuestionToken; }

std::string getTextOfPropertyName(Node* name) {
  std::string text;
  tryGetTextOfPropertyName(name, text);
  return text;
}

bool tryGetTextOfPropertyName(Node* name, std::string& text) {
  switch (name->kind) {
    case Kind::Identifier:
    case Kind::PrivateIdentifier:
    case Kind::StringLiteral:
    case Kind::NumericLiteral:
    case Kind::BigIntLiteral:
    case Kind::NoSubstitutionTemplateLiteral:
      text = name->text();
      return true;
    case Kind::ComputedPropertyName:
      if (isStringOrNumericLiteralLike(name->expression())) {
        text = name->expression()->text();
        return true;
      }
      break;
    case Kind::JsxNamespacedName:
      text = std::string(name->asJsxNamespacedName()->namespace_->text()) + ":" + std::string(name->name()->text());
      return true;
    default:
      break;
  }
  text.clear();
  return false;
}

bool isNonWhitespaceToken(Node* node) { return isTokenKind(node->kind) && !isWhitespaceOnlyJsxText(node); }

bool isWhitespaceOnlyJsxText(Node* node) {
  return node->kind == Kind::JsxText && node->asJsxText()->containsOnlyTriviaWhiteSpaces;
}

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

std::string getJSXImplicitImportBase(const core::CompilerOptions& compilerOptions, const SourceFile* file) {
  const Pragma* jsxImportSourcePragma = getPragmaFromSourceFile(file, "jsximportsource");
  const Pragma* jsxRuntimePragma = getPragmaFromSourceFile(file, "jsxruntime");
  if (getPragmaArgument(jsxRuntimePragma, "factory") == "classic") {
    return "";
  }
  if (compilerOptions.jsx == core::JsxEmit::ReactJSX || compilerOptions.jsx == core::JsxEmit::ReactJSXDev ||
      !compilerOptions.jsxImportSource.empty() || jsxImportSourcePragma != nullptr ||
      getPragmaArgument(jsxRuntimePragma, "factory") == "automatic") {
    std::string result = getPragmaArgument(jsxImportSourcePragma, "factory");
    if (result.empty()) {
      result = compilerOptions.jsxImportSource;
    }
    if (result.empty()) {
      result = "react";
    }
    return result;
  }
  return "";
}

std::string getJSXRuntimeImport(std::string_view base, const core::CompilerOptions& options) {
  if (base.empty()) {
    return std::string(base);
  }
  return std::string(base) + "/" + (options.jsx == core::JsxEmit::ReactJSXDev ? "jsx-dev-runtime" : "jsx-runtime");
}

const Pragma* getPragmaFromSourceFile(const SourceFile* file, std::string_view name) {
  const Pragma* result = nullptr;
  if (file != nullptr) {
    for (const Pragma& pragma : file->pragmas) {
      if (pragma.name == name) {
        result = &pragma;  // Last one wins
      }
    }
  }
  return result;
}

std::string getPragmaArgument(const Pragma* pragma, std::string_view name) {
  if (pragma != nullptr) {
    if (auto it = pragma->args.find(name); it != pragma->args.end()) {
      return it->second.value;
    }
  }
  return "";
}

bool isModuleExportsAccessExpression(Node* node) {
  if (isAccessExpression(node) && isModuleIdentifier(node->expression())) {
    if (Node* name = getElementOrPropertyAccessName(node); name != nullptr) {
      return name->text() == "exports";
    }
  }
  return false;
}

bool isCheckJSEnabledForFile(const SourceFile* sourceFile, const core::CompilerOptions& compilerOptions) {
  if (sourceFile->checkJsDirective.has_value()) {
    return sourceFile->checkJsDirective->enabled;
  }
  return compilerOptions.checkJs == core::Tristate::True;
}

bool isPlainJSFile(const SourceFile* file, core::Tristate checkJs) {
  return file != nullptr && (file->scriptKind == core::ScriptKind::JS || file->scriptKind == core::ScriptKind::JSX) &&
         !file->checkJsDirective.has_value() && checkJs == core::Tristate::Unknown;
}

bool isExclusivelyTypeOnlyImportOrExport(Node* node) {
  switch (node->kind) {
    case Kind::ExportDeclaration:
      return node->isTypeOnly();
    case Kind::ImportDeclaration:
    case Kind::JSImportDeclaration:
    case Kind::JSDocImportTag:
      if (Node* importClause = node->importClause(); importClause != nullptr) {
        return importClause->isTypeOnly();
      }
      break;
    default:
      break;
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

bool forEachChildAndJSDoc(Node* node, SourceFile* sourceFile, Visitor v) {
  for (Node* jsdoc : node->jsDoc(sourceFile)) {
    if (v(jsdoc)) {
      return true;
    }
  }
  return node->forEachChild(v);
}

bool shouldTransformImportCall(const tspath::RootedFilePath& /*fileName*/, const core::CompilerOptions& options,
                               core::ModuleKind impliedNodeFormatForEmit) {
  core::ModuleKind moduleKind = core::getEmitModuleKind(options);
  if ((core::ModuleKind::Node16 <= moduleKind && moduleKind <= core::ModuleKind::NodeNext) ||
      moduleKind == core::ModuleKind::Preserve) {
    return false;
  }
  return impliedNodeFormatForEmit < core::ModuleKind::ES2015;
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

bool isTagName(Node* node) {
  return node->parent != nullptr && isJSDocTag(node->parent) && node->parent->tagName() == node;
}

bool isJsxOpeningLikeElement(const Node* node) { return isJsxOpeningElement(node) || isJsxSelfClosingElement(node); }

bool isImportMeta(Node* node) {
  if (node->kind == Kind::MetaProperty) {
    return node->asMetaProperty()->keywordToken == Kind::ImportKeyword &&
           node->asMetaProperty()->name()->text() == "meta";
  }
  return false;
}

bool isSourceFileJS(const SourceFile* file) {
  return file->scriptKind == core::ScriptKind::JS || file->scriptKind == core::ScriptKind::JSX;
}

}  // namespace tspp::ast

namespace tspp::ast {

// Binder utilities, in Go's order (utilities.go).

namespace {

std::atomic<uint64_t> nextNodeId{0};
std::atomic<uint64_t> nextSymbolId{0};
std::atomic<uint64_t> nextNodeBlockId{0};
std::atomic<uint64_t> nextSymbolBlockId{0};
std::atomic<uint32_t> nextFileUidCounter{1};

struct DenseSequentialIdTable {
  std::shared_mutex mu;
  ankerl::unordered_dense::map<uint32_t, ankerl::unordered_dense::map<uint64_t, uint64_t>> byUid;

  uint64_t getOrAssign(uint64_t denseKey, std::atomic<uint64_t>& counter) {
    uint32_t uid = denseKeyFileUid(denseKey);
    {
      std::shared_lock lock(mu);
      if (auto uidIt = byUid.find(uid); uidIt != byUid.end()) {
        if (auto it = uidIt->second.find(denseKey); it != uidIt->second.end()) {
          return it->second;
        }
      }
    }
    std::unique_lock lock(mu);
    auto& inner = byUid[uid];
    auto [it, inserted] = inner.try_emplace(denseKey, 0);
    if (inserted) {
      it->second = counter.fetch_add(1) + 1;
    }
    return it->second;
  }

  void releaseUid(uint32_t uid) {
    {
      std::shared_lock lock(mu);
      if (byUid.find(uid) == byUid.end()) {
        return;
      }
    }
    std::unique_lock lock(mu);
    byUid.erase(uid);
  }

  size_t countUid(uint32_t uid) {
    std::shared_lock lock(mu);
    auto it = byUid.find(uid);
    return it != byUid.end() ? it->second.size() : 0;
  }
};

DenseSequentialIdTable& denseNodeIds() {
  static auto* table = new DenseSequentialIdTable();
  return *table;
}

DenseSequentialIdTable& denseSymbolIds() {
  static auto* table = new DenseSequentialIdTable();
  return *table;
}

}  // namespace

uint32_t nextFileUid() {
  uint32_t uid = nextFileUidCounter.fetch_add(1, std::memory_order_relaxed);
  TSPP_ASSERT(uid != 0, "file uid counter wrapped");
  return uid;
}

void releaseDenseIds(uint32_t fileUid) {
  if (fileUid == 0) {
    return;
  }
  denseNodeIds().releaseUid(fileUid);
  denseSymbolIds().releaseUid(fileUid);
}

size_t denseSequentialIdCount(uint32_t fileUid) {
  if (fileUid == 0) {
    return 0;
  }
  return denseNodeIds().countUid(fileUid) + denseSymbolIds().countUid(fileUid);
}

uint64_t getNodeId(Node* node) {
  uint64_t id = node->id.load(std::memory_order_relaxed);
  if (isDenseKey(id)) {
    return denseNodeIds().getOrAssign(id, nextNodeId);
  }
  if (id == 0) {
    // Worst case, we burn a few ids if we have to CAS.
    id = nextNodeId.fetch_add(1) + 1;
    uint64_t expected = 0;
    if (!node->id.compare_exchange_strong(expected, id)) {
      id = expected;
    }
  }
  return id;
}

uint64_t getSymbolId(Symbol* symbol) {
  uint64_t id = symbol->id.load(std::memory_order_relaxed);
  if (isDenseKey(id)) {
    return denseSymbolIds().getOrAssign(id, nextSymbolId);
  }
  if (id == 0) {
    // Worst case, we burn a few ids if we have to CAS.
    id = nextSymbolId.fetch_add(1) + 1;
    uint64_t expected = 0;
    if (!symbol->id.compare_exchange_strong(expected, id)) {
      id = expected;
    }
  }
  return id;
}

uint64_t NodeIdGenerator::getNodeId(Node* node) {
  uint64_t id = node->id.load(std::memory_order_relaxed);
  if (isDenseKey(id)) {
    return ast::getNodeId(node);
  }
  if (id == 0) {
    if (nextId == lastId) {
      nextId = nextNodeBlockId.fetch_add(blockIdSize);
      lastId = nextId + blockIdSize;
    }
    id = nextId + blockIdOffset;
    nextId++;
    uint64_t expected = 0;
    if (!node->id.compare_exchange_strong(expected, id)) {
      id = expected;
    }
  }
  return id;
}

uint64_t SymbolIdGenerator::getSymbolId(Symbol* symbol) {
  uint64_t id = symbol->id.load(std::memory_order_relaxed);
  if (isDenseKey(id)) {
    return ast::getSymbolId(symbol);
  }
  if (id == 0) {
    if (nextId == lastId) {
      nextId = nextSymbolBlockId.fetch_add(blockIdSize);
      lastId = nextId + blockIdSize;
    }
    id = nextId + blockIdOffset;
    nextId++;
    uint64_t expected = 0;
    if (!symbol->id.compare_exchange_strong(expected, id)) {
      id = expected;
    }
  }
  return id;
}

SymbolTable* getSymbolTable(SymbolTable*& data, core::Arena& arena) {
  if (data == nullptr) {
    data = newSymbolTable(arena);
  }
  return data;
}

SymbolTable* getMembers(Symbol* symbol, core::Arena& arena) {
  return getSymbolTable(symbol->ensureExtra(arena)->members, arena);
}

SymbolTable* getExports(Symbol* symbol, core::Arena& arena) {
  return getSymbolTable(symbol->ensureExtra(arena)->exports, arena);
}

SymbolTable* getLocals(Node* container, core::Arena& arena) {
  return getSymbolTable(container->localsContainerData()->locals, arena);
}

bool isDestructuringAssignment(Node* node) {
  if (isAssignmentExpression(node, true /*excludeCompoundAssignment*/)) {
    Kind kind = node->asBinaryExpression()->left->kind;
    return kind == Kind::ObjectLiteralExpression || kind == Kind::ArrayLiteralExpression;
  }
  return false;
}

bool isBindingPattern(const Node* node) {
  return node->kind == Kind::ObjectBindingPattern || node->kind == Kind::ArrayBindingPattern;
}

bool isForInOrOfStatement(const Node* node) {
  return node != nullptr && (node->kind == Kind::ForInStatement || node->kind == Kind::ForOfStatement);
}

bool isAssignmentTarget(Node* node) { return getAssignmentTarget(node) != nullptr; }

Node* getAssignmentTarget(Node* node) {
  for (;;) {
    Node* parent = node->parent;
    switch (parent->kind) {
      case Kind::BinaryExpression:
        if (isAssignmentOperator(parent->asBinaryExpression()->operatorToken->kind) &&
            parent->asBinaryExpression()->left == node) {
          return parent;
        }
        return nullptr;
      case Kind::PrefixUnaryExpression:
        if (parent->asPrefixUnaryExpression()->operator_ == Kind::PlusPlusToken ||
            parent->asPrefixUnaryExpression()->operator_ == Kind::MinusMinusToken) {
          return parent;
        }
        return nullptr;
      case Kind::PostfixUnaryExpression:
        if (parent->asPostfixUnaryExpression()->operator_ == Kind::PlusPlusToken ||
            parent->asPostfixUnaryExpression()->operator_ == Kind::MinusMinusToken) {
          return parent;
        }
        return nullptr;
      case Kind::ForInStatement:
      case Kind::ForOfStatement:
        if (parent->initializer() == node) {
          return parent;
        }
        return nullptr;
      case Kind::ParenthesizedExpression:
      case Kind::ArrayLiteralExpression:
      case Kind::SpreadElement:
      case Kind::NonNullExpression:
        node = parent;
        break;
      case Kind::SpreadAssignment:
        node = parent->parent;
        break;
      case Kind::ShorthandPropertyAssignment:
        if (parent->asShorthandPropertyAssignment()->name() != node) {
          return nullptr;
        }
        node = parent->parent;
        break;
      case Kind::PropertyAssignment:
        if (parent->asPropertyAssignment()->name() == node) {
          return nullptr;
        }
        node = parent->parent;
        break;
      default:
        return nullptr;
    }
  }
}

bool isLogicalBinaryOperator(Kind token) {
  return token == Kind::BarBarToken || token == Kind::AmpersandAmpersandToken;
}

bool isLogicalOrCoalescingBinaryOperator(Kind token) {
  return isLogicalBinaryOperator(token) || token == Kind::QuestionQuestionToken;
}

bool isLogicalOrCoalescingBinaryExpression(Node* expr) {
  return isBinaryExpression(expr) &&
         isLogicalOrCoalescingBinaryOperator(expr->asBinaryExpression()->operatorToken->kind);
}

bool isLogicalOrCoalescingAssignmentExpression(Node* expr) {
  return isBinaryExpression(expr) &&
         isLogicalOrCoalescingAssignmentOperator(expr->asBinaryExpression()->operatorToken->kind);
}

bool isLogicalExpression(Node* node) {
  for (;;) {
    if (node->kind == Kind::ParenthesizedExpression) {
      node = node->expression();
    } else if (node->kind == Kind::PrefixUnaryExpression &&
               node->asPrefixUnaryExpression()->operator_ == Kind::ExclamationToken) {
      node = node->asPrefixUnaryExpression()->operand;
    } else {
      return isLogicalOrCoalescingBinaryExpression(node);
    }
  }
}

bool isAccessor(const Node* node) { return node->kind == Kind::GetAccessor || node->kind == Kind::SetAccessor; }

bool isPropertyNameLiteral(const Node* node) {
  switch (node->kind) {
    case Kind::Identifier:
    case Kind::StringLiteral:
    case Kind::NoSubstitutionTemplateLiteral:
    case Kind::NumericLiteral:
      return true;
    default:
      return false;
  }
}

bool isEntityName(const Node* node) { return node->kind == Kind::Identifier || node->kind == Kind::QualifiedName; }

bool isPropertyName(const Node* node) {
  switch (node->kind) {
    case Kind::Identifier:
    case Kind::PrivateIdentifier:
    case Kind::StringLiteral:
    case Kind::NumericLiteral:
    case Kind::ComputedPropertyName:
      return true;
    default:
      return false;
  }
}

bool isIdentifierName(Node* node) {
  Node* parent = node->parent;
  switch (parent->kind) {
    case Kind::PropertyDeclaration:
    case Kind::PropertySignature:
    case Kind::MethodDeclaration:
    case Kind::MethodSignature:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::EnumMember:
    case Kind::PropertyAssignment:
    case Kind::PropertyAccessExpression:
      return parent->name() == node;
    case Kind::QualifiedName:
      return parent->asQualifiedName()->right == node;
    case Kind::BindingElement:
      return parent->propertyName() == node;
    case Kind::ImportSpecifier:
      return parent->propertyName() == node;
    case Kind::ExportSpecifier:
    case Kind::JsxAttribute:
    case Kind::JsxSelfClosingElement:
    case Kind::JsxOpeningElement:
    case Kind::JsxClosingElement:
      return true;
    default:
      return false;
  }
}

bool isPushOrUnshiftIdentifier(Node* node) {
  std::string_view text = node->text();
  return text == "push" || text == "unshift";
}

bool isBooleanLiteral(const Node* node) { return node->kind == Kind::TrueKeyword || node->kind == Kind::FalseKeyword; }

bool isSignedNumericLiteral(Node* node) {
  if (node->kind == Kind::PrefixUnaryExpression) {
    PrefixUnaryExpression* expr = node->asPrefixUnaryExpression();
    return (expr->operator_ == Kind::PlusToken || expr->operator_ == Kind::MinusToken) &&
           isNumericLiteral(expr->operand);
  }
  return false;
}

// Determines if node is the root expression of an OptionalChain
bool isOptionalChainRoot(Node* node) {
  return isOptionalChain(node) && !isNonNullExpression(node) && node->questionDotToken() != nullptr;
}

// Determines whether a node is the outermost `OptionalChain` in an ECMAScript `OptionalExpression`:
//
//  1. For `a?.b.c`, the outermost chain is `a?.b.c` (`c` is the end of the chain starting at `a?.`)
//  2. For `a?.b!`, the outermost chain is `a?.b` (`b` is the end of the chain starting at `a?.`)
//  3. For `(a?.b.c).d`, the outermost chain is `a?.b.c` (`c` is the end of the chain starting at `a?.` since parens
//     end the chain)
//  4. For `a?.b.c?.d`, both `a?.b.c` and `a?.b.c?.d` are outermost (`c` is the end of the chain starting at `a?.`,
//     and `d` is the end of the chain starting at `c?.`)
//  5. For `a?.(b?.c).d`, both `b?.c` and `a?.(b?.c)d` are outermost (`c` is the end of the chain starting at `b`,
//     and `d` is the end of the chain starting at `a?.`)
bool isOutermostOptionalChain(Node* node) {
  Node* parent = node->parent;
  return !isOptionalChain(parent) ||     // cases 1, 2, and 3
         isOptionalChainRoot(parent) ||  // case 4
         node != parent->expression();   // case 5
}

// Determines whether a node is the expression preceding an optional chain (i.e. `a` in `a?.b`).
bool isExpressionOfOptionalChainRoot(Node* node) {
  return isOptionalChainRoot(node->parent) && node->parent->expression() == node;
}

bool isNullishCoalesce(Node* node) {
  return node->kind == Kind::BinaryExpression &&
         node->asBinaryExpression()->operatorToken->kind == Kind::QuestionQuestionToken;
}

bool isFunctionLikeOrClassStaticBlockDeclaration(const Node* node) {
  return node != nullptr && (isFunctionLike(node) || isClassStaticBlockDeclaration(node));
}

bool isClassLike(const Node* node) {
  return node->kind == Kind::ClassDeclaration || node->kind == Kind::ClassExpression;
}

bool isClassOrInterfaceLike(const Node* node) {
  return node->kind == Kind::ClassDeclaration || node->kind == Kind::ClassExpression ||
         node->kind == Kind::InterfaceDeclaration;
}

bool isClassElement(const Node* node) {
  switch (node->kind) {
    case Kind::Constructor:
    case Kind::PropertyDeclaration:
    case Kind::MethodDeclaration:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::IndexSignature:
    case Kind::ClassStaticBlockDeclaration:
    case Kind::SemicolonClassElement:
      return true;
    default:
      return false;
  }
}

bool isMethodOrAccessor(const Node* node) {
  switch (node->kind) {
    case Kind::MethodDeclaration:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
      return true;
    default:
      return false;
  }
}

bool isPrivateIdentifierClassElementDeclaration(Node* node) {
  return (isPropertyDeclaration(node) || isMethodOrAccessor(node)) && isPrivateIdentifier(node->name());
}

bool isObjectLiteralOrClassExpressionMethodOrAccessor(Node* node) {
  Kind kind = node->kind;
  return (kind == Kind::MethodDeclaration || kind == Kind::GetAccessor || kind == Kind::SetAccessor) &&
         (node->parent->kind == Kind::ObjectLiteralExpression || node->parent->kind == Kind::ClassExpression);
}

bool isObjectLiteralMethod(Node* node) {
  return node != nullptr && node->kind == Kind::MethodDeclaration &&
         node->parent->kind == Kind::ObjectLiteralExpression;
}

bool isAutoAccessorPropertyDeclaration(Node* node) { return isPropertyDeclaration(node) && hasAccessorModifier(node); }

bool isParameterPropertyDeclaration(Node* node, Node* parent) {
  return isParameterDeclaration(node) && hasSyntacticModifier(node, ModifierFlags::ParameterPropertyModifier) &&
         parent->kind == Kind::Constructor;
}

bool isJsxChild(const Node* node) {
  switch (node->kind) {
    case Kind::JsxElement:
    case Kind::JsxExpression:
    case Kind::JsxSelfClosingElement:
    case Kind::JsxText:
    case Kind::JsxFragment:
      return true;
    default:
      return false;
  }
}

bool isJsxAttributeLike(const Node* node) { return isJsxAttribute(node) || isJsxSpreadAttribute(node); }

bool isDeclarationStatementKind(Kind kind) {
  switch (kind) {
    case Kind::FunctionDeclaration:
    case Kind::MissingDeclaration:
    case Kind::ClassDeclaration:
    case Kind::InterfaceDeclaration:
    case Kind::TypeAliasDeclaration:
    case Kind::JSTypeAliasDeclaration:
    case Kind::EnumDeclaration:
    case Kind::ModuleDeclaration:
    case Kind::ImportDeclaration:
    case Kind::JSImportDeclaration:
    case Kind::ImportEqualsDeclaration:
    case Kind::ExportDeclaration:
    case Kind::ExportAssignment:
    case Kind::NamespaceExportDeclaration:
      return true;
    default:
      return false;
  }
}

bool isDeclarationStatement(const Node* node) { return isDeclarationStatementKind(node->kind); }

bool isBlockOrCatchScoped(Node* declaration) {
  return core::hasFlag(getCombinedNodeFlags(declaration), NodeFlags::BlockScoped) ||
         isCatchClauseVariableDeclarationOrBindingElement(declaration);
}

bool isCatchClauseVariableDeclarationOrBindingElement(Node* declaration) {
  Node* node = getRootDeclaration(declaration);
  return node->kind == Kind::VariableDeclaration && node->parent->kind == Kind::CatchClause;
}

bool isPrologueDirective(Node* node) {
  return node->kind == Kind::ExpressionStatement && node->expression()->kind == Kind::StringLiteral;
}

SourceFile* getSourceFileOfNode(Node* node) {
  while (node != nullptr) {
    if (node->kind == Kind::SourceFile) {
      return node->asSourceFile();
    }
    node = node->parent;
  }
  return nullptr;
}

// Walks up the parents of a node to find the ancestor that matches the callback
Node* findAncestor(Node* node, core::FunctionRef<bool(Node*)> callback) {
  while (node != nullptr) {
    if (callback(node)) {
      return node;
    }
    node = node->parent;
  }
  return nullptr;
}

std::vector<Node*> findManyAncestors(Node* node, std::span<bool (*const)(const Node*)> callbacks) {
  std::vector<Node*> ancestors(callbacks.size(), nullptr);
  size_t found = 0;
  while (node != nullptr) {
    for (size_t i = 0; i < callbacks.size(); i++) {
      if (ancestors[i] == nullptr && callbacks[i](node)) {
        ancestors[i] = node;
        found++;
        if (found == callbacks.size()) {
          return ancestors;
        }
        break;
      }
    }
    node = node->parent;
  }
  return ancestors;
}

bool hasAccessorModifier(Node* node) { return hasSyntacticModifier(node, ModifierFlags::Accessor); }

bool hasStaticModifier(Node* node) { return hasSyntacticModifier(node, ModifierFlags::Static); }

bool isStatic(Node* node) {
  // https://tc39.es/ecma262/#sec-static-semantics-isstatic
  return (isClassElement(node) && hasStaticModifier(node)) || isClassStaticBlockDeclaration(node);
}

bool canHaveSymbol(const Node* node) {
  switch (node->kind) {
    case Kind::ArrowFunction:
    case Kind::BinaryExpression:
    case Kind::BindingElement:
    case Kind::CallExpression:
    case Kind::CallSignature:
    case Kind::ClassDeclaration:
    case Kind::ClassExpression:
    case Kind::ClassStaticBlockDeclaration:
    case Kind::Constructor:
    case Kind::ConstructorType:
    case Kind::ConstructSignature:
    case Kind::ElementAccessExpression:
    case Kind::EnumDeclaration:
    case Kind::EnumMember:
    case Kind::ExportAssignment:
    case Kind::ExportDeclaration:
    case Kind::ExportSpecifier:
    case Kind::FunctionDeclaration:
    case Kind::FunctionExpression:
    case Kind::FunctionType:
    case Kind::GetAccessor:
    case Kind::ImportClause:
    case Kind::ImportEqualsDeclaration:
    case Kind::ImportSpecifier:
    case Kind::IndexSignature:
    case Kind::InterfaceDeclaration:
    case Kind::JSTypeAliasDeclaration:
    case Kind::JsxAttribute:
    case Kind::JsxAttributes:
    case Kind::JsxSpreadAttribute:
    case Kind::MappedType:
    case Kind::MethodDeclaration:
    case Kind::MethodSignature:
    case Kind::ModuleDeclaration:
    case Kind::NamedTupleMember:
    case Kind::NamespaceExport:
    case Kind::NamespaceExportDeclaration:
    case Kind::NamespaceImport:
    case Kind::NewExpression:
    case Kind::NoSubstitutionTemplateLiteral:
    case Kind::NumericLiteral:
    case Kind::ObjectLiteralExpression:
    case Kind::Parameter:
    case Kind::PropertyAccessExpression:
    case Kind::PropertyAssignment:
    case Kind::PropertyDeclaration:
    case Kind::PropertySignature:
    case Kind::SetAccessor:
    case Kind::ShorthandPropertyAssignment:
    case Kind::SourceFile:
    case Kind::SpreadAssignment:
    case Kind::StringLiteral:
    case Kind::TypeAliasDeclaration:
    case Kind::TypeLiteral:
    case Kind::TypeParameter:
    case Kind::VariableDeclaration:
      return true;
    default:
      return false;
  }
}

bool isFunctionOrModuleBlock(const Node* node) {
  return isSourceFile(node) || isModuleBlock(node) || (isBlock(node) && isFunctionLike(node->parent));
}

bool isFunctionExpressionOrArrowFunction(const Node* node) {
  return isFunctionExpression(node) || isArrowFunction(node);
}

Node* getRootDeclaration(Node* node) {
  while (node->kind == Kind::BindingElement) {
    node = node->parent->parent;
  }
  return node;
}

ModifierFlags getCombinedModifierFlags(Node* node) {
  node = getRootDeclaration(node);
  ModifierFlags flags = node->modifierFlags();
  if (node->kind == Kind::VariableDeclaration) {
    node = node->parent;
  }
  if (node != nullptr && node->kind == Kind::VariableDeclarationList) {
    flags |= node->modifierFlags();
    node = node->parent;
  }
  if (node != nullptr && node->kind == Kind::VariableStatement) {
    flags |= node->modifierFlags();
  }
  return flags;
}

NodeFlags getCombinedNodeFlags(Node* node) {
  node = getRootDeclaration(node);
  NodeFlags flags = node->flags;
  if (node->kind == Kind::VariableDeclaration) {
    node = node->parent;
  }
  if (node != nullptr && node->kind == Kind::VariableDeclarationList) {
    flags |= node->flags;
    node = node->parent;
  }
  if (node != nullptr && node->kind == Kind::VariableStatement) {
    flags |= node->flags;
  }
  return flags;
}

bool isVarAwaitUsing(Node* node) {
  return (getCombinedNodeFlags(node) & NodeFlags::BlockScoped) == NodeFlags::AwaitUsing;
}

bool isVarUsing(Node* node) { return (getCombinedNodeFlags(node) & NodeFlags::BlockScoped) == NodeFlags::Using; }

Node* getNameOfDeclaration(Node* declaration) {
  if (declaration == nullptr) {
    return nullptr;
  }
  if (Node* nonAssignedName = getNonAssignedNameOfDeclaration(declaration); nonAssignedName != nullptr) {
    return nonAssignedName;
  }
  if (isFunctionExpression(declaration) || isArrowFunction(declaration) || isClassExpression(declaration)) {
    return getAssignedName(declaration);
  }
  return nullptr;
}

Node* getNonAssignedNameOfDeclaration(Node* declaration) {
  // !!!
  switch (declaration->kind) {
    case Kind::BinaryExpression:
    case Kind::CallExpression:
      switch (getAssignmentDeclarationKind(declaration)) {
        case JSDeclarationKind::Property:
        case JSDeclarationKind::ThisProperty:
        case JSDeclarationKind::ExportsProperty: {
          Node* left = declaration->asBinaryExpression()->left;
          if (Node* name = getElementOrPropertyAccessName(left); name != nullptr) {
            return name;
          }
          return left;
        }
        case JSDeclarationKind::ObjectDefinePropertyValue:
        case JSDeclarationKind::ObjectDefinePropertyExports:
          return declaration->arguments()[1];
        default:
          return nullptr;
      }
    case Kind::ExportAssignment: {
      Node* expr = declaration->expression();
      if (isIdentifier(expr)) {
        return expr;
      }
      return nullptr;
    }
    default:
      return declaration->name();
  }
}

Node* getAssignedName(Node* node) {
  Node* parent = node->parent;
  if (parent != nullptr) {
    switch (parent->kind) {
      case Kind::PropertyAssignment:
        return parent->asPropertyAssignment()->name();
      case Kind::BindingElement:
        return parent->asBindingElement()->name();
      case Kind::BinaryExpression:
        if (node == parent->asBinaryExpression()->right) {
          Node* left = parent->asBinaryExpression()->left;
          switch (left->kind) {
            case Kind::Identifier:
              return left;
            case Kind::PropertyAccessExpression:
              return left->asPropertyAccessExpression()->name();
            case Kind::ElementAccessExpression: {
              Node* arg = skipParentheses(left->asElementAccessExpression()->argumentExpression);
              if (isStringOrNumericLiteralLike(arg)) {
                return arg;
              }
              break;
            }
            default:
              break;
          }
        }
        break;
      case Kind::VariableDeclaration: {
        Node* name = parent->asVariableDeclaration()->name();
        if (isIdentifier(name)) {
          return name;
        }
        break;
      }
      default:
        break;
    }
  }
  return nullptr;
}

// A declaration has a dynamic name if all of the following are true:
//   1. The declaration has a computed property name.
//   2. The computed name is *not* expressed as a StringLiteral.
//   3. The computed name is *not* expressed as a NumericLiteral.
//   4. The computed name is *not* expressed as a PlusToken or MinusToken immediately followed by a NumericLiteral.
bool hasDynamicName(Node* declaration) {
  Node* name = getNameOfDeclaration(declaration);
  return name != nullptr && isDynamicName(name);
}

bool isDynamicName(Node* name) {
  Node* expr;
  switch (name->kind) {
    case Kind::ComputedPropertyName:
      expr = name->expression();
      break;
    case Kind::ElementAccessExpression:
      expr = skipParentheses(name->asElementAccessExpression()->argumentExpression);
      break;
    default:
      return false;
  }
  return !isStringOrNumericLiteralLike(expr) && !isSignedNumericLiteral(expr);
}

bool isDottedName(Node* node) {
  switch (node->kind) {
    case Kind::Identifier:
    case Kind::ThisKeyword:
    case Kind::SuperKeyword:
    case Kind::MetaProperty:
      return true;
    case Kind::PropertyAccessExpression:
    case Kind::ParenthesizedExpression:
      return isDottedName(node->expression());
    default:
      return false;
  }
}

bool isAmbientModuleSymbolName(std::string_view s) { return tryGetAmbientModuleNameFromSymbolName(s).has_value(); }

// Ambient module symbols are either of the form `"modulename"` or
// `InternalSymbolNamePrefix + "\"modulename\"pattern@nodeId"`; see `getDeclarationName`.
std::optional<std::string_view> tryGetAmbientModuleNameFromSymbolName(std::string_view s) {
  if (s.starts_with("\"") && s.ends_with("\"")) {
    TSPP_ASSERT(s.size() >= 2, "a one-character quote is not an ambient module name");
    return s.substr(1, s.size() - 2);
  }
  std::string patternPrefix = std::string(internalSymbolNamePrefix) + "\"";
  if (!s.starts_with(patternPrefix)) {
    return std::nullopt;
  }
  std::string_view rest = s.substr(patternPrefix.size());
  size_t markerIndex = rest.rfind("\"pattern@");
  if (markerIndex == std::string_view::npos || markerIndex < 1) {
    return std::nullopt;
  }
  return rest.substr(0, markerIndex);
}

bool isExternalOrCommonJSModule(const SourceFile* file) {
  return file->externalModuleIndicator != nullptr || file->commonJSModuleIndicator != nullptr;
}

bool isModuleAugmentationExternal(Node* node) {
  // external module augmentation is a ambient module declaration that is either:
  // - defined in the top level scope and source file is an external module
  // - defined inside ambient module declaration located in the top level scope and source file not an external
  //   module
  switch (node->parent->kind) {
    case Kind::SourceFile:
      return isExternalModule(node->parent->asSourceFile());
    case Kind::ModuleBlock: {
      Node* grandParent = node->parent->parent;
      return isAmbientModule(grandParent) && isSourceFile(grandParent->parent) &&
             !isExternalModule(grandParent->parent->asSourceFile());
    }
    default:
      return false;
  }
}

Node* getContainingClass(Node* node) {
  return findAncestor(node->parent, [](Node* n) { return isClassLike(n); });
}

namespace {

NodeList* getHeritageClauses(Node* node) {
  switch (node->kind) {
    case Kind::ClassDeclaration:
      return node->asClassDeclaration()->heritageClauses;
    case Kind::ClassExpression:
      return node->asClassExpression()->heritageClauses;
    case Kind::InterfaceDeclaration:
      return node->asInterfaceDeclaration()->heritageClauses;
    default:
      return nullptr;
  }
}

}  // namespace

std::span<Node* const> getExtendsHeritageClauseElements(Node* node) {
  return getHeritageElements(node, Kind::ExtendsKeyword);
}

std::span<Node* const> getImplementsHeritageClauseElements(Node* node) {
  return getHeritageElements(node, Kind::ImplementsKeyword);
}

std::span<Node* const> getHeritageElements(Node* node, Kind kind) {
  Node* clause = getHeritageClause(node, kind);
  if (clause != nullptr) {
    return clause->asHeritageClause()->types->nodes;
  }
  return {};
}

Node* getHeritageClauseElementName(Node* node) {
  if (isTypeReferenceNode(node)) {
    return node->asTypeReferenceNode()->typeName;
  }
  return node->asExpressionWithTypeArguments()->expression;
}

Node* getHeritageClause(Node* node, Kind kind) {
  NodeList* clauses = getHeritageClauses(node);
  if (clauses != nullptr) {
    for (Node* clause : clauses->nodes) {
      if (clause->asHeritageClause()->token == kind) {
        return clause;
      }
    }
  }
  return nullptr;
}

bool isPartOfTypeQuery(Node* node) {
  while (node->kind == Kind::QualifiedName || node->kind == Kind::Identifier) {
    node = node->parent;
  }
  return node->kind == Kind::TypeQuery;
}

bool isPartOfParameterDeclaration(Node* node) { return getRootDeclaration(node)->kind == Kind::Parameter; }

bool isInTopLevelContext(Node* node) {
  // The name of a class or function declaration is a BindingIdentifier in its surrounding scope.
  if (isIdentifier(node)) {
    Node* parent = node->parent;
    if ((isClassDeclaration(parent) || isFunctionDeclaration(parent)) && parent->name() == node) {
      node = parent;
    }
  }
  Node* container = getThisContainer(node, true /*includeArrowFunctions*/, false /*includeClassComputedPropertyName*/);
  return isSourceFile(container);
}

Node* getThisContainer(Node* node, bool includeArrowFunctions, bool includeClassComputedPropertyName) {
  for (;;) {
    node = node->parent;
    if (node == nullptr) {
      core::fatal("nil parent in getThisContainer");
    }
    switch (node->kind) {
      case Kind::ComputedPropertyName:
        if (includeClassComputedPropertyName && isClassLike(node->parent->parent)) {
          return node;
        }
        node = node->parent->parent;
        break;
      case Kind::Decorator:
        if (node->parent->kind == Kind::Parameter && isClassElement(node->parent->parent)) {
          // If the decorator's parent is a ParameterDeclaration, we resolve the this container from the grandparent
          // class declaration.
          node = node->parent->parent;
        } else if (isClassElement(node->parent)) {
          // If the decorator's parent is a class element, we resolve the 'this' container from the parent class
          // declaration.
          node = node->parent;
        }
        break;
      case Kind::ArrowFunction:
        if (includeArrowFunctions) {
          return node;
        }
        break;
      case Kind::FunctionDeclaration:
      case Kind::FunctionExpression:
      case Kind::ModuleDeclaration:
      case Kind::ClassStaticBlockDeclaration:
      case Kind::PropertyDeclaration:
      case Kind::PropertySignature:
      case Kind::MethodDeclaration:
      case Kind::MethodSignature:
      case Kind::Constructor:
      case Kind::GetAccessor:
      case Kind::SetAccessor:
      case Kind::CallSignature:
      case Kind::ConstructSignature:
      case Kind::IndexSignature:
      case Kind::EnumDeclaration:
      case Kind::SourceFile:
        return node;
      default:
        break;
    }
  }
}

Node* getNewTargetContainer(Node* node) {
  Node* container = getThisContainer(node, false /*includeArrowFunctions*/, false /*includeClassComputedPropertyName*/);
  if (container != nullptr) {
    switch (container->kind) {
      case Kind::Constructor:
      case Kind::FunctionDeclaration:
      case Kind::FunctionExpression:
        return container;
      default:
        break;
    }
  }
  return nullptr;
}

Node* getImmediatelyInvokedFunctionExpression(Node* fn) {
  if (isFunctionExpressionOrArrowFunction(fn)) {
    Node* prev = fn;
    Node* parent = fn->parent;
    while (isParenthesizedExpression(parent)) {
      prev = parent;
      parent = parent->parent;
    }
    if (isCallExpression(parent) && parent->expression() == prev) {
      return parent;
    }
  }
  return nullptr;
}

bool isEnumConst(Node* node) { return core::hasFlag(getCombinedModifierFlags(node), ModifierFlags::Const); }

bool expressionIsAlias(Node* node) { return isEntityNameExpression(node) || isClassExpression(node); }

bool isInstanceOfExpression(Node* node) {
  return isBinaryExpression(node) && node->asBinaryExpression()->operatorToken->kind == Kind::InstanceOfKeyword;
}

bool isJsonSourceFile(const SourceFile* file) { return file->scriptKind == core::ScriptKind::JSON; }

// GetModuleInstanceState is used during binding as well as in transformations and tests, and therefore may be
// invoked with a node that does not yet have its `Parent` pointer set. In this case, an `ancestors` represents a
// stack of virtual `Parent` pointers that can be used to walk up the tree. Since
// `getModuleInstanceStateForAliasTarget` may potentially walk up out of the provided `Node`, merely setting the parent
// pointers for a given `ModuleDeclaration` prior to invoking `GetModuleInstanceState` is not sufficient. It is,
// however, necessary that the `Parent` pointers for all ancestors of the `Node` provided to `GetModuleInstanceState`
// have been set.

namespace {

using Ancestors = std::vector<Node*>;
using Visited = std::unordered_map<uint64_t, ModuleInstanceState>;

ModuleInstanceState getModuleInstanceState(Node* node, Ancestors ancestors, Visited& visited);
ModuleInstanceState getModuleInstanceStateCached(Node* node, const Ancestors& ancestors, Visited& visited);

// Push a virtual parent pointer onto `ancestors` and return it.
Ancestors pushAncestor(Ancestors ancestors, Node* parent) {
  ancestors.push_back(parent);
  return ancestors;
}

// If a virtual `Parent` exists on the stack, returns the previous stack entry and the virtual `Parent`. Otherwise,
// we return no ancestors and the value of `node.Parent`.
std::pair<Ancestors, Node*> popAncestor(Ancestors ancestors, Node* node) {
  if (ancestors.empty()) {
    return {{}, node->parent};
  }
  Node* last = ancestors.back();
  ancestors.pop_back();
  return {std::move(ancestors), last};
}

ModuleInstanceState getModuleInstanceStateForAliasTarget(Node* node, const Ancestors& ancestors, Visited& visited) {
  Node* name = node->propertyNameOrName();
  if (name->kind != Kind::Identifier) {
    // Skip for invalid syntax like this: export { "x" }
    return ModuleInstanceState::Instantiated;
  }
  auto [rest, p] = popAncestor(ancestors, node);
  while (p != nullptr) {
    if (isBlock(p) || isModuleBlock(p) || isSourceFile(p)) {
      ModuleInstanceState found = ModuleInstanceState::Unknown;
      Ancestors statementsAncestors = pushAncestor(rest, p);
      for (Node* statement : p->statements()) {
        if (nodeHasName(statement, name)) {
          ModuleInstanceState state = getModuleInstanceStateCached(statement, statementsAncestors, visited);
          if (found == ModuleInstanceState::Unknown || state > found) {
            found = state;
          }
          if (found == ModuleInstanceState::Instantiated) {
            return found;
          }
          if (statement->kind == Kind::ImportEqualsDeclaration) {
            // Treat re-exports of import aliases as instantiated since they're ambiguous. This is consistent with
            // `export import x = mod.x` being treated as instantiated:
            //   import x = mod.x;
            //   export { x };
            found = ModuleInstanceState::Instantiated;
          }
        }
      }
      if (found != ModuleInstanceState::Unknown) {
        return found;
      }
    }
    std::tie(rest, p) = popAncestor(std::move(rest), p);
  }
  // Couldn't locate, assume could refer to a value
  return ModuleInstanceState::Instantiated;
}

ModuleInstanceState getModuleInstanceStateWorker(Node* node, Ancestors ancestors, Visited& visited) {
  // A module is uninstantiated if it contains only
  switch (node->kind) {
    case Kind::InterfaceDeclaration:
    case Kind::TypeAliasDeclaration:
    case Kind::JSTypeAliasDeclaration:
      return ModuleInstanceState::NonInstantiated;
    case Kind::EnumDeclaration:
      if (isEnumConst(node)) {
        return ModuleInstanceState::ConstEnumOnly;
      }
      break;
    case Kind::ImportDeclaration:
    case Kind::JSImportDeclaration:
    case Kind::ImportEqualsDeclaration:
      if (!hasSyntacticModifier(node, ModifierFlags::Export)) {
        return ModuleInstanceState::NonInstantiated;
      }
      break;
    case Kind::ExportDeclaration: {
      ExportDeclaration* decl = node->asExportDeclaration();
      if (decl->moduleSpecifier == nullptr && decl->exportClause != nullptr &&
          decl->exportClause->kind == Kind::NamedExports) {
        ModuleInstanceState state = ModuleInstanceState::NonInstantiated;
        ancestors = pushAncestor(std::move(ancestors), node);
        ancestors = pushAncestor(std::move(ancestors), decl->exportClause);
        for (Node* specifier : decl->exportClause->elements()) {
          ModuleInstanceState specifierState = getModuleInstanceStateForAliasTarget(specifier, ancestors, visited);
          if (specifierState > state) {
            state = specifierState;
          }
          if (state == ModuleInstanceState::Instantiated) {
            return state;
          }
        }
        return state;
      }
      break;
    }
    case Kind::ModuleBlock: {
      ModuleInstanceState state = ModuleInstanceState::NonInstantiated;
      ancestors = pushAncestor(std::move(ancestors), node);
      node->forEachChild([&](Node* n) {
        ModuleInstanceState childState = getModuleInstanceStateCached(n, ancestors, visited);
        switch (childState) {
          case ModuleInstanceState::NonInstantiated:
            return false;
          case ModuleInstanceState::ConstEnumOnly:
            state = ModuleInstanceState::ConstEnumOnly;
            return false;
          case ModuleInstanceState::Instantiated:
            state = ModuleInstanceState::Instantiated;
            return true;
          default:
            core::fatal("Unhandled case in getModuleInstanceStateWorker");
        }
      });
      return state;
    }
    case Kind::ModuleDeclaration:
      return getModuleInstanceState(node, std::move(ancestors), visited);
    default:
      break;
  }
  return ModuleInstanceState::Instantiated;
}

ModuleInstanceState getModuleInstanceState(Node* node, Ancestors ancestors, Visited& visited) {
  ModuleDeclaration* module = node->asModuleDeclaration();
  if (module->body != nullptr) {
    return getModuleInstanceStateCached(module->body, pushAncestor(std::move(ancestors), node), visited);
  }
  return ModuleInstanceState::Instantiated;
}

// Keyed by node id as in Go: getNodeId assigns ids, and ids show up in symbol names, so the same nodes must get them.
ModuleInstanceState getModuleInstanceStateCached(Node* node, const Ancestors& ancestors, Visited& visited) {
  uint64_t nodeId = getNodeId(node);
  if (auto it = visited.find(nodeId); it != visited.end()) {
    if (it->second != ModuleInstanceState::Unknown) {
      return it->second;
    }
    return ModuleInstanceState::NonInstantiated;
  }
  visited[nodeId] = ModuleInstanceState::Unknown;
  ModuleInstanceState result = getModuleInstanceStateWorker(node, ancestors, visited);
  visited[nodeId] = result;
  return result;
}

}  // namespace

ModuleInstanceState getModuleInstanceState(Node* node) {
  Visited visited;
  return getModuleInstanceState(node, {}, visited);
}

bool isInstantiatedModule(Node* node, bool preserveConstEnums) {
  ModuleInstanceState moduleState = getModuleInstanceState(node);
  return moduleState == ModuleInstanceState::Instantiated ||
         (preserveConstEnums && moduleState == ModuleInstanceState::ConstEnumOnly);
}

bool nodeHasName(Node* statement, Node* id) {
  Node* name = statement->name();
  if (name != nullptr) {
    return isIdentifier(name) && name->text() == id->text();
  }
  if (isVariableStatement(statement)) {
    std::span<Node* const> declarations =
        statement->asVariableStatement()->declarationList->asVariableDeclarationList()->declarations->nodes;
    return std::any_of(declarations.begin(), declarations.end(), [id](Node* d) { return nodeHasName(d, id); });
  }
  return false;
}

bool isNonLocalAlias(const Symbol* symbol, SymbolFlags excludes) {
  if (symbol == nullptr) {
    return false;
  }
  return (symbol->flags() & (SymbolFlags::Alias | excludes)) == SymbolFlags::Alias ||
         (core::hasFlag(symbol->flags(), SymbolFlags::Alias) &&
          core::hasFlag(symbol->flags(), SymbolFlags::Assignment));
}

bool moduleExportNameIsDefault(Node* node) { return node->text() == internalSymbolNameDefault; }

core::ModuleKind getImpliedNodeFormatForFile(const tspath::RootedFilePath& fileName, std::string_view packageJsonType) {
  static constexpr std::array<std::string_view, 3> esm{tspath::extensionDmts, tspath::extensionMts,
                                                       tspath::extensionMjs};
  static constexpr std::array<std::string_view, 3> cjs{tspath::extensionDcts, tspath::extensionCts,
                                                       tspath::extensionCjs};
  static constexpr std::array<std::string_view, 5> either{
      tspath::extensionDts, tspath::extensionTs, tspath::extensionTsx, tspath::extensionJs, tspath::extensionJsx};
  core::ModuleKind impliedNodeFormat = core::resolutionModeNone;
  if (fileName.extensionIsOneOf(esm)) {
    impliedNodeFormat = core::resolutionModeESM;
  } else if (fileName.extensionIsOneOf(cjs)) {
    impliedNodeFormat = core::resolutionModeCommonJS;
  } else if (fileName.extensionIsOneOf(either)) {
    impliedNodeFormat = packageJsonType == "module" ? core::resolutionModeESM : core::resolutionModeCommonJS;
  }
  return impliedNodeFormat;
}

core::ModuleKind getEmitModuleFormatOfFileWorker(const tspath::RootedFilePath& fileName,
                                                 const core::CompilerOptions& options,
                                                 const SourceFileMetaData& sourceFileMetaData) {
  core::ModuleKind result =
      getImpliedNodeFormatForEmitWorker(fileName, core::getEmitModuleKind(options), sourceFileMetaData);
  if (result != core::ModuleKind::None) {
    return result;
  }
  return core::getEmitModuleKind(options);
}

core::ModuleKind getImpliedNodeFormatForEmitWorker(const tspath::RootedFilePath& fileName,
                                                   core::ModuleKind emitModuleKind,
                                                   const SourceFileMetaData& sourceFileMetaData) {
  static constexpr std::array<std::string_view, 2> cjs{tspath::extensionCjs, tspath::extensionCts};
  static constexpr std::array<std::string_view, 2> esm{tspath::extensionMjs, tspath::extensionMts};
  if (core::ModuleKind::Node16 <= emitModuleKind && emitModuleKind <= core::ModuleKind::NodeNext) {
    return sourceFileMetaData.impliedNodeFormat;
  }
  if (sourceFileMetaData.impliedNodeFormat == core::ModuleKind::CommonJS &&
      (sourceFileMetaData.packageJsonType == "commonjs" || fileName.extensionIsOneOf(cjs))) {
    return core::ModuleKind::CommonJS;
  }
  if (sourceFileMetaData.impliedNodeFormat == core::ModuleKind::ESNext &&
      (sourceFileMetaData.packageJsonType == "module" || fileName.extensionIsOneOf(esm))) {
    return core::ModuleKind::ESNext;
  }
  return core::ModuleKind::None;
}

bool isVariableDeclarationInitializedToRequire(Node* node) {
  if (node->kind == Kind::BindingElement) {
    node = node->parent->parent;
  }
  return isVariableDeclarationInitializedWithRequireHelper(node, false /*allowAccessedRequire*/);
}

bool isVariableDeclarationInitializedWithRequireHelper(Node* node, bool allowAccessedRequire) {
  if (!isInJSFile(node)) {
    return false;
  }
  if (node->kind != Kind::VariableDeclaration) {
    return false;
  }
  Node* initializer = node->initializer();
  if (initializer == nullptr) {
    return false;
  }
  if (allowAccessedRequire) {
    initializer = getLeftmostAccessExpression(initializer);
  }
  return !core::hasFlag(node->parent->parent->modifierFlags(), ModifierFlags::Export) && node->type() == nullptr &&
         isRequireCall(initializer, true /*requireStringLiteralLikeArgument*/);
}

bool isExpandoInitializer(Node* declaration, Node* initializer) {
  if (initializer == nullptr) {
    return false;
  }
  if (isFunctionExpressionOrArrowFunction(initializer)) {
    return true;
  }
  if (isInJSFile(initializer)) {
    return isClassExpression(initializer) || (isObjectLiteralExpression(initializer) &&
                                              initializer->properties().empty() && declaration->type() == nullptr);
  }
  return false;
}

bool isImplicitlyExportedJSDocDeclaration(Node* node) {
  if (!isSourceFile(node->parent) || !isExternalOrCommonJSModule(node->parent->asSourceFile())) {
    return false;
  }
  if (isJSTypeAliasDeclaration(node)) {
    return true;
  }
  // A reparsed ModuleDeclaration synthesized from a JSDoc @typedef/@callback dotted name should also be treated as
  // implicitly exported in modules.
  return isModuleDeclaration(node) && core::hasFlag(node->flags, NodeFlags::Reparsed);
}

bool hasContextSensitiveParameters(Node* node) {
  // Functions with type parameters are not context sensitive. Go's TypeParameters() is nil for an empty `<>` list
  // too: the parser's arena clones an empty slice as nil.
  if (node->typeParameters().empty()) {
    // Functions with any parameters that lack type annotations are context sensitive.
    for (Node* p : node->parameters()) {
      if (p->type() == nullptr) {
        return true;
      }
    }
    if (!isArrowFunction(node)) {
      // If the first parameter is not an explicit this parameter, then the function has an implicit this
      // parameter which is subject to contextual typing.
      std::span<Node* const> parameters = node->parameters();
      Node* parameter = parameters.empty() ? nullptr : parameters[0];
      if (parameter == nullptr || !isThisParameter(parameter)) {
        return core::hasFlag(node->flags, NodeFlags::ContainsThis);
      }
    }
  }
  return false;
}

bool isPotentiallyExecutableNode(Node* node) {
  if (FirstStatement <= node->kind && node->kind <= LastStatement) {
    if (isVariableStatement(node)) {
      Node* declarationList = node->asVariableStatement()->declarationList;
      if (core::hasFlag(getCombinedNodeFlags(declarationList), NodeFlags::BlockScoped)) {
        return true;
      }
      std::span<Node* const> declarations = declarationList->asVariableDeclarationList()->declarations->nodes;
      return std::any_of(declarations.begin(), declarations.end(), [](Node* d) { return d->initializer() != nullptr; });
    }
    return true;
  }
  return isClassDeclaration(node) || isEnumDeclaration(node) || isModuleDeclaration(node);
}

// Go IsCallLikeExpression.
bool isCallLikeExpression(Node* node) {
  switch (node->kind) {
    case Kind::JsxOpeningElement:
    case Kind::JsxSelfClosingElement:
    case Kind::JsxOpeningFragment:
    case Kind::CallExpression:
    case Kind::NewExpression:
    case Kind::TaggedTemplateExpression:
    case Kind::Decorator:
      return true;
    case Kind::BinaryExpression:
      return node->asBinaryExpression()->operatorToken->kind == Kind::InstanceOfKeyword;
    default:
      return false;
  }
}

// Go IsDeclaration.
bool isDeclaration(Node* node) {
  if (node->kind == Kind::TypeParameter) {
    return node->parent != nullptr;
  }
  return isDeclarationNode(node);
}

// Go IsDeclarationName.
bool isDeclarationName(Node* name) {
  return !isSourceFile(name) && !isBindingPattern(name) && isDeclaration(name->parent) && name->parent->name() == name;
}

// Go IsDeclarationNameOrImportPropertyName: like isDeclarationName, but true for the left of `import { x as y }` or
// `export { x as y }`.
bool isDeclarationNameOrImportPropertyName(Node* name) {
  switch (name->parent->kind) {
    case Kind::ImportSpecifier:
    case Kind::ExportSpecifier:
      return isIdentifier(name) || name->kind == Kind::StringLiteral;
    default:
      return isDeclarationName(name);
  }
}

// Go IsLiteralComputedPropertyDeclarationName.
bool isLiteralComputedPropertyDeclarationName(Node* node) {
  return isStringOrNumericLiteralLike(node) && node->parent->kind == Kind::ComputedPropertyName &&
         isDeclaration(node->parent->parent);
}

// Go TryGetClassImplementingOrExtendingHeritageClauseElement.
Node* tryGetClassImplementingOrExtendingHeritageClauseElement(Node* node, bool& isImplements) {
  isImplements = false;
  if ((isExpressionWithTypeArguments(node) || isTypeReferenceNode(node)) && isHeritageClause(node->parent) &&
      isClassLike(node->parent->parent)) {
    isImplements = node->parent->asHeritageClause()->token == Kind::ImplementsKeyword;
    return node->parent->parent;
  }
  return nullptr;
}

// Go IsExpressionWithTypeArgumentsInClassExtendsClause.
bool isExpressionWithTypeArgumentsInClassExtendsClause(Node* node) {
  if (!isExpressionWithTypeArguments(node)) {
    return false;
  }
  bool isImplements = false;
  return tryGetClassImplementingOrExtendingHeritageClauseElement(node, isImplements) != nullptr && !isImplements;
}

// Go IsNameOfHeritageClauseTypeReference.
bool isNameOfHeritageClauseTypeReference(Node* node) {
  while (isQualifiedName(node->parent)) {
    node = node->parent;
  }
  return isTypeReferenceNode(node->parent) && node->parent->asTypeReferenceNode()->typeName == node &&
         isHeritageClause(node->parent->parent);
}

// Go IsJSDocNameReferenceContext.
bool isJSDocNameReferenceContext(Node* node) {
  return core::hasFlag(node->flags, NodeFlags::JSDoc) &&
         findAncestor(node, [](Node* n) { return isJSDocNameReference(n) || isJSDocLinkLike(n); }) != nullptr;
}

bool isTypeDeclaration(Node* node) {
  switch (node->kind) {
    case Kind::TypeParameter:
    case Kind::ClassDeclaration:
    case Kind::InterfaceDeclaration:
    case Kind::TypeAliasDeclaration:
    case Kind::JSTypeAliasDeclaration:
    case Kind::EnumDeclaration:
      return true;
    case Kind::ImportClause:
      return node->isTypeOnly() && node->asImportClause()->name() != nullptr;
    case Kind::ImportSpecifier:
    case Kind::ExportSpecifier:
      return node->parent->parent->isTypeOnly();
    default:
      return false;
  }
}

// Go IsTypeDeclarationName.
bool isTypeDeclarationName(Node* name) {
  return name->kind == Kind::Identifier && isTypeDeclaration(name->parent) &&
         getNameOfDeclaration(name->parent) == name;
}

namespace {

// Go findCloneInNode.
Node* findCloneInNode(Node* node, Node* original) {
  while (true) {
    if (node->kind == original->kind && node->pos() == original->pos() && node->end() == original->end()) {
      return node;
    }
    bool foundContainingChild = node->forEachChild([&](Node* n) {
      if (original->pos() >= n->pos() && original->end() <= n->end()) {
        node = n;
        return true;
      }
      return false;
    });
    if (!foundContainingChild) {
      return nullptr;
    }
  }
}

}  // namespace

// Go GetReparsedNodeForNode: the reparsed clone of a JSDoc node, which the binder gives the symbol.
Node* getReparsedNodeForNode(Node* node) {
  if (node != nullptr && core::hasFlag(node->flags, NodeFlags::JSDoc) &&
      !core::hasFlag(node->flags, NodeFlags::Reparsed)) {
    if (SourceFile* file = getSourceFileOfNode(node); file != nullptr && !file->reparsedClones.empty()) {
      const std::vector<Node*>& clones = file->reparsedClones;
      auto it = std::lower_bound(clones.begin(), clones.end(), node, [](Node* a, Node* b) {
        return a->pos() != b->pos() ? a->pos() < b->pos() : a->end() < b->end();
      });
      bool found = it != clones.end() && (*it)->pos() == node->pos() && (*it)->end() == node->end();
      size_t pos = static_cast<size_t>(it - clones.begin());
      if (!found && pos > 0) {
        --pos;
      }
      if (pos < clones.size()) {
        Node* candidate = clones[pos];
        if (node->pos() >= candidate->pos() && node->end() <= candidate->end()) {
          if (Node* reparsed = findCloneInNode(candidate, node); reparsed != nullptr) {
            return reparsed;
          }
        }
      }
    }
  }
  return node;
}

bool isAsyncFunction(Node* node) {
  switch (node->kind) {
    case Kind::FunctionDeclaration:
    case Kind::FunctionExpression:
    case Kind::ArrowFunction:
    case Kind::MethodDeclaration: {
      BodyBase* data = node->bodyData();
      return data->body != nullptr && data->asteriskToken == nullptr &&
             hasSyntacticModifier(node, ModifierFlags::Async);
    }
    default:
      return false;
  }
}

bool isLiteralExpression(const Node* node) { return isLiteralKind(node->kind); }

bool isFunctionLikeDeclaration(const Node* node) {
  return node != nullptr && isFunctionLikeDeclarationKind(node->kind);
}

namespace {

bool isStatementKindButNotDeclarationKind(Kind kind) {
  switch (kind) {
    case Kind::BreakStatement:
    case Kind::ContinueStatement:
    case Kind::DebuggerStatement:
    case Kind::DoStatement:
    case Kind::ExpressionStatement:
    case Kind::EmptyStatement:
    case Kind::ForInStatement:
    case Kind::ForOfStatement:
    case Kind::ForStatement:
    case Kind::IfStatement:
    case Kind::LabeledStatement:
    case Kind::ReturnStatement:
    case Kind::SwitchStatement:
    case Kind::ThrowStatement:
    case Kind::TryStatement:
    case Kind::VariableStatement:
    case Kind::WhileStatement:
    case Kind::WithStatement:
    case Kind::NotEmittedStatement:
      return true;
    default:
      return false;
  }
}

bool isBlockStatement(const Node* node) {
  if (node->kind != Kind::Block) {
    return false;
  }
  if (node->parent != nullptr &&
      (node->parent->kind == Kind::TryStatement || node->parent->kind == Kind::CatchClause)) {
    return false;
  }
  return !isFunctionBlock(node);
}

bool isPartOfTypeExpressionWithTypeArguments(Node* node) {
  Node* parent = node->parent;
  return isHeritageClause(parent) &&
         (!isClassLike(parent->parent) || parent->asHeritageClause()->token == Kind::ImplementsKeyword);
}

bool isPartOfTypeNodeInParent(Node* node) {
  Node* parent = node->parent;
  if (parent->kind == Kind::TypeQuery) {
    return false;
  }
  if (parent->kind == Kind::ImportType) {
    return !parent->asImportTypeNode()->isTypeOf;
  }
  if (parent->kind >= FirstTypeNode && parent->kind <= LastTypeNode) {
    return true;
  }
  switch (parent->kind) {
    case Kind::ExpressionWithTypeArguments:
      return isPartOfTypeExpressionWithTypeArguments(parent);
    case Kind::TypeParameter:
      return node == parent->asTypeParameterDeclaration()->constraint;
    case Kind::VariableDeclaration:
    case Kind::Parameter:
    case Kind::PropertyDeclaration:
    case Kind::PropertySignature:
    case Kind::FunctionDeclaration:
    case Kind::FunctionExpression:
    case Kind::ArrowFunction:
    case Kind::Constructor:
    case Kind::MethodDeclaration:
    case Kind::MethodSignature:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::CallSignature:
    case Kind::ConstructSignature:
    case Kind::IndexSignature:
    case Kind::TypeAssertionExpression:
      return node == parent->type();
    case Kind::CallExpression:
    case Kind::NewExpression:
    case Kind::TaggedTemplateExpression:
      return std::ranges::find(parent->typeArguments(), node) != parent->typeArguments().end();
    default:
      return false;
  }
}

bool isIdentifierInNonEmittingHeritageClause(Node* node) {
  if (!isIdentifier(node)) {
    return false;
  }
  Node* parent = node->parent;
  while (isPropertyAccessExpression(parent) || isExpressionWithTypeArguments(parent)) {
    parent = parent->parent;
  }
  return isHeritageClause(parent) &&
         (parent->asHeritageClause()->token == Kind::ImplementsKeyword || isInterfaceDeclaration(parent->parent));
}

bool isPartOfPossiblyValidTypeOrAbstractComputedPropertyName(Node* node) {
  while (node->kind == Kind::Identifier || node->kind == Kind::PropertyAccessExpression) {
    node = node->parent;
  }
  if (node->kind != Kind::ComputedPropertyName) {
    return false;
  }
  if (hasSyntacticModifier(node->parent, ModifierFlags::Abstract)) {
    return true;
  }
  return node->parent->parent->kind == Kind::InterfaceDeclaration || node->parent->parent->kind == Kind::TypeLiteral;
}

bool isShorthandPropertyNameUseSite(Node* useSite) {
  return isIdentifier(useSite) && isShorthandPropertyAssignment(useSite->parent) &&
         useSite->parent->asShorthandPropertyAssignment()->name() == useSite;
}

}  // namespace

bool isStatement(const Node* node) {
  Kind kind = node->kind;
  return isStatementKindButNotDeclarationKind(kind) || isDeclarationStatementKind(kind) || isBlockStatement(node);
}

bool isFunctionBlock(const Node* node) {
  return node != nullptr && node->kind == Kind::Block && node->parent != nullptr && isFunctionLike(node->parent);
}

Node* walkUpParenthesizedTypes(Node* node) {
  while (node != nullptr && node->kind == Kind::ParenthesizedType) {
    node = node->parent;
  }
  return node;
}

Node* findAncestorOrQuit(Node* node, core::FunctionRef<FindAncestorResult(Node*)> callback) {
  while (node != nullptr) {
    switch (callback(node)) {
      case FindAncestorResult::Quit:
        return nullptr;
      case FindAncestorResult::True:
        return node;
      case FindAncestorResult::False:
        break;
    }
    node = node->parent;
  }
  return nullptr;
}

bool isNodeDescendantOf(const Node* node, const Node* ancestor) {
  while (node != nullptr) {
    if (node == ancestor) {
      return true;
    }
    node = node->parent;
  }
  return false;
}

Node* getJSDocDeprecatedTag(Node* node) {
  for (Node* jsdoc : node->jsDoc(nullptr)) {
    if (NodeList* tags = jsdoc->asJSDoc()->tags; tags != nullptr) {
      for (Node* tag : tags->nodes) {
        if (isJSDocDeprecatedTag(tag)) {
          return tag;
        }
      }
    }
  }
  return nullptr;
}

bool isDeprecatedDeclarationWithCachedFlags(Node* declaration, NodeFlags combinedFlags) {
  if (!core::hasFlag(combinedFlags, NodeFlags::PossiblyContainsDeprecatedTag)) {
    return false;
  }
  // The JSDoc is attached to the node that has the flag, such as a VariableStatement rather than its declaration.
  for (Node* n = declaration; n != nullptr; n = n->parent) {
    if (core::hasFlag(n->flags, NodeFlags::PossiblyContainsDeprecatedTag)) {
      return getJSDocDeprecatedTag(n) != nullptr;
    }
  }
  return false;
}

bool isVarConst(Node* node) { return (getCombinedNodeFlags(node) & NodeFlags::BlockScoped) == NodeFlags::Const; }

bool isVarConstLike(Node* node) {
  switch (getCombinedNodeFlags(node) & NodeFlags::BlockScoped) {
    case NodeFlags::Const:
    case NodeFlags::Using:
    case NodeFlags::AwaitUsing:
      return true;
    default:
      return false;
  }
}

bool isVarLet(Node* node) { return (getCombinedNodeFlags(node) & NodeFlags::BlockScoped) == NodeFlags::Let; }

bool isModuleOrEnumDeclaration(const Node* node) {
  return node->kind == Kind::ModuleDeclaration || node->kind == Kind::EnumDeclaration;
}

bool isJsxTagName(const Node* node) {
  const Node* parent = node->parent;
  switch (parent->kind) {
    case Kind::JsxOpeningElement:
    case Kind::JsxClosingElement:
    case Kind::JsxSelfClosingElement:
      return const_cast<Node*>(parent)->tagName() == node;
    default:
      return false;
  }
}

bool isExpressionNode(Node* node) {
  switch (node->kind) {
    case Kind::SuperKeyword:
    case Kind::NullKeyword:
    case Kind::TrueKeyword:
    case Kind::FalseKeyword:
    case Kind::RegularExpressionLiteral:
    case Kind::ArrayLiteralExpression:
    case Kind::ObjectLiteralExpression:
    case Kind::PropertyAccessExpression:
    case Kind::ElementAccessExpression:
    case Kind::CallExpression:
    case Kind::NewExpression:
    case Kind::TaggedTemplateExpression:
    case Kind::AsExpression:
    case Kind::TypeAssertionExpression:
    case Kind::SatisfiesExpression:
    case Kind::NonNullExpression:
    case Kind::ParenthesizedExpression:
    case Kind::FunctionExpression:
    case Kind::ClassExpression:
    case Kind::ArrowFunction:
    case Kind::VoidExpression:
    case Kind::DeleteExpression:
    case Kind::TypeOfExpression:
    case Kind::PrefixUnaryExpression:
    case Kind::PostfixUnaryExpression:
    case Kind::BinaryExpression:
    case Kind::ConditionalExpression:
    case Kind::SpreadElement:
    case Kind::TemplateExpression:
    case Kind::OmittedExpression:
    case Kind::JsxElement:
    case Kind::JsxSelfClosingElement:
    case Kind::JsxFragment:
    case Kind::YieldExpression:
    case Kind::AwaitExpression:
      return true;
    case Kind::MetaProperty:
      return !isImportCall(node->parent) || node->parent->expression() != node;
    case Kind::ExpressionWithTypeArguments:
      return !isHeritageClause(node->parent);
    case Kind::QualifiedName:
      while (node->parent->kind == Kind::QualifiedName) {
        node = node->parent;
      }
      return isTypeQueryNode(node->parent) || isJSDocLinkLike(node->parent) || isJSDocNameReference(node->parent) ||
             isJsxTagName(node);
    case Kind::PrivateIdentifier:
      return isBinaryExpression(node->parent) && node->parent->asBinaryExpression()->left == node &&
             node->parent->asBinaryExpression()->operatorToken->kind == Kind::InKeyword;
    case Kind::Identifier:
      if (isTypeQueryNode(node->parent) || isJSDocLinkLike(node->parent) || isJSDocNameReference(node->parent) ||
          isJsxTagName(node)) {
        return true;
      }
      [[fallthrough]];
    case Kind::NumericLiteral:
    case Kind::BigIntLiteral:
    case Kind::StringLiteral:
    case Kind::NoSubstitutionTemplateLiteral:
    case Kind::ThisKeyword:
      return isInExpressionContext(node);
    default:
      return false;
  }
}

bool isInExpressionContext(Node* node) {
  Node* parent = node->parent;
  switch (parent->kind) {
    case Kind::VariableDeclaration:
    case Kind::Parameter:
    case Kind::PropertyDeclaration:
    case Kind::PropertySignature:
    case Kind::EnumMember:
    case Kind::PropertyAssignment:
    case Kind::BindingElement:
      return parent->initializer() == node;
    case Kind::ExpressionStatement:
    case Kind::IfStatement:
    case Kind::DoStatement:
    case Kind::WhileStatement:
    case Kind::ReturnStatement:
    case Kind::WithStatement:
    case Kind::SwitchStatement:
    case Kind::CaseClause:
    case Kind::DefaultClause:
    case Kind::ThrowStatement:
    case Kind::TypeAssertionExpression:
    case Kind::AsExpression:
    case Kind::TemplateSpan:
    case Kind::ComputedPropertyName:
    case Kind::SatisfiesExpression:
      return parent->expression() == node;
    case Kind::ForStatement: {
      ForStatement* s = parent->asForStatement();
      return (s->initializer == node && s->initializer->kind != Kind::VariableDeclarationList) ||
             s->condition == node || s->incrementor == node;
    }
    case Kind::ForInStatement:
    case Kind::ForOfStatement: {
      ForInOrOfStatement* s = parent->asForInOrOfStatement();
      return (s->initializer == node && s->initializer->kind != Kind::VariableDeclarationList) || s->expression == node;
    }
    case Kind::Decorator:
    case Kind::JsxExpression:
    case Kind::JsxSpreadAttribute:
    case Kind::SpreadAssignment:
      return true;
    case Kind::ExpressionWithTypeArguments:
      return parent->expression() == node && !isPartOfTypeNode(parent);
    case Kind::ShorthandPropertyAssignment:
      return parent->asShorthandPropertyAssignment()->objectAssignmentInitializer == node;
    case Kind::FunctionExpression:
    case Kind::ClassExpression:
      return parent->name() != node;
    default:
      return isExpressionNode(parent);
  }
}

bool isPartOfTypeNode(Node* node) {
  Kind kind = node->kind;
  if (kind >= FirstTypeNode && kind <= LastTypeNode) {
    return true;
  }
  switch (node->kind) {
    case Kind::AnyKeyword:
    case Kind::UnknownKeyword:
    case Kind::NumberKeyword:
    case Kind::BigIntKeyword:
    case Kind::StringKeyword:
    case Kind::BooleanKeyword:
    case Kind::SymbolKeyword:
    case Kind::ObjectKeyword:
    case Kind::UndefinedKeyword:
    case Kind::NullKeyword:
    case Kind::NeverKeyword:
      return true;
    case Kind::VoidKeyword:
      return node->parent->kind != Kind::VoidExpression;
    case Kind::ExpressionWithTypeArguments:
      return isPartOfTypeExpressionWithTypeArguments(node);
    case Kind::TypeParameter:
      return node->parent->kind == Kind::MappedType || node->parent->kind == Kind::InferType;
    case Kind::Identifier: {
      Node* parent = node->parent;
      if (isQualifiedName(parent) && parent->asQualifiedName()->right == node) {
        return isPartOfTypeNodeInParent(parent);
      }
      if (isPropertyAccessExpression(parent) && parent->asPropertyAccessExpression()->name() == node) {
        return isPartOfTypeNodeInParent(parent);
      }
      return isPartOfTypeNodeInParent(node);
    }
    case Kind::QualifiedName:
    case Kind::PropertyAccessExpression:
    case Kind::ThisKeyword:
      return isPartOfTypeNodeInParent(node);
    default:
      return false;
  }
}

bool isJSDocLinkLike(const Node* node) {
  return node->kind == Kind::JSDocLink || node->kind == Kind::JSDocLinkCode || node->kind == Kind::JSDocLinkPlain;
}

bool isJSDocTag(const Node* node) { return node->kind >= FirstJSDocTagNode && node->kind <= LastJSDocTagNode; }

bool isConstAssertion(Node* node) {
  switch (node->kind) {
    case Kind::AsExpression:
    case Kind::TypeAssertionExpression:
      return isConstTypeReference(node->type());
    default:
      return false;
  }
}

bool isConstTypeReference(Node* node) {
  return isTypeReferenceNode(node) && node->typeArguments().empty() &&
         isIdentifier(node->asTypeReferenceNode()->typeName) &&
         node->asTypeReferenceNode()->typeName->text() == "const";
}

bool isGlobalSourceFile(const Node* node) {
  return node->kind == Kind::SourceFile && !isExternalOrCommonJSModule(node->asSourceFile());
}

Node* getDeclarationOfKind(const Symbol* symbol, Kind kind) {
  for (Node* declaration : symbol->declarations()) {
    if (declaration->kind == kind) {
      return declaration;
    }
  }
  return nullptr;
}

Node* findConstructorDeclaration(Node* node) {
  for (Node* member : node->members()) {
    if (isConstructorDeclaration(member) && nodeIsPresent(member->body())) {
      return member;
    }
  }
  return nullptr;
}

Node* getFirstIdentifier(Node* node) {
  switch (node->kind) {
    case Kind::Identifier:
      return node;
    case Kind::QualifiedName:
      return getFirstIdentifier(node->asQualifiedName()->left);
    case Kind::PropertyAccessExpression:
      return getFirstIdentifier(node->asPropertyAccessExpression()->expression);
    default:
      core::fatal("Unhandled case in getFirstIdentifier");
  }
}

bool isThisInTypeQuery(Node* node) {
  if (!isThisIdentifier(node)) {
    return false;
  }
  while (isQualifiedName(node->parent) && node->parent->asQualifiedName()->left == node) {
    node = node->parent;
  }
  return node->parent->kind == Kind::TypeQuery;
}

bool isVariableLike(const Node* node) {
  switch (node->kind) {
    case Kind::BindingElement:
    case Kind::EnumMember:
    case Kind::Parameter:
    case Kind::PropertyAssignment:
    case Kind::PropertyDeclaration:
    case Kind::PropertySignature:
    case Kind::ShorthandPropertyAssignment:
    case Kind::VariableDeclaration:
      return true;
    default:
      return false;
  }
}

bool isVariableParameterOrProperty(const Node* node) {
  switch (node->kind) {
    case Kind::VariableDeclaration:
    case Kind::Parameter:
    case Kind::PropertySignature:
    case Kind::PropertyDeclaration:
      return true;
    default:
      return false;
  }
}

bool isValidTypeOnlyAliasUseSite(Node* useSite) {
  return core::hasFlag(useSite->flags, NodeFlags::Ambient | NodeFlags::JSDoc) || isPartOfTypeQuery(useSite) ||
         isIdentifierInNonEmittingHeritageClause(useSite) ||
         isPartOfPossiblyValidTypeOrAbstractComputedPropertyName(useSite) ||
         !(isExpressionNode(useSite) || isShorthandPropertyNameUseSite(useSite));
}

bool isRightSideOfQualifiedNameOrPropertyAccess(const Node* node) {
  const Node* parent = node->parent;
  switch (parent->kind) {
    case Kind::QualifiedName:
      return parent->asQualifiedName()->right == node;
    case Kind::PropertyAccessExpression:
      return parent->asPropertyAccessExpression()->name() == node;
    case Kind::MetaProperty:
      return parent->asMetaProperty()->name() == node;
    default:
      return false;
  }
}

Node* getContainingFunction(Node* node) {
  return findAncestor(node->parent, [](Node* n) { return isFunctionLike(n); });
}

namespace {

enum class AccessKind : int32_t {
  Read = 0,
  Write = 1,
  ReadWrite = 2,
};

AccessKind reverseAccessKind(AccessKind a) {
  switch (a) {
    case AccessKind::Read:
      return AccessKind::Write;
    case AccessKind::Write:
      return AccessKind::Read;
    case AccessKind::ReadWrite:
      return AccessKind::ReadWrite;
  }
  core::fatal("Unhandled case in reverseAccessKind");
}

AccessKind accessKind(Node* node) {
  Node* parent = node->parent;
  if (parent == nullptr) {
    return AccessKind::Read;
  }
  switch (parent->kind) {
    case Kind::ParenthesizedExpression:
      return accessKind(parent);
    case Kind::PrefixUnaryExpression: {
      Kind op = parent->asPrefixUnaryExpression()->operator_;
      if (op == Kind::PlusPlusToken || op == Kind::MinusMinusToken) {
        return AccessKind::ReadWrite;
      }
      return AccessKind::Read;
    }
    case Kind::PostfixUnaryExpression: {
      Kind op = parent->asPostfixUnaryExpression()->operator_;
      if (op == Kind::PlusPlusToken || op == Kind::MinusMinusToken) {
        return AccessKind::ReadWrite;
      }
      return AccessKind::Read;
    }
    case Kind::BinaryExpression: {
      BinaryExpression* bin = parent->asBinaryExpression();
      if (bin->left == node && isAssignmentOperator(bin->operatorToken->kind)) {
        return bin->operatorToken->kind == Kind::EqualsToken ? AccessKind::Write : AccessKind::ReadWrite;
      }
      return AccessKind::Read;
    }
    case Kind::PropertyAccessExpression:
      if (parent->asPropertyAccessExpression()->name() != node) {
        return AccessKind::Read;
      }
      return accessKind(parent);
    case Kind::PropertyAssignment: {
      AccessKind parentAccess = accessKind(parent->parent);
      if (node == parent->asPropertyAssignment()->name()) {
        return reverseAccessKind(parentAccess);
      }
      return parentAccess;
    }
    case Kind::ShorthandPropertyAssignment:
      if (node == parent->asShorthandPropertyAssignment()->objectAssignmentInitializer) {
        return AccessKind::Read;
      }
      return accessKind(parent->parent);
    case Kind::ArrayLiteralExpression:
      return accessKind(parent);
    case Kind::ForInStatement:
    case Kind::ForOfStatement:
      if (node == parent->asForInOrOfStatement()->initializer) {
        return AccessKind::Write;
      }
      return AccessKind::Read;
    default:
      return AccessKind::Read;
  }
}

bool isCommonJSContainingModuleKind(core::ModuleKind kind) {
  return kind == core::ModuleKind::CommonJS || (core::ModuleKind::Node16 <= kind && kind <= core::ModuleKind::NodeNext);
}

}  // namespace

bool isWriteOnlyAccess(Node* node) { return accessKind(node) == AccessKind::Write; }

bool isWriteAccess(Node* node) { return accessKind(node) != AccessKind::Read; }

bool isBlockScope(const Node* node, const Node* parentNode) {
  switch (node->kind) {
    case Kind::SourceFile:
    case Kind::CaseBlock:
    case Kind::CatchClause:
    case Kind::ModuleDeclaration:
    case Kind::ForStatement:
    case Kind::ForInStatement:
    case Kind::ForOfStatement:
    case Kind::Constructor:
    case Kind::MethodDeclaration:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::FunctionDeclaration:
    case Kind::FunctionExpression:
    case Kind::ArrowFunction:
    case Kind::PropertyDeclaration:
    case Kind::ClassStaticBlockDeclaration:
      return true;
    case Kind::Block:
      return !isFunctionLikeOrClassStaticBlockDeclaration(parentNode);
    default:
      return false;
  }
}

Node* getEnclosingBlockScopeContainer(Node* node) {
  return findAncestor(node->parent, [](Node* current) { return isBlockScope(current, current->parent); });
}

bool isAssertionExpression(const Node* node) {
  return node->kind == Kind::TypeAssertionExpression || node->kind == Kind::AsExpression;
}

bool isEffectiveExternalModule(const SourceFile* node, const core::CompilerOptions& compilerOptions) {
  return isExternalModule(node) || (isCommonJSContainingModuleKind(core::getEmitModuleKind(compilerOptions)) &&
                                    node->commonJSModuleIndicator != nullptr);
}

bool isPropertyAccessOrQualifiedName(const Node* node) {
  return node->kind == Kind::PropertyAccessExpression || node->kind == Kind::QualifiedName;
}

bool isLabelName(Node* node) { return isLabelOfLabeledStatement(node) || isJumpStatementTarget(node); }

bool isLabelOfLabeledStatement(Node* node) {
  if (!isIdentifier(node)) {
    return false;
  }
  if (!isLabeledStatement(node->parent)) {
    return false;
  }
  return node == node->parent->label();
}

bool isJumpStatementTarget(Node* node) {
  if (!isIdentifier(node)) {
    return false;
  }
  if (!isBreakOrContinueStatement(node->parent)) {
    return false;
  }
  return node == node->parent->label();
}

bool isBreakOrContinueStatement(const Node* node) {
  return node->kind == Kind::BreakStatement || node->kind == Kind::ContinueStatement;
}

bool isTypeOnlyImportDeclaration(Node* node) {
  switch (node->kind) {
    case Kind::ImportSpecifier:
      return node->isTypeOnly() || node->parent->parent->isTypeOnly();
    case Kind::NamespaceImport:
      return node->parent->isTypeOnly();
    case Kind::ImportClause:
    case Kind::ImportEqualsDeclaration:
      return node->isTypeOnly();
    default:
      return false;
  }
}

FunctionFlags getFunctionFlags(Node* node) {
  if (node == nullptr) {
    return FunctionFlags::Invalid;
  }
  BodyBase* data = node->bodyData();
  if (data == nullptr) {
    return FunctionFlags::Invalid;
  }
  FunctionFlags flags = FunctionFlags::Normal;
  switch (node->kind) {
    case Kind::FunctionDeclaration:
    case Kind::FunctionExpression:
    case Kind::MethodDeclaration:
      if (data->asteriskToken != nullptr) {
        flags |= FunctionFlags::Generator;
      }
      [[fallthrough]];
    case Kind::ArrowFunction:
      if (hasSyntacticModifier(node, ModifierFlags::Async)) {
        flags |= FunctionFlags::Async;
      }
      break;
    default:
      break;
  }
  if (data->body == nullptr) {
    flags |= FunctionFlags::Invalid;
  }
  return flags;
}

// ast.go
bool isLocalsContainer(Node* node) { return node->localsContainerData() != nullptr; }

// symbol.go
std::string_view symbolName(Symbol* symbol) {
  if (symbol->valueDeclaration() != nullptr && isPrivateIdentifierClassElementDeclaration(symbol->valueDeclaration())) {
    return symbol->valueDeclaration()->name()->text();
  }
  return symbol->name();
}

bool isCommaExpression(Node* node) {
  return node->kind == Kind::BinaryExpression && node->asBinaryExpression()->operatorToken->kind == Kind::CommaToken;
}

bool isCommaSequence(Node* node) { return isCommaExpression(node); }

bool isIterationStatement(const Node* node, bool lookInLabeledStatements) {
  switch (node->kind) {
    case Kind::ForStatement:
    case Kind::ForInStatement:
    case Kind::ForOfStatement:
    case Kind::DoStatement:
    case Kind::WhileStatement:
      return true;
    case Kind::LabeledStatement:
      return lookInLabeledStatements &&
             isIterationStatement(node->asLabeledStatement()->statement, lookInLabeledStatements);
    default:
      return false;
  }
}

bool isObjectLiteralElement(const Node* node) {
  switch (node->kind) {
    case Kind::PropertyAssignment:
    case Kind::ShorthandPropertyAssignment:
    case Kind::SpreadAssignment:
    case Kind::MethodDeclaration:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
      return true;
    default:
      return false;
  }
}

bool canHaveIllegalModifiers(const Node* node) {
  switch (node->kind) {
    case Kind::ClassStaticBlockDeclaration:
    case Kind::PropertyAssignment:
    case Kind::ShorthandPropertyAssignment:
    case Kind::MissingDeclaration:
    case Kind::NamespaceExportDeclaration:
      return true;
    default:
      return false;
  }
}

bool canHaveModifiers(const Node* node) {
  switch (node->kind) {
    case Kind::TypeParameter:
    case Kind::Parameter:
    case Kind::PropertySignature:
    case Kind::PropertyDeclaration:
    case Kind::MethodSignature:
    case Kind::MethodDeclaration:
    case Kind::Constructor:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::IndexSignature:
    case Kind::ConstructorType:
    case Kind::FunctionExpression:
    case Kind::ArrowFunction:
    case Kind::ClassExpression:
    case Kind::VariableStatement:
    case Kind::FunctionDeclaration:
    case Kind::ClassDeclaration:
    case Kind::InterfaceDeclaration:
    case Kind::TypeAliasDeclaration:
    case Kind::EnumDeclaration:
    case Kind::ModuleDeclaration:
    case Kind::ImportEqualsDeclaration:
    case Kind::ImportDeclaration:
    case Kind::JSImportDeclaration:
    case Kind::ExportAssignment:
    case Kind::ExportDeclaration:
      return true;
    default:
      return false;
  }
}

bool forEachReturnStatement(Node* body, core::FunctionRef<bool(Node*)> visitor) {
  auto traverse = [&](auto& self, Node* node) -> bool {
    if (node == nullptr) {
      return false;
    }
    switch (node->kind) {
      case Kind::ReturnStatement:
        return visitor(node);
      case Kind::CaseBlock:
      case Kind::Block:
      case Kind::IfStatement:
      case Kind::DoStatement:
      case Kind::WhileStatement:
      case Kind::ForStatement:
      case Kind::ForInStatement:
      case Kind::ForOfStatement:
      case Kind::WithStatement:
      case Kind::SwitchStatement:
      case Kind::CaseClause:
      case Kind::DefaultClause:
      case Kind::LabeledStatement:
      case Kind::TryStatement:
      case Kind::CatchClause:
        return node->forEachChild([&](Node* child) { return self(self, child); });
      default:
        return false;
    }
  };
  return traverse(traverse, body);
}

bool isThisParameter(Node* node) {
  return isParameterDeclaration(node) && node->name() != nullptr && isThisIdentifier(node->name());
}

Node* getClassLikeDeclarationOfSymbol(const Symbol* symbol) {
  for (Node* d : symbol->declarations()) {
    if (isClassLike(d)) {
      return d;
    }
  }
  return nullptr;
}

bool isTypeReferenceType(const Node* node) {
  return node->kind == Kind::TypeReference || node->kind == Kind::ExpressionWithTypeArguments;
}

Node* getThisParameter(Node* signature) {
  auto params = signature->parameters();
  if (!params.empty() && isThisParameter(params[0])) {
    return params[0];
  }
  return nullptr;
}

bool isJsxCallLike(const Node* node) {
  switch (node->kind) {
    case Kind::JsxOpeningElement:
    case Kind::JsxSelfClosingElement:
    case Kind::JsxOpeningFragment:
      return true;
    default:
      return false;
  }
}

bool isCallLikeOrFunctionLikeExpression(Node* node) {
  return isCallLikeExpression(node) || isFunctionExpressionOrArrowFunction(node);
}

Node* getInvokedExpression(Node* node) {
  switch (node->kind) {
    case Kind::TaggedTemplateExpression:
      return node->asTaggedTemplateExpression()->tag;
    case Kind::JsxOpeningElement:
    case Kind::JsxSelfClosingElement:
      return node->tagName();
    case Kind::BinaryExpression:
      return node->asBinaryExpression()->right;
    case Kind::JsxOpeningFragment:
      return node;
    default:
      return node->expression();
  }
}

int indexOfNode(std::span<Node* const> nodes, Node* node) {
  auto it = std::lower_bound(nodes.begin(), nodes.end(), node,
                             [](Node* a, Node* b) { return compareNodePositions(a, b) < 0; });
  if (it != nodes.end() && compareNodePositions(*it, node) == 0) {
    return static_cast<int>(it - nodes.begin());
  }
  return -1;
}

bool isCallOrNewExpression(const Node* node) {
  return node->kind == Kind::CallExpression || node->kind == Kind::NewExpression;
}

bool hasModifier(Node* node, ModifierFlags flags) { return core::hasFlag(node->modifierFlags(), flags); }

bool hasAbstractModifier(Node* node) { return hasSyntacticModifier(node, ModifierFlags::Abstract); }

bool isUnterminatedLiteral(Node* node) {
  switch (node->kind) {
    case Kind::NumericLiteral:
      return core::hasFlag(node->asNumericLiteral()->tokenFlags, TokenFlags::Unterminated);
    case Kind::BigIntLiteral:
      return core::hasFlag(node->asBigIntLiteral()->tokenFlags, TokenFlags::Unterminated);
    case Kind::StringLiteral:
      return core::hasFlag(node->asStringLiteral()->tokenFlags, TokenFlags::Unterminated);
    case Kind::RegularExpressionLiteral:
      return core::hasFlag(node->asRegularExpressionLiteral()->tokenFlags, TokenFlags::Unterminated);
    case Kind::NoSubstitutionTemplateLiteral:
      return core::hasFlag(node->asNoSubstitutionTemplateLiteral()->tokenFlags, TokenFlags::Unterminated) ||
             core::hasFlag(node->asNoSubstitutionTemplateLiteral()->templateFlags, TokenFlags::Unterminated);
    case Kind::TemplateHead:
      return core::hasFlag(node->asTemplateHead()->templateFlags, TokenFlags::Unterminated);
    case Kind::TemplateMiddle:
      return core::hasFlag(node->asTemplateMiddle()->templateFlags, TokenFlags::Unterminated);
    case Kind::TemplateTail:
      return core::hasFlag(node->asTemplateTail()->templateFlags, TokenFlags::Unterminated);
    default:
      return false;
  }
}

// Whether a class element is a static or instance property declaration with an initializer.
bool isInitializedProperty(Node* member) {
  return member->kind == Kind::PropertyDeclaration && member->initializer() != nullptr;
}

bool hasDecorators(Node* node) { return hasSyntacticModifier(node, ModifierFlags::Decorator); }

bool hasInferredType(Node* node) {
  switch (node->kind) {
    case Kind::Parameter:
    case Kind::PropertySignature:
    case Kind::PropertyDeclaration:
    case Kind::BindingElement:
    case Kind::PropertyAccessExpression:
    case Kind::ElementAccessExpression:
    case Kind::BinaryExpression:
    case Kind::CallExpression:
    case Kind::VariableDeclaration:
    case Kind::ExportAssignment:
    case Kind::PropertyAssignment:
    case Kind::ShorthandPropertyAssignment:
    case Kind::JSDocParameterTag:
    case Kind::JSDocPropertyTag:
      return true;
    default:
      return false;
  }
}

Node* getJSDocRoot(Node* node) {
  return findAncestor(node->parent, [](Node* n) { return n->kind == Kind::JSDoc; });
}

Node* getJSDocHost(Node* node) {
  Node* jsDoc = getJSDocRoot(node);
  if (jsDoc == nullptr) {
    return nullptr;
  }
  return jsDoc->parent;
}

Node* getNextJSDocCommentLocation(Node* node) {
  if (Node* parent = node->parent; parent != nullptr) {
    switch (parent->kind) {
      case Kind::PropertyAssignment:
      case Kind::ExportAssignment:
      case Kind::PropertyDeclaration:
      case Kind::VariableDeclaration:
      case Kind::SatisfiesExpression:
      case Kind::ReturnStatement:
      case Kind::VariableStatement:
      case Kind::ExpressionStatement:
        return parent;
      case Kind::VariableDeclarationList:
        if (parent->asVariableDeclarationList()->declarations->nodes[0] == node) {
          return parent;
        }
        break;
      default:
        break;
    }
  }
  return nullptr;
}

Node* getHostSignatureFromJSDoc(Node* node) {
  Node* host = getJSDocHost(node);
  if (host == nullptr) {
    return nullptr;
  }
  if (isPropertySignatureDeclaration(host) && host->type() != nullptr && isFunctionLike(host->type())) {
    return host->type();
  }
  if (isFunctionLike(host)) {
    return host;
  }
  return nullptr;
}

std::vector<Node*> getSemanticJsxChildren(std::span<Node* const> children) {
  std::vector<Node*> result;
  for (Node* child : children) {
    switch (child->kind) {
      case Kind::JsxExpression:
        if (child->expression() != nullptr) {
          result.push_back(child);
        }
        break;
      case Kind::JsxText:
        if (!child->asJsxText()->containsOnlyTriviaWhiteSpaces) {
          result.push_back(child);
        }
        break;
      default:
        result.push_back(child);
        break;
    }
  }
  return result;
}

// Returns true if the node kind has a comment property.
bool hasComment(Kind kind) {
  switch (kind) {
    case Kind::JSDoc:
    case Kind::JSDocUnknownTag:
    case Kind::JSDocAugmentsTag:
    case Kind::JSDocImplementsTag:
    case Kind::JSDocDeprecatedTag:
    case Kind::JSDocPublicTag:
    case Kind::JSDocPrivateTag:
    case Kind::JSDocProtectedTag:
    case Kind::JSDocReadonlyTag:
    case Kind::JSDocOverrideTag:
    case Kind::JSDocCallbackTag:
    case Kind::JSDocOverloadTag:
    case Kind::JSDocParameterTag:
    case Kind::JSDocPropertyTag:
    case Kind::JSDocReturnTag:
    case Kind::JSDocThisTag:
    case Kind::JSDocTypeTag:
    case Kind::JSDocTemplateTag:
    case Kind::JSDocTypedefTag:
    case Kind::JSDocSeeTag:
    case Kind::JSDocThrowsTag:
    case Kind::JSDocSatisfiesTag:
    case Kind::JSDocImportTag:
      return true;
    default:
      return false;
  }
}

Node* skipTypeParentheses(Node* node) {
  while (isParenthesizedTypeNode(node)) {
    node = node->type();
  }
  return node;
}

Node* getFirstConstructorWithBody(Node* node) {
  for (Node* member : node->members()) {
    if (isConstructorDeclaration(member) && nodeIsPresent(member->body())) {
      return member;
    }
  }
  return nullptr;
}

bool hasAmbientModifier(Node* node) { return hasSyntacticModifier(node, ModifierFlags::Ambient); }

bool nodeCanBeDecorated(bool useLegacyDecorators, Node* node, Node* parent, Node* grandparent) {
  // private names cannot be used with decorators yet
  if (useLegacyDecorators && node->name() != nullptr && isPrivateIdentifier(node->name())) {
    return false;
  }
  switch (node->kind) {
    case Kind::ClassDeclaration:
      // class declarations are valid targets
      return true;
    case Kind::ClassExpression:
      // class expressions are valid targets for native decorators
      return !useLegacyDecorators;
    case Kind::PropertyDeclaration:
      // property declarations are valid if their parent is a class declaration.
      return parent != nullptr &&
             ((useLegacyDecorators && isClassDeclaration(parent)) ||
              (!useLegacyDecorators && isClassLike(parent) && !hasAbstractModifier(node) && !hasAmbientModifier(node)));
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::MethodDeclaration:
      // if this method has a body and its parent is a class declaration, this is a valid target.
      return parent != nullptr && node->body() != nullptr &&
             ((useLegacyDecorators && isClassDeclaration(parent)) || (!useLegacyDecorators && isClassLike(parent)));
    case Kind::Parameter:
      // ParameterDeclaration decorator support for ES decorators must wait until it is standardized
      if (!useLegacyDecorators) {
        return false;
      }
      // if the parameter's parent has a body and its grandparent is a class declaration, this is a valid target.
      return parent != nullptr && parent->body() != nullptr &&
             (parent->kind == Kind::Constructor || parent->kind == Kind::MethodDeclaration ||
              parent->kind == Kind::SetAccessor) &&
             getThisParameter(parent) != node && grandparent != nullptr && grandparent->kind == Kind::ClassDeclaration;
    default:
      return false;
  }
}

bool classOrConstructorParameterIsDecorated(bool useLegacyDecorators, Node* node) {
  if (nodeIsDecorated(useLegacyDecorators, node, nullptr, nullptr)) {
    return true;
  }
  Node* constructor = getFirstConstructorWithBody(node);
  return constructor != nullptr && childIsDecorated(useLegacyDecorators, constructor, node);
}

bool classElementOrClassElementParameterIsDecorated(bool useLegacyDecorators, Node* node, Node* parent) {
  NodeList* parameters = nullptr;
  if (isAccessor(node)) {
    AllAccessorDeclarations decls = getAllAccessorDeclarations(parent->members(), node);
    Node* firstAccessorWithDecorators = nullptr;
    if (hasDecorators(decls.firstAccessor)) {
      firstAccessorWithDecorators = decls.firstAccessor;
    } else if (decls.secondAccessor != nullptr && hasDecorators(decls.secondAccessor)) {
      firstAccessorWithDecorators = decls.secondAccessor;
    }
    if (firstAccessorWithDecorators == nullptr || node != firstAccessorWithDecorators) {
      return false;
    }
    if (decls.setAccessor != nullptr) {
      parameters = decls.setAccessor->parameterList();
    }
  } else if (isMethodDeclaration(node)) {
    parameters = node->parameterList();
  }
  if (nodeIsDecorated(useLegacyDecorators, node, parent, nullptr)) {
    return true;
  }
  if (parameters != nullptr) {
    for (Node* parameter : parameters->nodes) {
      if (isThisParameter(parameter)) {
        continue;
      }
      if (nodeIsDecorated(useLegacyDecorators, parameter, node, parent)) {
        return true;
      }
    }
  }
  return false;
}

bool nodeIsDecorated(bool useLegacyDecorators, Node* node, Node* parent, Node* grandparent) {
  return hasDecorators(node) && nodeCanBeDecorated(useLegacyDecorators, node, parent, grandparent);
}

bool nodeOrChildIsDecorated(bool useLegacyDecorators, Node* node, Node* parent, Node* grandparent) {
  return nodeIsDecorated(useLegacyDecorators, node, parent, grandparent) ||
         childIsDecorated(useLegacyDecorators, node, parent);
}

bool childIsDecorated(bool useLegacyDecorators, Node* node, Node* parent) {
  switch (node->kind) {
    case Kind::ClassDeclaration:
    case Kind::ClassExpression:
      return std::ranges::any_of(node->members(),
                                 [&](Node* m) { return nodeOrChildIsDecorated(useLegacyDecorators, m, node, parent); });
    case Kind::MethodDeclaration:
    case Kind::SetAccessor:
    case Kind::Constructor:
      return std::ranges::any_of(node->parameters(),
                                 [&](Node* p) { return nodeIsDecorated(useLegacyDecorators, p, node, parent); });
    default:
      return false;
  }
}

AllAccessorDeclarations getAllAccessorDeclarationsForDeclaration(Node* accessor,
                                                                 std::span<Node* const> declarationsOfSymbol) {
  Kind otherKind = Kind::Unknown;
  if (accessor->kind == Kind::SetAccessor) {
    otherKind = Kind::GetAccessor;
  } else if (accessor->kind == Kind::GetAccessor) {
    otherKind = Kind::SetAccessor;
  } else {
    TSPP_ASSERT(false, "unexpected accessor kind");
  }
  Node* otherAccessor = nullptr;
  for (Node* d : declarationsOfSymbol) {
    if (d->kind == otherKind) {
      otherAccessor = d;
      break;
    }
  }
  AllAccessorDeclarations result;
  if (otherAccessor != nullptr && otherAccessor->pos() < accessor->pos()) {
    result.firstAccessor = otherAccessor;
    result.secondAccessor = accessor;
  } else {
    result.firstAccessor = accessor;
    result.secondAccessor = otherAccessor;
  }
  if (accessor->kind == Kind::SetAccessor) {
    result.setAccessor = accessor;
    result.getAccessor = otherAccessor;
  } else {
    result.getAccessor = accessor;
    result.setAccessor = otherAccessor;
  }
  return result;
}

AllAccessorDeclarations getAllAccessorDeclarations(std::span<Node* const> parentDeclarations, Node* accessor) {
  if (hasDynamicName(accessor)) {
    // Dynamic names can only be matched up by the checker's symbol lookup, so the result holds just this accessor.
    std::array<Node*, 1> self{accessor};
    return getAllAccessorDeclarationsForDeclaration(accessor, self);
  }
  std::string accessorName = getPropertyNameForPropertyNameNode(accessor->name());
  bool accessorStatic = isStatic(accessor);
  std::vector<Node*> matches;
  for (Node* member : parentDeclarations) {
    if (!isAccessor(member) || isStatic(member) != accessorStatic) {
      continue;
    }
    if (getPropertyNameForPropertyNameNode(member->name()) == accessorName) {
      matches.push_back(member);
    }
  }
  return getAllAccessorDeclarationsForDeclaration(accessor, matches);
}

Node* getRestParameterElementType(Node* node) {
  if (node == nullptr) {
    return node;
  }
  if (node->kind == Kind::ArrayType) {
    return node->asArrayTypeNode()->elementType;
  }
  if (node->kind == Kind::TypeReference && node->asTypeReferenceNode()->typeArguments != nullptr) {
    auto nodes = node->asTypeReferenceNode()->typeArguments->nodes;
    return nodes.empty() ? nullptr : nodes[0];
  }
  return nullptr;
}

bool isExpandoPropertyDeclaration(Node* node) { return node != nullptr && isBinaryExpression(node); }

bool isSuperProperty(Node* node) {
  return (node->kind == Kind::PropertyAccessExpression || node->kind == Kind::ElementAccessExpression) &&
         node->expression()->kind == Kind::SuperKeyword;
}

// Whether node is a potential source of an assigned name for a class, function or arrow function.
bool isNamedEvaluationSource(Node* node) {
  switch (node->kind) {
    case Kind::PropertyAssignment:
      return !isProtoSetter(node->name());
    case Kind::ShorthandPropertyAssignment:
      return node->asShorthandPropertyAssignment()->objectAssignmentInitializer != nullptr;
    case Kind::VariableDeclaration:
      return isIdentifier(node->name()) && node->initializer() != nullptr;
    case Kind::Parameter:
      return isIdentifier(node->name()) && node->initializer() != nullptr &&
             node->asParameterDeclaration()->dotDotDotToken == nullptr;
    case Kind::BindingElement:
      return isIdentifier(node->name()) && node->initializer() != nullptr &&
             node->asBindingElement()->dotDotDotToken == nullptr;
    case Kind::PropertyDeclaration:
      return node->initializer() != nullptr;
    case Kind::BinaryExpression:
      switch (node->asBinaryExpression()->operatorToken->kind) {
        case Kind::EqualsToken:
        case Kind::AmpersandAmpersandEqualsToken:
        case Kind::BarBarEqualsToken:
        case Kind::QuestionQuestionEqualsToken:
          return isIdentifier(node->asBinaryExpression()->left);
        default:
          break;
      }
      break;
    case Kind::ExportAssignment:
      return true;
    default:
      break;
  }
  return false;
}

bool isProtoSetter(Node* node) { return (isIdentifier(node) || isStringLiteral(node)) && node->text() == "__proto__"; }

Node* walkUpBindingElementsAndPatterns(Node* binding) {
  Node* node = binding->parent;
  while (node != nullptr && node->parent != nullptr && isBindingElement(node->parent)) {
    node = node->parent->parent;
  }
  return node != nullptr ? node->parent : nullptr;
}

bool isLiteralImportTypeNode(const Node* node) {
  return isImportTypeNode(node) && isLiteralTypeNode(node->asImportTypeNode()->argument) &&
         isStringLiteral(node->asImportTypeNode()->argument->asLiteralTypeNode()->literal);
}

bool isImportOrExportSpecifier(const Node* node) { return isImportSpecifier(node) || isExportSpecifier(node); }

bool isModuleWithStringLiteralName(Node* node) {
  return isModuleDeclaration(node) && node->name() != nullptr && node->name()->kind == Kind::StringLiteral;
}

bool hasImportAttributes(const Node* node) {
  switch (node->kind) {
    case Kind::ImportDeclaration:
    case Kind::JSImportDeclaration:
    case Kind::ExportDeclaration:
    case Kind::ImportType:
      return true;
    default:
      return false;
  }
}

Node* getImportAttributes(Node* node) {
  switch (node->kind) {
    case Kind::ImportDeclaration:
    case Kind::JSImportDeclaration:
      return node->asImportDeclaration()->attributes;
    case Kind::ExportDeclaration:
      return node->asExportDeclaration()->attributes;
    case Kind::ImportType:
      return node->asImportTypeNode()->attributes;
    default:
      core::fatal("Unhandled case in getImportAttributes");
  }
}

bool isInternalModuleImportEqualsDeclaration(Node* node) {
  return isImportEqualsDeclaration(node) &&
         node->asImportEqualsDeclaration()->moduleReference->kind != Kind::ExternalModuleReference;
}

bool isExternalModuleImportEqualsDeclaration(Node* node) {
  return isImportEqualsDeclaration(node) &&
         node->asImportEqualsDeclaration()->moduleReference->kind == Kind::ExternalModuleReference;
}

Node* getExternalModuleImportEqualsDeclarationExpression(Node* node) {
  TSPP_ASSERT(isExternalModuleImportEqualsDeclaration(node), "expected external module import equals declaration");
  return node->asImportEqualsDeclaration()->moduleReference->expression();
}

Node* getNamespaceDeclarationNode(Node* node) {
  switch (node->kind) {
    case Kind::ImportDeclaration:
    case Kind::JSImportDeclaration: {
      Node* importClause = node->asImportDeclaration()->importClause;
      if (importClause != nullptr && importClause->asImportClause()->namedBindings != nullptr &&
          isNamespaceImport(importClause->asImportClause()->namedBindings)) {
        return importClause->asImportClause()->namedBindings;
      }
      return nullptr;
    }
    case Kind::ImportEqualsDeclaration:
      return node;
    case Kind::ExportDeclaration: {
      Node* exportClause = node->asExportDeclaration()->exportClause;
      if (exportClause != nullptr && isNamespaceExport(exportClause)) {
        return exportClause;
      }
      return nullptr;
    }
    default:
      core::fatal("Unhandled case in getNamespaceDeclarationNode");
  }
}

bool isAliasSymbolDeclaration(Node* node) {
  switch (node->kind) {
    case Kind::ImportEqualsDeclaration:
    case Kind::NamespaceExportDeclaration:
    case Kind::NamespaceImport:
    case Kind::NamespaceExport:
    case Kind::ImportSpecifier:
    case Kind::ExportSpecifier:
      return true;
    case Kind::ImportClause:
      return node->asImportClause()->name() != nullptr;
    case Kind::ExportAssignment:
      return expressionIsAlias(node->expression());
    case Kind::VariableDeclaration:
    case Kind::BindingElement:
      return isVariableDeclarationInitializedToRequire(node);
    case Kind::BinaryExpression: {
      JSDeclarationKind dk = getAssignmentDeclarationKind(node);
      return (dk == JSDeclarationKind::ModuleExports || dk == JSDeclarationKind::ExportsProperty) &&
             expressionIsAlias(node->asBinaryExpression()->right);
    }
    default:
      return false;
  }
}

bool isParseTreeNode(const Node* node) { return !core::hasFlag(node->flags, NodeFlags::Synthesized); }

bool isTypeOnlyExportDeclaration(Node* node) {
  switch (node->kind) {
    case Kind::ExportSpecifier:
      return node->asExportSpecifier()->isTypeOnly || (node->parent != nullptr && node->parent->parent != nullptr &&
                                                       node->parent->parent->asExportDeclaration()->isTypeOnly);
    case Kind::ExportDeclaration: {
      auto* d = node->asExportDeclaration();
      return d->isTypeOnly && d->moduleSpecifier != nullptr && d->exportClause == nullptr;
    }
    case Kind::NamespaceExport:
      return node->parent != nullptr && node->parent->asExportDeclaration()->isTypeOnly;
    default:
      return false;
  }
}

bool isTypeOnlyImportOrExportDeclaration(Node* node) {
  return isTypeOnlyImportDeclaration(node) || isTypeOnlyExportDeclaration(node);
}

std::string getPropertyNameForPropertyNameNode(Node* name) {
  switch (name->kind) {
    case Kind::Identifier:
    case Kind::PrivateIdentifier:
    case Kind::StringLiteral:
    case Kind::NoSubstitutionTemplateLiteral:
    case Kind::NumericLiteral:
    case Kind::BigIntLiteral:
    case Kind::JsxNamespacedName:
      return std::string(name->text());
    case Kind::ComputedPropertyName: {
      Node* nameExpression = name->expression();
      if (isStringOrNumericLiteralLike(nameExpression)) {
        return std::string(nameExpression->text());
      }
      if (isSignedNumericLiteral(nameExpression)) {
        std::string text(nameExpression->asPrefixUnaryExpression()->operand->text());
        if (nameExpression->asPrefixUnaryExpression()->operator_ == Kind::MinusToken) {
          text = "-" + text;
        }
        return text;
      }
      return std::string(internalSymbolNameMissing);
    }
    default:
      break;
  }
  core::fatal("Unhandled case in getPropertyNameForPropertyNameNode");
}

bool isPartOfTypeOnlyImportOrExportDeclaration(Node* node) {
  return findAncestor(node, [](Node* n) { return isTypeOnlyImportOrExportDeclaration(n); }) != nullptr;
}

bool isEmittableImport(Node* node) {
  switch (node->kind) {
    case Kind::ImportDeclaration: {
      Node* clause = node->asImportDeclaration()->importClause;
      return clause != nullptr && clause->asImportClause()->phaseModifier != Kind::TypeKeyword;
    }
    case Kind::ExportDeclaration:
      return !node->asExportDeclaration()->isTypeOnly;
    case Kind::ImportEqualsDeclaration:
      return !node->asImportEqualsDeclaration()->isTypeOnly;
    case Kind::CallExpression:
      return isImportCall(node);
    default:
      return false;
  }
}

bool isResolutionModeOverrideHost(const Node* node) {
  if (node == nullptr) {
    return false;
  }
  switch (node->kind) {
    case Kind::ImportType:
    case Kind::ExportDeclaration:
    case Kind::ImportDeclaration:
    case Kind::JSImportDeclaration:
      return true;
    default:
      return false;
  }
}

bool hasResolutionModeOverride(Node* node) {
  if (node == nullptr) {
    return false;
  }
  Node* attributes = nullptr;
  switch (node->kind) {
    case Kind::ImportType:
      attributes = node->asImportTypeNode()->attributes;
      break;
    case Kind::ImportDeclaration:
    case Kind::JSImportDeclaration:
      attributes = node->asImportDeclaration()->attributes;
      break;
    case Kind::ExportDeclaration:
      attributes = node->asExportDeclaration()->attributes;
      break;
    default:
      break;
  }
  return attributes != nullptr && getResolutionModeOverride(attributes).has_value();
}

bool isStringTextContainingNode(const Node* node) {
  return node->kind == Kind::StringLiteral || isTemplateLiteralKind(node->kind);
}

bool isTemplateLiteralKind(Kind kind) { return FirstTemplateToken <= kind && kind <= LastTemplateToken; }

bool isTemplateLiteralToken(const Node* node) { return isTemplateLiteralKind(node->kind); }

bool isExternalModuleAugmentation(Node* node) { return isAmbientModule(node) && isModuleAugmentationExternal(node); }

Node* getNonAugmentationDeclaration(const Symbol* symbol) {
  for (Node* d : symbol->declarations()) {
    if (!isExternalModuleAugmentation(d) && !isGlobalScopeAugmentation(d)) {
      return d;
    }
  }
  return nullptr;
}

SourceFile* getSourceFileOfModule(const Symbol* module) {
  Node* declaration = module->valueDeclaration();
  if (declaration == nullptr) {
    declaration = getNonAugmentationDeclaration(module);
  }
  return declaration == nullptr ? nullptr : getSourceFileOfNode(declaration);
}

bool isImportOrImportEqualsDeclaration(const Node* node) {
  return isImportDeclaration(node) || isImportEqualsDeclaration(node);
}

bool isPrimitiveLiteralValue(Node* node, bool includeBigInt) {
  switch (node->kind) {
    case Kind::TrueKeyword:
    case Kind::FalseKeyword:
    case Kind::NumericLiteral:
    case Kind::StringLiteral:
    case Kind::NoSubstitutionTemplateLiteral:
      return true;
    case Kind::BigIntLiteral:
      return includeBigInt;
    case Kind::PrefixUnaryExpression: {
      auto* prefix = node->asPrefixUnaryExpression();
      if (prefix->operator_ == Kind::MinusToken) {
        return isNumericLiteral(prefix->operand) || (includeBigInt && isBigIntLiteral(prefix->operand));
      }
      if (prefix->operator_ == Kind::PlusToken) {
        return isNumericLiteral(prefix->operand);
      }
      return false;
    }
    default:
      return false;
  }
}

bool isImportDeclarationOrJSImportDeclaration(const Node* node) {
  return node != nullptr && (node->kind == Kind::ImportDeclaration || node->kind == Kind::JSImportDeclaration);
}

bool isInfinityOrNaNString(std::string_view name) { return name == "Infinity" || name == "-Infinity" || name == "NaN"; }

Node* getLeftmostAccessExpression(Node* expr) {
  while (isAccessExpression(expr)) {
    expr = expr->expression();
  }
  return expr;
}

bool isVariableDeclarationInitializedToBareOrAccessedRequire(Node* node) {
  return isVariableDeclarationInitializedWithRequireHelper(node, true /*allowAccessedRequire*/);
}

Node* getModuleSpecifierOfBareOrAccessedRequire(Node* node) {
  if (isVariableDeclarationInitializedWithRequireHelper(node, false /*allowAccessedRequire*/)) {
    return node->initializer()->asCallExpression()->arguments->nodes[0];
  }
  if (isVariableDeclarationInitializedWithRequireHelper(node, true /*allowAccessedRequire*/)) {
    Node* leftmost = getLeftmostAccessExpression(node->initializer());
    if (isRequireCall(leftmost, true /*requireStringLiteralLikeArgument*/)) {
      return leftmost->asCallExpression()->arguments->nodes[0];
    }
  }
  return nullptr;
}

Node* getClassExtendsHeritageElement(Node* node) {
  std::span<Node* const> heritageElements = getHeritageElements(node, Kind::ExtendsKeyword);
  if (!heritageElements.empty()) {
    return heritageElements[0];
  }
  return nullptr;
}

bool isJSDocSingleCommentNodeList(NodeList* nodeList) {
  if (nodeList == nullptr || nodeList->nodes.empty()) {
    return false;
  }
  Node* parent = nodeList->nodes[0]->parent;
  if (parent == nullptr) {
    return false;
  }
  return isJSDocSingleCommentNode(parent) && nodeList == parent->commentList();
}

// See `isJSDocSingleCommentNode`.
bool isJSDocSingleCommentNodeComment(Node* node) {
  if (node == nullptr || node->parent == nullptr) {
    return false;
  }
  return isJSDocSingleCommentNode(node->parent) && node == node->parent->commentList()->nodes[0];
}

// In Strada, if a JSDoc node has a single comment, that comment is represented as a string property as a
// simplification, and therefore that comment is not visited by `forEachChild`.
bool isJSDocSingleCommentNode(Node* node) {
  return hasComment(node->kind) && node->commentList() != nullptr && node->commentList()->nodes.size() == 1;
}

bool isPrototypeAccess(Node* node) {
  if (isBindableStaticAccessExpression(node, false /*excludeThisKeyword*/)) {
    if (Node* name = getElementOrPropertyAccessName(node); name != nullptr) {
      return name->text() == "prototype";
    }
  }
  return false;
}

}  // namespace tspp::ast

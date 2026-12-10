// Port of tsc/internal/ls/utilities.go: the functions hover, signature help and inlay hints use.

#include <algorithm>
#include <memory>
#include <string_view>

#include "ast/ast.hpp"
#include "ast/utilities.hpp"
#include "astnav/tokens.hpp"
#include "ls/languageservice.hpp"
#include "scanner/scanner.hpp"

namespace tspp::ls {

using ast::Kind;
using ast::Node;

bool isInString(ast::SourceFile* sourceFile, int32_t position, Node* previousToken) {
  if (previousToken != nullptr && ast::isStringTextContainingNode(previousToken)) {
    int32_t start = astnav::getStartOfNode(previousToken, sourceFile, false /*includeJSDoc*/);
    int32_t end = previousToken->end();

    // To be "in" one of these literals, the position has to be:
    //   1. entirely within the token text.
    //   2. at the end position of an unterminated token.
    //   3. at the end of a regular expression (due to trailing flags like '/foo/g').
    if (start < position && position < end) {
      return true;
    }

    if (position == end) {
      return ast::isUnterminatedLiteral(previousToken);
    }
  }
  return false;
}

std::optional<ast::CommentRange> isInComment(ast::SourceFile* file, int32_t position, Node* tokenAtPosition) {
  return getRangeOfEnclosingComment(file, position, astnav::findPrecedingToken(file, position), tokenAtPosition);
}

// Get info for an expression like `f <` that may be the start of type arguments.
std::optional<PossibleTypeArgumentInfo> getPossibleTypeArgumentsInfo(Node* tokenIn, ast::SourceFile* sourceFile) {
  // This is a rare case, but one that saves on a _lot_ of work if true - if the source file has _no_ `<` character,
  // then there obviously can't be any type arguments - no expensive brace-matching backwards scanning required
  if (sourceFile->text.rfind('<') == std::string_view::npos) {
    return std::nullopt;
  }

  Node* token = tokenIn;
  // This function determines if the node could be a type argument position. When editing, it is common to have an
  // incomplete type argument list (e.g. missing ">"), so the tree can have any shape depending on the tokens before
  // the current node. Instead, scanning for an identifier followed by a "<" before current node will typically give
  // us better results than inspecting the tree. Note that we also balance out the already provided type arguments,
  // arrays, object literals while doing so.
  int remainingLessThanTokens = 0;
  int nTypeArguments = 0;
  while (token != nullptr) {
    switch (token->kind) {
      case Kind::LessThanToken:
        // Found the beginning of the generic argument expression
        token = astnav::findPrecedingToken(sourceFile, token->pos());
        if (token != nullptr && token->kind == Kind::QuestionDotToken) {
          token = astnav::findPrecedingToken(sourceFile, token->pos());
        }
        if (token == nullptr || !ast::isIdentifier(token)) {
          return std::nullopt;
        }
        if (remainingLessThanTokens == 0) {
          if (ast::isDeclarationName(token)) {
            return std::nullopt;
          }
          return PossibleTypeArgumentInfo{.called = token, .nTypeArguments = nTypeArguments};
        }
        remainingLessThanTokens--;
        break;
      case Kind::GreaterThanGreaterThanGreaterThanToken:
        remainingLessThanTokens += 3;
        break;
      case Kind::GreaterThanGreaterThanToken:
        remainingLessThanTokens += 2;
        break;
      case Kind::GreaterThanToken:
        remainingLessThanTokens++;
        break;
      case Kind::CloseBraceToken:
        // This can be object type, skip until we find the matching open brace token
        token = findPrecedingMatchingToken(token, Kind::OpenBraceToken, sourceFile);
        if (token == nullptr) {
          return std::nullopt;
        }
        break;
      case Kind::CloseParenToken:
        token = findPrecedingMatchingToken(token, Kind::OpenParenToken, sourceFile);
        if (token == nullptr) {
          return std::nullopt;
        }
        break;
      case Kind::CloseBracketToken:
        token = findPrecedingMatchingToken(token, Kind::OpenBracketToken, sourceFile);
        if (token == nullptr) {
          return std::nullopt;
        }
        break;
      case Kind::CommaToken:
        // Valid tokens in a type name. Skip.
        nTypeArguments++;
        break;
      case Kind::EqualsGreaterThanToken:
      case Kind::Identifier:
      case Kind::StringLiteral:
      case Kind::NumericLiteral:
      case Kind::BigIntLiteral:
      case Kind::TrueKeyword:
      case Kind::FalseKeyword:
      case Kind::TypeOfKeyword:
      case Kind::ExtendsKeyword:
      case Kind::KeyOfKeyword:
      case Kind::DotToken:
      case Kind::BarToken:
      case Kind::QuestionToken:
      case Kind::ColonToken:
        // do nothing
        break;
      default:
        if (!ast::isTypeNode(token)) {
          // Invalid token in type
          return std::nullopt;
        }
        break;
    }
    token = astnav::findPrecedingToken(sourceFile, token->pos());
  }
  return std::nullopt;
}

bool isNamespaceReference(Node* node) {
  return isQualifiedNameNamespaceReference(node) || isPropertyAccessNamespaceReference(node);
}

bool isQualifiedNameNamespaceReference(Node* node) {
  Node* root = node;
  bool isLastClause = true;
  if (root->parent->kind == Kind::QualifiedName) {
    while (root->parent != nullptr && root->parent->kind == Kind::QualifiedName) {
      root = root->parent;
    }

    isLastClause = root->asQualifiedName()->right == node;
  }

  return root->parent->kind == Kind::TypeReference && !isLastClause;
}

bool isPropertyAccessNamespaceReference(Node* node) {
  Node* root = node;
  bool isLastClause = true;
  if (root->parent->kind == Kind::PropertyAccessExpression) {
    while (root->parent != nullptr && root->parent->kind == Kind::PropertyAccessExpression) {
      root = root->parent;
    }

    isLastClause = root->name() == node;
  }

  if (!isLastClause && root->parent->kind == Kind::ExpressionWithTypeArguments &&
      root->parent->parent->kind == Kind::HeritageClause) {
    Node* decl = root->parent->parent->parent;
    return (decl->kind == Kind::ClassDeclaration &&
            root->parent->parent->asHeritageClause()->token == Kind::ImplementsKeyword) ||
           (decl->kind == Kind::InterfaceDeclaration &&
            root->parent->parent->asHeritageClause()->token == Kind::ExtendsKeyword);
  }

  return false;
}

bool isTypeReference(Node* node) {
  if (ast::isRightSideOfQualifiedNameOrPropertyAccess(node)) {
    node = node->parent;
  }

  switch (node->kind) {
    case Kind::ThisKeyword:
      return !ast::isExpressionNode(node);
    case Kind::ThisType:
      return true;
    default:
      break;
  }

  switch (node->parent->kind) {
    case Kind::TypeReference:
      return true;
    case Kind::ImportType:
      return !node->parent->asImportTypeNode()->isTypeOf;
    case Kind::ExpressionWithTypeArguments:
      return ast::isPartOfTypeNode(node->parent);
    default:
      return false;
  }
}

bool isInRightSideOfInternalImportEqualsDeclaration(Node* node) {
  if (node->parent == nullptr) {
    return false;
  }
  while (node->parent->kind == Kind::QualifiedName) {
    node = node->parent;
  }

  return ast::isInternalModuleImportEqualsDeclaration(node->parent) &&
         node->parent->asImportEqualsDeclaration()->moduleReference == node;
}

core::TextRange createRangeFromNode(Node* node, ast::SourceFile* file) {
  return core::TextRange(scanner::getTokenPosOfNode(node, file, false /*includeJSDoc*/), node->end());
}

Node* getContainerNode(Node* node) {
  for (Node* parent = node->parent; parent != nullptr; parent = parent->parent) {
    switch (parent->kind) {
      case Kind::SourceFile:
      case Kind::MethodDeclaration:
      case Kind::MethodSignature:
      case Kind::FunctionDeclaration:
      case Kind::FunctionExpression:
      case Kind::GetAccessor:
      case Kind::SetAccessor:
      case Kind::ClassDeclaration:
      case Kind::InterfaceDeclaration:
      case Kind::EnumDeclaration:
      case Kind::ModuleDeclaration:
        return parent;
      default:
        break;
    }
  }
  return nullptr;
}

Node* getAdjustedLocation(Node* node, bool forRename, ast::SourceFile* sourceFile) {
  Node* parent = node->parent;
  // /**/<modifier> [|name|] ...
  // /**/<modifier> <class|interface|type|enum|module|namespace|function|get|set> [|name|] ...
  // /**/<class|interface|type|enum|module|namespace|function|get|set> [|name|] ...
  // /**/import [|name|] = ...
  //
  // NOTE: If the node is a modifier, we don't adjust its location if it is the `default` modifier as that is handled
  // specially by `getSymbolAtLocation`.
  auto isModifier = [&](Node* n) {
    if (ast::isModifier(n) && (forRename || n->kind != Kind::DefaultKeyword)) {
      if (!ast::canHaveModifiers(parent)) {
        return false;
      }
      std::span<Node* const> modifiers = parent->modifierNodes();
      return std::ranges::find(modifiers, n) != modifiers.end();
    }
    switch (n->kind) {
      case Kind::ClassKeyword:
        return ast::isClassDeclaration(parent) || ast::isClassExpression(n);
      case Kind::FunctionKeyword:
        return ast::isFunctionDeclaration(parent) || ast::isFunctionExpression(n);
      case Kind::InterfaceKeyword:
        return ast::isInterfaceDeclaration(parent);
      case Kind::EnumKeyword:
        return ast::isEnumDeclaration(parent);
      case Kind::TypeKeyword:
        return ast::isTypeAliasDeclaration(parent);
      case Kind::NamespaceKeyword:
      case Kind::ModuleKeyword:
        return ast::isModuleDeclaration(parent);
      case Kind::ImportKeyword:
        return ast::isImportEqualsDeclaration(parent);
      case Kind::GetKeyword:
        return ast::isGetAccessorDeclaration(parent);
      case Kind::SetKeyword:
        return ast::isSetAccessorDeclaration(parent);
      default:
        return false;
    }
  };
  if (isModifier(node)) {
    if (sourceFile == nullptr) {
      sourceFile = ast::getSourceFileOfNode(node);
    }
    if (Node* location = getAdjustedLocationForDeclaration(parent, forRename, sourceFile); location != nullptr) {
      return location;
    }
  }

  // /**/<var|let|const> [|name|] ...
  if ((node->kind == Kind::VarKeyword || node->kind == Kind::ConstKeyword || node->kind == Kind::LetKeyword) &&
      ast::isVariableDeclarationList(parent) && parent->asVariableDeclarationList()->declarations->nodes.size() == 1) {
    Node* declaration = parent->asVariableDeclarationList()->declarations->nodes[0];
    if (ast::isIdentifier(declaration->name())) {
      return declaration->name();
    }
  }

  if (node->kind == Kind::TypeKeyword) {
    // import /**/type [|name|] from ...;
    // import /**/type { [|name|] } from ...;
    // import /**/type { propertyName as [|name|] } from ...;
    // import /**/type ... from "[|module|]";
    if (ast::isImportClause(parent) && parent->isTypeOnly()) {
      if (Node* location = getAdjustedLocationForImportDeclaration(parent->parent, forRename); location != nullptr) {
        return location;
      }
    }
    // export /**/type { [|name|] } from ...;
    // export /**/type { propertyName as [|name|] } from ...;
    // export /**/type * from "[|module|]";
    // export /**/type * as ... from "[|module|]";
    if (ast::isExportDeclaration(parent) && parent->isTypeOnly()) {
      if (Node* location = getAdjustedLocationForExportDeclaration(parent, forRename); location != nullptr) {
        return location;
      }
    }
  }

  // import { propertyName /**/as [|name|] } ...
  // import * /**/as [|name|] ...
  // export { propertyName /**/as [|name|] } ...
  // export * /**/as [|name|] ...
  if (node->kind == Kind::AsKeyword) {
    if ((parent->kind == Kind::ImportSpecifier && parent->propertyName() != nullptr) ||
        (parent->kind == Kind::ExportSpecifier && parent->propertyName() != nullptr) ||
        parent->kind == Kind::NamespaceImport || parent->kind == Kind::NamespaceExport) {
      return parent->name();
    }
    if (parent->kind == Kind::ExportDeclaration) {
      if (Node* exportClause = parent->asExportDeclaration()->exportClause;
          exportClause != nullptr && exportClause->kind == Kind::NamespaceExport) {
        return exportClause->name();
      }
    }
  }

  // /**/import [|name|] from ...;
  // /**/import { [|name|] } from ...;
  // /**/import { propertyName as [|name|] } from ...;
  // /**/import ... from "[|module|]";
  // /**/import "[|module|]";
  if (node->kind == Kind::ImportKeyword && parent->kind == Kind::ImportDeclaration) {
    if (Node* location = getAdjustedLocationForImportDeclaration(parent, forRename); location != nullptr) {
      return location;
    }
  }

  if (node->kind == Kind::ExportKeyword) {
    // /**/export { [|name|] } ...;
    // /**/export { propertyName as [|name|] } ...;
    // /**/export * from "[|module|]";
    // /**/export * as ... from "[|module|]";
    if (parent->kind == Kind::ExportDeclaration) {
      if (Node* location = getAdjustedLocationForExportDeclaration(parent, forRename); location != nullptr) {
        return location;
      }
    }
    // NOTE: We don't adjust the location of the `default` keyword as that is handled specially by
    // `getSymbolAtLocation`.
    // /**/export default [|name|];
    // /**/export = [|name|];
    if (parent->kind == Kind::ExportAssignment) {
      return ast::skipOuterExpressions(parent->expression(), ast::OuterExpressionKinds::All);
    }
  }
  // import name = /**/require("[|module|]");
  if (node->kind == Kind::RequireKeyword && parent->kind == Kind::ExternalModuleReference) {
    return parent->expression();
  }
  // import ... /**/from "[|module|]";
  // export ... /**/from "[|module|]";
  if (node->kind == Kind::FromKeyword) {
    if ((parent->kind == Kind::ImportDeclaration || parent->kind == Kind::ExportDeclaration) &&
        parent->moduleSpecifier() != nullptr) {
      return parent->moduleSpecifier();
    }
  }
  // class ... /**/extends [|name|] ...
  // class ... /**/implements [|name|] ...
  // class ... /**/implements name1, name2 ...
  // interface ... /**/extends [|name|] ...
  // interface ... /**/extends name1, name2 ...
  if ((node->kind == Kind::ExtendsKeyword || node->kind == Kind::ImplementsKeyword) &&
      parent->kind == Kind::HeritageClause && parent->asHeritageClause()->token == node->kind) {
    auto getAdjustedLocationForHeritageClause = [](ast::HeritageClause* clause) -> Node* {
      // /**/extends [|name|]
      // /**/implements [|name|]
      if (clause->types->nodes.size() == 1) {
        return ast::getHeritageClauseElementName(clause->types->nodes[0]);
      }

      // fall through `getAdjustedLocation`
      //    /**/extends name1, name2 ...
      //    /**/implements name1, name2 ...
      return nullptr;
    };

    if (Node* location = getAdjustedLocationForHeritageClause(parent->asHeritageClause()); location != nullptr) {
      return location;
    }
  }
  if (node->kind == Kind::ExtendsKeyword) {
    // ... <T /**/extends [|U|]> ...
    if (parent->kind == Kind::TypeParameter) {
      if (Node* constraint = parent->asTypeParameterDeclaration()->constraint;
          constraint != nullptr && constraint->kind == Kind::TypeReference) {
        return constraint->asTypeReferenceNode()->typeName;
      }
    }
    // ... T /**/extends [|U|] ? ...
    if (parent->kind == Kind::ConditionalType) {
      if (Node* extendsType = parent->asConditionalTypeNode()->extendsType;
          extendsType != nullptr && extendsType->kind == Kind::TypeReference) {
        return extendsType->asTypeReferenceNode()->typeName;
      }
    }
  }
  // ... T extends /**/infer [|U|] ? ...
  if (node->kind == Kind::InferKeyword && parent->kind == Kind::InferType) {
    return parent->asInferTypeNode()->typeParameter->name();
  }
  // { [ [|K|] /**/in keyof T]: ... }
  if (node->kind == Kind::InKeyword && parent->kind == Kind::TypeParameter &&
      parent->parent->kind == Kind::MappedType) {
    return parent->name();
  }
  // /**/keyof [|T|]
  if (node->kind == Kind::KeyOfKeyword && parent->kind == Kind::TypeOperator &&
      parent->asTypeOperatorNode()->operator_ == Kind::KeyOfKeyword) {
    if (Node* parentType = parent->type(); parentType != nullptr && parentType->kind == Kind::TypeReference) {
      return parentType->asTypeReferenceNode()->typeName;
    }
  }
  // /**/readonly [|name|][]
  if (node->kind == Kind::ReadonlyKeyword && parent->kind == Kind::TypeOperator &&
      parent->asTypeOperatorNode()->operator_ == Kind::ReadonlyKeyword) {
    if (Node* parentType = parent->type(); parentType != nullptr && parentType->kind == Kind::ArrayType &&
                                           parentType->asArrayTypeNode()->elementType->kind == Kind::TypeReference) {
      return parentType->asArrayTypeNode()->elementType->asTypeReferenceNode()->typeName;
    }
  }

  if (!forRename) {
    // /**/new [|name|]
    // /**/void [|name|]
    // /**/void obj.[|name|]
    // /**/typeof [|name|]
    // /**/typeof obj.[|name|]
    // /**/await [|name|]
    // /**/await obj.[|name|]
    // /**/yield [|name|]
    // /**/yield obj.[|name|]
    // /**/delete obj.[|name|]
    if ((node->kind == Kind::NewKeyword && parent->kind == Kind::NewExpression) ||
        (node->kind == Kind::VoidKeyword && parent->kind == Kind::VoidExpression) ||
        (node->kind == Kind::TypeOfKeyword && parent->kind == Kind::TypeOfExpression) ||
        (node->kind == Kind::AwaitKeyword && parent->kind == Kind::AwaitExpression) ||
        (node->kind == Kind::YieldKeyword && parent->kind == Kind::YieldExpression) ||
        (node->kind == Kind::DeleteKeyword && parent->kind == Kind::DeleteExpression)) {
      if (Node* expr = parent->expression(); expr != nullptr) {
        return ast::skipOuterExpressions(expr, ast::OuterExpressionKinds::All);
      }
    }

    // left /**/in [|name|]
    // left /**/instanceof [|name|]
    if ((node->kind == Kind::InKeyword || node->kind == Kind::InstanceOfKeyword) &&
        parent->kind == Kind::BinaryExpression && parent->asBinaryExpression()->operatorToken == node) {
      return ast::skipOuterExpressions(parent->asBinaryExpression()->right, ast::OuterExpressionKinds::All);
    }

    // left /**/as [|name|]
    if (node->kind == Kind::AsKeyword && parent->kind == Kind::AsExpression) {
      if (Node* asExprType = parent->type(); asExprType != nullptr && asExprType->kind == Kind::TypeReference) {
        return asExprType->asTypeReferenceNode()->typeName;
      }
    }

    // for (... /**/in [|name|])
    // for (... /**/of [|name|])
    if ((node->kind == Kind::InKeyword && parent->kind == Kind::ForInStatement) ||
        (node->kind == Kind::OfKeyword && parent->kind == Kind::ForOfStatement)) {
      return ast::skipOuterExpressions(parent->expression(), ast::OuterExpressionKinds::All);
    }
  }

  return node;
}

Node* getAdjustedLocationForDeclaration(Node* node, bool forRename, ast::SourceFile* sourceFile) {
  if (node->name() != nullptr) {
    return node->name();
  }
  if (forRename) {
    return nullptr;
  }
  switch (node->kind) {
    case Kind::ClassDeclaration:
    case Kind::FunctionDeclaration:
      // for class and function declarations, use the `default` modifier when the declaration is unnamed.
      for (Node* modifier : node->modifierNodes()) {
        if (modifier->kind == Kind::DefaultKeyword) {
          return modifier;
        }
      }
      return nullptr;
    case Kind::ClassExpression:
      // for class expressions, use the `class` keyword when the class is unnamed
      return astnav::findChildOfKind(node, Kind::ClassKeyword, sourceFile);
    case Kind::FunctionExpression:
      // for function expressions, use the `function` keyword when the function is unnamed
      return astnav::findChildOfKind(node, Kind::FunctionKeyword, sourceFile);
    case Kind::Constructor:
      return node;
    default:
      return nullptr;
  }
}

Node* getAdjustedLocationForImportDeclaration(Node* node, bool forRename) {
  ast::ImportDeclaration* decl = node->asImportDeclaration();
  if (decl->importClause != nullptr) {
    if (Node* name = decl->importClause->name(); name != nullptr) {
      if (decl->importClause->asImportClause()->namedBindings != nullptr) {
        // do not adjust if we have both a name and named bindings
        return nullptr;
      }
      // /**/import [|name|] from ...;
      // import /**/type [|name|] from ...;
      return decl->importClause->name();
    }

    // /**/import { [|name|] } from ...;
    // /**/import { propertyName as [|name|] } from ...;
    // /**/import * as [|name|] from ...;
    // import /**/type { [|name|] } from ...;
    // import /**/type { propertyName as [|name|] } from ...;
    // import /**/type * as [|name|] from ...;
    if (Node* namedBindings = decl->importClause->asImportClause()->namedBindings; namedBindings != nullptr) {
      switch (namedBindings->kind) {
        case Kind::NamedImports: {
          // do nothing if there is more than one binding
          std::span<Node* const> elements = namedBindings->elements();
          if (elements.size() != 1) {
            return nullptr;
          }
          return elements[0]->name();
        }
        case Kind::NamespaceImport:
          return namedBindings->name();
        default:
          break;
      }
    }
  }
  if (!forRename) {
    // /**/import "[|module|]";
    // /**/import ... from "[|module|]";
    // import /**/type ... from "[|module|]";
    return decl->moduleSpecifier;
  }
  return nullptr;
}

Node* getAdjustedLocationForExportDeclaration(Node* node, bool forRename) {
  ast::ExportDeclaration* decl = node->asExportDeclaration();
  if (decl->exportClause != nullptr) {
    // /**/export { [|name|] } ...
    // /**/export { propertyName as [|name|] } ...
    // /**/export * as [|name|] ...
    // export /**/type { [|name|] } from ...
    // export /**/type { propertyName as [|name|] } from ...
    // export /**/type * as [|name|] ...
    switch (decl->exportClause->kind) {
      case Kind::NamedExports: {
        // do nothing if there is more than one binding
        std::span<Node* const> elements = decl->exportClause->elements();
        if (elements.size() != 1) {
          return nullptr;
        }
        return elements[0]->name();
      }
      case Kind::NamespaceExport:
        return decl->exportClause->name();
      default:
        break;
    }
  }
  if (!forRename) {
    // /**/export * from "[|module|]";
    // export /**/type * from "[|module|]";
    return decl->moduleSpecifier;
  }
  return nullptr;
}

ast::SemanticMeaning getMeaningFromLocation(Node* node) {
  using ast::SemanticMeaning;
  node = getAdjustedLocation(ast::getReparsedNodeForNode(node), false /*forRename*/, nullptr);
  Node* parent = node->parent;
  if (ast::isSourceFile(node)) {
    return SemanticMeaning::Value;
  }
  if (parent->kind == Kind::ExportAssignment || parent->kind == Kind::ExportSpecifier ||
      parent->kind == Kind::ExternalModuleReference || parent->kind == Kind::ImportSpecifier ||
      parent->kind == Kind::ImportClause || (parent->kind == Kind::ImportEqualsDeclaration && node == parent->name())) {
    return SemanticMeaning::All;
  }
  if (isInRightSideOfInternalImportEqualsDeclaration(node)) {
    //     import a = |b|; // Namespace
    //     import a = |b.c|; // Value, type, namespace
    //     import a = |b.c|.d; // Namespace
    Node* name = node;
    if (node->kind != Kind::QualifiedName) {
      name = node->parent->kind == Kind::QualifiedName && node->parent->asQualifiedName()->right == node ? node->parent
                                                                                                         : nullptr;
    }
    if (name != nullptr && name->parent->kind == Kind::ImportEqualsDeclaration) {
      return SemanticMeaning::All;
    }
    return SemanticMeaning::Namespace;
  }
  if (ast::isDeclarationName(node)) {
    return getMeaningFromDeclaration(parent);
  }
  if (ast::isEntityName(node) && ast::isJSDocNameReferenceContext(node)) {
    return SemanticMeaning::All;
  }
  if (isTypeReference(node)) {
    return SemanticMeaning::Type;
  }
  if (isNamespaceReference(node)) {
    return SemanticMeaning::Namespace;
  }
  if (ast::isTypeParameterDeclaration(parent)) {
    return SemanticMeaning::Type;
  }
  if (ast::isLiteralTypeNode(parent)) {
    // This might be T["name"], which is actually referencing a property and not a type. So allow both meanings.
    return SemanticMeaning::Type | SemanticMeaning::Value;
  }
  return SemanticMeaning::Value;
}

ast::SemanticMeaning getMeaningFromDeclaration(Node* node) {
  using ast::SemanticMeaning;
  switch (node->kind) {
    case Kind::VariableDeclaration:
    case Kind::Parameter:
    case Kind::BindingElement:
    case Kind::PropertyDeclaration:
    case Kind::PropertySignature:
    case Kind::PropertyAssignment:
    case Kind::ShorthandPropertyAssignment:
    case Kind::MethodDeclaration:
    case Kind::MethodSignature:
    case Kind::Constructor:
    case Kind::GetAccessor:
    case Kind::SetAccessor:
    case Kind::FunctionDeclaration:
    case Kind::FunctionExpression:
    case Kind::ArrowFunction:
    case Kind::CatchClause:
    case Kind::JsxAttribute:
      return SemanticMeaning::Value;

    case Kind::TypeParameter:
    case Kind::InterfaceDeclaration:
    case Kind::TypeAliasDeclaration:
    case Kind::JSTypeAliasDeclaration:
    case Kind::TypeLiteral:
      return SemanticMeaning::Type;

    case Kind::EnumMember:
    case Kind::ClassDeclaration:
      return SemanticMeaning::Value | SemanticMeaning::Type;

    case Kind::ModuleDeclaration:
      if (ast::isAmbientModule(node)) {
        return SemanticMeaning::Namespace | SemanticMeaning::Value;
      }
      if (ast::getModuleInstanceState(node) == ast::ModuleInstanceState::Instantiated) {
        return SemanticMeaning::Namespace | SemanticMeaning::Value;
      }
      return SemanticMeaning::Namespace;

    case Kind::EnumDeclaration:
    case Kind::NamedImports:
    case Kind::ImportSpecifier:
    case Kind::ImportEqualsDeclaration:
    case Kind::ImportDeclaration:
    case Kind::JSImportDeclaration:
    case Kind::ExportAssignment:
    case Kind::ExportDeclaration:
      return SemanticMeaning::All;

    // An external module can be a Value
    case Kind::SourceFile:
      return SemanticMeaning::Namespace | SemanticMeaning::Value;

    default:
      return SemanticMeaning::All;
  }
}

bool rangeContainsRange(core::TextRange r1, core::TextRange r2) {
  return startEndContainsRange(r1.pos(), r1.end(), r2);
}

bool startEndContainsRange(int32_t start, int32_t end, core::TextRange textRange) {
  return start <= textRange.pos() && end >= textRange.end();
}

std::vector<checker::Signature*> getPossibleGenericSignatures(Node* called, int typeArgumentCount,
                                                              checker::Checker* c) {
  checker::Type* typeAtLocation = c->getTypeAtLocation(called);
  if (ast::isOptionalChain(called->parent)) {
    typeAtLocation =
        removeOptionality(typeAtLocation, ast::isOptionalChainRoot(called->parent), true /*isOptionalChain*/, c);
  }
  std::span<checker::Signature* const> signatures =
      ast::isNewExpression(called->parent) ? c->getSignaturesOfType(typeAtLocation, checker::SignatureKind::Construct)
                                           : c->getSignaturesOfType(typeAtLocation, checker::SignatureKind::Call);
  std::vector<checker::Signature*> result;
  for (checker::Signature* s : signatures) {
    std::span<checker::Type* const> typeParams = c->signatureTypeParameters(s);
    if (!typeParams.empty() && static_cast<int>(typeParams.size()) >= typeArgumentCount) {
      result.push_back(s);
    }
  }
  return result;
}

checker::Type* removeOptionality(checker::Type* t, bool isOptionalExpression, bool isOptionalChain,
                                 checker::Checker* c) {
  if (isOptionalExpression) {
    return c->getNonNullableType(t);
  }
  if (isOptionalChain) {
    return c->getNonOptionalType(t);
  }
  return t;
}

bool isNoSubstitutionTemplateLiteral(Node* node) { return node->kind == Kind::NoSubstitutionTemplateLiteral; }

bool isTaggedTemplateExpression(Node* node) { return node->kind == Kind::TaggedTemplateExpression; }

bool isInsideTemplateLiteral(Node* node, int32_t position, ast::SourceFile* sourceFile) {
  return ast::isTemplateLiteralKind(node->kind) &&
         ((scanner::getTokenPosOfNode(node, sourceFile, false) < position && position < node->end()) ||
          (ast::isUnterminatedLiteral(node) && position == node->end()));
}

// Pseudo-literals
bool isTemplateHead(Node* node) { return node->kind == Kind::TemplateHead; }

bool isTemplateTail(Node* node) { return node->kind == Kind::TemplateTail; }

Node* findPrecedingMatchingToken(Node* token, Kind matchingTokenKind, ast::SourceFile* sourceFile) {
  std::string_view closeTokenText = scanner::tokenToString(token->kind);
  std::string_view matchingTokenText = scanner::tokenToString(matchingTokenKind);
  // Text-scan based fast path - can be bamboozled by comments and other trivia, but often provides a good, fast
  // approximation without too much extra work in the cases where it fails.
  std::string_view precedingText = sourceFile->text.substr(0, token->pos());
  size_t bestGuessIndex = precedingText.rfind(matchingTokenText);
  if (bestGuessIndex == std::string_view::npos) {
    return nullptr;  // if the token text doesn't appear in the file, there can't be a match - super fast bail
  }
  // we can only use the textual result directly if we didn't have to count any close tokens within the range
  size_t lastClose = precedingText.rfind(closeTokenText);
  if (lastClose == std::string_view::npos || lastClose < bestGuessIndex) {
    Node* nodeAtGuess = astnav::findPrecedingToken(sourceFile, static_cast<int32_t>(bestGuessIndex) + 1);
    if (nodeAtGuess != nullptr && nodeAtGuess->kind == matchingTokenKind) {
      return nodeAtGuess;
    }
  }
  Kind tokenKind = token->kind;
  int remainingMatchingTokens = 0;
  while (true) {
    Node* preceding = astnav::findPrecedingToken(sourceFile, token->pos());
    if (preceding == nullptr) {
      return nullptr;
    }
    token = preceding;
    if (token->kind == matchingTokenKind) {
      if (remainingMatchingTokens == 0) {
        return token;
      }
      remainingMatchingTokens--;
    } else if (token->kind == tokenKind) {
      remainingMatchingTokens++;
    }
  }
}

ast::NodeList* findContainingList(Node* node, ast::SourceFile* file) {
  // The node might be a list element (nonsynthetic) or a comma (synthetic). Either way, it will be parented by the
  // container of the SyntaxList, not the SyntaxList itself.
  ast::NodeList* list = nullptr;
  auto visitNode = [](Node* n, ast::NodeVisitor&) { return n; };
  auto visitNodes = [&](ast::NodeList* nodes, ast::NodeVisitor&) {
    if (nodes != nullptr && rangeContainsRange(nodes->loc, node->loc)) {
      list = nodes;
    }
    return nodes;
  };
  astnav::visitEachChildAndJSDoc(node->parent, file, visitNode, visitNodes);
  return list;
}

std::vector<ast::CommentRange> getLeadingCommentRangesOfNode(Node* node, ast::SourceFile* file) {
  std::vector<ast::CommentRange> ranges;
  if (node->kind == Kind::JsxText) {
    return ranges;
  }
  scanner::getLeadingCommentRanges(file->text, node->pos(), [&](const ast::CommentRange& r) {
    ranges.push_back(r);
    return true;
  });
  return ranges;
}

// Equivalent to Strada's `node.getChildren()` for non-JSDoc nodes.
std::vector<Node*> getChildrenFromNonJSDocNode(Node* node, ast::SourceFile* sourceFile) {
  std::vector<Node*> childNodes;
  node->forEachChild([&](Node* child) {
    childNodes.push_back(child);
    return false;
  });

  // If the node has no children, don't scan for tokens. This prevents creating tokens for leaf nodes' own text.
  if (childNodes.empty()) {
    return {};
  }

  std::vector<Node*> children;
  int32_t pos = node->pos();
  for (Node* child : childNodes) {
    std::unique_ptr<scanner::Scanner> s = scanner::getScannerForSourceFile(sourceFile, pos);
    while (pos < child->pos()) {
      Kind token = s->token();
      int32_t tokenFullStart = s->tokenFullStart();
      int32_t tokenEnd = s->tokenEnd();
      children.push_back(sourceFile->getOrCreateToken(token, tokenFullStart, tokenEnd, node, s->tokenFlags()));
      pos = tokenEnd;
      s->scan();
    }
    children.push_back(child);
    pos = child->end();
  }
  std::unique_ptr<scanner::Scanner> s = scanner::getScannerForSourceFile(sourceFile, pos);
  while (pos < node->end()) {
    Kind token = s->token();
    int32_t tokenFullStart = s->tokenFullStart();
    int32_t tokenEnd = s->tokenEnd();
    children.push_back(sourceFile->getOrCreateToken(token, tokenFullStart, tokenEnd, node, s->tokenFlags()));
    pos = tokenEnd;
    s->scan();
  }
  return children;
}

// Returns the containing object literal property declaration given a possible name node, e.g. "a" in x = { "a": 1 }
Node* getContainingObjectLiteralElement(Node* node) {
  Node* element = getContainingObjectLiteralElementWorker(node);
  if (element != nullptr &&
      (ast::isObjectLiteralExpression(element->parent) || ast::isJsxAttributes(element->parent))) {
    return element;
  }
  return nullptr;
}

Node* getContainingObjectLiteralElementWorker(Node* node) {
  switch (node->kind) {
    case Kind::StringLiteral:
    case Kind::NoSubstitutionTemplateLiteral:
    case Kind::NumericLiteral:
      if (node->parent->kind == Kind::ComputedPropertyName) {
        if (isObjectLiteralOrJsxElement(node->parent->parent)) {
          return node->parent->parent;
        }
        return nullptr;
      }
      [[fallthrough]];
    case Kind::Identifier:
    case Kind::JsxNamespacedName:
      if (isObjectLiteralOrJsxElement(node->parent) &&
          (node->parent->parent->kind == Kind::ObjectLiteralExpression ||
           node->parent->parent->kind == Kind::JsxAttributes) &&
          node->parent->name() == node) {
        return node->parent;
      }
      break;
    default:
      break;
  }
  return nullptr;
}

bool isObjectLiteralOrJsxElement(Node* node) {
  return ast::isObjectLiteralElement(node) || ast::isJsxAttribute(node) || ast::isJsxSpreadAttribute(node);
}

}  // namespace tspp::ls

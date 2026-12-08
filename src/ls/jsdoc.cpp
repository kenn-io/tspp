// Port of tsc/internal/ls/jsdoc.go: finding the JSDoc that documents a declaration, which hover and signature help
// show. GetSymbolDocumentationComment, GetSymbolJSDocTags and the tag text helpers serve other requests and are not
// ported.

#include "ast/ast.hpp"
#include "ast/utilities.hpp"
#include "ls/languageservice.hpp"

namespace tspp::ls {

using ast::Node;

Node* getJSDoc(Node* node) {
  std::span<Node* const> jsdoc = node->jsDoc(nullptr);
  return jsdoc.empty() ? nullptr : jsdoc.back();
}

Node* getJSDocOrTag(checker::Checker* c, Node* node, ankerl::unordered_dense::set<ast::Symbol*>& seenSymbols) {
  if (node == nullptr) {
    return nullptr;
  }
  if (Node* jsdoc = getJSDoc(node); jsdoc != nullptr) {
    return jsdoc;
  }
  if (ast::isParameterDeclaration(node)) {
    Node* name = node->name();
    if (ast::isBindingPattern(name)) {
      // For binding patterns, match JSDoc @param tags by position rather than by name
      return getJSDocParameterTagByPosition(c, node);
    }
    return getMatchingJSDocTag(c, node->parent, name->text(), isMatchingParameterTag, seenSymbols);
  }
  if (ast::isTypeParameterDeclaration(node)) {
    return getMatchingJSDocTag(c, node->parent, node->name()->text(), isMatchingTemplateTag, seenSymbols);
  }
  if (ast::isVariableDeclaration(node) && ast::isVariableDeclarationList(node->parent) &&
      !node->parent->asVariableDeclarationList()->declarations->nodes.empty() &&
      node->parent->asVariableDeclarationList()->declarations->nodes[0] == node) {
    return getJSDocOrTag(c, node->parent->parent, seenSymbols);
  }
  if ((ast::isFunctionExpressionOrArrowFunction(node) || ast::isClassExpression(node)) &&
      (ast::isVariableDeclaration(node->parent) || ast::isPropertyDeclaration(node->parent) ||
       ast::isPropertyAssignment(node->parent)) &&
      node->parent->initializer() == node) {
    return getJSDocOrTag(c, node->parent, seenSymbols);
  }
  if (ast::isBindingElement(node) && ast::isObjectBindingPattern(node->parent)) {
    if (Node* name = node->propertyNameOrName(); ast::isIdentifier(name)) {
      if (checker::Type* objectType = c->getTypeAtLocation(node->parent); objectType != nullptr) {
        if (ast::Symbol* prop = c->getPropertyOfType(objectType, name->text()); prop != nullptr) {
          for (Node* d : prop->declarations()) {
            if (Node* jsdoc = getJSDoc(d); jsdoc != nullptr) {
              return jsdoc;
            }
          }
        }
      }
    }
  }
  if (ast::Symbol* symbol = ast::nodeSymbol(node); symbol != nullptr && node->parent != nullptr) {
    if (ast::isFunctionDeclaration(node) || ast::isMethodDeclaration(node) || ast::isMethodSignatureDeclaration(node) ||
        ast::isConstructorDeclaration(node) || ast::isConstructSignatureDeclaration(node)) {
      Node* firstSignature = nullptr;
      for (Node* d : symbol->declarations()) {
        if (ast::isFunctionLike(d)) {
          firstSignature = d;
          break;
        }
      }
      if (firstSignature != nullptr && node != firstSignature) {
        if (Node* jsDoc = getJSDocOrTag(c, firstSignature, seenSymbols); jsDoc != nullptr) {
          return jsDoc;
        }
      }
    }
    if (ast::isClassOrInterfaceLike(node->parent)) {
      bool isStatic = ast::hasStaticModifier(node);
      checker::Type* classType = c->getDeclaredTypeOfSymbol(ast::nodeSymbol(node->parent));
      if (isStatic) {
        // For static members, use the checker's base constructor type resolution. This correctly handles
        // intersection constructor types from mixins (e.g., typeof MixinClass & T) by preserving the full
        // intersection.
        checker::Type* staticBaseType = c->getApparentType(c->getBaseConstructorTypeOfClass(classType));
        if (ast::Symbol* prop = c->getPropertyOfType(staticBaseType, symbol->name());
            prop != nullptr && prop->valueDeclaration() != nullptr && seenSymbols.insert(prop).second) {
          if (Node* jsDoc = getJSDocOrTag(c, prop->valueDeclaration(), seenSymbols); jsDoc != nullptr) {
            return jsDoc;
          }
        }
      } else {
        for (checker::Type* baseType : c->getBaseTypes(classType)) {
          if (ast::Symbol* prop = c->getPropertyOfType(baseType, symbol->name());
              prop != nullptr && prop->valueDeclaration() != nullptr && seenSymbols.insert(prop).second) {
            if (Node* jsDoc = getJSDocOrTag(c, prop->valueDeclaration(), seenSymbols); jsDoc != nullptr) {
              return jsDoc;
            }
          }
        }
      }
    }
  }
  return nullptr;
}

Node* getMatchingJSDocTag(checker::Checker* c, Node* node, std::string_view name,
                          bool (*match)(Node*, std::string_view),
                          ankerl::unordered_dense::set<ast::Symbol*>& seenSymbols) {
  if (Node* jsdoc = getJSDocOrTag(c, node, seenSymbols); jsdoc != nullptr && jsdoc->kind == ast::Kind::JSDoc) {
    if (ast::NodeList* tags = jsdoc->asJSDoc()->tags; tags != nullptr) {
      for (Node* tag : tags->nodes) {
        if (match(tag, name)) {
          return tag;
        }
      }
    }
  }
  return nullptr;
}

// Finds a JSDoc @param tag for a binding pattern parameter by position. Since binding patterns don't have a simple
// name, we match the @param tag at the same index as the parameter.
Node* getJSDocParameterTagByPosition(checker::Checker* c, Node* param) {
  Node* parent = param->parent;
  if (parent == nullptr) {
    return nullptr;
  }

  // Find the parameter's index in the parent's parameters list
  std::span<Node* const> params = parent->parameters();
  int paramIndex = -1;
  for (size_t i = 0; i < params.size(); i++) {
    if (params[i] == param) {
      paramIndex = static_cast<int>(i);
      break;
    }
  }
  if (paramIndex < 0) {
    return nullptr;
  }

  // Get the JSDoc for the parent function/method
  ankerl::unordered_dense::set<ast::Symbol*> seenSymbols;
  Node* jsdoc = getJSDocOrTag(c, parent, seenSymbols);
  if (jsdoc == nullptr || jsdoc->kind != ast::Kind::JSDoc) {
    return nullptr;
  }

  // Collect all @param tags in order
  ast::NodeList* tags = jsdoc->asJSDoc()->tags;
  if (tags == nullptr) {
    return nullptr;
  }

  int paramTagIndex = 0;
  for (Node* tag : tags->nodes) {
    if (tag->kind == ast::Kind::JSDocParameterTag) {
      if (paramTagIndex == paramIndex) {
        return tag;
      }
      paramTagIndex++;
    }
  }
  return nullptr;
}

bool isMatchingParameterTag(Node* tag, std::string_view name) {
  return tag->kind == ast::Kind::JSDocParameterTag && isNodeWithName(tag, name);
}

bool isMatchingTemplateTag(Node* tag, std::string_view name) {
  if (tag->kind != ast::Kind::JSDocTemplateTag) {
    return false;
  }
  return std::ranges::any_of(tag->typeParameters(), [&](Node* tp) { return isNodeWithName(tp, name); });
}

bool isNodeWithName(Node* node, std::string_view name) {
  Node* nodeName = node->name();
  return ast::isIdentifier(nodeName) && nodeName->text() == name;
}

}  // namespace tspp::ls

// Port of tsc/internal/ls/definition.go: getDeclarationsFromLocation, which hover's documentation links use.
// Go-to-definition itself is not ported.

#include "ast/ast.hpp"
#include "ast/utilities.hpp"
#include "ls/languageservice.hpp"

namespace tspp::ls {

using ast::Kind;
using ast::Node;

Node* getDeclarationNameForKeyword(Node* node) {
  if (node->kind >= ast::FirstKeyword && node->kind <= ast::LastKeyword) {
    if (ast::isVariableDeclarationList(node->parent)) {
      std::span<Node* const> declarations = node->parent->asVariableDeclarationList()->declarations->nodes;
      if (!declarations.empty() && declarations[0]->name() != nullptr) {
        return declarations[0]->name();
      }
    } else if (node->parent->declarationData() != nullptr && node->parent->name() != nullptr &&
               node->pos() < node->parent->name()->pos()) {
      return node->parent->name();
    }
  }
  return node;
}

std::vector<Node*> getDeclarationsFromLocation(checker::Checker* c, Node* node) {
  if (ast::isIdentifier(node) && ast::isShorthandPropertyAssignment(node->parent)) {
    // Because name in short-hand property assignment has two different meanings: property name and property value,
    // using go-to-definition at such position should go to the variable declaration of the property value rather
    // than go to the declaration of the property name (in this case stay at the same position). However, if
    // go-to-definition is performed at the location of property access, we would like to go to definition of the
    // property in the short-hand assignment. This case and others are handled by the following code. and the
    // contextual type's property declarations
    ast::Symbol* shorthandSymbol = c->getResolvedSymbol(node);
    std::vector<Node*> declarations;
    if (shorthandSymbol != nullptr) {
      declarations.assign(shorthandSymbol->declarations().begin(), shorthandSymbol->declarations().end());
    }
    std::vector<Node*> contextualDeclarations = getDeclarationsFromObjectLiteralElement(c, node);
    declarations.insert(declarations.end(), contextualDeclarations.begin(), contextualDeclarations.end());
    return declarations;
  }

  if (ast::isPropertyName(node) && ast::isBindingElement(node->parent) &&
      ast::isObjectBindingPattern(node->parent->parent)) {
    // If the node is the name of a BindingElement within an ObjectBindingPattern instead of just returning the
    // declaration of the symbol (which is itself), we should try to get to the original type of the
    // ObjectBindingPattern and return the property declaration for the referenced property.
    ast::BindingElement* bindingEl = node->parent->asBindingElement();
    Node* propertyNameOrName = bindingEl->propertyName != nullptr ? bindingEl->propertyName : node->parent->name();
    if (bindingEl->dotDotDotToken == nullptr && node == propertyNameOrName) {
      std::string name;
      if (ast::tryGetTextOfPropertyName(node, name)) {
        checker::Type* t = c->getTypeAtLocation(node->parent->parent);
        std::vector<checker::Type*> types{t};
        if (t->isUnion()) {
          types.assign(t->types().begin(), t->types().end());
        }
        std::vector<Node*> result;
        for (checker::Type* unionType : types) {
          if (ast::Symbol* prop = c->getPropertyOfType(unionType, name); prop != nullptr) {
            result.insert(result.end(), prop->declarations().begin(), prop->declarations().end());
          }
        }
        return result;
      }
    }
  }

  node = getDeclarationNameForKeyword(node);
  if (ast::Symbol* symbol = c->getSymbolAtLocation(node); symbol != nullptr) {
    if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Class) &&
        !core::hasFlag(symbol->flags(), ast::SymbolFlags::Function | ast::SymbolFlags::Variable) &&
        node->kind == Kind::ConstructorKeyword) {
      if (ast::Symbol* constructor = symbol->members()->get(ast::internalSymbolNameConstructor);
          constructor != nullptr) {
        symbol = constructor;
      }
    }
    if (core::hasFlag(symbol->flags(), ast::SymbolFlags::Alias)) {
      if (auto [resolved, ok] = c->resolveAliasExported(symbol); ok) {
        symbol = resolved;
      }
    }
    std::vector<Node*> objectLiteralElementDeclarations = getDeclarationsFromObjectLiteralElement(c, node);
    if (!objectLiteralElementDeclarations.empty()) {
      return objectLiteralElementDeclarations;
    }
    if (!symbol->declarations().empty()) {
      return std::vector<Node*>(symbol->declarations().begin(), symbol->declarations().end());
    }
  }
  if (std::vector<Node*> indexInfos = c->getIndexSignaturesAtLocation(node); !indexInfos.empty()) {
    return indexInfos;
  }
  return {};
}

// Returns declarations from the contextual type of an object literal element, if available.
std::vector<Node*> getDeclarationsFromObjectLiteralElement(checker::Checker* c, Node* node) {
  Node* element = getContainingObjectLiteralElement(node);
  if (element == nullptr) {
    return {};
  }

  checker::Type* contextualType = c->getContextualTypeExported(element->parent, checker::ContextFlags::None);
  if (contextualType == nullptr) {
    return {};
  }

  std::vector<ast::Symbol*> properties =
      c->getPropertySymbolsFromContextualType(element, contextualType, false /*unionSymbolOk*/);
  if (std::ranges::any_of(properties, [&](ast::Symbol* p) {
        return p->valueDeclaration() != nullptr && ast::isObjectLiteralExpression(p->valueDeclaration()->parent) &&
               ast::isObjectLiteralElement(p->valueDeclaration()) && p->valueDeclaration()->name() == node;
      })) {
    if (checker::Type* withoutNodeInferencesType =
            c->getContextualTypeExported(element->parent, checker::ContextFlags::IgnoreNodeInferences);
        withoutNodeInferencesType != nullptr) {
      if (std::vector<ast::Symbol*> withoutNodeInferencesProperties =
              c->getPropertySymbolsFromContextualType(element, withoutNodeInferencesType, false /*unionSymbolOk*/);
          !withoutNodeInferencesProperties.empty()) {
        properties = std::move(withoutNodeInferencesProperties);
      }
    }
  }

  std::vector<Node*> result;
  for (ast::Symbol* prop : properties) {
    result.insert(result.end(), prop->declarations().begin(), prop->declarations().end());
  }
  return result;
}

}  // namespace tspp::ls

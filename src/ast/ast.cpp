#include "ast/ast.hpp"

#include <algorithm>

namespace tspp::ast {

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

Node* NodeFactory::newNode(Kind kind, Node* node) {
  nodeCount_++;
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

Node* cloneSourceFile(SourceFile* /*node*/, NodeFactory& /*f*/) {
  core::fatal("SourceFile.Clone is not ported yet (no caller in the parser)");
}

}  // namespace tspp::ast

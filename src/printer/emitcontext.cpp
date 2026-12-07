// Port of tsc/internal/printer/emitcontext.go. The parts ported so far.

#include "printer/emitcontext.hpp"

#include "core/assert.hpp"

namespace tspp::printer {

EmitContext::EmitContext()
    : factory_(ast::NodeFactoryHooks{
          [](ast::Node* node) { node->flags |= ast::NodeFlags::Synthesized; },
          [this](ast::Node* updated, ast::Node* original) { setOriginal(updated, original); },
          [this](ast::Node* updated, ast::Node* original) { setOriginal(updated, original); },
      }) {}

//
// Original Node Tracking
//

// Sets the original node for a given node.
void EmitContext::setOriginal(ast::Node* node, ast::Node* original) { setOriginalEx(node, original, false); }

void EmitContext::setOriginalEx(ast::Node* node, ast::Node* original, bool allowOverwrite) {
  TSPP_ASSERT(original != nullptr, "Original cannot be nil.");
  auto it = original_.find(node);
  if (it == original_.end()) {
    original_[node] = original;
    if (auto e = emitNodes_.find(original); e != emitNodes_.end()) {
      // Go copyFrom: synthesized comments stay with the original. The source is copied before the insertion below,
      // which can move the map's values.
      EmitNodeFlags flags = e->second.flags;
      EmitFlags emitFlags = e->second.emitFlags;
      core::TextRange commentRange = e->second.commentRange;
      EmitNode& target = emitNodes_[node];
      target.flags = flags;
      target.emitFlags = emitFlags;
      target.commentRange = commentRange;
    }
    if (auto d = display_.find(original); d != display_.end()) {
      display_[node] = d->second;
    }
  } else {
    TSPP_ASSERT(allowOverwrite || it->second == original, "Original node already set.");
    if (allowOverwrite) {
      it->second = original;
    }
  }
}

// Gets the original node for a given node.
ast::Node* EmitContext::original(ast::Node* node) const {
  if (auto it = original_.find(node); it != original_.end()) {
    return it->second;
  }
  return nullptr;
}

// Gets the most original node associated with this node by walking Original pointers.
ast::Node* EmitContext::mostOriginal(ast::Node* node) const {
  if (node != nullptr) {
    for (ast::Node* o = original(node); o != nullptr; o = original(node)) {
      node = o;
    }
  }
  return node;
}

// Gets the original parse tree node for a given node.
ast::Node* EmitContext::parseNode(ast::Node* node) const {
  node = mostOriginal(node);
  if (node != nullptr && !core::hasFlag(node->flags, ast::NodeFlags::Synthesized)) {
    return node;
  }
  return nullptr;
}

//
// Emit-related Data
//

const EmitContext::EmitNode* EmitContext::tryGetEmitNode(ast::Node* node) const {
  if (auto it = emitNodes_.find(node); it != emitNodes_.end()) {
    return &it->second;
  }
  return nullptr;
}

// DisplayTypeArguments returns type arguments shown with node: after an identifier in an entity name or property
// access, as in C<string>.x, or in place of a signature's type parameters, as in <string>(value: string). They may
// include type parameter declarations, as in C<out T extends string = "a">.prototype.
ast::NodeList* EmitContext::displayTypeArguments(ast::Node* node) const {
  if (auto it = display_.find(node); it != display_.end()) {
    return it->second;
  }
  return nullptr;
}

void EmitContext::setDisplayTypeArguments(ast::Node* node, ast::NodeList* typeArguments) {
  display_[node] = typeArguments;
}

EmitFlags EmitContext::emitFlags(ast::Node* node) const {
  if (const EmitNode* e = tryGetEmitNode(node); e != nullptr) {
    return e->emitFlags;
  }
  return EmitFlags::None;
}

void EmitContext::setEmitFlags(ast::Node* node, EmitFlags flags) { emitNodes_[node].emitFlags = flags; }

void EmitContext::addEmitFlags(ast::Node* node, EmitFlags flags) { emitNodes_[node].emitFlags |= flags; }

// Gets the range to use for a node when emitting comments.
core::TextRange EmitContext::commentRange(ast::Node* node) const {
  if (const EmitNode* e = tryGetEmitNode(node);
      e != nullptr && core::hasFlag(e->flags, EmitNodeFlags::HasCommentRange)) {
    return e->commentRange;
  }
  return node->loc;
}

// Sets the range to use for a node when emitting comments.
void EmitContext::setCommentRange(ast::Node* node, core::TextRange loc) {
  EmitNode& e = emitNodes_[node];
  e.commentRange = loc;
  e.flags =
      static_cast<EmitNodeFlags>(static_cast<uint8_t>(e.flags) | static_cast<uint8_t>(EmitNodeFlags::HasCommentRange));
}

void EmitContext::assignCommentRange(ast::Node* to, ast::Node* from) { setCommentRange(to, commentRange(from)); }

ast::Node* EmitContext::addSyntheticLeadingComment(ast::Node* node, ast::Kind kind, std::string text,
                                                   bool hasTrailingNewLine) {
  emitNodes_[node].leadingComments.push_back(
      SynthesizedComment{kind, core::TextRange(-1, -1), false, hasTrailingNewLine, std::move(text)});
  return node;
}

const std::vector<SynthesizedComment>* EmitContext::getSyntheticLeadingComments(ast::Node* node) const {
  if (const EmitNode* e = tryGetEmitNode(node); e != nullptr) {
    return &e->leadingComments;
  }
  return nullptr;
}

ast::Node* EmitContext::addSyntheticTrailingComment(ast::Node* node, ast::Kind kind, std::string text,
                                                    bool hasTrailingNewLine) {
  emitNodes_[node].trailingComments.push_back(
      SynthesizedComment{kind, core::TextRange(-1, -1), false, hasTrailingNewLine, std::move(text)});
  return node;
}

const std::vector<SynthesizedComment>* EmitContext::getSyntheticTrailingComments(ast::Node* node) const {
  if (const EmitNode* e = tryGetEmitNode(node); e != nullptr) {
    return &e->trailingComments;
  }
  return nullptr;
}

}  // namespace tspp::printer

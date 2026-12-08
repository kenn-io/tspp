#pragma once

// Port of tsc/internal/printer/emitcontext.go: the data emit attaches to nodes outside the tree. The parts ported so
// far: original nodes, emit flags, comment ranges, synthesized comments and display type arguments.

#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "ast/factory.hpp"
#include "ast/node.hpp"
#include "core/text.hpp"
#include "printer/emitflags.hpp"

namespace tspp::printer {

struct SynthesizedComment {
  ast::Kind kind = ast::Kind::Unknown;
  core::TextRange loc{-1, -1};
  bool hasLeadingNewLine = false;
  bool hasTrailingNewLine = false;
  std::string text;
};

class EmitContext {
 public:
  EmitContext();
  EmitContext(const EmitContext&) = delete;
  EmitContext& operator=(const EmitContext&) = delete;

  // The factory for the nodes this context describes: it marks them synthesized, and an updated or cloned node
  // records the node it came from.
  ast::NodeFactory& factory() { return factory_; }

  // Original Node Tracking
  void setOriginal(ast::Node* node, ast::Node* original);
  void setOriginalEx(ast::Node* node, ast::Node* original, bool allowOverwrite);
  ast::Node* original(ast::Node* node) const;
  ast::Node* mostOriginal(ast::Node* node) const;
  ast::Node* parseNode(ast::Node* node) const;

  // Emit-related Data
  ast::NodeList* displayTypeArguments(ast::Node* node) const;
  void setDisplayTypeArguments(ast::Node* node, ast::NodeList* typeArguments);
  void clearDisplayTypeArguments() { display_.clear(); }
  EmitFlags emitFlags(ast::Node* node) const;
  void setEmitFlags(ast::Node* node, EmitFlags flags);
  void addEmitFlags(ast::Node* node, EmitFlags flags);
  core::TextRange commentRange(ast::Node* node) const;
  void setCommentRange(ast::Node* node, core::TextRange loc);
  void assignCommentRange(ast::Node* to, ast::Node* from);
  ast::Node* addSyntheticLeadingComment(ast::Node* node, ast::Kind kind, std::string text, bool hasTrailingNewLine);
  const std::vector<SynthesizedComment>* getSyntheticLeadingComments(ast::Node* node) const;
  ast::Node* addSyntheticTrailingComment(ast::Node* node, ast::Kind kind, std::string text, bool hasTrailingNewLine);
  const std::vector<SynthesizedComment>* getSyntheticTrailingComments(ast::Node* node) const;

 private:
  enum class EmitNodeFlags : uint8_t { None = 0, HasCommentRange = 1 << 0 };
  struct EmitNode {
    EmitNodeFlags flags = EmitNodeFlags::None;
    EmitFlags emitFlags = EmitFlags::None;
    core::TextRange commentRange{-1, -1};
    std::vector<SynthesizedComment> leadingComments;
    std::vector<SynthesizedComment> trailingComments;
  };

  const EmitNode* tryGetEmitNode(ast::Node* node) const;

  ast::NodeFactory factory_;
  ankerl::unordered_dense::map<ast::Node*, ast::Node*> original_;
  ankerl::unordered_dense::map<ast::Node*, ast::NodeList*> display_;
  ankerl::unordered_dense::map<ast::Node*, EmitNode> emitNodes_;
};

}  // namespace tspp::printer

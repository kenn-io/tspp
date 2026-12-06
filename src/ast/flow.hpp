#pragma once

// Port of tsc/internal/ast/flow.go: the control flow graph nodes the binder builds.

#include <cstdint>

#include "ast/flowflags.gen.hpp"
#include "ast/node.hpp"
#include "core/arena.hpp"
#include "core/assert.hpp"

namespace tspp::ast {

struct FlowList;

struct FlowNode {
  FlowFlags flags = FlowFlags::Unreachable;
  Node* node = nullptr;                // Associated AST node
  FlowNode* antecedent = nullptr;      // Antecedent for all but FlowLabel
  FlowList* antecedents = nullptr;     // Linked list of antecedents for FlowLabel
};

struct FlowList {
  FlowNode* flow = nullptr;
  FlowList* next = nullptr;
};

using FlowLabel = FlowNode;

// Synthetic node kinds past the real ones, as in Go.
inline constexpr Kind kindFlowSwitchClauseData = static_cast<Kind>(static_cast<int>(Kind::Count) + 1);
inline constexpr Kind kindFlowReduceLabelData = static_cast<Kind>(static_cast<int>(Kind::Count) + 2);

// Synthetic AST node for FlowFlags::SwitchClause.
struct FlowSwitchClauseData : NodeBase {
  Node* switchStatement = nullptr;
  int32_t clauseStart = 0;  // Start index of case/default clause range
  int32_t clauseEnd = 0;    // End index of case/default clause range

  bool isEmpty() const { return clauseStart == clauseEnd; }
};

// Synthetic AST node for FlowFlags::ReduceLabel.
struct FlowReduceLabelData : NodeBase {
  FlowLabel* target = nullptr;      // Target label
  FlowList* antecedents = nullptr;  // Temporary antecedent list
};

// Go's NewFlowSwitchClauseData and NewFlowReduceLabelData: not counted as factory nodes.
Node* newFlowSwitchClauseData(core::Arena& arena, Node* switchStatement, int32_t clauseStart, int32_t clauseEnd);
Node* newFlowReduceLabelData(core::Arena& arena, FlowLabel* target, FlowList* antecedents);

inline FlowSwitchClauseData* asFlowSwitchClauseData(Node* node) {
  TSPP_ASSERT(node->kind == kindFlowSwitchClauseData, "Invalid node cast to FlowSwitchClauseData");
  return static_cast<FlowSwitchClauseData*>(node);
}

inline FlowReduceLabelData* asFlowReduceLabelData(Node* node) {
  TSPP_ASSERT(node->kind == kindFlowReduceLabelData, "Invalid node cast to FlowReduceLabelData");
  return static_cast<FlowReduceLabelData*>(node);
}

}  // namespace tspp::ast

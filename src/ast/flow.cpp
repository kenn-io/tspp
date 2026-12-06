// Port of tsc/internal/ast/flow.go.

#include "ast/flow.hpp"

namespace tspp::ast {

Node* newFlowSwitchClauseData(core::Arena& arena, Node* switchStatement, int32_t clauseStart, int32_t clauseEnd) {
  auto* node = arena.make<FlowSwitchClauseData>();
  node->switchStatement = switchStatement;
  node->clauseStart = clauseStart;
  node->clauseEnd = clauseEnd;
  node->loc = core::undefinedTextRange();
  node->kind = kindFlowSwitchClauseData;
  return node;
}

Node* newFlowReduceLabelData(core::Arena& arena, FlowLabel* target, FlowList* antecedents) {
  auto* node = arena.make<FlowReduceLabelData>();
  node->target = target;
  node->antecedents = antecedents;
  node->loc = core::undefinedTextRange();
  node->kind = kindFlowReduceLabelData;
  return node;
}

}  // namespace tspp::ast

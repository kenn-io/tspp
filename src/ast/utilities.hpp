#pragma once

// Port of tsc/internal/ast/utilities.go. Functions arrive as the parser and later stages use them, in Go's order.

#include <span>

#include "ast/kind.gen.hpp"
#include "ast/modifierflags.gen.hpp"

namespace tspp::ast {

struct Node;

ModifierFlags modifierToFlag(Kind token);
ModifierFlags modifiersToFlags(std::span<Node* const> modifiers);

}  // namespace tspp::ast

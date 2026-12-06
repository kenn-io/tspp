#pragma once

// Port of tsc/internal/ast/ast.go. Ported so far: the types the scanner produces. Nodes arrive with the parser.

#include <cstdint>

#include "core/text.hpp"

namespace tspp::ast {

enum class CommentDirectiveKind : int32_t {
  Unknown,
  ExpectError,
  Ignore,
};

struct CommentDirective {
  core::TextRange loc;
  CommentDirectiveKind kind;
  friend bool operator==(const CommentDirective&, const CommentDirective&) = default;
};

// Go ast.PositionIsSynthesized.
constexpr bool positionIsSynthesized(int32_t pos) { return pos < 0; }

}  // namespace tspp::ast

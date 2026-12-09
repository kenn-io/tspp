#pragma once

// Port of tsc/internal/printer/emitflags.go.

#include <cstdint>

#include "core/flags.hpp"

namespace tspp::printer {

enum class EmitFlags : uint32_t {
  None = 0,
  SingleLine = 1u << 0,                       // The contents of this node should be emitted on a single line.
  MultiLine = 1u << 1,                        // The contents of this node should be emitted on multiple lines.
  NoLeadingSourceMap = 1u << 2,               // Do not emit a leading source map location for this node.
  NoTrailingSourceMap = 1u << 3,              // Do not emit a trailing source map location for this node.
  NoNestedSourceMaps = 1u << 4,               // Do not emit source map locations for children of this node.
  NoTokenLeadingSourceMaps = 1u << 5,         // Do not emit leading source map location for token nodes.
  NoTokenTrailingSourceMaps = 1u << 6,        // Do not emit trailing source map location for token nodes.
  NoLeadingComments = 1u << 7,                // Do not emit leading comments for this node.
  NoTrailingComments = 1u << 8,               // Do not emit trailing comments for this node.
  NoNestedComments = 1u << 9,                 // Do not emit nested comments for children of this node.
  HelperName = 1u << 10,                      // The Identifier refers to an *unscoped* emit helper
  ExportName = 1u << 11,                      // Ensure an export prefix is added for an identifier
  LocalName = 1u << 12,                       // Ensure an export prefix is not added for an identifier
  Indented = 1u << 13,                        // Adds an explicit extra indentation level for class and function bodies
  NoIndentation = 1u << 14,                   // Do not indent the node.
  ReuseTempVariableScope = 1u << 15,          // Reuse the existing temp variable scope during emit.
  CustomPrologue = 1u << 16,                  // Treat the statement as if it were a prologue directive
  NoAsciiEscaping = 1u << 17,                 // Write synthesized text without ASCII escaping substitutions.
  ExternalHelpers = 1u << 18,                 // This source file has external helpers
  StartOnNewLine = 1u << 19,                  // Start this node on a new line
  IndirectCall = 1u << 20,                    // Emit CallExpression as an indirect call: `(0, f)()`
  AsyncFunctionBody = 1u << 21,               // The node was originally an async function body.
  NoLexicalArguments = 1u << 22,              // Do not capture `arguments` for this arrow function.
  TransformPrivateStaticElements = 1u << 23,  // Transform static private elements regardless of --target.
  NoLexicalThis = 1u << 24,                   // Do not capture `this` for this node's subtree.
  NoSourceMap = NoLeadingSourceMap | NoTrailingSourceMap,
  NoTokenSourceMaps = NoTokenLeadingSourceMaps | NoTokenTrailingSourceMaps,
  NoComments = NoLeadingComments | NoTrailingComments,
};
TSPP_BITMASK(EmitFlags)

}  // namespace tspp::printer

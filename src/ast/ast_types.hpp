#pragma once

// Plain value types from tsc/internal/ast/ast.go that the scanner and parser produce alongside nodes.

#include <cstdint>
#include <map>
#include <string>
#include <string_view>

#include "ast/kind.gen.hpp"
#include "core/options.gen.hpp"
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

struct CommentRange : core::TextRange {
  Kind kind = Kind::Unknown;
  bool hasTrailingNewLine = false;
};

struct SourceFileMetaData {
  std::string packageJsonType;
  tspath::RootedDirectoryPath packageJsonDirectory;
  core::ModuleKind impliedNodeFormat = core::ModuleKind::None;  // Go core.ResolutionMode
};

struct FileReference : core::TextRange {
  std::string fileName;
  core::ModuleKind resolutionMode = core::ModuleKind::None;
  bool preserve = false;
};

struct PragmaArgument : core::TextRange {
  std::string name;
  std::string value;
};

struct Pragma : CommentRange {
  std::string name;
  // Go keeps a map; iteration order never matters there, and a sorted map keeps dumps deterministic here.
  std::map<std::string, PragmaArgument, std::less<>> args;
};

struct CheckJsDirective {
  bool enabled = false;
  CommentRange range;
};

}  // namespace tspp::ast

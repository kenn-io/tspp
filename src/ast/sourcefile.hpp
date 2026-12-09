#pragma once

// SourceFile, hand-written in tsc/internal/ast/ast.go (the schema marks it handWritten). Ported so far: the fields
// the parser sets. Binder, line-map and language-service fields arrive with their consumers; content-mapped files
// are out of scope.

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "ast/ast_types.hpp"
#include "ast/diagnostic.hpp"
#include "ast/factory.hpp"
#include "ast/nodes.gen.hpp"
#include "ast/parseoptions.hpp"
#include "core/core.hpp"
#include "core/languagevariant.hpp"
#include "core/pattern.hpp"
#include "core/scriptkind.gen.hpp"
#include "core/tristate.gen.hpp"

namespace tspp::ast {

struct PatternAmbientModule {
  core::Pattern pattern;
  Symbol* symbol = nullptr;
};

struct SourceFile : NodeBase, DeclarationBase, LocalsContainerBase, CompositeBase {
  // Set by newSourceFile
  SourceFileParseOptions parseOptions;
  std::string_view text;
  NodeList* statements = nullptr;  // NodeList[Statement]
  Node* endOfFileToken = nullptr;  // EndOfFileToken

  // Set by the parser
  std::vector<DiagnosticPtr> diagnostics;
  std::vector<DiagnosticPtr> jsDiagnostics;
  std::vector<DiagnosticPtr> jsdocDiagnostics;
  core::LanguageVariant languageVariant = core::LanguageVariant::Standard;
  core::ScriptKind scriptKind = core::ScriptKind::Unknown;
  bool isDeclarationFile = false;
  core::Tristate usesUriStyleNodeCoreModules = core::Tristate::Unknown;
  int32_t identifierCount = 0;
  std::vector<Node*> imports;              // LiteralLikeNode
  std::vector<Node*> moduleAugmentations;  // ModuleName
  std::vector<std::string_view> ambientModuleNames;
  std::vector<CommentDirective> commentDirectives;
  // Once hasLazyJSDoc is set, jsdocCache grows as JSDoc is parsed lazily: read it under jsdocMu.
  std::unordered_map<Node*, std::span<Node* const>> jsdocCache;
  std::shared_mutex jsdocMu;
  bool hasLazyJSDoc = false;
  // Owns the nodes of lazily parsed JSDoc. Guarded by jsdocMu.
  std::unique_ptr<NodeFactory> lazyJSDocFactory;
  std::vector<Node*> reparsedClones;
  std::vector<Pragma> pragmas;
  std::vector<FileReference> referencedFiles;
  std::vector<FileReference> typeReferenceDirectives;
  std::vector<FileReference> libReferenceDirectives;
  std::optional<CheckJsDirective> checkJsDirective;
  int32_t nodeCount = 0;
  int32_t textCount = 0;
  // Immutable per-file dense index metadata (set once by parser/binder, 0 if not dense-indexed).
  uint32_t fileUid = 0;
  std::array<uint32_t, 3> denseNodeCounts = {};
  uint32_t denseSymbolCount = 0;
  Node* commonJSModuleIndicator = nullptr;
  // If this is the SourceFile itself, then this module was "forced" to be an external module.
  Node* externalModuleIndicator = nullptr;

  // Set by the binder
  std::vector<DiagnosticPtr> bindDiagnostics;
  int32_t symbolCount = 0;
  std::vector<PatternAmbientModule> patternAmbientModules;
  SymbolTable* globalExports = nullptr;

  // Go's ECMALineMap: line starts, computed once on first use by whichever thread asks first.
  std::span<const core::TextPos> ecmaLineMap() {
    std::call_once(ecmaLineMapOnce_, [this] { ecmaLineMap_ = core::computeECMALineStarts(text); });
    return ecmaLineMap_;
  }

  // The factory that created this file's nodes; it owns their memory.
  std::unique_ptr<NodeFactory> factory;

  // Holds text's bytes when the file's creator hands them over; a Go string keeps its bytes alive by itself.
  std::shared_ptr<const std::string> textStorage;

  const tspath::RootedFilePath& fileName() const { return parseOptions.fileName; }

  // Go resolveJSDoc: the JSDoc of n, parsed on first use and cached.
  std::span<Node* const> resolveJSDoc(Node* n);

  // Go GetOrCreateToken: the token of kind at [pos, end) under parent, which the parser keeps no node for. The
  // language service makes these while it navigates tokens; the file caches them so that each is made once.
  Node* getOrCreateToken(Kind tokenKind, int32_t pos, int32_t end, Node* tokenParent, TokenFlags tokenFlags);

  // Go BindOnce: runs bind the first time any thread asks, and makes later callers wait for it.
  template <class F>
  void bindOnce(F&& bind) {
    std::call_once(bindOnce_, [&] {
      std::forward<F>(bind)();
      isBound_.store(true, std::memory_order_release);
    });
  }
  bool isBound() const { return isBound_.load(std::memory_order_acquire); }

 private:
  std::once_flag bindOnce_;
  std::atomic<bool> isBound_{false};
  core::ECMALineStarts ecmaLineMap_;
  std::once_flag ecmaLineMapOnce_;
  struct TokenCacheKey {
    Node* parent;
    int32_t pos;
    int32_t end;
    bool operator==(const TokenCacheKey&) const = default;
  };
  struct TokenCacheKeyHash {
    size_t operator()(const TokenCacheKey& k) const {
      return std::hash<const void*>{}(k.parent) ^ (static_cast<size_t>(k.pos) * 0x9E3779B97F4A7C15ULL) ^
             (static_cast<size_t>(static_cast<uint32_t>(k.end)) << 32);
    }
  };
  std::mutex tokenCacheMu_;
  std::unordered_map<TokenCacheKey, Node*, TokenCacheKeyHash> tokenCache_;
  // Owns the tokens in tokenCache_.
  std::unique_ptr<NodeFactory> tokenFactory_;
};

// Go SetParseJSDocForNode: the parser registers the function that parses a node's JSDoc lazily. It allocates the new
// nodes in the file's lazyJSDocFactory and is called with jsdocMu held exclusively.
using ParseJSDocForNode = std::vector<Node*> (*)(SourceFile* sourceFile, Node* node);
void setParseJSDocForNode(ParseJSDocForNode fn);

}  // namespace tspp::ast

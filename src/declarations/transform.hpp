#pragma once

// Port of tsc/internal/transformers/declarations/transform.go and tracker.go, for the diagnostics declaration emit
// reports. tspp does not emit declaration files, so the transformer walks a source file as Go's does, making the same
// checker queries in the same order, and keeps whether each node would be kept instead of the rewritten node.

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "ast/diagnostic.hpp"
#include "ast/node.hpp"
#include "checker/emitresolver.hpp"
#include "core/options.gen.hpp"
#include "declarations/diagnostics.hpp"
#include "nodebuilder/types.hpp"

namespace tspp::declarations {

// Go getDeclarationDiagnostics for one file: the declaration emit diagnostics of file, when it would be emitted.
std::vector<ast::DiagnosticPtr> getDeclarationDiagnostics(checker::EmitResolver& resolver,
                                                          const core::CompilerOptions& options, ast::SourceFile* file);

// The transformer is also its node builder's symbol tracker (Go SymbolTrackerImpl), whose state it shares.
class DeclarationTransformer : public nodebuilder::SymbolTracker {
 public:
  DeclarationTransformer(checker::EmitResolver& resolver, const core::CompilerOptions& options);

  // Go TransformSourceFile.
  void transformSourceFile(ast::SourceFile* file);
  std::vector<ast::DiagnosticPtr>& getDiagnostics() { return diagnostics_; }

 private:
  struct SavedDiagnosticContext {
    SymbolAccessibilityDiagnosticContext diagnosticContext;
    ast::Node* errorNameNode = nullptr;
    bool suppressNewDiagnosticContexts = false;
  };

  // tracker.go
 public:
  void popErrorFallbackNode() override;
  void pushErrorFallbackNode(ast::Node* node) override;
  void reportCyclicStructureError() override;
  void reportInaccessibleThisError() override;
  void reportInaccessibleUniqueSymbolError() override;
  void reportInferenceFallback(ast::Node* node) override;
  void reportLikelyUnsafeImportRequiredError(std::string_view specifier, std::string_view symbolName) override;
  void reportNonSerializableProperty(std::string_view propertyName) override;
  void reportNonlocalAugmentation(ast::SourceFile* containingFile, ast::Symbol* parentSymbol,
                                  ast::Symbol* augmentingSymbol) override;
  void reportPrivateInBaseOfClassExpression(std::string_view propertyName) override;
  void reportTruncationError() override;
  bool trackSymbol(ast::Symbol* symbol, ast::Node* enclosingDeclaration, ast::SymbolFlags meaning) override;

 private:
  bool isBoundExpando(ast::Node* node);
  bool isChildOfBoundExpando(ast::Node* node);
  ast::Node* errorFallbackNode();
  ast::Node* errorLocation();
  std::string errorDeclarationNameWithFallback();
  bool handleSymbolAccessibilityError(const printer::SymbolAccessibilityResult& symbolAccessibilityResult);
  void addDiagnostic(ast::DiagnosticPtr diagnostic) { diagnostics_.push_back(std::move(diagnostic)); }
  void reportExpandoFunctionErrors(ast::Node* node);

  // transform.go
  bool shouldStripInternal(ast::Node* node);
  bool isInternalDeclaration(ast::Node* node, ast::SourceFile* sourceFile);
  bool visit(ast::Node* node);
  void visitNodes(std::span<ast::Node* const> nodes);
  void visitEachChild(ast::Node* node);
  bool visitSourceFile(ast::SourceFile* node);
  void transformSourceFileStatements(ast::SourceFile* node);
  void transformAndReplaceLatePaintedStatements();
  SavedDiagnosticContext setupDiagnosticContext(ast::Node* input, bool& canProduceDiagnostic);
  void restoreDiagnosticContext(const SavedDiagnosticContext& saved);
  bool visitDeclarationSubtree(ast::Node* input);
  void checkName(ast::Node* node);
  bool transformHeritageClause(ast::Node* clause);
  bool transformConditionalTypeNode(ast::Node* input);
  bool transformVariableDeclaration(ast::Node* input);
  bool visitCJSExportAssignments(ast::Node* expression);
  bool visitNestedExpressions(ast::Node* expression);
  void transformCommonJSExport(ast::Node* input, ast::Node* nameExpr);
  void transformExpandoAssignment(ast::Node* node);
  void transformExpandoHost(ast::Node* declaration);
  void createFullExpandoBlock(ast::Node* root);
  bool recreateBindingElements(std::span<ast::Node* const> elements);
  bool recreateBindingElement(ast::Node* e);
  bool transformPropertyOrSignature(ast::Node* input);
  void updateAccessorParamList(ast::Node* input, bool isPrivate);
  bool transformMethodLike(ast::Node* input);
  bool visitDeclarationStatements(ast::Node* input);
  bool transformExportAssignment(ast::Node* input, ast::Node* assignment, ast::Node* expression, bool isExportEquals);
  void ensureType(ast::Node* node, bool ignorePrivate);
  bool shouldPrintWithInitializer(ast::Node* node);
  void checkEntityNameVisibility(ast::Node* entityName, ast::Node* enclosingDeclaration);
  bool transformTopLevelDeclaration(ast::Node* input);
  bool transformModuleDeclaration(ast::Node* input);
  void buildClassMembers(ast::Node* classNode);
  struct ThisPropertyAssignmentKey {
    std::string name;
    ast::Node* node = nullptr;
    bool isStatic = false;
    bool isPrivate = false;
    bool operator==(const ThisPropertyAssignmentKey&) const = default;
  };
  struct ThisPropertyAssignmentKeyHash {
    using is_avalanching = void;
    uint64_t operator()(const ThisPropertyAssignmentKey& k) const {
      uint64_t h = ankerl::unordered_dense::hash<std::string>{}(k.name);
      h = ankerl::unordered_dense::detail::hash_impl::mix(h, reinterpret_cast<uintptr_t>(k.node));
      return ankerl::unordered_dense::detail::hash_impl::mix(h, (uint64_t{k.isStatic} << 1) | uint64_t{k.isPrivate});
    }
  };
  static ThisPropertyAssignmentKey getThisPropertyAssignmentKey(ast::Node* name, ast::Node* node, bool isStatic);
  bool visitThisPropertyAssignments(ast::Node* node);
  void collectThisPropertyAssignments(ast::Node* classNode);
  void transformClassExpressionToDeclaration(ast::Node* classExpr);
  bool transformClassDeclaration(ast::Node* input);
  void walkBindingPattern(ast::Node* pattern, ast::Node* param);
  bool transformVariableStatement(ast::Node* input);
  void ensureTypeParams(ast::Node* node, ast::NodeList* params);
  void updateParamList(ast::Node* node, ast::NodeList* params);
  void ensureParameter(ast::Node* p);
  void ensureNoInitializer(ast::Node* node);
  void visitBindingName(ast::Node* node);
  bool transformImportDeclaration(ast::Node* decl);
  bool transformImportEqualsDeclaration(ast::Node* decl);

  checker::EmitResolver* resolver_;
  const core::CompilerOptions* options_;
  std::vector<ast::DiagnosticPtr> diagnostics_;

  // SymbolTrackerSharedState
  bool isolatedDeclarations_ = false;
  GetIsolatedDeclarationError getIsolatedDeclarationError_;
  std::vector<ast::Node*> lateMarkedStatements_;
  SymbolAccessibilityDiagnosticContext diagnosticContext_;
  ast::Node* errorNameNode_ = nullptr;
  ast::SourceFile* currentSourceFile_ = nullptr;
  std::vector<ast::Node*> fallbackStack_;

  ast::Node* enclosingDeclaration_ = nullptr;
  bool suppressNewDiagnosticContexts_ = false;
  // true when serializing members of a class expression kept as a class declaration
  bool inClassExpressionDeclaration_ = false;
  // SymbolTrackerImpl: the class expression symbol whose use is recorded rather than reported
  ast::Symbol* watchedClassSymbol_ = nullptr;
  bool classSymbolTracked_ = false;
  bool needsDeclare_ = false;
  // Go lateStatementReplacementMap: whether each late-painted statement was kept (Go stores the replacement, which is
  // nil when the statement was dropped).
  ankerl::unordered_dense::map<ast::Node*, bool> lateStatementReplacementMap_;
  ankerl::unordered_dense::set<ThisPropertyAssignmentKey, ThisPropertyAssignmentKeyHash> seenProperties_;
  ankerl::unordered_dense::set<std::string> witnessedCjsExports_;
  ankerl::unordered_dense::set<ast::Node*> expandoHosts_;
  ankerl::unordered_dense::map<ast::Node*, std::vector<ast::Node*>> deferredExpandoAssignments_;
};

}  // namespace tspp::declarations

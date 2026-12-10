#pragma once

// Port of tsc/internal/compiler/checkerpool.go: the program's checkers and the files each one checks.
//
// Each checker has its own symbol, type and instantiation caches. Files are assigned to checkers by a weighted
// streaming graph partition of the import graph (FENNEL), so related files share a checker's caches while the
// checkers' estimated loads stay balanced. Not ported: the CheckerPool interface the project system implements,
// tracing, and the AssignCheckers test hook.

#include <atomic>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "ast/ast.hpp"
#include "checker/checker.hpp"
#include "core/function_ref.hpp"

namespace tspp::compiler {

class Program;

struct CheckerAssociationPolicy {
  bool prioritizeSourceFiles = false;
  int sourceFileWeightMultiplier = 1;
  int balancePenaltyMultiplier = 1;
};

CheckerAssociationPolicy getCheckerAssociationPolicy(int64_t totalWeight, int64_t declarationWeight, int checkerCount);
std::vector<int> getCheckerAssociationsInOrder(std::span<const int64_t> fileWeights,
                                               const std::vector<std::vector<int>>& adjacentFiles,
                                               const std::vector<int>* fileOrder, int checkerCount,
                                               int penaltyMultiplier);
std::vector<int> getCheckerAssociationOrder(std::span<const int64_t> fileWeights,
                                            const std::vector<bool>& isDeclarationFile, bool prioritizeSourceFiles);
int64_t getCheckerAssociationBaseWeight(int64_t nodeCount, int64_t textLength);
bool shouldPrioritizeSourceFiles(int64_t totalWeight, int64_t declarationWeight, int checkerCount);
std::vector<int64_t> getCheckerAssociationWeights(std::span<const int64_t> baseWeights,
                                                  std::span<const int64_t> importCounts);

class CheckerPool {
 public:
  explicit CheckerPool(Program& program, checker::CheckerHost& host);

  // Go getCheckerForFileNonExclusive: the file's checker, without locking.
  checker::Checker& getCheckerForFileNonExclusive(ast::SourceFile* file);
  // Go getCheckerForFileExclusive: the file's checker, holding its lock until the returned lock is released.
  std::pair<checker::Checker*, std::unique_lock<std::mutex>> getCheckerForFileExclusive(ast::SourceFile* file);
  // Go getCheckerNonExclusive: the first checker, without locking.
  checker::Checker& getCheckerNonExclusive();
  // Go GetChecker(ctx, nil): the first checker, locked.
  std::pair<checker::Checker*, std::unique_lock<std::mutex>> getChecker();
  // Runs cb on each checker in parallel, each under its lock.
  void forEachCheckerParallel(core::FunctionRef<void(size_t idx, checker::Checker& c)> cb);
  std::vector<ast::DiagnosticPtr> getGlobalDiagnostics();
  // Runs one task per checker in parallel. Each task visits the given files assigned to its checker, in order.
  void forEachCheckerGroupDo(std::span<ast::SourceFile* const> files, bool singleThreaded,
                             core::FunctionRef<void(checker::Checker& c, size_t fileIndex, ast::SourceFile* file)> cb);
  // The indices of files grouped by checker, in order within each group.
  std::vector<std::vector<size_t>> groupFilesByChecker(std::span<ast::SourceFile* const> files);

  // Every created checker, for statistics. Creates them.
  std::span<const std::unique_ptr<checker::Checker>> checkers();
  // The checkers created so far, without creating any.
  std::span<const std::unique_ptr<checker::Checker>> createdCheckers() const;
  size_t checkerCount() const { return checkers_.size(); }

 private:
  void createCheckers();
  std::vector<std::vector<int>> getImportAdjacency();
  size_t indexOf(checker::Checker* c) const;

  Program& program_;
  checker::CheckerHost& host_;
  std::once_flag createCheckersOnce_;
  std::atomic<bool> created_ = false;
  std::vector<std::unique_ptr<checker::Checker>> checkers_;
  std::vector<std::unique_ptr<std::mutex>> locks_;
  ankerl::unordered_dense::map<ast::SourceFile*, checker::Checker*> fileAssociations_;
};

}  // namespace tspp::compiler

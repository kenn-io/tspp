#include "compiler/checkerpool.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>

#include <tbb/parallel_for.h>

#include "compiler/compiler.hpp"
#include "core/workgroup.hpp"

namespace tspp::compiler {

// The constants below are empirical safety factors for a work proxy that cannot observe future semantic cache
// construction; see checkerpool.go for the sweeps that chose them.
namespace {

constexpr int64_t checkerAssociationTextWeightDivisor = 100;
constexpr int checkerAssociationSourceFileWeightMultiplier = 4;
constexpr int checkerAssociationBalancePenaltyMultiplier = 16;
constexpr int checkerAssociationPrioritizedSourcePenalty = 12;
constexpr int checkerAssociationStrongBalanceMinCheckerCount = 4;

}  // namespace

// Selects one of three calibrated regimes:
//  1. Source-dominated, any checker count: source files first by descending weight; unmodified source-file weight;
//     checkerAssociationPrioritizedSourcePenalty.
//  2. Declaration-heavy, at least checkerAssociationStrongBalanceMinCheckerCount: program order;
//     checkerAssociationSourceFileWeightMultiplier; checkerAssociationBalancePenaltyMultiplier.
//  3. Declaration-heavy, fewer checkers: program order; unmodified source-file weight; unscaled adapted FENNEL
//     penalty.
CheckerAssociationPolicy getCheckerAssociationPolicy(int64_t totalWeight, int64_t declarationWeight, int checkerCount) {
  if (shouldPrioritizeSourceFiles(totalWeight, declarationWeight, checkerCount)) {
    return CheckerAssociationPolicy{.prioritizeSourceFiles = true,
                                    .sourceFileWeightMultiplier = 1,
                                    .balancePenaltyMultiplier = checkerAssociationPrioritizedSourcePenalty};
  }
  if (checkerCount >= checkerAssociationStrongBalanceMinCheckerCount) {
    return CheckerAssociationPolicy{.sourceFileWeightMultiplier = checkerAssociationSourceFileWeightMultiplier,
                                    .balancePenaltyMultiplier = checkerAssociationBalancePenaltyMultiplier};
  }
  return CheckerAssociationPolicy{.sourceFileWeightMultiplier = 1, .balancePenaltyMultiplier = 1};
}

// Partitions the import graph using a weighted adaptation of FENNEL's streaming graph-partitioning objective with
// gamma = 3/2. Each file is placed where it has the most already-placed neighbors, minus the incremental convex load
// penalty. A null order means stable program order. The preferred maximum checker weight is the larger of the
// largest file and roughly 101% of average; if no checker can accept a file under that bound, the file is assigned
// to the least-loaded checker. Ties are deterministic.
std::vector<int> getCheckerAssociationsInOrder(std::span<const int64_t> fileWeights,
                                               const std::vector<std::vector<int>>& adjacentFiles,
                                               const std::vector<int>* fileOrder, int checkerCount,
                                               int penaltyMultiplier) {
  if (fileWeights.empty()) {
    return {};
  }

  int64_t totalWeight = 0;
  int64_t maxFileWeight = 0;
  int64_t edgeCount = 0;
  for (size_t i = 0; i < fileWeights.size(); i++) {
    totalWeight += fileWeights[i];
    maxFileWeight = std::max(maxFileWeight, fileWeights[i]);
    edgeCount += static_cast<int64_t>(adjacentFiles[i].size());
  }

  std::vector<int> associations(fileWeights.size(), -1);
  std::vector<int64_t> checkerWeights(checkerCount, 0);
  int64_t averageCheckerWeight = (totalWeight + checkerCount - 1) / checkerCount;
  int64_t maxCheckerWeight = std::max(maxFileWeight, averageCheckerWeight + averageCheckerWeight / 100);
  double totalWeightFloat = static_cast<double>(totalWeight);
  double alpha = static_cast<double>(penaltyMultiplier) * static_cast<double>(edgeCount / 2) *
                 std::sqrt(static_cast<double>(checkerCount)) / (totalWeightFloat * std::sqrt(totalWeightFloat));
  std::vector<int> neighborCounts(checkerCount, 0);

  for (size_t position = 0; position < fileWeights.size(); position++) {
    size_t fileIndex = fileOrder != nullptr ? static_cast<size_t>((*fileOrder)[position]) : position;

    std::ranges::fill(neighborCounts, 0);
    for (int adjacentFile : adjacentFiles[fileIndex]) {
      if (int checkerIndex = associations[adjacentFile]; checkerIndex >= 0) {
        neighborCounts[checkerIndex]++;
      }
    }

    int bestChecker = -1;
    double bestScore = -std::numeric_limits<double>::infinity();
    for (int checkerIndex = 0; checkerIndex < checkerCount; checkerIndex++) {
      int64_t checkerWeight = checkerWeights[checkerIndex];
      if (checkerWeight + fileWeights[fileIndex] > maxCheckerWeight) {
        continue;
      }
      double oldWeight = static_cast<double>(checkerWeight);
      double newWeight = static_cast<double>(checkerWeight + fileWeights[fileIndex]);
      double newPenalty = newWeight * std::sqrt(newWeight);
      double oldPenalty = oldWeight * std::sqrt(oldWeight);
      double penalty = alpha * (newPenalty - oldPenalty);
      double score = static_cast<double>(neighborCounts[checkerIndex]) - penalty;
      if (score > bestScore ||
          (score == bestScore && (bestChecker < 0 || checkerWeight < checkerWeights[bestChecker]))) {
        bestChecker = checkerIndex;
        bestScore = score;
      }
    }
    if (bestChecker < 0) {
      bestChecker = 0;
      for (int checkerIndex = 1; checkerIndex < checkerCount; checkerIndex++) {
        if (checkerWeights[checkerIndex] < checkerWeights[bestChecker]) {
          bestChecker = checkerIndex;
        }
      }
    }
    associations[fileIndex] = bestChecker;
    checkerWeights[bestChecker] += fileWeights[fileIndex];
  }
  return associations;
}

// Places source files before declarations and orders each group by descending estimated work. An empty result
// preserves program order.
std::vector<int> getCheckerAssociationOrder(std::span<const int64_t> fileWeights,
                                            const std::vector<bool>& isDeclarationFile, bool prioritizeSourceFiles) {
  if (!prioritizeSourceFiles) {
    return {};
  }
  std::vector<int> fileOrder(fileWeights.size());
  std::iota(fileOrder.begin(), fileOrder.end(), 0);
  std::ranges::sort(fileOrder, [&](int left, int right) {
    if (isDeclarationFile[left] != isDeclarationFile[right]) {
      return !isDeclarationFile[left];
    }
    if (fileWeights[left] != fileWeights[right]) {
      return fileWeights[left] > fileWeights[right];
    }
    return left < right;
  });
  return fileOrder;
}

int64_t getCheckerAssociationBaseWeight(int64_t nodeCount, int64_t textLength) {
  return std::max<int64_t>(nodeCount + textLength / checkerAssociationTextWeightDivisor, 1);
}

// Whether all declaration-file base work is at most half of one average checker load.
bool shouldPrioritizeSourceFiles(int64_t totalWeight, int64_t declarationWeight, int checkerCount) {
  return declarationWeight * checkerCount * 2 <= totalWeight;
}

// Combines local syntax work with syntactic import fanout. One import unit is totalBaseWeight / totalImports, so
// imports collectively contribute approximately the same vertex weight as syntax.
std::vector<int64_t> getCheckerAssociationWeights(std::span<const int64_t> baseWeights,
                                                  std::span<const int64_t> importCounts) {
  int64_t totalBaseWeight = 0;
  int64_t totalImports = 0;
  for (size_t i = 0; i < baseWeights.size(); i++) {
    totalBaseWeight += baseWeights[i];
    totalImports += importCounts[i];
  }
  int64_t importWeight = 0;
  if (totalImports > 0) {
    importWeight = std::max<int64_t>(totalBaseWeight / totalImports, 1);
  }
  std::vector<int64_t> fileWeights(baseWeights.size());
  for (size_t i = 0; i < baseWeights.size(); i++) {
    fileWeights[i] = baseWeights[i] + importCounts[i] * importWeight;
  }
  return fileWeights;
}

// Go newCheckerPoolWithAssignment, without the assignment hook.
CheckerPool::CheckerPool(Program& program, checker::CheckerHost& host) : program_(program), host_(host) {
  int64_t checkerCount = defaultCheckerCount;
  if (program.singleThreaded() || program.useStore()) {
    checkerCount = 1;
  } else if (std::optional<int64_t> c = program.options().checkers; c.has_value()) {
    checkerCount = *c;
  }
  checkerCount = std::max<int64_t>(
      std::min<int64_t>({checkerCount, static_cast<int64_t>(program.getSourceFiles().size()), maxCheckerCount}), 1);
  checkers_.resize(static_cast<size_t>(checkerCount));
  for (int64_t i = 0; i < checkerCount; i++) {
    locks_.push_back(std::make_unique<std::mutex>());
  }
}

checker::Checker& CheckerPool::getCheckerForFileNonExclusive(ast::SourceFile* file) {
  createCheckers();
  return *fileAssociations_.at(file);
}

std::pair<checker::Checker*, std::unique_lock<std::mutex>> CheckerPool::getCheckerForFileExclusive(
    ast::SourceFile* file) {
  createCheckers();
  checker::Checker* c = fileAssociations_.at(file);
  return {c, std::unique_lock<std::mutex>(*locks_[indexOf(c)])};
}

checker::Checker& CheckerPool::getCheckerNonExclusive() {
  createCheckers();
  return *checkers_[0];
}

std::pair<checker::Checker*, std::unique_lock<std::mutex>> CheckerPool::getChecker() {
  createCheckers();
  return {checkers_[0].get(), std::unique_lock<std::mutex>(*locks_[0])};
}

void CheckerPool::createCheckers() {
  std::call_once(createCheckersOnce_, [this] {
    size_t checkerCount = checkers_.size();
    if (checkerCount > 1) {
      (void)program_.checkerPrelude();
    }
    {
      core::WorkGroup wg(program_.singleThreaded());
      for (size_t i = 0; i < checkerCount; i++) {
        wg.queue([this, i] { checkers_[i] = std::make_unique<checker::Checker>(host_); });
      }
      wg.runAndWait();
    }

    std::span<ast::SourceFile* const> files = program_.getSourceFiles();
    std::vector<int> associations(files.size(), 0);
    if (checkerCount > 1) {
      std::vector<int64_t> baseWeights(files.size());
      std::vector<int64_t> importCounts(files.size());
      std::vector<bool> isDeclarationFile(files.size());
      int64_t totalBaseWeight = 0;
      int64_t declarationBaseWeight = 0;
      for (size_t i = 0; i < files.size(); i++) {
        ast::SourceFile* file = files[i];
        int64_t baseWeight = getCheckerAssociationBaseWeight(file->nodeCount, static_cast<int64_t>(file->text.size()));
        totalBaseWeight += baseWeight;
        if (file->isDeclarationFile) {
          declarationBaseWeight += baseWeight;
        }
        baseWeights[i] = baseWeight;
        importCounts[i] = static_cast<int64_t>(file->imports.size());
        isDeclarationFile[i] = file->isDeclarationFile;
      }
      CheckerAssociationPolicy policy =
          getCheckerAssociationPolicy(totalBaseWeight, declarationBaseWeight, static_cast<int>(checkerCount));
      if (policy.sourceFileWeightMultiplier != 1) {
        // Apply this before import normalization. The policy intentionally increases both source-file work and the
        // normalized import unit.
        for (size_t i = 0; i < files.size(); i++) {
          if (!isDeclarationFile[i]) {
            baseWeights[i] *= policy.sourceFileWeightMultiplier;
          }
        }
      }
      std::vector<int64_t> fileWeights = getCheckerAssociationWeights(baseWeights, importCounts);
      std::vector<std::vector<int>> adjacentFiles = getImportAdjacency();
      std::vector<int> fileOrder =
          getCheckerAssociationOrder(fileWeights, isDeclarationFile, policy.prioritizeSourceFiles);
      associations =
          getCheckerAssociationsInOrder(fileWeights, adjacentFiles, policy.prioritizeSourceFiles ? &fileOrder : nullptr,
                                        static_cast<int>(checkerCount), policy.balancePenaltyMultiplier);
    }
    fileAssociations_.reserve(files.size());
    for (size_t i = 0; i < files.size(); i++) {
      fileAssociations_[files[i]] = checkers_[associations[i]].get();
    }
    created_.store(true, std::memory_order_release);
  });
}

// Returns an undirected import graph represented by file index. A directed import from A to B makes both files
// adjacent because either file can benefit from sharing checker caches with the other.
std::vector<std::vector<int>> CheckerPool::getImportAdjacency() {
  std::span<ast::SourceFile* const> files = program_.getSourceFiles();
  ankerl::unordered_dense::map<ast::SourceFile*, int> fileIndices;
  fileIndices.reserve(files.size());
  for (size_t i = 0; i < files.size(); i++) {
    fileIndices[files[i]] = static_cast<int>(i);
  }
  // Go looks the imports up in one pass. Here the lookups run in parallel, and one pass joins them in file order.
  std::vector<std::vector<int>> importedFiles(files.size());
  auto findImportedFiles = [&](size_t fileIndex) {
    auto it = program_.processedFiles().resolvedModules.find(files[fileIndex]->parseOptions.pathKey);
    if (it == program_.processedFiles().resolvedModules.end()) {
      return;
    }
    for (const auto& [key, resolved] : it->second) {
      if (resolved == nullptr || !resolved->isResolved()) {
        continue;
      }
      ast::SourceFile* importedFile = program_.getSourceFileForResolvedModule(*resolved);
      auto found = fileIndices.find(importedFile);
      if (found == fileIndices.end() || found->second == static_cast<int>(fileIndex)) {
        continue;
      }
      importedFiles[fileIndex].push_back(found->second);
    }
  };
  tbb::parallel_for(size_t{0}, files.size(), findImportedFiles);
  std::vector<std::vector<int>> adjacentFiles(files.size());
  for (size_t fileIndex = 0; fileIndex < files.size(); fileIndex++) {
    for (int importedIndex : importedFiles[fileIndex]) {
      adjacentFiles[fileIndex].push_back(importedIndex);
      adjacentFiles[static_cast<size_t>(importedIndex)].push_back(static_cast<int>(fileIndex));
    }
  }
  return adjacentFiles;
}

// Runs cb for each checker in the pool concurrently, locking and unlocking checker mutexes as it goes, making it
// safe to call from many threads simultaneously.
void CheckerPool::forEachCheckerParallel(core::FunctionRef<void(size_t idx, checker::Checker& c)> cb) {
  createCheckers();
  core::WorkGroup wg(program_.singleThreaded());
  for (size_t idx = 0; idx < checkers_.size(); idx++) {
    wg.queue([this, idx, cb] {
      std::lock_guard lock(*locks_[idx]);
      cb(idx, *checkers_[idx]);
    });
  }
  wg.runAndWait();
}

std::vector<ast::DiagnosticPtr> CheckerPool::getGlobalDiagnostics() {
  createCheckers();
  std::vector<std::vector<ast::DiagnosticPtr>> globalDiagnostics(checkers_.size());
  forEachCheckerParallel([&](size_t idx, checker::Checker& c) { globalDiagnostics[idx] = c.getGlobalDiagnostics(); });
  std::vector<ast::DiagnosticPtr> all;
  for (std::vector<ast::DiagnosticPtr>& diagnostics : globalDiagnostics) {
    all.insert(all.end(), std::make_move_iterator(diagnostics.begin()), std::make_move_iterator(diagnostics.end()));
  }
  return sortAndDeduplicateDiagnostics(std::move(all));
}

void CheckerPool::forEachCheckerGroupDo(
    std::span<ast::SourceFile* const> files, bool singleThreaded,
    core::FunctionRef<void(checker::Checker& c, size_t fileIndex, ast::SourceFile* file)> cb) {
  program_.bindSourceFiles();
  createCheckers();

  core::WorkGroup wg(singleThreaded);
  for (size_t checkerIdx = 0; checkerIdx < checkers_.size(); checkerIdx++) {
    wg.queue([this, checkerIdx, files, cb] {
      std::lock_guard lock(*locks_[checkerIdx]);
      checker::Checker* c = checkers_[checkerIdx].get();
      for (size_t i = 0; i < files.size(); i++) {
        if (c == fileAssociations_.at(files[i])) {
          cb(*c, i, files[i]);
        }
      }
    });
  }
  wg.runAndWait();
}

std::vector<std::vector<size_t>> CheckerPool::groupFilesByChecker(std::span<ast::SourceFile* const> files) {
  createCheckers();
  std::vector<std::vector<size_t>> groups(checkers_.size());
  for (size_t i = 0; i < files.size(); i++) {
    groups[indexOf(fileAssociations_.at(files[i]))].push_back(i);
  }
  return groups;
}

std::span<const std::unique_ptr<checker::Checker>> CheckerPool::checkers() {
  createCheckers();
  return checkers_;
}

std::span<const std::unique_ptr<checker::Checker>> CheckerPool::createdCheckers() const {
  if (!created_.load(std::memory_order_acquire)) {
    return {};
  }
  return checkers_;
}

size_t CheckerPool::indexOf(checker::Checker* c) const {
  for (size_t i = 0; i < checkers_.size(); i++) {
    if (checkers_[i].get() == c) {
      return i;
    }
  }
  core::fatal("checker pool: a checker the pool does not own");
}

}  // namespace tspp::compiler

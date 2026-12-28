#pragma once

// Per-program shared-store bridge for src/checker (M4 step 3b).
//
// Maps bound AST SourceFiles, Symbols, and dense Nodes into one store::Program key space and owns the shared tables
// used in store mode (--store). Single-task store mode runs one Checker over store::Task in program order, committing
// each file and publishing diagnostics through QueryFrameStack<store::DiagnosticPayload>.

#include <ankerl/unordered_dense.h>

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

#include "ast/ast.hpp"
#include "store/cells.hpp"
#include "store/ids.hpp"
#include "store/program.hpp"
#include "store/table.hpp"

namespace tspp::checker {

inline constexpr store::FileId kInvalidStoreFile = ~store::FileId{0};
inline constexpr uint32_t kExtraSymbolBit = uint32_t{1} << 30;

struct StoreKey {
  store::FileId file = kInvalidStoreFile;
  store::Key key = 0;

  constexpr bool valid() const { return file != kInvalidStoreFile; }
};

// Immutable per-program mapping from SourceFile::fileUid + local dense index to (store::FileId, store::Key).
class CheckerStoreLayout {
 public:
  struct SparseEntry {
    store::FileId fileId = kInvalidStoreFile;
    store::Key symbolKeyBase = 0;
    std::array<store::Key, ast::kDenseNodeClassCount> nodeKeyBase = {};
  };

  struct CompactEntry {
    store::FileId fileId = kInvalidStoreFile;
    std::array<store::Key, ast::kDenseNodeClassCount + 1> keyBases = {};
  };

  static CheckerStoreLayout build(std::span<ast::SourceFile* const> files,
                                  std::vector<store::FileLayout>& outFileLayouts, store::Key& outTotalKeys);

  store::FileId fileIdOf(const ast::SourceFile* file) const {
    if (file == nullptr) {
      return kInvalidStoreFile;
    }
    if (uint32_t uid = file->fileUid; uid != 0) {
      if (uint32_t off = uid - minUid_; off < compactSpan_) [[likely]] {
        return compact_[off].fileId;
      }
      if (compactSpan_ == 0) {
        auto it = sparse_.find(uid);
        return it != sparse_.end() ? it->second.fileId : kInvalidStoreFile;
      }
      return kInvalidStoreFile;
    }
    auto it = fallbackFileIds_.find(file);
    return it != fallbackFileIds_.end() ? it->second : kInvalidStoreFile;
  }

  StoreKey symbolKey(const ast::Symbol* sym) const {
    uint64_t raw = sym->id.load(std::memory_order_relaxed);
    if (!ast::isDenseKeyOfClass(raw, 0)) {
      return {};
    }
    uint32_t uid = ast::denseKeyFileUid(raw);
    uint32_t localIdx = ast::denseKeyLocalIndex(raw);
    if (uint32_t off = uid - minUid_; off < compactSpan_) [[likely]] {
      const CompactEntry& entry = compact_[off];
      if (entry.fileId != kInvalidStoreFile) [[likely]] {
        return StoreKey{.file = entry.fileId, .key = entry.keyBases[0] + localIdx};
      }
      return {};
    }
    return symbolKeySlow(uid, localIdx);
  }

  StoreKey nodeKeyOfClass(const ast::Node* node, ast::DenseNodeClass cls) const {
    uint64_t raw = node->id.load(std::memory_order_relaxed);
    uint8_t clsIdx = static_cast<uint8_t>(cls);
    if (!ast::isDenseKeyOfClass(raw, clsIdx)) {
      return {};
    }
    uint32_t uid = ast::denseKeyFileUid(raw);
    uint32_t localIdx = ast::denseKeyLocalIndex(raw);
    if (uint32_t off = uid - minUid_; off < compactSpan_) [[likely]] {
      const CompactEntry& entry = compact_[off];
      if (entry.fileId != kInvalidStoreFile) [[likely]] {
        return StoreKey{.file = entry.fileId, .key = entry.keyBases[clsIdx] + localIdx};
      }
      return {};
    }
    return nodeKeySlow(uid, localIdx, clsIdx - 1);
  }

  StoreKey nodeKey(const ast::Node* node) const {
    uint64_t raw = node->id.load(std::memory_order_relaxed);
    if (!ast::isDenseKey(raw)) {
      return {};
    }
    uint8_t cls = ast::denseKeyClass(raw);
    if (cls == 0 || cls > ast::kDenseNodeClassCount) {
      return {};
    }
    uint32_t uid = ast::denseKeyFileUid(raw);
    uint32_t localIdx = ast::denseKeyLocalIndex(raw);
    if (uint32_t off = uid - minUid_; off < compactSpan_) [[likely]] {
      const CompactEntry& entry = compact_[off];
      if (entry.fileId != kInvalidStoreFile) [[likely]] {
        return StoreKey{.file = entry.fileId, .key = entry.keyBases[cls] + localIdx};
      }
      return {};
    }
    return nodeKeySlow(uid, localIdx, cls - 1);
  }

 private:
  [[gnu::noinline, gnu::cold]] StoreKey symbolKeySlow(uint32_t uid, uint32_t localIdx) const;
  [[gnu::noinline, gnu::cold]] StoreKey nodeKeySlow(uint32_t uid, uint32_t localIdx, size_t classIdx) const;

  uint32_t minUid_ = 0;
  uint32_t compactSpan_ = 0;
  std::vector<CompactEntry> compact_;
  ankerl::unordered_dense::map<uint32_t, SparseEntry> sparse_;
  ankerl::unordered_dense::map<const ast::SourceFile*, store::FileId> fallbackFileIds_;
};

class Checker;
class CheckerPrelude;
struct InternTables;
struct Signature;
struct Type;

// Program-wide map from an id to the object it names, over reserved memory, so an id stored in a shared table means
// the same object to every task. Ids are handed to tasks in blocks; a task's ids increase in creation order.
template <class T>
class IdRegistry {
 public:
  explicit IdRegistry(size_t capacity) : cells_(capacity) {}
  IdRegistry(const IdRegistry&) = delete;
  IdRegistry& operator=(const IdRegistry&) = delete;

  // The first id of a block of n ids no other task holds.
  uint32_t reserve(uint32_t n) {
    uint32_t first = next_.fetch_add(n, std::memory_order_relaxed);
    TSPP_ASSERT(size_t{first} + n <= cells_.capacity(), "checker store: id registry full");
    return first;
  }
  void set(uint32_t id, T* object) {
    cells_.at(id).store(reinterpret_cast<uintptr_t>(object), std::memory_order_release);
  }
  T* get(uint32_t id) const {
    auto* object = reinterpret_cast<T*>(cells_.at(id).load(std::memory_order_acquire));
    TSPP_ASSERT(object != nullptr, "checker store: id not registered");
    return object;
  }
  // Registers the prelude's objects under their own ids, which are 1 through their count, and hands out later ids
  // after them.
  void adopt(std::span<T* const> objects) {
    for (T* object : objects) {
      set(object->id, object);
    }
    next_.store(static_cast<uint32_t>(objects.size()) + 1, std::memory_order_relaxed);
  }

 private:
  store::CellArray cells_;
  std::atomic<uint32_t> next_{1};
};

// Program-lifetime store backing checker tables in store mode.
class CheckerStore {
 public:
  static std::unique_ptr<CheckerStore> build(std::span<ast::SourceFile* const> files);
  CheckerStore(const CheckerStore&) = delete;
  CheckerStore& operator=(const CheckerStore&) = delete;
  ~CheckerStore();

  const CheckerStoreLayout& layout() const { return layout_; }
  store::Program& program() { return program_; }
  const store::Program& program() const { return program_; }

  store::FileId fileIdOf(const ast::SourceFile* file) const { return layout_.fileIdOf(file); }
  // A query for one file checks it before the other files, even if it comes last in the program.
  void setFirstFile(const ast::SourceFile* file) { firstFile_ = fileIdOf(file); }
  store::FileId checkOrder(store::FileId file) const { return file == firstFile_ ? 0 : file + 1; }
  StoreKey symbolKey(const ast::Symbol* sym) const { return layout_.symbolKey(sym); }
  StoreKey nodeKey(const ast::Node* node) const { return layout_.nodeKey(node); }
  StoreKey nodeKeyOfClass(const ast::Node* node, ast::DenseNodeClass cls) const {
    return layout_.nodeKeyOfClass(node, cls);
  }

  // CheckerStoreLayout puts a file's symbol keys before all its node keys. Pair each
  // node table with a symbol table of the same policy so the two share one visited-file
  // array per task and one set of pages for committed entries. The key determines which
  // id a cell holds, including TypeId vs SignatureId in declarations_.
  store::SharedTable& valueSymbolTypes() { return resolvedTypes_; }
  const store::SharedTable& valueSymbolTypes() const { return resolvedTypes_; }
  store::SharedTable& typeNodes() { return resolvedTypes_; }
  const store::SharedTable& typeNodes() const { return resolvedTypes_; }
  store::SharedTable& declaredTypes() { return declarations_; }
  const store::SharedTable& declaredTypes() const { return declarations_; }
  store::SharedTable& declarationSignatures() { return declarations_; }
  const store::SharedTable& declarationSignatures() const { return declarations_; }
  store::SharedTable& aliasTargets() { return referencedSymbols_; }
  const store::SharedTable& aliasTargets() const { return referencedSymbols_; }
  store::SharedTable& typeReferenceSymbols() { return referencedSymbols_; }
  const store::SharedTable& typeReferenceSymbols() const { return referencedSymbols_; }
  store::SharedTable& typeAliases() { return typeAliases_; }
  const store::SharedTable& typeAliases() const { return typeAliases_; }

  // Visited-file local expression tables (KeepVisitedFileLocal): visited-file writes stay in Task::visited.
  store::SharedTable& exprTypes() { return exprTypes_; }
  const store::SharedTable& exprTypes() const { return exprTypes_; }
  store::SharedTable& resolvedSignatures() { return resolvedSignatures_; }
  const store::SharedTable& resolvedSignatures() const { return resolvedSignatures_; }
  store::SharedTable& resolvedSymbols() { return resolvedSymbols_; }
  const store::SharedTable& resolvedSymbols() const { return resolvedSymbols_; }

  IdRegistry<Type>& types() { return types_; }
  // The intern tables every task shares, so equal types that different tasks make are one object.
  InternTables& interns() { return *interns_; }

  // Symbols named in shared tables. An AST symbol is named by its store key; any other symbol by an index that the
  // first task to name it takes. Index 0 is the unknown symbol, which every task names without asking.
  void setAstSymbol(store::Key key, ast::Symbol* symbol) { astSymbols_.set(key, symbol); }
  ast::Symbol* astSymbol(store::Key key) const { return astSymbols_.get(key); }
  uint32_t extraSymbolIndex(ast::Symbol* symbol);
  ast::Symbol* extraSymbol(uint32_t index) const { return extraSymbols_.get(index); }
  IdRegistry<Signature>& signatures() { return signatures_; }
  // The checker of each task, by the file uid it gives the symbols and nodes it creates, so another task can find the
  // links of those objects.
  void registerTask(uint32_t uid, Checker* checker) {
    std::lock_guard lock(tasksMu_);
    tasks_.emplace_back(uid, checker);
    if (programOwner_ == nullptr) {
      programOwner_ = checker;
    }
  }
  size_t taskCount() const {
    std::lock_guard lock(tasksMu_);
    return tasks_.size();
  }
  // The first task, whose link stores hold the links of every object no task created.
  Checker* programOwner() const { return programOwner_; }
  // Locks for rare one-time installs on shared objects that have no lock of their own (a lazily instantiated type's
  // property array), striped by the object's address.
  std::mutex& stripe(const void* p) { return stripes_[(reinterpret_cast<uintptr_t>(p) >> 4) % stripes_.size()]; }
  // Every registered task. Tasks register before any runs on a thread, so reading the list needs no lock then.
  std::span<const std::pair<uint32_t, Checker*>> tasks() const { return tasks_; }
  Checker* taskForUid(uint32_t uid) const {
    for (const auto& [taskUid, checker] : tasks_) {
      if (taskUid == uid) {
        return checker;
      }
    }
    return nullptr;
  }
  // Registers the prelude's types and signatures once, before any task makes its own.
  void adoptPrelude(const CheckerPrelude& prelude);

  // Counted by tasks that may run on several threads.
  struct Stats {
    std::atomic<uint64_t> commits{0};
    std::atomic<uint64_t> discardedAttempts{0};
    std::atomic<uint64_t> contentOrderTieBreaks{0};
    std::atomic<uint64_t> creationIdTieBreaks{0};
  };
  // Cycles, limits and the explanation of an error can depend on which file reached a type
  // first. Stop taking new files and let one checker repeat the check in program order.
  void noteOrderDependence() { orderDependent_.store(true, std::memory_order_relaxed); }
  bool orderDependent() const { return orderDependent_.load(std::memory_order_relaxed); }
  Stats& stats() { return stats_; }
  const Stats& stats() const { return stats_; }

 private:
  CheckerStore(CheckerStoreLayout layout, std::vector<store::FileLayout> fileLayouts, store::Key totalKeys);

  CheckerStoreLayout layout_;
  store::Program program_;
  store::SharedTable resolvedTypes_;
  store::SharedTable declarations_;
  store::SharedTable referencedSymbols_;
  store::SharedTable typeAliases_;
  store::SharedTable exprTypes_;
  store::SharedTable resolvedSignatures_;
  store::SharedTable resolvedSymbols_;
  IdRegistry<ast::Symbol> astSymbols_;
  IdRegistry<ast::Symbol> extraSymbols_{size_t{1} << 26};
  std::mutex extraSymbolsMu_;
  ankerl::unordered_dense::map<ast::Symbol*, uint32_t> extraSymbolIndexes_;
  IdRegistry<Type> types_{size_t{1} << 28};
  IdRegistry<Signature> signatures_{size_t{1} << 26};
  std::unique_ptr<InternTables> interns_;
  std::once_flag adoptPreludeOnce_;
  mutable std::mutex tasksMu_;
  std::vector<std::pair<uint32_t, Checker*>> tasks_;
  std::array<std::mutex, 256> stripes_;
  Checker* programOwner_ = nullptr;
  Stats stats_;
  store::FileId firstFile_ = kInvalidStoreFile;
  std::atomic<bool> orderDependent_{false};
};

}  // namespace tspp::checker

#include "checker/checker_store.hpp"

#include "checker/checker.hpp"
#include "checker/prelude.hpp"
#include "checker/types.hpp"

#include <algorithm>

namespace tspp::checker {

CheckerStoreLayout CheckerStoreLayout::build(std::span<ast::SourceFile* const> files,
                                             std::vector<store::FileLayout>& outFileLayouts, store::Key& outTotalKeys) {
  CheckerStoreLayout out;
  outFileLayouts.clear();
  outFileLayouts.reserve(files.size());
  outTotalKeys = 0;

  uint32_t minUid = ~uint32_t{0};
  uint32_t maxUid = 0;
  uint32_t denseFiles = 0;
  for (const ast::SourceFile* f : files) {
    if (f == nullptr || f->fileUid == 0) {
      continue;
    }
    minUid = std::min(minUid, f->fileUid);
    maxUid = std::max(maxUid, f->fileUid);
    ++denseFiles;
  }

  bool useCompact = false;
  if (denseFiles > 0) {
    uint64_t span = uint64_t{maxUid} - uint64_t{minUid} + 1;
    useCompact = span <= std::max<uint64_t>(256, uint64_t{denseFiles} * 4);
    if (useCompact) {
      out.minUid_ = minUid;
      out.compactSpan_ = static_cast<uint32_t>(span);
      out.compact_.assign(static_cast<size_t>(span), CompactEntry{});
    } else {
      out.sparse_.reserve(denseFiles);
    }
  }

  for (size_t i = 0; i < files.size(); ++i) {
    const ast::SourceFile* f = files[i];
    store::FileId fid = static_cast<store::FileId>(i);
    if (f == nullptr) {
      outFileLayouts.push_back(store::FileLayout{.firstKey = outTotalKeys, .keyCount = 0});
      continue;
    }
    if (f->fileUid == 0) {
      out.fallbackFileIds_[f] = fid;
      outFileLayouts.push_back(store::FileLayout{.firstKey = outTotalKeys, .keyCount = 0});
      continue;
    }
    store::Key firstKey = outTotalKeys;
    store::Key symBase = firstKey;
    store::Key cursor = firstKey + f->denseSymbolCount;
    std::array<store::Key, ast::kDenseNodeClassCount> nodeBases = {};
    for (size_t c = 0; c < ast::kDenseNodeClassCount; ++c) {
      nodeBases[c] = cursor;
      cursor += f->denseNodeCounts[c];
    }
    store::Key keyCount = cursor - firstKey;
    outFileLayouts.push_back(store::FileLayout{.firstKey = firstKey, .keyCount = keyCount});
    outTotalKeys = cursor;

    if (useCompact) {
      size_t off = f->fileUid - minUid;
      if (out.compact_[off].fileId == kInvalidStoreFile) {
        out.compact_[off].fileId = fid;
        out.compact_[off].keyBases[0] = symBase;
        for (size_t c = 0; c < ast::kDenseNodeClassCount; ++c) {
          out.compact_[off].keyBases[c + 1] = nodeBases[c];
        }
      }
    } else {
      out.sparse_.try_emplace(f->fileUid,
                              SparseEntry{.fileId = fid, .symbolKeyBase = symBase, .nodeKeyBase = nodeBases});
    }
  }
  return out;
}

StoreKey CheckerStoreLayout::symbolKeySlow(uint32_t uid, uint32_t localIdx) const {
  if (compactSpan_ != 0) {
    return {};
  }
  auto it = sparse_.find(uid);
  if (it == sparse_.end() || it->second.fileId == kInvalidStoreFile) {
    return {};
  }
  return StoreKey{.file = it->second.fileId, .key = it->second.symbolKeyBase + localIdx};
}

StoreKey CheckerStoreLayout::nodeKeySlow(uint32_t uid, uint32_t localIdx, size_t classIdx) const {
  if (compactSpan_ != 0) {
    return {};
  }
  auto it = sparse_.find(uid);
  if (it == sparse_.end() || it->second.fileId == kInvalidStoreFile) {
    return {};
  }
  return StoreKey{.file = it->second.fileId, .key = it->second.nodeKeyBase[classIdx] + localIdx};
}

CheckerStore::CheckerStore(CheckerStoreLayout layout, std::vector<store::FileLayout> fileLayouts, store::Key totalKeys)
    : layout_(std::move(layout)),
      program_(std::move(fileLayouts)),
      valueSymbolTypes_(program_, totalKeys),
      declaredTypes_(program_, totalKeys),
      typeAliases_(program_, totalKeys),
      aliasTargets_(program_, totalKeys),
      typeNodes_(program_, totalKeys),
      typeReferenceSymbols_(program_, totalKeys),
      declarationSignatures_(program_, totalKeys),
      exprTypes_(program_, totalKeys, store::TablePolicy::KeepVisitedFileLocal),
      resolvedSignatures_(program_, totalKeys, store::TablePolicy::KeepVisitedFileLocal),
      resolvedSymbols_(program_, totalKeys, store::TablePolicy::KeepVisitedFileLocal),
      astSymbols_(std::max<size_t>(totalKeys, 1)),
      interns_(std::make_unique<InternTables>()) {
  interns_->setShared();
}

CheckerStore::~CheckerStore() = default;

std::unique_ptr<CheckerStore> CheckerStore::build(std::span<ast::SourceFile* const> files) {
  std::vector<store::FileLayout> fileLayouts;
  store::Key totalKeys = 0;
  CheckerStoreLayout layout = CheckerStoreLayout::build(files, fileLayouts, totalKeys);
  return std::unique_ptr<CheckerStore>(new CheckerStore(std::move(layout), std::move(fileLayouts), totalKeys));
}

uint32_t CheckerStore::extraSymbolIndex(ast::Symbol* symbol) {
  std::lock_guard lock(extraSymbolsMu_);
  auto [it, inserted] = extraSymbolIndexes_.try_emplace(symbol, 0);
  if (inserted) {
    it->second = extraSymbols_.reserve(1);
    extraSymbols_.set(it->second, symbol);
  }
  return it->second;
}

void CheckerStore::adoptPrelude(const CheckerPrelude& prelude) {
  std::call_once(adoptPreludeOnce_, [&] {
    types_.adopt(prelude.types());
    signatures_.adopt(prelude.signatures());
  });
}

}  // namespace tspp::checker

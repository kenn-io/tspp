#pragma once

// Per-file dense paged link stores keyed by Node* or Symbol*.
//
// Parsed AST nodes carry an immutable per-file dense key partitioned by DenseNodeClass (SymbolNodes, Signatures,
// TypeNodes) and bound symbols carry an immutable per-file dense key (class 0) in Node::id / Symbol::id.
// Checker-created transient symbols and synthetic nodes carry a checker-local dense key (localUid, localIndex).
// DenseLayout maps each program SourceFile::fileUid to page-aligned 64-slot page bases using compact SoA arrays
// (4 bytes per file per class) when UIDs are compact and a hash map when sparse (such as CachedCompilerHost sharing
// lib.*.d.ts across conformance programs). Nodes and symbols without a matching dense key fall back to a
// pointer-keyed map.

#include <ankerl/unordered_dense.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

#include "ast/ast.hpp"
#include "core/arena.hpp"
#include "core/assert.hpp"
#include "core/linkstore.hpp"

namespace tspp::checker {

inline constexpr uint32_t kDensePageShift = 6;
inline constexpr uint32_t kDensePageSize = uint32_t{1} << kDensePageShift;  // 64 slots per leaf page
inline constexpr uint32_t kDensePageMask = kDensePageSize - 1;
inline constexpr uint32_t kDenseMidShift = 6;
inline constexpr uint32_t kDenseMidSize = uint32_t{1} << kDenseMidShift;  // 64 leaf pages (4,096 slots) per mid page
inline constexpr uint32_t kDenseMidMask = kDenseMidSize - 1;
inline constexpr uint32_t kInvalidPageBase = ~uint32_t{0};

// Immutable per-program mapping from SourceFile::fileUid to page-aligned dense page bases. Built once per Program
// after binding and shared read-only by every Checker in its pool.
class DenseLayout {
 public:
  struct SparseBases {
    std::array<uint32_t, ast::kDenseNodeClassCount> nodePageBase = {kInvalidPageBase, kInvalidPageBase,
                                                                    kInvalidPageBase};
    uint32_t symbolPageBase = kInvalidPageBase;
  };

  static DenseLayout build(std::span<ast::SourceFile* const> files) {
    DenseLayout out;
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
    if (denseFiles == 0) {
      return out;
    }
    uint64_t span = uint64_t{maxUid} - uint64_t{minUid} + 1;
    bool useCompact = span <= std::max<uint64_t>(256, uint64_t{denseFiles} * 4);
    std::vector<uint8_t> seen;
    if (useCompact) {
      out.minUid_ = minUid;
      out.compactSpan_ = static_cast<uint32_t>(span);
      for (auto& bases : out.compactNodeBases_) {
        bases.assign(static_cast<size_t>(span), kInvalidPageBase);
      }
      out.compactSymbolBases_.assign(static_cast<size_t>(span), kInvalidPageBase);
      seen.assign(static_cast<size_t>(span), 0);
    } else {
      out.sparse_.reserve(denseFiles);
    }
    for (const ast::SourceFile* f : files) {
      if (f == nullptr || f->fileUid == 0) {
        continue;
      }
      if (useCompact) {
        size_t off = f->fileUid - minUid;
        if (seen[off] != 0) {
          continue;
        }
        seen[off] = 1;
        for (size_t c = 0; c < ast::kDenseNodeClassCount; ++c) {
          if (uint32_t np = (f->denseNodeCounts[c] + kDensePageMask) >> kDensePageShift; np > 0) {
            out.compactNodeBases_[c][off] = out.totalNodePages_[c];
            out.totalNodePages_[c] += np;
          }
        }
        if (uint32_t sp = (f->denseSymbolCount + kDensePageMask) >> kDensePageShift; sp > 0) {
          out.compactSymbolBases_[off] = out.totalSymbolPages_;
          out.totalSymbolPages_ += sp;
        }
      } else {
        auto [it, inserted] = out.sparse_.try_emplace(f->fileUid);
        if (!inserted) {
          continue;
        }
        SparseBases& slot = it->second;
        for (size_t c = 0; c < ast::kDenseNodeClassCount; ++c) {
          if (uint32_t np = (f->denseNodeCounts[c] + kDensePageMask) >> kDensePageShift; np > 0) {
            slot.nodePageBase[c] = out.totalNodePages_[c];
            out.totalNodePages_[c] += np;
          }
        }
        if (uint32_t sp = (f->denseSymbolCount + kDensePageMask) >> kDensePageShift; sp > 0) {
          slot.symbolPageBase = out.totalSymbolPages_;
          out.totalSymbolPages_ += sp;
        }
      }
    }
    return out;
  }

  uint32_t minUid() const { return minUid_; }
  uint32_t compactSpan() const { return compactSpan_; }
  const uint32_t* compactNodeBases(ast::DenseNodeClass cls) const {
    return compactSpan_ != 0 ? compactNodeBases_[static_cast<size_t>(cls) - 1].data() : nullptr;
  }
  const uint32_t* compactSymbolBases() const { return compactSpan_ != 0 ? compactSymbolBases_.data() : nullptr; }

  uint32_t totalNodePages(ast::DenseNodeClass cls) const { return totalNodePages_[static_cast<size_t>(cls) - 1]; }
  uint32_t totalSymbolPages() const { return totalSymbolPages_; }
  uint32_t nodeMidCount(ast::DenseNodeClass cls) const {
    return (totalNodePages(cls) + kDenseMidMask) >> kDenseMidShift;
  }
  uint32_t symbolMidCount() const { return (totalSymbolPages_ + kDenseMidMask) >> kDenseMidShift; }

  uint32_t sparseNodePageBase(uint32_t fileUid, ast::DenseNodeClass cls) const {
    auto it = sparse_.find(fileUid);
    return it != sparse_.end() ? it->second.nodePageBase[static_cast<size_t>(cls) - 1] : kInvalidPageBase;
  }

  uint32_t sparseSymbolPageBase(uint32_t fileUid) const {
    auto it = sparse_.find(fileUid);
    return it != sparse_.end() ? it->second.symbolPageBase : kInvalidPageBase;
  }

  uint32_t nodePageBase(uint32_t fileUid, ast::DenseNodeClass cls) const {
    if (uint32_t off = fileUid - minUid_; off < compactSpan_) [[likely]] {
      return compactNodeBases_[static_cast<size_t>(cls) - 1][off];
    }
    return compactSpan_ == 0 ? sparseNodePageBase(fileUid, cls) : kInvalidPageBase;
  }

  uint32_t symbolPageBase(uint32_t fileUid) const {
    if (uint32_t off = fileUid - minUid_; off < compactSpan_) [[likely]] {
      return compactSymbolBases_[off];
    }
    return compactSpan_ == 0 ? sparseSymbolPageBase(fileUid) : kInvalidPageBase;
  }

  size_t bytesAllocated() const {
    size_t bytes = compactSymbolBases_.capacity() * sizeof(uint32_t);
    for (const auto& bases : compactNodeBases_) {
      bytes += bases.capacity() * sizeof(uint32_t);
    }
    if (!sparse_.empty()) {
      bytes += sparse_.values().capacity() * sizeof(typename decltype(sparse_)::value_type) +
               sparse_.bucket_count() * sizeof(uint64_t);
    }
    return bytes;
  }

 private:
  uint32_t minUid_ = 0;
  uint32_t compactSpan_ = 0;
  std::array<uint32_t, ast::kDenseNodeClassCount> totalNodePages_ = {};
  uint32_t totalSymbolPages_ = 0;
  std::array<std::vector<uint32_t>, ast::kDenseNodeClassCount> compactNodeBases_;
  std::vector<uint32_t> compactSymbolBases_;
  ankerl::unordered_dense::map<uint32_t, SparseBases> sparse_;
};

template <class V>
inline constexpr core::LinkPages defaultDenseLinkLayout =
    sizeof(V) <= sizeof(V*) && std::is_trivially_destructible_v<V> ? core::LinkPages::Inline
                                                                   : core::LinkPages::Pointers;

template <class Key, class V, bool IsSymbol, ast::DenseNodeClass NodeClass,
          core::LinkPages AstLayout = defaultDenseLinkLayout<V>, core::LinkPages LocalLayout = AstLayout,
          bool FlatPageTable = false>
class DenseLinkStore {
 public:
  static constexpr uint8_t expectedClass = IsSymbol ? 0 : static_cast<uint8_t>(NodeClass);
  static constexpr core::LinkPages astLayout = AstLayout;
  static constexpr core::LinkPages localLayout = LocalLayout;

  explicit DenseLinkStore(core::Arena& arena, const DenseLayout* layout = nullptr, uint32_t localUid = 0,
                          uint32_t preludeUid = 0)
      : arena_(&arena),
        storage_(arena),
        layout_(layout),
        compactBases_(layout != nullptr
                          ? (IsSymbol ? layout->compactSymbolBases() : layout->compactNodeBases(NodeClass))
                          : nullptr),
        minUid_(layout != nullptr ? layout->minUid() : 0),
        compactSpan_(layout != nullptr ? layout->compactSpan() : 0),
        localUid_(localUid),
        preludeUid_(preludeUid),
        midCount_(layout != nullptr ? (IsSymbol ? layout->symbolMidCount() : layout->nodeMidCount(NodeClass)) : 0),
        totalPages_(layout != nullptr ? (IsSymbol ? layout->totalSymbolPages() : layout->totalNodePages(NodeClass))
                                      : 0),
        fallback_(arena) {}
  DenseLinkStore(const DenseLinkStore&) = delete;
  DenseLinkStore& operator=(const DenseLinkStore&) = delete;

  // Store mode (M4): objects another task created keep their links in that task's store. Given an object's file uid,
  // the lookup returns that task's store, or nullptr.
  using OwnerLookup = DenseLinkStore* (*)(const void* context, uint32_t uid);
  void setOwnerLookup(OwnerLookup lookup, const void* context) {
    ownerLookup_ = lookup;
    ownerContext_ = context;
  }
  // Store mode: the store holding the links of every object no task created (AST, prelude), shared by all tasks.
  // Turning off this store's AST page lookup sends those keys down the slow path, which forwards them, so the fast
  // path of the other modes carries no extra test.
  void setProgramOwner(DenseLinkStore* owner) {
    programOwner_ = owner != this ? owner : nullptr;
    if (programOwner_ != nullptr) {
      compactSpan_ = 0;
      layout_ = nullptr;
    }
  }

  V* get(Key* key) {
    uint64_t raw = key->id.load(std::memory_order_relaxed);
    if (ast::isDenseKeyOfClass(raw, expectedClass)) [[likely]] {
      uint32_t uid = ast::denseKeyFileUid(raw);
      uint32_t localIdx = ast::denseKeyLocalIndex(raw);
      if constexpr (IsSymbol) {
        if (uid == localUid_) {
          return getFromPages(localPages_, localIdx);
        }
      }
      uint32_t base = lookupPageBase(uid);
      if (base != kInvalidPageBase) [[likely]] {
        return getAst(base + (localIdx >> kDensePageShift), localIdx & kDensePageMask);
      }
    }
    return getSlow(key, raw);
  }

  bool has(Key* key) const { return tryGet(key) != nullptr; }

  V* tryGet(Key* key) const {
    uint64_t raw = key->id.load(std::memory_order_relaxed);
    if (ast::isDenseKeyOfClass(raw, expectedClass)) [[likely]] {
      uint32_t uid = ast::denseKeyFileUid(raw);
      uint32_t localIdx = ast::denseKeyLocalIndex(raw);
      if constexpr (IsSymbol) {
        if (uid == localUid_) {
          return tryGetFromPages(localPages_, localIdx);
        }
      }
      uint32_t base = lookupPageBase(uid);
      if (base != kInvalidPageBase) [[likely]] {
        return tryGetAst(base + (localIdx >> kDensePageShift), localIdx & kDensePageMask);
      }
    }
    return tryGetSlow(key, raw);
  }

  bool empty() const {
    return astTable_ == nullptr && localPages_.empty() && preludePages_.empty() && fallback_.empty();
  }

  // Copies populated entries from a frozen prelude store (whose localUid_ equals this store's preludeUid_) using the
  // same DenseLayout.
  void copyFromPrelude(const DenseLinkStore& src) {
    copyFromPrelude(src, [](V& dst, const V& val) { dst = val; });
  }

  template <class CloneFn>
  void copyFromPrelude(const DenseLinkStore& src, CloneFn&& clone) {
    if (src.empty()) {
      return;
    }
    TSPP_ASSERT(src.localUid_ == preludeUid_, "copyFromPrelude requires matching preludeUid");
    auto copyAstPage = [&](uint32_t pageIdx, const AstPage* page) {
      if (page == nullptr) {
        return;
      }
      if constexpr (AstLayout == core::LinkPages::Pointers) {
        for (uint32_t slot = 0; slot < kDensePageSize; ++slot) {
          if (const V* val = page->slots[slot]; val != nullptr) {
            clone(*getAst(pageIdx, slot), *val);
          }
        }
      } else {
        uint64_t bits = page->present;
        while (bits != 0) {
          uint32_t slot = static_cast<uint32_t>(__builtin_ctzll(bits));
          clone(*getAst(pageIdx, slot), page->slots[slot]);
          bits &= bits - 1;
        }
      }
    };
    if (src.astTable_ != nullptr) {
      if constexpr (FlatPageTable) {
        for (uint32_t p = 0; p < src.totalPages_; ++p) {
          copyAstPage(p, src.astTable_[p]);
        }
      } else {
        for (uint32_t m = 0; m < src.midCount_; ++m) {
          const MidPage* mid = src.astTable_[m];
          if (mid == nullptr) {
            continue;
          }
          for (uint32_t sub = 0; sub < kDenseMidSize; ++sub) {
            copyAstPage((m << kDenseMidShift) | sub, mid->pages[sub]);
          }
        }
      }
    }
    for (size_t p = 0; p < src.localPages_.size(); ++p) {
      const LocalPage* page = src.localPages_[p];
      if (page == nullptr) {
        continue;
      }
      uint32_t baseIdx = static_cast<uint32_t>(p << kDensePageShift);
      if constexpr (LocalLayout == core::LinkPages::Pointers) {
        for (uint32_t slot = 0; slot < kDensePageSize; ++slot) {
          if (const V* val = page->slots[slot]; val != nullptr) {
            clone(*getFromPages(preludePages_, baseIdx + slot), *val);
          }
        }
      } else {
        uint64_t bits = page->present;
        while (bits != 0) {
          uint32_t slot = static_cast<uint32_t>(__builtin_ctzll(bits));
          clone(*getFromPages(preludePages_, baseIdx + slot), page->slots[slot]);
          bits &= bits - 1;
        }
      }
    }
    fallback_.copyFrom(src.fallback_, clone);
  }

  struct Stats {
    size_t astPageBytes = 0;
    size_t astObjBytes = 0;
    size_t astPages = 0;
    size_t astEntries = 0;
    size_t localPageBytes = 0;
    size_t localObjBytes = 0;
    size_t localPages = 0;
    size_t localEntries = 0;
    size_t fallbackBytes = 0;
  };

  Stats stats() const {
    Stats s;
    s.fallbackBytes = fallback_.bytesAllocated();
    auto countAstPage = [&](const AstPage* page) {
      if (page == nullptr) {
        return;
      }
      s.astPages++;
      s.astPageBytes += sizeof(AstPage);
      if constexpr (AstLayout == core::LinkPages::Pointers) {
        for (const V* slot : page->slots) {
          if (slot != nullptr) {
            s.astEntries++;
            s.astObjBytes += sizeof(V);
          }
        }
      } else {
        s.astEntries += static_cast<size_t>(__builtin_popcountll(page->present));
      }
    };
    if constexpr (FlatPageTable) {
      if (astTable_ != nullptr) {
        s.astPageBytes += size_t{totalPages_} * sizeof(AstPage*);
        for (uint32_t p = 0; p < totalPages_; ++p) {
          countAstPage(astTable_[p]);
        }
      }
    } else {
      if (astTable_ != nullptr) {
        s.astPageBytes += size_t{midCount_} * sizeof(MidPage*);
        for (uint32_t m = 0; m < midCount_; ++m) {
          const MidPage* mid = astTable_[m];
          if (mid == nullptr) {
            continue;
          }
          s.astPageBytes += sizeof(MidPage);
          for (const AstPage* page : mid->pages) {
            countAstPage(page);
          }
        }
      }
    }
    auto countLocalPages = [&](const std::vector<LocalPage*>& pages) {
      s.localPageBytes += pages.capacity() * sizeof(LocalPage*);
      for (const LocalPage* page : pages) {
        if (page == nullptr) {
          continue;
        }
        s.localPages++;
        s.localPageBytes += sizeof(LocalPage);
        if constexpr (LocalLayout == core::LinkPages::Pointers) {
          for (const V* slot : page->slots) {
            if (slot != nullptr) {
              s.localEntries++;
              s.localObjBytes += sizeof(V);
            }
          }
        } else {
          s.localEntries += static_cast<size_t>(__builtin_popcountll(page->present));
        }
      }
    };
    countLocalPages(localPages_);
    countLocalPages(preludePages_);
    return s;
  }

  size_t bytesAllocated() const {
    Stats s = stats();
    return s.astPageBytes + s.astObjBytes + s.localPageBytes + s.localObjBytes + s.fallbackBytes;
  }

 private:
  OwnerLookup ownerLookup_ = nullptr;
  const void* ownerContext_ = nullptr;
  DenseLinkStore* programOwner_ = nullptr;

  struct PointerPage {
    V* slots[kDensePageSize];
  };
  struct InlinePage {
    uint64_t present = 0;
    V slots[kDensePageSize];
  };
  using AstPage = std::conditional_t<AstLayout == core::LinkPages::Inline, InlinePage, PointerPage>;
  using LocalPage = std::conditional_t<LocalLayout == core::LinkPages::Inline, InlinePage, PointerPage>;
  static_assert(AstLayout == core::LinkPages::Pointers || std::is_trivially_destructible_v<V>,
                "inline pages live in the arena, which runs no destructors");
  static_assert(LocalLayout == core::LinkPages::Pointers || std::is_trivially_destructible_v<V>,
                "inline pages live in the arena, which runs no destructors");
  struct MidPage {
    AstPage* pages[kDenseMidSize];
  };

  uint32_t lookupPageBase(uint32_t uid) const {
    if (uint32_t off = uid - minUid_; off < compactSpan_) [[likely]] {
      return compactBases_[off];
    }
    if (compactSpan_ == 0 && layout_ != nullptr) {
      if constexpr (IsSymbol) {
        return layout_->sparseSymbolPageBase(uid);
      } else {
        return layout_->sparseNodePageBase(uid, NodeClass);
      }
    }
    return kInvalidPageBase;
  }

  V* getAst(uint32_t pageIdx, uint32_t slotIdx) {
    TSPP_ASSERT(pageIdx < totalPages_, "DenseLinkStore AST page index out of range");
    AstPage* page;
    if constexpr (FlatPageTable) {
      if (astTable_ == nullptr) [[unlikely]] {
        astTable_ = arena_->makeArray<AstPage*>(totalPages_).data();
      }
      AstPage*& slot = astTable_[pageIdx];
      if (slot == nullptr) [[unlikely]] {
        slot = arena_->make<AstPage>();
      }
      page = slot;
    } else {
      if (astTable_ == nullptr) [[unlikely]] {
        astTable_ = arena_->makeArray<MidPage*>(midCount_).data();
      }
      MidPage*& mid = astTable_[pageIdx >> kDenseMidShift];
      if (mid == nullptr) [[unlikely]] {
        mid = arena_->make<MidPage>();
      }
      AstPage*& slot = mid->pages[pageIdx & kDenseMidMask];
      if (slot == nullptr) [[unlikely]] {
        slot = arena_->make<AstPage>();
      }
      page = slot;
    }
    if constexpr (AstLayout == core::LinkPages::Inline) {
      page->present |= uint64_t{1} << slotIdx;
      return &page->slots[slotIdx];
    } else {
      V*& link = page->slots[slotIdx];
      if (link == nullptr) {
        link = storage_.create();
      }
      return link;
    }
  }

  V* tryGetAst(uint32_t pageIdx, uint32_t slotIdx) const {
    AstPage* page;
    if constexpr (FlatPageTable) {
      if (astTable_ == nullptr || pageIdx >= totalPages_) {
        return nullptr;
      }
      page = astTable_[pageIdx];
    } else {
      if (astTable_ == nullptr || pageIdx >= totalPages_) {
        return nullptr;
      }
      const MidPage* mid = astTable_[pageIdx >> kDenseMidShift];
      if (mid == nullptr) {
        return nullptr;
      }
      page = mid->pages[pageIdx & kDenseMidMask];
    }
    if (page == nullptr) {
      return nullptr;
    }
    if constexpr (AstLayout == core::LinkPages::Inline) {
      return (page->present & (uint64_t{1} << slotIdx)) != 0 ? &page->slots[slotIdx] : nullptr;
    } else {
      return page->slots[slotIdx];
    }
  }

  [[gnu::noinline, gnu::cold]] V* getSlow(Key* key, uint64_t raw) {
    if (programOwner_ != nullptr && (!ast::isDenseKey(raw) || ast::denseKeyFileUid(raw) != localUid_)) {
      return programOwner_->get(key);
    }
    if (ast::isDenseKeyOfClass(raw, expectedClass)) {
      uint32_t uid = ast::denseKeyFileUid(raw);
      uint32_t localIdx = ast::denseKeyLocalIndex(raw);
      if constexpr (!IsSymbol) {
        if (uid == localUid_) {
          return getFromPages(localPages_, localIdx);
        }
      }
      if (uid == preludeUid_) {
        return getFromPages(preludePages_, localIdx);
      }
      if (ownerLookup_ != nullptr) {
        if (DenseLinkStore* owner = ownerLookup_(ownerContext_, uid); owner != nullptr && owner != this) {
          return owner->getFromPages(owner->localPages_, localIdx);
        }
      }
    }
    return fallback_.get(key);
  }

  [[gnu::noinline, gnu::cold]] V* tryGetSlow(Key* key, uint64_t raw) const {
    if (programOwner_ != nullptr && (!ast::isDenseKey(raw) || ast::denseKeyFileUid(raw) != localUid_)) {
      return programOwner_->tryGet(key);
    }
    if (ast::isDenseKeyOfClass(raw, expectedClass)) {
      uint32_t uid = ast::denseKeyFileUid(raw);
      uint32_t localIdx = ast::denseKeyLocalIndex(raw);
      if constexpr (!IsSymbol) {
        if (uid == localUid_) {
          return tryGetFromPages(localPages_, localIdx);
        }
      }
      if (uid == preludeUid_) {
        return tryGetFromPages(preludePages_, localIdx);
      }
      if (ownerLookup_ != nullptr) {
        if (const DenseLinkStore* owner = ownerLookup_(ownerContext_, uid); owner != nullptr && owner != this) {
          return owner->tryGetFromPages(owner->localPages_, localIdx);
        }
      }
    }
    return fallback_.tryGet(key);
  }

  V* getFromPages(std::vector<LocalPage*>& pages, uint32_t localIdx) {
    size_t pageIdx = localIdx >> kDensePageShift;
    if (pageIdx >= pages.size()) [[unlikely]] {
      pages.resize(pageIdx + 1, nullptr);
    }
    LocalPage*& page = pages[pageIdx];
    if (page == nullptr) [[unlikely]] {
      page = arena_->make<LocalPage>();
    }
    uint32_t slotIdx = localIdx & kDensePageMask;
    if constexpr (LocalLayout == core::LinkPages::Inline) {
      page->present |= uint64_t{1} << slotIdx;
      return &page->slots[slotIdx];
    } else {
      V*& link = page->slots[slotIdx];
      if (link == nullptr) {
        link = storage_.create();
      }
      return link;
    }
  }

  V* tryGetFromPages(const std::vector<LocalPage*>& pages, uint32_t localIdx) const {
    size_t pageIdx = localIdx >> kDensePageShift;
    if (pageIdx >= pages.size()) {
      return nullptr;
    }
    LocalPage* page = pages[pageIdx];
    if (page == nullptr) {
      return nullptr;
    }
    uint32_t slotIdx = localIdx & kDensePageMask;
    if constexpr (LocalLayout == core::LinkPages::Inline) {
      return (page->present & (uint64_t{1} << slotIdx)) != 0 ? &page->slots[slotIdx] : nullptr;
    } else {
      return page->slots[slotIdx];
    }
  }

  core::Arena* arena_;
  core::detail::LinkStorage<V> storage_;
  const DenseLayout* layout_;
  const uint32_t* compactBases_;
  uint32_t minUid_;
  uint32_t compactSpan_;
  uint32_t localUid_;
  uint32_t preludeUid_;
  uint32_t midCount_;
  uint32_t totalPages_;
  std::conditional_t<FlatPageTable, AstPage**, MidPage**> astTable_ = nullptr;
  std::vector<LocalPage*> localPages_;
  std::vector<LocalPage*> preludePages_;
  core::LinkStore<const Key*, V> fallback_;
};

template <class V, ast::DenseNodeClass NodeClass, core::LinkPages AstLayout = defaultDenseLinkLayout<V>,
          core::LinkPages LocalLayout = AstLayout, bool FlatPageTable = false>
using NodeLinkStore = DenseLinkStore<ast::Node, V, false, NodeClass, AstLayout, LocalLayout, FlatPageTable>;

template <class V, core::LinkPages AstLayout = defaultDenseLinkLayout<V>, core::LinkPages LocalLayout = AstLayout,
          bool FlatPageTable = false>
using SymbolLinkStore =
    DenseLinkStore<ast::Symbol, V, true, ast::DenseNodeClass::None, AstLayout, LocalLayout, FlatPageTable>;

}  // namespace tspp::checker

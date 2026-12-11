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
  // Store mode with several threads: other tasks add links here, so the fallback map takes shard locks. Call before the
  // store has links.
  void setShared() { fallback_.setShared(); }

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
    src.forEachAstPage([&](uint32_t pageIdx, const AstPage* page) {
      forEachLink(page, [&](uint32_t slot, const V& val) { clone(*getAst(pageIdx, slot), val); });
    });
    src.localPages_.forEach([&](size_t p, const LocalPage* page) {
      uint32_t baseIdx = static_cast<uint32_t>(p << kDensePageShift);
      forEachLink(page, [&](uint32_t slot, const V& val) { clone(*getFromPages(preludePages_, baseIdx + slot), val); });
    });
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
    if (astTable_.load(std::memory_order_acquire) != nullptr) {
      s.astPageBytes += FlatPageTable ? size_t{totalPages_} * sizeof(AstPage*) : size_t{midCount_} * sizeof(MidPage*);
    }
    forEachAstPage([&](uint32_t, const AstPage* page) {
      s.astPages++;
      s.astPageBytes += sizeof(AstPage);
      forEachLink(page, [&](uint32_t, const V&) {
        s.astEntries++;
        s.astObjBytes += AstLayout == core::LinkPages::Pointers ? sizeof(V) : 0;
      });
    });
    auto countLocalPages = [&](const PageVector& pages) {
      s.localPageBytes += pages.tableBytes();
      pages.forEach([&](size_t, const LocalPage* page) {
        s.localPages++;
        s.localPageBytes += sizeof(LocalPage);
        forEachLink(page, [&](uint32_t, const V&) {
          s.localEntries++;
          s.localObjBytes += LocalLayout == core::LinkPages::Pointers ? sizeof(V) : 0;
        });
      });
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

  // Every page pointer and slot is installed once with a compare-and-swap and read with an acquire load: in store
  // mode another task's thread may add links here (forwarded keys) while this task reads. Memory for what a caller
  // installs comes from the caller's arena and storage, which only its thread touches; a losing candidate is dropped.
  struct PointerPage {
    std::atomic<V*> slots[kDensePageSize];
  };
  struct InlinePage {
    std::atomic<uint64_t> present{0};
    V slots[kDensePageSize];
  };
  using AstPage = std::conditional_t<AstLayout == core::LinkPages::Inline, InlinePage, PointerPage>;
  using LocalPage = std::conditional_t<LocalLayout == core::LinkPages::Inline, InlinePage, PointerPage>;
  static_assert(AstLayout == core::LinkPages::Pointers || std::is_trivially_destructible_v<V>,
                "inline pages live in the arena, which runs no destructors");
  static_assert(LocalLayout == core::LinkPages::Pointers || std::is_trivially_destructible_v<V>,
                "inline pages live in the arena, which runs no destructors");
  struct MidPage {
    std::atomic<AstPage*> pages[kDenseMidSize];
  };

  template <class T, class Make>
  static T* installOnce(std::atomic<T*>& slot, Make&& make) {
    T* cur = slot.load(std::memory_order_acquire);
    if (cur != nullptr) [[likely]] {
      return cur;
    }
    T* fresh = make();
    if (slot.compare_exchange_strong(cur, fresh, std::memory_order_acq_rel, std::memory_order_acquire)) {
      return fresh;
    }
    return cur;
  }

  // A page table that grows without moving: fixed segments of 1024 pages under an inline directory that covers every
  // dense local index, so a reader never sees a table being reallocated.
  class PageVector {
   public:
    LocalPage* get(size_t i) const {
      auto [seg, off] = locate(i);
      const std::atomic<LocalPage*>* segment = segments_[seg].load(std::memory_order_acquire);
      return segment != nullptr ? segment[off].load(std::memory_order_acquire) : nullptr;
    }
    std::atomic<LocalPage*>& slot(size_t i, core::Arena& arena) {
      auto [seg, off] = locate(i);
      std::atomic<LocalPage*>* segment =
          installOnce(segments_[seg], [&] { return arena.makeArray<std::atomic<LocalPage*>>(kSegmentPages).data(); });
      return segment[off];
    }
    bool empty() const {
      for (const auto& segment : segments_) {
        if (segment.load(std::memory_order_acquire) != nullptr) {
          return false;
        }
      }
      return true;
    }
    template <class Fn>
    void forEach(Fn&& fn) const {
      for (size_t seg = 0; seg < kSegments; ++seg) {
        const std::atomic<LocalPage*>* segment = segments_[seg].load(std::memory_order_acquire);
        if (segment == nullptr) {
          continue;
        }
        size_t first = seg * kSegmentPages;
        for (size_t off = 0; off < kSegmentPages; ++off) {
          if (LocalPage* page = segment[off].load(std::memory_order_acquire); page != nullptr) {
            fn(first + off, page);
          }
        }
      }
    }
    size_t tableBytes() const {
      size_t bytes = 0;
      for (size_t seg = 0; seg < kSegments; ++seg) {
        if (segments_[seg].load(std::memory_order_acquire) != nullptr) {
          bytes += kSegmentPages * sizeof(LocalPage*);
        }
      }
      return bytes;
    }

   private:
    static constexpr size_t kSegmentShift = 10;
    static constexpr size_t kSegmentPages = size_t{1} << kSegmentShift;
    static constexpr size_t kSegments = ((size_t{ast::kMaxDenseLocalIndex} >> kDensePageShift) >> kSegmentShift) + 1;
    static std::pair<size_t, size_t> locate(size_t i) { return {i >> kSegmentShift, i & (kSegmentPages - 1)}; }
    std::atomic<std::atomic<LocalPage*>*> segments_[kSegments] = {};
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

  V* getAst(uint32_t pageIdx, uint32_t slotIdx) { return getAstWith(pageIdx, slotIdx, *arena_, storage_); }

  V* getAstWith(uint32_t pageIdx, uint32_t slotIdx, core::Arena& arena, core::detail::LinkStorage<V>& storage) {
    if (const AstPage* page = astPage(pageIdx); page != nullptr) [[likely]] {
      if (V* link = trySlotLink(page, slotIdx); link != nullptr) [[likely]] {
        return link;
      }
    }
    return installAst(pageIdx, slotIdx, arena, storage);
  }

  [[gnu::noinline]] V* installAst(uint32_t pageIdx, uint32_t slotIdx, core::Arena& arena,
                                  core::detail::LinkStorage<V>& storage) {
    TSPP_ASSERT(pageIdx < totalPages_, "DenseLinkStore AST page index out of range");
    AstPage* page;
    if constexpr (FlatPageTable) {
      std::atomic<AstPage*>* table =
          installOnce(astTable_, [&] { return arena.makeArray<std::atomic<AstPage*>>(totalPages_).data(); });
      page = installOnce(table[pageIdx], [&] { return arena.make<AstPage>(); });
    } else {
      std::atomic<MidPage*>* table =
          installOnce(astTable_, [&] { return arena.makeArray<std::atomic<MidPage*>>(midCount_).data(); });
      MidPage* mid = installOnce(table[pageIdx >> kDenseMidShift], [&] { return arena.make<MidPage>(); });
      page = installOnce(mid->pages[pageIdx & kDenseMidMask], [&] { return arena.make<AstPage>(); });
    }
    return slotLink(page, slotIdx, storage);
  }

  template <class Page>
  static V* slotLink(Page* page, uint32_t slotIdx, core::detail::LinkStorage<V>& storage) {
    if constexpr (std::is_same_v<Page, InlinePage>) {
      uint64_t bit = uint64_t{1} << slotIdx;
      if ((page->present.load(std::memory_order_acquire) & bit) == 0) {
        page->present.fetch_or(bit, std::memory_order_acq_rel);
      }
      return &page->slots[slotIdx];
    } else {
      return installOnce(page->slots[slotIdx], [&] { return storage.create(); });
    }
  }

  template <class Page>
  static V* trySlotLink(const Page* page, uint32_t slotIdx) {
    if constexpr (std::is_same_v<Page, InlinePage>) {
      return (page->present.load(std::memory_order_acquire) & (uint64_t{1} << slotIdx)) != 0
                 ? const_cast<V*>(&page->slots[slotIdx])
                 : nullptr;
    } else {
      return page->slots[slotIdx].load(std::memory_order_acquire);
    }
  }

  template <class Fn>
  void forEachAstPage(Fn&& fn) const {
    for (uint32_t p = 0; p < totalPages_; ++p) {
      if (const AstPage* page = astPage(p); page != nullptr) {
        fn(p, page);
      }
    }
  }

  template <class Page, class Fn>
  static void forEachLink(const Page* page, Fn&& fn) {
    if constexpr (std::is_same_v<Page, InlinePage>) {
      uint64_t bits = page->present.load(std::memory_order_acquire);
      while (bits != 0) {
        uint32_t slot = static_cast<uint32_t>(__builtin_ctzll(bits));
        fn(slot, page->slots[slot]);
        bits &= bits - 1;
      }
    } else {
      for (uint32_t slot = 0; slot < kDensePageSize; ++slot) {
        if (const V* val = page->slots[slot].load(std::memory_order_acquire); val != nullptr) {
          fn(slot, *val);
        }
      }
    }
  }

  const AstPage* astPage(uint32_t pageIdx) const {
    auto* table = astTable_.load(std::memory_order_acquire);
    if (table == nullptr || pageIdx >= totalPages_) {
      return nullptr;
    }
    if constexpr (FlatPageTable) {
      return table[pageIdx].load(std::memory_order_acquire);
    } else {
      const MidPage* mid = table[pageIdx >> kDenseMidShift].load(std::memory_order_acquire);
      return mid != nullptr ? mid->pages[pageIdx & kDenseMidMask].load(std::memory_order_acquire) : nullptr;
    }
  }

  V* tryGetAst(uint32_t pageIdx, uint32_t slotIdx) const {
    const AstPage* page = astPage(pageIdx);
    return page != nullptr ? trySlotLink(page, slotIdx) : nullptr;
  }

  [[gnu::noinline, gnu::cold]] V* getSlow(Key* key, uint64_t raw) {
    if (programOwner_ != nullptr && (!ast::isDenseKey(raw) || ast::denseKeyFileUid(raw) != localUid_)) {
      return programOwner_->getForwarded(key, raw, *arena_, storage_);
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
          return owner->getFromPagesWith(owner->localPages_, localIdx, *arena_, storage_);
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

  V* getFromPages(PageVector& pages, uint32_t localIdx) { return getFromPagesWith(pages, localIdx, *arena_, storage_); }

  static V* getFromPagesWith(PageVector& pages, uint32_t localIdx, core::Arena& arena,
                             core::detail::LinkStorage<V>& storage) {
    if (const LocalPage* page = pages.get(localIdx >> kDensePageShift); page != nullptr) [[likely]] {
      if (V* link = trySlotLink(page, localIdx & kDensePageMask); link != nullptr) [[likely]] {
        return link;
      }
    }
    return installLocal(pages, localIdx, arena, storage);
  }

  [[gnu::noinline]] static V* installLocal(PageVector& pages, uint32_t localIdx, core::Arena& arena,
                                           core::detail::LinkStorage<V>& storage) {
    LocalPage* page =
        installOnce(pages.slot(localIdx >> kDensePageShift, arena), [&] { return arena.make<LocalPage>(); });
    return slotLink(page, localIdx & kDensePageMask, storage);
  }

  static V* tryGetFromPages(const PageVector& pages, uint32_t localIdx) {
    const LocalPage* page = pages.get(localIdx >> kDensePageShift);
    return page != nullptr ? trySlotLink(page, localIdx & kDensePageMask) : nullptr;
  }

  // The program owner's get for a key another task forwarded: like get, but what it installs comes from the caller.
  V* getForwarded(Key* key, uint64_t raw, core::Arena& arena, core::detail::LinkStorage<V>& storage) {
    if (ast::isDenseKeyOfClass(raw, expectedClass)) {
      uint32_t uid = ast::denseKeyFileUid(raw);
      uint32_t localIdx = ast::denseKeyLocalIndex(raw);
      if (uid == localUid_) {
        return getFromPagesWith(localPages_, localIdx, arena, storage);
      }
      if (uint32_t base = lookupPageBase(uid); base != kInvalidPageBase) {
        return getAstWith(base + (localIdx >> kDensePageShift), localIdx & kDensePageMask, arena, storage);
      }
      if (uid == preludeUid_) {
        return getFromPagesWith(preludePages_, localIdx, arena, storage);
      }
      if (ownerLookup_ != nullptr) {
        if (DenseLinkStore* owner = ownerLookup_(ownerContext_, uid); owner != nullptr && owner != this) {
          return owner->getFromPagesWith(owner->localPages_, localIdx, arena, storage);
        }
      }
    }
    return fallback_.getWith(key, storage);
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
  std::atomic<std::conditional_t<FlatPageTable, std::atomic<AstPage*>*, std::atomic<MidPage*>*>> astTable_ = nullptr;
  PageVector localPages_;
  PageVector preludePages_;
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

#pragma once

// Port of tsc/internal/core/linkstore.go: arena-backed link stores and paged dense link stores.
//
// Trivially destructible link types allocate from the caller's Arena with zero per-object teardown. Link types that
// own dynamic containers allocate from a pointer-stable std::deque so their destructors run when the store is
// destroyed.

#include <ankerl/unordered_dense.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <type_traits>

#include "core/arena.hpp"
#include "core/assert.hpp"
#include "core/intern_map.hpp"

namespace tspp::core {

inline constexpr uint32_t linkPageShift = 8;
inline constexpr uint32_t linkPageSize = 1U << linkPageShift;
inline constexpr uint32_t linkPageMask = linkPageSize - 1;

namespace detail {

template <class V, bool Trivial = std::is_trivially_destructible_v<V>>
class LinkStorage;

template <class V>
class LinkStorage<V, true> {
 public:
  explicit LinkStorage(Arena& arena) : arena_(&arena) {}

  V* create() { return arena_->make<V>(); }

 private:
  Arena* arena_;
};

template <class V>
class LinkStorage<V, false> {
 public:
  explicit LinkStorage(Arena& /*arena*/) {}

  V* create() { return &items_.emplace_back(); }

 private:
  std::deque<V> items_;
};

}  // namespace detail

template <class K, class V, class Hash = ankerl::unordered_dense::hash<K>>
class LinkStore {
 public:
  explicit LinkStore(Arena& arena) : storage_(arena) {}
  LinkStore(const LinkStore&) = delete;
  LinkStore& operator=(const LinkStore&) = delete;

  // Store mode (M4): the links of an object that another task created live in that task's store. The lookup returns
  // that store for such a key, or nullptr when the key's links live here.
  using OwnerLookup = LinkStore* (*)(const void* context, const K& key);
  void setOwnerLookup(OwnerLookup lookup, const void* context) {
    ownerLookup_ = lookup;
    ownerContext_ = context;
  }

  // Store mode with several threads: tasks insert into each other's stores, so the entries take shard locks. Call
  // before the store has entries.
  void setShared() { entries_.setShared(); }

  V* get(const K& key) { return getWith(key, storage_); }

  bool has(const K& key) const { return tryGet(key) != nullptr; }

  V* tryGet(const K& key) const {
    if (ownerLookup_ != nullptr) [[unlikely]] {
      if (const LinkStore* owner = ownerLookup_(ownerContext_, key); owner != nullptr && owner != this) {
        return owner->tryGet(key);
      }
    }
    return entries_.find(key);
  }

  bool empty() const { return entries_.empty(); }

  template <class Fn>
  void forEach(Fn&& fn) const {
    entries_.forEach([&](const K& key, V* val) { fn(key, *val); });
  }

  void copyFrom(const LinkStore& src) {
    copyFrom(src, [](V& dst, const V& val) { dst = val; });
  }

  template <class CloneFn>
  void copyFrom(const LinkStore& src, CloneFn&& clone) {
    if (src.empty()) {
      return;
    }
    src.entries_.forEach([&](const K& key, const V* val) { clone(*get(key), *val); });
  }

  size_t bytesAllocated() const { return entries_.size() * (sizeof(K) + sizeof(V*) * 3 + sizeof(V)); }

  // A record another task asks for is created in that task's storage, which only its thread touches, and installed
  // here; if two tasks create one at once, both use the one installed first.
  V* getWith(const K& key, detail::LinkStorage<V>& storage) {
    if (ownerLookup_ != nullptr) [[unlikely]] {
      if (LinkStore* owner = ownerLookup_(ownerContext_, key); owner != nullptr && owner != this) {
        return owner->getWith(key, storage);
      }
    }
    if (V* found = entries_.find(key); found != nullptr) {
      return found;
    }
    return entries_.insert(key, storage.create());
  }

 private:
  OwnerLookup ownerLookup_ = nullptr;
  const void* ownerContext_ = nullptr;

  InternMap<K, V*, Hash> entries_;
  detail::LinkStorage<V> storage_;
};

// How a PagedLinkStore keeps its links. Pointer pages hold a pointer to each link, which is allocated on its own;
// inline pages hold the links themselves, which saves a dependent load per lookup and a pointer per link, but
// constructs a whole page of links on the page's first use. Inline pages suit links no larger than a pointer, the
// default, and larger links that nearly every key gets.
enum class LinkPages : uint8_t { Pointers, Inline };

// A sparse-array store for dense uint64 keys in [0, maxEntries) using a 3-level 8-bit radix tree (256^3 = 16M).
// Keeping a lazy root avoids allocating empty page directories when keys come from high block offsets in a
// long-lived process (such as the conformance runner or a language server).
template <class V, LinkPages Layout = sizeof(V) <= sizeof(V*) && std::is_trivially_destructible_v<V>
                                          ? LinkPages::Inline
                                          : LinkPages::Pointers>
class PagedLinkStore {
 public:
  static constexpr uint64_t maxEntries = uint64_t{1} << (linkPageShift * 3);
  static constexpr LinkPages layout = Layout;

  explicit PagedLinkStore(Arena& arena) : arena_(&arena), storage_(arena) {}
  PagedLinkStore(const PagedLinkStore&) = delete;
  PagedLinkStore& operator=(const PagedLinkStore&) = delete;

  V* get(uint64_t key) {
    TSPP_ASSERT(key < maxEntries, "PagedLinkStore key out of range");
    if (root_ == nullptr) {
      root_ = arena_->make<RootPage>();
    }
    MidPage*& mid = root_->mids[(key >> (linkPageShift * 2)) & linkPageMask];
    if (mid == nullptr) {
      mid = arena_->make<MidPage>();
    }
    Page*& page = mid->pages[(key >> linkPageShift) & linkPageMask];
    if (page == nullptr) {
      page = arena_->make<Page>();
    }
    size_t i = key & linkPageMask;
    if constexpr (Layout == LinkPages::Inline) {
      page->present[i / 64] |= uint64_t{1} << (i % 64);
      return &page->slots[i];
    } else {
      V*& link = page->slots[i];
      if (link == nullptr) {
        link = storage_.create();
      }
      return link;
    }
  }

  bool has(uint64_t key) const { return tryGet(key) != nullptr; }

  V* tryGet(uint64_t key) const {
    if (root_ == nullptr || key >= maxEntries) {
      return nullptr;
    }
    const MidPage* mid = root_->mids[(key >> (linkPageShift * 2)) & linkPageMask];
    if (mid == nullptr) {
      return nullptr;
    }
    Page* page = mid->pages[(key >> linkPageShift) & linkPageMask];
    if (page == nullptr) {
      return nullptr;
    }
    size_t i = key & linkPageMask;
    if constexpr (Layout == LinkPages::Inline) {
      return (page->present[i / 64] >> (i % 64) & 1) != 0 ? &page->slots[i] : nullptr;
    } else {
      return page->slots[i];
    }
  }

  size_t bytesAllocated() const {
    if (root_ == nullptr) {
      return 0;
    }
    size_t total = sizeof(RootPage);
    for (const MidPage* mid : root_->mids) {
      if (mid == nullptr) {
        continue;
      }
      total += sizeof(MidPage);
      for (const Page* page : mid->pages) {
        if (page == nullptr) {
          continue;
        }
        total += sizeof(Page);
        if constexpr (Layout == LinkPages::Pointers) {
          for (const V* slot : page->slots) {
            if (slot != nullptr) {
              total += sizeof(V);
            }
          }
        }
      }
    }
    return total;
  }

 private:
  struct PointerPage {
    V* slots[linkPageSize];
  };
  struct InlinePage {
    // Which slots a get has created; the others hold default links that tryGet does not report.
    uint64_t present[linkPageSize / 64] = {};
    V slots[linkPageSize];
  };
  using Page = std::conditional_t<Layout == LinkPages::Inline, InlinePage, PointerPage>;
  static_assert(Layout == LinkPages::Pointers || std::is_trivially_destructible_v<V>,
                "inline pages live in the arena, which runs no destructors");
  struct MidPage {
    Page* pages[linkPageSize];
  };
  struct RootPage {
    MidPage* mids[linkPageSize];
  };

  Arena* arena_;
  detail::LinkStorage<V> storage_;
  RootPage* root_ = nullptr;
};

}  // namespace tspp::core

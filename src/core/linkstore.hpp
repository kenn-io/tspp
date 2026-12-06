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

  V* get(const K& key) {
    auto [it, inserted] = entries_.try_emplace(key, nullptr);
    if (inserted) {
      it->second = storage_.create();
    }
    return it->second;
  }

  bool has(const K& key) const { return entries_.contains(key); }

  V* tryGet(const K& key) const {
    auto it = entries_.find(key);
    return it == entries_.end() ? nullptr : it->second;
  }

 private:
  ankerl::unordered_dense::map<K, V*, Hash> entries_;
  detail::LinkStorage<V> storage_;
};

// A sparse-array store for dense uint64 keys in [0, maxEntries) using a 3-level 8-bit radix tree (256^3 = 16M).
// Keeping a lazy root avoids allocating empty page directories when keys come from high block offsets in a
// long-lived process (such as the conformance runner or a language server).
template <class V>
class PagedLinkStore {
 public:
  static constexpr uint64_t maxEntries = uint64_t{1} << (linkPageShift * 3);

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
    V*& link = page->slots[key & linkPageMask];
    if (link == nullptr) {
      link = storage_.create();
    }
    return link;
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
    const Page* page = mid->pages[(key >> linkPageShift) & linkPageMask];
    if (page == nullptr) {
      return nullptr;
    }
    return page->slots[key & linkPageMask];
  }

 private:
  struct Page {
    V* slots[linkPageSize];
  };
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

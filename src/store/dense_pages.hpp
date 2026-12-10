#pragma once

// 2-level 64x64 dense page table for task-local per-key storage without hashing.
//
// Each mid page holds 64 leaf pages (4,096 keys) and each leaf page holds 64 Slots. Pages are arena-allocated on
// demand, so untouched key ranges use no memory and destroying the owning arena releases all pages at once.

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

#include "core/arena.hpp"

namespace tspp::store {

template <class Slot>
class DenseLocalPages {
  static_assert(std::is_trivially_destructible_v<Slot>, "DenseLocalPages slots live in an arena");

 public:
  static constexpr uint32_t kLeafShift = 6;
  static constexpr uint32_t kLeafSize = uint32_t{1} << kLeafShift;  // 64 slots
  static constexpr uint32_t kLeafMask = kLeafSize - 1;
  static constexpr uint32_t kMidShift = 6;
  static constexpr uint32_t kMidSize = uint32_t{1} << kMidShift;  // 64 leaf pages = 4,096 slots
  static constexpr uint32_t kMidMask = kMidSize - 1;
  static constexpr uint32_t kRootShift = kLeafShift + kMidShift;  // 12

  struct LeafPage {
    std::array<Slot, kLeafSize> slots{};
  };
  struct MidPage {
    std::array<LeafPage*, kMidSize> pages{};
  };

  Slot* tryGet(uint32_t key) {
    uint32_t rootIdx = key >> kRootShift;
    if (rootIdx >= roots_.size()) {
      return nullptr;
    }
    MidPage* mid = roots_[rootIdx];
    if (mid == nullptr) {
      return nullptr;
    }
    LeafPage* leaf = mid->pages[(key >> kLeafShift) & kMidMask];
    if (leaf == nullptr) {
      return nullptr;
    }
    return &leaf->slots[key & kLeafMask];
  }

  const Slot* tryGet(uint32_t key) const {
    uint32_t rootIdx = key >> kRootShift;
    if (rootIdx >= roots_.size()) {
      return nullptr;
    }
    const MidPage* mid = roots_[rootIdx];
    if (mid == nullptr) {
      return nullptr;
    }
    const LeafPage* leaf = mid->pages[(key >> kLeafShift) & kMidMask];
    if (leaf == nullptr) {
      return nullptr;
    }
    return &leaf->slots[key & kLeafMask];
  }

  Slot& get(uint32_t key, core::Arena& arena) {
    uint32_t rootIdx = key >> kRootShift;
    if (rootIdx >= roots_.size()) {
      roots_.resize(static_cast<size_t>(rootIdx) + 1, nullptr);
    }
    MidPage*& mid = roots_[rootIdx];
    if (mid == nullptr) {
      mid = arena.make<MidPage>();
    }
    LeafPage*& leaf = mid->pages[(key >> kLeafShift) & kMidMask];
    if (leaf == nullptr) {
      leaf = arena.make<LeafPage>();
    }
    return leaf->slots[key & kLeafMask];
  }

  void clear() { roots_.clear(); }
  bool empty() const { return roots_.empty(); }

 private:
  std::vector<MidPage*> roots_;
};

}  // namespace tspp::store

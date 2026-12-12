#pragma once

// A bump allocator for objects that live as long as their owner (a source file's AST, a checker task's types).
// Objects are never freed one by one; the whole arena is released at once. Only trivially destructible types may
// live here, so releasing the arena never needs to run destructors.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace tspp::core {

class Arena {
 public:
  // The growth limit applies to ordinary chunks. A larger single allocation still gets a chunk that fits.
  explicit Arena(size_t initialChunkSize = 4 * 1024, size_t maxChunkSize = 1024 * 1024)
      : maxChunkSize_(std::max<size_t>(maxChunkSize, 1024)),
        nextChunkSize_(std::clamp<size_t>(initialChunkSize, 1024, maxChunkSize_)) {}
  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;
  // Nothing moves an arena, and a defaulted move would leave the source's cursor in the destination's chunks.
  Arena(Arena&&) = delete;
  Arena& operator=(Arena&&) = delete;
  ~Arena();

  template <class T, class... Args>
  T* make(Args&&... args) {
    static_assert(std::is_trivially_destructible_v<T>, "arena objects are never destroyed");
    void* p = allocate(sizeof(T), alignof(T));
    return ::new (p) T{std::forward<Args>(args)...};
  }

  // n value-initialized elements.
  template <class T>
  std::span<T> makeArray(size_t n) {
    static_assert(std::is_trivially_destructible_v<T>, "arena objects are never destroyed");
    if (n == 0) {
      return {};
    }
    T* p = static_cast<T*>(allocate(sizeof(T) * n, alignof(T)));
    std::uninitialized_value_construct_n(p, n);
    return {p, n};
  }

  template <class T>
  std::span<T> copyArray(std::span<const T> items) {
    std::span<T> out = makeArray<T>(items.size());
    std::copy(items.begin(), items.end(), out.begin());
    return out;
  }

  std::string_view copyString(std::string_view s);

  // Bytes handed out so far, including alignment padding.
  size_t bytesUsed() const { return used_; }

  void* allocate(size_t size, size_t align) {
    auto p = (reinterpret_cast<uintptr_t>(cursor_) + (align - 1)) & ~(uintptr_t{align} - 1);
    if (p + size > reinterpret_cast<uintptr_t>(limit_) || cursor_ == nullptr) [[unlikely]] {
      return allocateSlow(size, align);
    }
    used_ += p + size - reinterpret_cast<uintptr_t>(cursor_);
    cursor_ = reinterpret_cast<std::byte*>(p + size);
    return reinterpret_cast<void*>(p);
  }

 private:
  struct Chunk {
    std::byte* data;
    size_t size;
  };

  void* allocateSlow(size_t size, size_t align);

  std::byte* cursor_ = nullptr;
  std::byte* limit_ = nullptr;
  const size_t maxChunkSize_;
  size_t nextChunkSize_;
  size_t used_ = 0;
  std::vector<Chunk> chunks_;
};

}  // namespace tspp::core

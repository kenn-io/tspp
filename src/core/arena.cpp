#include "core/arena.hpp"

#include <mimalloc.h>

#include "core/assert.hpp"

namespace tspp::core {

namespace {

constexpr size_t maxChunkSize = 1024 * 1024;

}  // namespace

Arena::~Arena() {
  for (std::byte* chunk : chunks_) {
    mi_free(chunk);
  }
}

void* Arena::allocateSlow(size_t size, size_t align) {
  size_t chunkSize = std::max(nextChunkSize_, size + align);
  auto* chunk = static_cast<std::byte*>(mi_malloc_aligned(chunkSize, 16));
  if (chunk == nullptr) {
    fatal("out of memory");
  }
  chunks_.push_back(chunk);
  cursor_ = chunk;
  limit_ = chunk + chunkSize;
  nextChunkSize_ = std::min(nextChunkSize_ * 2, maxChunkSize);
  return allocate(size, align);
}

std::string_view Arena::copyString(std::string_view s) {
  if (s.empty()) {
    return {};
  }
  auto* p = static_cast<char*>(allocate(s.size(), 1));
  std::memcpy(p, s.data(), s.size());
  return {p, s.size()};
}

}  // namespace tspp::core

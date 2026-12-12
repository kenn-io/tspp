#include "core/arena.hpp"

#include <new>

#include "core/assert.hpp"

namespace tspp::core {

namespace {

constexpr std::align_val_t kChunkAlign{16};

}  // namespace

Arena::~Arena() {
  for (const Chunk& chunk : chunks_) {
    ::operator delete(chunk.data, chunk.size, kChunkAlign);
  }
}

void* Arena::allocateSlow(size_t size, size_t align) {
  size_t chunkSize = std::max(nextChunkSize_, size + align);
  auto* chunk = static_cast<std::byte*>(::operator new(chunkSize, kChunkAlign, std::nothrow));
  if (chunk == nullptr) {
    fatal("out of memory");
  }
  chunks_.push_back(Chunk{chunk, chunkSize});
  cursor_ = chunk;
  limit_ = chunk + chunkSize;
  nextChunkSize_ = std::min(chunkSize * 2, maxChunkSize_);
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

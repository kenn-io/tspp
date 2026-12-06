#include "core/arena.hpp"

#include <new>

#include "core/assert.hpp"

namespace tspp::core {

namespace {

constexpr size_t maxChunkSize = 1024 * 1024;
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
  if (chunks_.size() == 1 && chunkSize >= 32 * 1024) {
    // A pre-sized first chunk that slightly underestimated grows by 50% instead of doubling into huge slack.
    nextChunkSize_ = std::clamp(chunkSize / 2, size_t{16 * 1024}, maxChunkSize);
  } else {
    nextChunkSize_ = std::min(chunkSize * 2, maxChunkSize);
  }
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

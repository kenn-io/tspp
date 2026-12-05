#pragma once

// Port of tsc/internal/core/text.go.

#include <algorithm>
#include <cstdint>

namespace tspp::core {

// A UTF-8 byte offset into source text. Signed, as in Go, because -1 marks a synthesized position.
using TextPos = int32_t;

class TextRange {
 public:
  constexpr TextRange() = default;
  constexpr TextRange(TextPos pos, TextPos end) : pos_(pos), end_(end) {}

  constexpr TextPos pos() const { return pos_; }
  constexpr TextPos end() const { return end_; }
  constexpr TextPos len() const { return end_ - pos_; }
  constexpr bool isValid() const { return pos_ >= 0 || end_ >= 0; }
  constexpr bool contains(TextPos pos) const { return pos >= pos_ && pos < end_; }
  constexpr bool containsInclusive(TextPos pos) const { return pos >= pos_ && pos <= end_; }
  constexpr bool containsExclusive(TextPos pos) const { return pos_ < pos && pos < end_; }
  constexpr TextRange withPos(TextPos pos) const { return {pos, end_}; }
  constexpr TextRange withEnd(TextPos end) const { return {pos_, end}; }
  constexpr bool containedBy(TextRange other) const { return other.pos_ <= pos_ && other.end_ >= end_; }
  constexpr bool overlaps(TextRange other) const { return std::max(pos_, other.pos_) < std::min(end_, other.end_); }
  // Like overlaps, but touching ranges intersect: [0, 5) intersects [5, 10).
  constexpr bool intersects(TextRange other) const { return std::max(pos_, other.pos_) <= std::min(end_, other.end_); }

  friend constexpr bool operator==(TextRange, TextRange) = default;

 private:
  TextPos pos_ = 0;
  TextPos end_ = 0;
};

constexpr TextRange newTextRange(TextPos pos, TextPos end) { return {pos, end}; }
constexpr TextRange undefinedTextRange() { return {-1, -1}; }

constexpr int compareTextRanges(TextRange r1, TextRange r2) {
  if (int c = r1.pos() - r2.pos(); c != 0) {
    return c;
  }
  return r1.end() - r2.end();
}

}  // namespace tspp::core

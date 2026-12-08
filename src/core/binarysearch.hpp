#pragma once

// Port of tsc/internal/core/binarysearch.go.

#include <cstddef>
#include <span>
#include <utility>

namespace tspp::core {

// Go BinarySearchUniqueFunc: searches x, whose elements cmp orders uniquely, for the one cmp reports as equal. cmp
// gets each probed element's index and value, and returns a negative number when the target lies after it, a
// positive one when it lies before it, and zero on a match. Returns the match's index and true, or the index where
// the target would be inserted and false.
template <class T, class Cmp>
std::pair<int, bool> binarySearchUniqueFunc(std::span<T> x, Cmp&& cmp) {
  int n = static_cast<int>(x.size());
  if (n == 0) {
    return {0, false};
  }
  int low = 0;
  int high = n - 1;
  while (low <= high) {
    int middle = low + ((high - low) >> 1);
    int value = cmp(middle, x[middle]);
    if (value < 0) {
      low = middle + 1;
    } else if (value > 0) {
      high = middle - 1;
    } else {
      return {middle, true};
    }
  }
  return {low, false};
}

}  // namespace tspp::core

#include "core/function_ref.hpp"

#include <gtest/gtest.h>

namespace tspp::core {
namespace {

bool isEven(int n) { return n % 2 == 0; }

bool isPositive(const int& n) { return n > 0; }

int countIf(const int* values, int size, FunctionRef<bool(int)> predicate) {
  int count = 0;
  for (int i = 0; i < size; ++i) {
    if (predicate(values[i])) {
      ++count;
    }
  }
  return count;
}

TEST(FunctionRef, CallsALambdaWithItsCaptures) {
  int values[] = {1, 5, 9, 12};
  int limit = 6;
  EXPECT_EQ(countIf(values, 4, [&](int n) { return n > limit; }), 2);
}

TEST(FunctionRef, CallsAFunctionPassedByName) {
  int values[] = {-2, 3, 4, 7};
  EXPECT_EQ(countIf(values, 4, isEven), 2);
  EXPECT_EQ(countIf(values, 4, &isEven), 2);
  // A function whose parameter only converts from the reference's argument type.
  EXPECT_EQ(countIf(values, 4, isPositive), 3);
}

}  // namespace
}  // namespace tspp::core

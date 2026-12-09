// A buried object is never destroyed, and in sanitizer builds the leak checker that runs at exit does not report it.

#include "core/burypointer.hpp"

#include <gtest/gtest.h>

#include <memory>

namespace tspp::core {
namespace {

struct Tracked {
  bool* destroyed;
  int value = 42;
  ~Tracked() { *destroyed = true; }
};

TEST(BuryPointerTest, KeepsTheObjectAliveWithoutDestroyingIt) {
  bool destroyed = false;
  std::unique_ptr<Tracked> owned(new Tracked{&destroyed});
  Tracked* raw = owned.get();
  buryPointer(std::move(owned));
  EXPECT_EQ(owned, nullptr);
  EXPECT_FALSE(destroyed);
  EXPECT_EQ(raw->value, 42);
}

TEST(BuryPointerTest, IgnoresNull) { buryPointer(std::unique_ptr<int>()); }

}  // namespace
}  // namespace tspp::core

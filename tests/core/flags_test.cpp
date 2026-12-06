#include "core/flags.hpp"

#include <gtest/gtest.h>

#include <cstdint>

namespace tspp::core {
namespace {

enum class SampleFlags : uint32_t { None = 0, A = 1 << 0, B = 1 << 1, C = 1 << 2 };
TSPP_BITMASK(SampleFlags)

TEST(Bitmask, GoFlagIdiomsMapToHelpers) {
  SampleFlags flags = SampleFlags::A | SampleFlags::C;
  EXPECT_TRUE(hasFlag(flags, SampleFlags::A | SampleFlags::B));       // x&F != 0
  EXPECT_FALSE(hasAllFlags(flags, SampleFlags::A | SampleFlags::B));  // x&F == F
  flags &= ~SampleFlags::A;                                           // x &^= F
  EXPECT_EQ(flags, SampleFlags::C);
  EXPECT_FALSE(hasFlag(flags, SampleFlags::None));
}

}  // namespace
}  // namespace tspp::core

#pragma once

// Go's panic and debug.Assert. tspp does not throw below the driver: a broken invariant aborts with a message.

#include <source_location>
#include <string_view>

namespace tspp::core {

[[noreturn]] void fatal(std::string_view message, std::source_location where = std::source_location::current());

}  // namespace tspp::core

#define TSPP_ASSERT(condition, message) \
  do {                                  \
    if (!(condition)) [[unlikely]] {    \
      ::tspp::core::fatal(message);     \
    }                                   \
  } while (false)

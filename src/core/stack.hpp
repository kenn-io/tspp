#pragma once

// Go's goroutine stacks grow up to 1 GiB, so tsgo recurses through deeply nested input (the corpus has
// expressions nested ten thousand deep) where a default 8 MiB thread stack overflows. Work that recurses over
// the AST runs on a thread with a stack as large as Go's limit; the address space is reserved, and only the pages
// that the recursion touches are committed.

#include <cstddef>

#include "core/function_ref.hpp"

namespace tspp::core {

inline constexpr size_t goMaxStackSize = size_t{1} << 30;

// Runs fn on a new thread with the given stack size and waits for it.
void callWithStack(size_t stackSize, FunctionRef<void()> fn);

}  // namespace tspp::core

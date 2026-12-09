#pragma once

// Keeps an object alive until the process exits, without ever freeing it. A command-line run ends right after it
// reports its results, and the operating system reclaims the whole address space at once; freeing a program's
// millions of objects one by one first only delays the exit. tsgo's tsc does the same by calling os.Exit.
//
// A buried pointer stays reachable from a static slot, so a leak checker does not report the object.

#include <memory>

namespace tspp::core {

void buryPointer(const void* p);

template <class T>
void buryPointer(std::unique_ptr<T> p) {
  buryPointer(static_cast<const void*>(p.release()));
}

}  // namespace tspp::core

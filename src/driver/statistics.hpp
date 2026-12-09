#pragma once

// Port of tsc/internal/execute/tsc/statistics.go: what --diagnostics and --extendedDiagnostics print after a
// compilation. The parts ported so far report one program.

#include <chrono>
#include <cstdint>
#include <functional>
#include <string_view>

#include "compiler/compiler.hpp"

namespace tspp::driver {

// Go CompileTimes, for the phases tspp runs.
struct CompileTimes {
  std::chrono::steady_clock::duration configTime{};
  std::chrono::steady_clock::duration parseTime{};
  std::chrono::steady_clock::duration bindTime{};
  std::chrono::steady_clock::duration checkTime{};
  std::chrono::steady_clock::duration totalTime{};
};

struct Statistics {
  int64_t files = 0;
  int64_t lines = 0;
  int64_t identifiers = 0;
  int64_t symbols = 0;
  int64_t types = 0;
  int64_t instantiations = 0;
  // Go reports the Go heap after a collection and its allocation count; tspp reports its peak resident set and no
  // allocation count, which its allocators do not keep.
  int64_t memoryUsedKiB = 0;
  int64_t memoryAllocs = 0;
  const CompileTimes* compileTimes = nullptr;

  void report(const std::function<void(std::string_view)>& write) const;
};

Statistics statisticsFromProgram(compiler::Program& program, const CompileTimes& compileTimes);

}  // namespace tspp::driver

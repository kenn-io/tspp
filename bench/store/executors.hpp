#pragma once

// Three ways to run a workload: the serial reference (one thread, plain maps), private stores per thread (as
// tsgo's and tsrs's checkers do), and the shared store.

#include <cstdint>
#include <functional>

#include "report.hpp"
#include "store/commit.hpp"
#include "store/driver.hpp"
#include "workload.hpp"

namespace tspp::store::workload {

struct Counters {
  uint64_t computed = 0;
  uint64_t hits = 0;
  uint64_t misses = 0;
  uint64_t recordProperties = 0;  // record properties computed
  DriverStats driver;
};

struct StoreOptions {
  int threads = 1;
  Validator validator;
  // Orders the first attempts, heaviest first; defaults to program order.
  std::function<uint64_t(FileId)> weight;
};

Report runSerial(const Workload& workload, Counters& counters);
Report runPrivate(const Workload& workload, int threads, Counters& counters);
Report runStore(const Workload& workload, const StoreOptions& options, Counters& counters);
inline Report runStore(const Workload& workload, int threads, Counters& counters) {
  return runStore(workload, StoreOptions{.threads = threads}, counters);
}

}  // namespace tspp::store::workload

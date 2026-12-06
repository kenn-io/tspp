#pragma once

// Zero-overhead-when-off sampling CPU profiler emitting standard pprof protobuf (perftools.profiles.Profile).
//
// Activated when TSPP_CPUPROFILE=<path> is set in the environment (optional TSPP_CPUPROFILE_HZ=<hz>, default 1000),
// or directly via ScopedCpuProfile(path, hz) in tests. Works on Linux without CAP_PERFMON or perf_event_paranoid
// changes by sampling via ITIMER_PROF / SIGPROF across all threads. Full call stacks are unwound via frame pointers
// in the `profile` CMake preset (TSPP_FRAME_POINTERS); other presets record leaf PCs safely.

#include <cstdint>
#include <string>

namespace tspp::core {

struct CpuProfileStats {
  uint64_t samples = 0;
  uint64_t dropped = 0;
  uint64_t mappings = 0;
  uint64_t locations = 0;
};

class ScopedCpuProfile {
 public:
  // Activates only if TSPP_CPUPROFILE is set and non-empty in the environment.
  ScopedCpuProfile();
  // Activates explicitly, writing a pprof protobuf file to outputPath on stop()/destruction.
  explicit ScopedCpuProfile(std::string outputPath, int hz = 1000);

  ScopedCpuProfile(const ScopedCpuProfile&) = delete;
  ScopedCpuProfile& operator=(const ScopedCpuProfile&) = delete;
  ~ScopedCpuProfile();

  bool active() const { return active_; }
  // Stops sampling early and flushes the profile. Safe to call multiple times; destructor calls it if still active.
  CpuProfileStats stop();

 private:
  void start(std::string outputPath, int hz);

  bool active_ = false;
  std::string outputPath_;
};

}  // namespace tspp::core

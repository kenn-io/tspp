#include "core/cpuprofile.hpp"

#include <gtest/gtest.h>

#ifdef __linux__
#include <signal.h>
#include <time.h>
#include <unistd.h>
#endif

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace tspp::core {
namespace {

#ifdef __linux__

[[gnu::noinline]] uint64_t burnCpuBatch(uint64_t seed) {
  uint64_t x = seed;
  for (int i = 0; i < 200000; ++i) {
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    x *= 0x2545F4914F6CDD1DULL;
  }
  return x;
}

int64_t currentProcessCpuNanos() {
  struct timespec ts{};
  if (::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) {
    return 0;
  }
  return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + static_cast<int64_t>(ts.tv_nsec);
}

struct WireReader {
  const uint8_t* ptr;
  const uint8_t* end;
  bool ok = true;

  bool eof() const { return ptr >= end; }

  uint64_t readVarint() {
    uint64_t result = 0;
    int shift = 0;
    while (ptr < end && shift < 64) {
      uint8_t byte = *ptr++;
      result |= static_cast<uint64_t>(byte & 0x7FU) << shift;
      if ((byte & 0x80U) == 0) {
        return result;
      }
      shift += 7;
    }
    ok = false;
    return 0;
  }

  std::string_view readBytes() {
    uint64_t len = readVarint();
    if (!ok || len > static_cast<uint64_t>(end - ptr)) {
      ok = false;
      return {};
    }
    std::string_view sv(reinterpret_cast<const char*>(ptr), static_cast<size_t>(len));
    ptr += len;
    return sv;
  }
};

struct DecodedProfile {
  size_t sampleTypes = 0;
  size_t samples = 0;
  uint64_t totalSampleCount = 0;
  size_t mappings = 0;
  size_t locations = 0;
  int64_t durationNanos = 0;
  int64_t period = 0;
  std::vector<std::string> stringTable;
  bool valid = false;
};

DecodedProfile decodeProfile(const std::vector<uint8_t>& bytes) {
  DecodedProfile out;
  WireReader r{bytes.data(), bytes.data() + bytes.size()};
  while (!r.eof() && r.ok) {
    uint64_t tag = r.readVarint();
    uint32_t field = static_cast<uint32_t>(tag >> 3);
    uint32_t wire = static_cast<uint32_t>(tag & 7U);
    if (wire == 0) {
      uint64_t v = r.readVarint();
      if (field == 10) {
        out.durationNanos = static_cast<int64_t>(v);
      } else if (field == 12) {
        out.period = static_cast<int64_t>(v);
      }
    } else if (wire == 2) {
      std::string_view payload = r.readBytes();
      if (!r.ok) {
        return out;
      }
      if (field == 1) {
        out.sampleTypes++;
      } else if (field == 2) {
        out.samples++;
        WireReader sr{reinterpret_cast<const uint8_t*>(payload.data()),
                      reinterpret_cast<const uint8_t*>(payload.data()) + payload.size()};
        size_t locCount = 0;
        std::vector<int64_t> values;
        while (!sr.eof() && sr.ok) {
          uint64_t stag = sr.readVarint();
          uint32_t sfield = static_cast<uint32_t>(stag >> 3);
          uint32_t swire = static_cast<uint32_t>(stag & 7U);
          if (swire != 0) {
            sr.ok = false;
            break;
          }
          uint64_t sv = sr.readVarint();
          if (sfield == 1) {
            locCount++;
          } else if (sfield == 2) {
            values.push_back(static_cast<int64_t>(sv));
          }
        }
        if (!sr.ok || locCount == 0 || values.size() != 2 || values[0] <= 0 || values[1] <= 0) {
          return out;
        }
        out.totalSampleCount += static_cast<uint64_t>(values[0]);
      } else if (field == 3) {
        out.mappings++;
      } else if (field == 4) {
        out.locations++;
      } else if (field == 6) {
        out.stringTable.emplace_back(payload);
      }
    } else {
      r.ok = false;
      break;
    }
  }
  out.valid = r.ok && r.eof();
  return out;
}

TEST(CpuProfileTest, InactiveWhenEnvUnset) {
  std::string saved;
  bool hadEnv = false;
  if (const char* cur = std::getenv("TSPP_CPUPROFILE"); cur != nullptr) {
    hadEnv = true;
    saved = cur;
    ::unsetenv("TSPP_CPUPROFILE");
  }

  ScopedCpuProfile prof;
  EXPECT_FALSE(prof.active());
  CpuProfileStats stats = prof.stop();
  EXPECT_EQ(stats.samples, 0U);
  EXPECT_EQ(stats.mappings, 0U);
  EXPECT_EQ(stats.locations, 0U);

  if (hadEnv) {
    ::setenv("TSPP_CPUPROFILE", saved.c_str(), 1);
  }
}

TEST(CpuProfileTest, CapturesValidPprofProto) {
  std::string path = "/tmp/tspp-cpuprofile-test-" + std::to_string(::getpid()) + ".pb";
  std::remove(path.c_str());

  CpuProfileStats stats;
  uint64_t sink = 0x123456789ABCDEF0ULL;
  {
    ScopedCpuProfile prof(path, 1000);
    ASSERT_TRUE(prof.active());

    // Burn ~40ms of process CPU time so ITIMER_PROF fires reliably even on 250Hz kernels.
    int64_t startCpu = currentProcessCpuNanos();
    for (int iter = 0; iter < 5000; ++iter) {
      sink = burnCpuBatch(sink);
      if (currentProcessCpuNanos() - startCpu >= 40'000'000LL) {
        break;
      }
    }

    stats = prof.stop();
    EXPECT_FALSE(prof.active());
    // A late SIGPROF delivered after stop() must be absorbed instead of killing the process via SIG_DFL.
    EXPECT_EQ(::raise(SIGPROF), 0);
    CpuProfileStats secondStop = prof.stop();
    EXPECT_EQ(secondStop.samples, 0U);
  }

  EXPECT_NE(sink, 0U);
  EXPECT_GT(stats.samples, 0U);
  EXPECT_GT(stats.mappings, 0U);
  EXPECT_GT(stats.locations, 0U);

  std::ifstream in(path, std::ios::binary);
  ASSERT_TRUE(in.is_open());
  std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  in.close();
  std::remove(path.c_str());

  ASSERT_FALSE(bytes.empty());
  DecodedProfile decoded = decodeProfile(bytes);
  ASSERT_TRUE(decoded.valid);
  EXPECT_EQ(decoded.sampleTypes, 2U);
  EXPECT_GT(decoded.samples, 0U);
  EXPECT_EQ(decoded.totalSampleCount, stats.samples);
  EXPECT_EQ(decoded.mappings, stats.mappings);
  EXPECT_EQ(decoded.locations, stats.locations);
  EXPECT_GT(decoded.durationNanos, 0);
  EXPECT_GT(decoded.period, 0);
  ASSERT_FALSE(decoded.stringTable.empty());
  EXPECT_EQ(decoded.stringTable[0], "");
}

#endif  // __linux__

}  // namespace
}  // namespace tspp::core

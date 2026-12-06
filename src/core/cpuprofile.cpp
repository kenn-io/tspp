#include "core/cpuprofile.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#ifdef __linux__
#include <fcntl.h>
#include <signal.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#endif

namespace tspp::core {

namespace {

#ifdef __linux__

constexpr size_t kMaxDepth = 64;
constexpr size_t kNumShards = 16;
constexpr size_t kSlotsPerShard = 1024;  // 16,384 distinct stacks across 16 shards
constexpr size_t kMaxFpRanges = 16;

struct AddrRange {
  uintptr_t start = 0;
  uintptr_t end = 0;
};

struct StackSlot {
  uint64_t hash = 0;
  uint32_t count = 0;
  uint8_t depth = 0;
  std::array<uintptr_t, kMaxDepth> frames{};
};

struct SampleShard {
  std::atomic_flag busy = ATOMIC_FLAG_INIT;
  std::array<StackSlot, kSlotsPerShard> slots{};
};

struct MappingEntry {
  uint64_t start = 0;
  uint64_t limit = 0;
  uint64_t offset = 0;
  std::string filename;
};

struct ProfilerState {
  int hz = 1000;
  int64_t periodNanos = 1'000'000'000LL / 1000;
  int64_t startWallNanos = 0;
  int64_t startCpuNanos = 0;
  std::chrono::steady_clock::time_point startSteady;
  size_t fpRangeCount = 0;
  std::array<AddrRange, kMaxFpRanges> fpSafeRanges{};
  std::atomic<uint64_t> totalSamples{0};
  std::atomic<uint64_t> droppedSamples{0};
  std::array<SampleShard, kNumShards> shards{};
};

int64_t processCpuNanos() {
  struct timespec ts{};
  if (::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) {
    return 0;
  }
  return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + static_cast<int64_t>(ts.tv_nsec);
}

std::atomic<ProfilerState*> gActive{nullptr};
std::atomic<int32_t> gInHandler{0};
std::atomic<bool> gHandlerInstalled{false};

uint64_t hashStack(const uintptr_t* frames, size_t depth) noexcept {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (size_t i = 0; i < depth; ++i) {
    h ^= static_cast<uint64_t>(frames[i]);
    h *= 0x100000001b3ULL;
  }
  return h == 0 ? 1 : h;
}

[[maybe_unused]] bool inFpSafeRange(const ProfilerState* st, uintptr_t pc) noexcept {
  for (size_t i = 0; i < st->fpRangeCount; ++i) {
    if (pc >= st->fpSafeRanges[i].start && pc < st->fpSafeRanges[i].end) {
      return true;
    }
  }
  return false;
}

bool recordInShard(SampleShard& shard, uint64_t h, const uintptr_t* frames, size_t depth) noexcept {
  size_t idx = static_cast<size_t>((h >> 4) & (kSlotsPerShard - 1));
  for (size_t probe = 0; probe < kSlotsPerShard; ++probe) {
    StackSlot& slot = shard.slots[(idx + probe) & (kSlotsPerShard - 1)];
    if (slot.hash == 0) {
      slot.hash = h;
      slot.depth = static_cast<uint8_t>(depth);
      for (size_t i = 0; i < depth; ++i) {
        slot.frames[i] = frames[i];
      }
      slot.count = 1;
      return true;
    }
    if (slot.hash == h && slot.depth == depth) {
      bool eq = true;
      for (size_t i = 0; i < depth; ++i) {
        if (slot.frames[i] != frames[i]) {
          eq = false;
          break;
        }
      }
      if (eq) {
        slot.count++;
        return true;
      }
    }
  }
  return false;
}

void sigprofHandler(int /*sig*/, siginfo_t* /*info*/, void* uctxVoid) {
  gInHandler.fetch_add(1);
  ProfilerState* st = gActive.load();
  if (st == nullptr || uctxVoid == nullptr) {
    gInHandler.fetch_sub(1);
    return;
  }

  auto* uctx = static_cast<const ucontext_t*>(uctxVoid);
  uintptr_t pc = 0;
  uintptr_t fp = 0;
  uintptr_t sp = 0;
#if defined(__x86_64__)
  pc = static_cast<uintptr_t>(uctx->uc_mcontext.gregs[REG_RIP]);
  fp = static_cast<uintptr_t>(uctx->uc_mcontext.gregs[REG_RBP]);
  sp = static_cast<uintptr_t>(uctx->uc_mcontext.gregs[REG_RSP]);
#elif defined(__aarch64__)
  pc = static_cast<uintptr_t>(uctx->uc_mcontext.pc);
  fp = static_cast<uintptr_t>(uctx->uc_mcontext.regs[29]);
  sp = static_cast<uintptr_t>(uctx->uc_mcontext.sp);
#endif

  std::array<uintptr_t, kMaxDepth> frames{};
  size_t depth = 0;
  if (pc != 0) {
    frames[depth++] = pc;
  }

#if defined(TSPP_FRAME_POINTERS) && (defined(__x86_64__) || defined(__aarch64__))
  // Only walk the frame-pointer chain while pc belongs to a binary/library compiled with frame pointers.
  if (inFpSafeRange(st, pc)) {
    constexpr uintptr_t kMaxFrameStep = 1ULL << 20;
    uintptr_t curFp = fp;
    uintptr_t minFp = sp;
    while (depth < kMaxDepth && curFp >= minFp && (curFp & 7U) == 0 && (curFp - minFp) < kMaxFrameStep) {
      const auto* frame = reinterpret_cast<const uintptr_t*>(curFp);
      uintptr_t nextFp = frame[0];
      uintptr_t retPc = frame[1];
      if (retPc == 0) {
        break;
      }
      // Subtract 1 from return address so pprof attributes the sample to the call instruction.
      frames[depth++] = retPc - 1;
      if (!inFpSafeRange(st, retPc)) {
        break;
      }
      if (nextFp <= curFp || (nextFp - curFp) >= kMaxFrameStep) {
        break;
      }
      minFp = curFp;
      curFp = nextFp;
    }
  }
#else
  (void)fp;
  (void)sp;
#endif

  if (depth > 0) {
    uint64_t h = hashStack(frames.data(), depth);
    size_t s0 = static_cast<size_t>(h & (kNumShards - 1));
    bool stored = false;
    for (size_t attempt = 0; attempt < 2; ++attempt) {
      SampleShard& shard = st->shards[(s0 + attempt) & (kNumShards - 1)];
      if (!shard.busy.test_and_set()) {
        stored = recordInShard(shard, h, frames.data(), depth);
        shard.busy.clear();
        break;
      }
    }
    if (stored) {
      st->totalSamples.fetch_add(1);
    } else {
      st->droppedSamples.fetch_add(1);
    }
  }

  gInHandler.fetch_sub(1);
}

std::string readSelfExePath() {
  std::string path(4096, '\0');
  ssize_t n = ::readlink("/proc/self/exe", path.data(), path.size() - 1);
  if (n <= 0) {
    return {};
  }
  path.resize(static_cast<size_t>(n));
  return path;
}

std::vector<MappingEntry> readProcSelfMaps() {
  std::vector<MappingEntry> mappings;
  std::ifstream in("/proc/self/maps");
  std::string line;
  while (std::getline(in, line)) {
    // Format: start-end perms offset dev inode [pathname]
    size_t dash = line.find('-');
    if (dash == std::string::npos) {
      continue;
    }
    size_t sp1 = line.find(' ', dash + 1);
    if (sp1 == std::string::npos) {
      continue;
    }
    size_t sp2 = line.find(' ', sp1 + 1);
    if (sp2 == std::string::npos || sp2 - (sp1 + 1) < 4) {
      continue;
    }
    // Executable mappings only (r-xp).
    if (line[sp1 + 3] != 'x') {
      continue;
    }
    size_t sp3 = line.find(' ', sp2 + 1);
    if (sp3 == std::string::npos) {
      continue;
    }
    uint64_t lo = std::strtoull(line.c_str(), nullptr, 16);
    uint64_t hi = std::strtoull(line.c_str() + dash + 1, nullptr, 16);
    uint64_t offset = std::strtoull(line.c_str() + sp2 + 1, nullptr, 16);

    // Skip dev and inode.
    size_t sp4 = line.find(' ', sp3 + 1);
    if (sp4 == std::string::npos) {
      continue;
    }
    size_t sp5 = line.find(' ', sp4 + 1);
    std::string inode = sp5 == std::string::npos ? line.substr(sp4 + 1) : line.substr(sp4 + 1, sp5 - (sp4 + 1));
    std::string filename;
    if (sp5 != std::string::npos) {
      size_t pathStart = line.find_first_not_of(' ', sp5 + 1);
      if (pathStart != std::string::npos) {
        filename = line.substr(pathStart);
        constexpr std::string_view kDeleted = " (deleted)";
        if (filename.ends_with(kDeleted)) {
          filename.resize(filename.size() - kDeleted.size());
        }
      }
    }
    if (inode == "0" && filename.empty()) {
      continue;
    }
    mappings.push_back(MappingEntry{.start = lo, .limit = hi, .offset = offset, .filename = std::move(filename)});
  }
  return mappings;
}

// Minimal protobuf wire encoder for perftools.profiles.Profile (tags verified against Go runtime/pprof/proto.go).
class ProtoWriter {
 public:
  void writeVarint(uint64_t v) {
    while (v >= 0x80) {
      buf_.push_back(static_cast<uint8_t>((v & 0x7F) | 0x80));
      v >>= 7;
    }
    buf_.push_back(static_cast<uint8_t>(v));
  }

  void writeTag(uint32_t fieldNumber, uint32_t wireType) { writeVarint((uint64_t{fieldNumber} << 3) | wireType); }

  void writeUint64(uint32_t field, uint64_t v) {
    if (v == 0) {
      return;
    }
    writeTag(field, 0);
    writeVarint(v);
  }

  void writeInt64(uint32_t field, int64_t v) {
    if (v == 0) {
      return;
    }
    writeTag(field, 0);
    writeVarint(static_cast<uint64_t>(v));
  }

  void writeRepeatedUint64(uint32_t field, uint64_t v) {
    writeTag(field, 0);
    writeVarint(v);
  }

  void writeRepeatedInt64(uint32_t field, int64_t v) {
    writeTag(field, 0);
    writeVarint(static_cast<uint64_t>(v));
  }

  void writeString(uint32_t field, std::string_view s) {
    writeTag(field, 2);
    writeVarint(s.size());
    const auto* bytes = reinterpret_cast<const uint8_t*>(s.data());
    buf_.insert(buf_.end(), bytes, bytes + s.size());
  }

  void writeMessage(uint32_t field, const ProtoWriter& sub) {
    writeTag(field, 2);
    writeVarint(sub.buf_.size());
    buf_.insert(buf_.end(), sub.buf_.begin(), sub.buf_.end());
  }

  const std::vector<uint8_t>& bytes() const { return buf_; }

 private:
  std::vector<uint8_t> buf_;
};

class StringTable {
 public:
  StringTable() { strings_.emplace_back(""); }  // index 0 must be ""

  int64_t intern(std::string_view s) {
    if (s.empty()) {
      return 0;
    }
    auto [it, inserted] = index_.emplace(std::string(s), static_cast<int64_t>(strings_.size()));
    if (inserted) {
      strings_.push_back(it->first);
    }
    return it->second;
  }

  const std::vector<std::string>& strings() const { return strings_; }

 private:
  std::vector<std::string> strings_;
  std::unordered_map<std::string, int64_t> index_;
};

ProtoWriter encodeValueType(StringTable& strings, std::string_view type, std::string_view unit) {
  ProtoWriter w;
  w.writeInt64(1, strings.intern(type));
  w.writeInt64(2, strings.intern(unit));
  return w;
}

CpuProfileStats writePprof(const std::string& path, const ProfilerState& st) {
  CpuProfileStats stats;
  stats.samples = st.totalSamples.load();
  stats.dropped = st.droppedSamples.load();

  std::vector<MappingEntry> mappings = readProcSelfMaps();
  stats.mappings = mappings.size();

  StringTable strings;
  ProtoWriter profile;

  // Profile.sample_type (field 1): [samples/count, cpu/nanoseconds]
  profile.writeMessage(1, encodeValueType(strings, "samples", "count"));
  profile.writeMessage(1, encodeValueType(strings, "cpu", "nanoseconds"));

  // Map unique PCs to 1-based Location IDs.
  std::unordered_map<uintptr_t, uint64_t> addrToLocId;
  std::vector<uintptr_t> locations;

  auto getLocId = [&](uintptr_t addr) -> uint64_t {
    auto [it, inserted] = addrToLocId.emplace(addr, static_cast<uint64_t>(locations.size() + 1));
    if (inserted) {
      locations.push_back(addr);
    }
    return it->second;
  };

  int64_t periodNanos = st.periodNanos;
  int64_t cpuDeltaNanos = processCpuNanos() - st.startCpuNanos;
  uint64_t totalObserved = stats.samples + stats.dropped;
  if (totalObserved >= 8 && cpuDeltaNanos > 0) {
    periodNanos = std::max<int64_t>(1, cpuDeltaNanos / static_cast<int64_t>(totalObserved));
  }

  // Profile.sample (field 2)
  for (const SampleShard& shard : st.shards) {
    for (const StackSlot& slot : shard.slots) {
      if (slot.hash == 0 || slot.count == 0) {
        continue;
      }
      ProtoWriter sample;
      for (size_t i = 0; i < slot.depth; ++i) {
        sample.writeRepeatedUint64(1, getLocId(slot.frames[i]));
      }
      int64_t count = static_cast<int64_t>(slot.count);
      sample.writeRepeatedInt64(2, count);
      sample.writeRepeatedInt64(2, count * periodNanos);
      profile.writeMessage(2, sample);
    }
  }

  // Profile.mapping (field 3)
  for (size_t i = 0; i < mappings.size(); ++i) {
    const MappingEntry& m = mappings[i];
    ProtoWriter mp;
    mp.writeUint64(1, static_cast<uint64_t>(i + 1));
    mp.writeUint64(2, m.start);
    mp.writeUint64(3, m.limit);
    mp.writeUint64(4, m.offset);
    mp.writeInt64(5, strings.intern(m.filename));
    profile.writeMessage(3, mp);
  }

  // Profile.location (field 4)
  stats.locations = locations.size();
  for (size_t i = 0; i < locations.size(); ++i) {
    uintptr_t addr = locations[i];
    uint64_t mappingId = 0;
    for (size_t m = 0; m < mappings.size(); ++m) {
      if (addr >= mappings[m].start && addr < mappings[m].limit) {
        mappingId = static_cast<uint64_t>(m + 1);
        break;
      }
    }
    ProtoWriter loc;
    loc.writeUint64(1, static_cast<uint64_t>(i + 1));
    loc.writeUint64(2, mappingId);
    loc.writeUint64(3, static_cast<uint64_t>(addr));
    profile.writeMessage(4, loc);
  }

  // Profile.time_nanos (field 9), duration_nanos (field 10), period_type (field 11), period (field 12)
  int64_t durationNanos =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - st.startSteady).count();
  profile.writeInt64(9, st.startWallNanos);
  profile.writeInt64(10, std::max<int64_t>(1, durationNanos));
  profile.writeMessage(11, encodeValueType(strings, "cpu", "nanoseconds"));
  profile.writeInt64(12, periodNanos);

  // Profile.string_table (field 6)
  for (const std::string& s : strings.strings()) {
    profile.writeString(6, s);
  }

  int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
  if (fd < 0) {
    std::fprintf(stderr, "tspp: cpuprofile: cannot open %s for writing\n", path.c_str());
    return stats;
  }
  const std::vector<uint8_t>& data = profile.bytes();
  size_t written = 0;
  while (written < data.size()) {
    ssize_t n = ::write(fd, data.data() + written, data.size() - written);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      std::fprintf(stderr, "tspp: cpuprofile: failed writing %s\n", path.c_str());
      break;
    }
    written += static_cast<size_t>(n);
  }
  ::close(fd);
  return stats;
}

std::string findBuildRoot(const std::string& selfExe) {
  std::string dir = selfExe;
  for (int depth = 0; depth < 6; ++depth) {
    size_t slash = dir.rfind('/');
    if (slash == std::string::npos || slash == 0) {
      break;
    }
    dir.resize(slash);
    std::string marker = dir + "/CMakeCache.txt";
    if (::access(marker.c_str(), F_OK) == 0) {
      return dir + "/";
    }
  }
  return {};
}

#endif  // __linux__

}  // namespace

ScopedCpuProfile::ScopedCpuProfile() {
  const char* path = std::getenv("TSPP_CPUPROFILE");
  if (path == nullptr || *path == '\0') {
    return;
  }
  int hz = 1000;
  if (const char* hzEnv = std::getenv("TSPP_CPUPROFILE_HZ"); hzEnv != nullptr && *hzEnv != '\0') {
    int parsed = std::atoi(hzEnv);
    if (parsed >= 10 && parsed <= 10000) {
      hz = parsed;
    }
  }
  start(path, hz);
}

ScopedCpuProfile::ScopedCpuProfile(std::string outputPath, int hz) {
  if (!outputPath.empty()) {
    start(std::move(outputPath), std::clamp(hz, 10, 10000));
  }
}

ScopedCpuProfile::~ScopedCpuProfile() {
  if (active_) {
    stop();
  }
}

void ScopedCpuProfile::start(std::string outputPath, int hz) {
#ifdef __linux__
  if (gActive.load() != nullptr) {
    return;
  }
  auto* st = new ProfilerState();
  st->hz = hz;
  st->periodNanos = 1'000'000'000LL / hz;
  st->startWallNanos =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  st->startCpuNanos = processCpuNanos();
  st->startSteady = std::chrono::steady_clock::now();

  std::string selfExe = readSelfExePath();
  // Allow frame-pointer walks through both our executable and sibling shared libraries in the same CMake build
  // tree (such as FetchContent's libtbb.so built with the same profile flags).
  std::string buildDir = findBuildRoot(selfExe);
  for (const MappingEntry& m : readProcSelfMaps()) {
    if (st->fpRangeCount >= kMaxFpRanges) {
      break;
    }
    if (!selfExe.empty() && (m.filename == selfExe || (!buildDir.empty() && m.filename.starts_with(buildDir)))) {
      st->fpSafeRanges[st->fpRangeCount++] = AddrRange{m.start, m.limit};
    }
  }

  // Install the handler once and leave it installed after stop() so any SIGPROF still pending on another
  // thread when ITIMER_PROF is disarmed is absorbed safely (gActive == nullptr) instead of hitting SIG_DFL.
  if (!gHandlerInstalled.load()) {
    struct sigaction sa{};
    sa.sa_sigaction = sigprofHandler;
    sa.sa_flags = SA_RESTART | SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    if (::sigaction(SIGPROF, &sa, nullptr) != 0) {
      delete st;
      return;
    }
    gHandlerInstalled.store(true);
  }

  gActive.store(st);
  int64_t intervalUs = std::max<int64_t>(100, 1'000'000LL / hz);
  struct itimerval it{};
  it.it_interval.tv_sec = intervalUs / 1'000'000;
  it.it_interval.tv_usec = intervalUs % 1'000'000;
  it.it_value = it.it_interval;
  if (::setitimer(ITIMER_PROF, &it, nullptr) != 0) {
    gActive.store(nullptr);
    while (gInHandler.load() > 0) {
      // Wait for any in-flight SIGPROF handler to finish reading st.
    }
    delete st;
    return;
  }

#ifndef TSPP_FRAME_POINTERS
  std::fprintf(stderr, "tspp: cpuprofile: leaf-only samples (build with --preset profile for full call stacks)\n");
#endif

  outputPath_ = std::move(outputPath);
  active_ = true;
#else
  (void)outputPath;
  (void)hz;
  std::fprintf(stderr, "tspp: cpuprofile is supported on Linux only\n");
#endif
}

CpuProfileStats ScopedCpuProfile::stop() {
  CpuProfileStats stats;
  if (!active_) {
    return stats;
  }
  active_ = false;
#ifdef __linux__
  struct itimerval zero{};
  ::setitimer(ITIMER_PROF, &zero, nullptr);
  ProfilerState* st = gActive.exchange(nullptr);
  if (st == nullptr) {
    return stats;
  }
  while (gInHandler.load() > 0) {
    // Wait for any in-flight SIGPROF handler that loaded st before gActive was cleared.
  }
  stats = writePprof(outputPath_, *st);
  delete st;
#endif
  return stats;
}

}  // namespace tspp::core

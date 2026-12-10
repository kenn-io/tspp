// store-sim: runs an M4a workload through one executor and prints its timing, report digest and counters, or measures
// the store's operations one at a time.
//
//   store-sim --params <file> --executor serial|private|store --threads N [--report <file>]
//   store-sim --microbench

#include <sys/resource.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "executors.hpp"
#include "store/interner.hpp"
#include "store/program.hpp"
#include "store/table.hpp"
#include "store/task.hpp"
#include "workload.hpp"

namespace {

using namespace tspp::store;
using namespace tspp::store::workload;
using Clock = std::chrono::steady_clock;

double seconds(Clock::time_point start) { return std::chrono::duration<double>(Clock::now() - start).count(); }

double cpuSeconds(const timeval& t) { return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_usec) / 1e6; }

int usage() {
  std::fprintf(stderr,
               "usage: store-sim --params <file> --executor serial|private|store --threads N [--report <file>]\n"
               "       store-sim --microbench\n");
  return 2;
}

// Nanoseconds per operation for the store's primitives, each on one thread.
void microbench() {
  constexpr uint32_t kKeys = 1'000'000;
  constexpr int kRounds = 10;
  auto report = [](const char* what, double secs, double ops) { std::printf("%s ns=%.2f\n", what, secs * 1e9 / ops); };
  Program program({FileLayout{.firstKey = 0, .keyCount = kKeys}});
  SharedTable table(program, kKeys);
  {
    auto start = Clock::now();
    for (int r = 0; r < kRounds; r++) {
      Task task(program);
      task.beginFile(0);
      for (uint32_t k = 0; k < kKeys; k++) {
        task.write(table, 0, k, k + 1);
      }
    }
    report("task-write", seconds(start), double{kKeys} * kRounds);
  }
  {
    Task task(program);
    task.beginFile(0);
    for (uint32_t k = 0; k < kKeys; k++) {
      task.write(table, 0, k, k + 1);
    }
    auto start = Clock::now();
    task.commit();
    report("commit-per-entry", seconds(start), kKeys);
  }
  {
    Task task(program);
    task.beginFile(0);
    uint64_t sum = 0;
    auto start = Clock::now();
    for (int r = 0; r < kRounds; r++) {
      for (uint32_t k = 0; k < kKeys; k++) {
        sum += task.read(table, 0, (k * 2654435761u) % kKeys);
      }
    }
    report("shared-read-hit", seconds(start), double{kKeys} * kRounds);
    std::printf("checksum=%llu\n", static_cast<unsigned long long>(sum));
  }
  {
    Program empty({FileLayout{.firstKey = 0, .keyCount = kKeys}});
    SharedTable missing(empty, kKeys);
    Task task(empty);
    task.beginFile(0);
    uint64_t sum = 0;
    auto start = Clock::now();
    for (int r = 0; r < kRounds; r++) {
      for (uint32_t k = 0; k < kKeys; k++) {
        sum += task.read(missing, 0, (k * 2654435761u) % kKeys);
      }
    }
    report("shared-read-miss", seconds(start), double{kKeys} * kRounds);
    std::printf("checksum=%llu\n", static_cast<unsigned long long>(sum));
  }
  {
    Task task(program);
    std::vector<uint32_t> words(4);
    auto start = Clock::now();
    for (uint32_t i = 0; i < kKeys; i++) {
      words[0] = i;
      task.intern(words, false);
    }
    report("intern-new", seconds(start), kKeys);
    start = Clock::now();
    for (uint32_t i = 0; i < kKeys; i++) {
      words[0] = i;
      task.intern(words, false);
    }
    report("intern-existing", seconds(start), kKeys);
  }
  {
    SharedTable visitedLocal(program, kKeys, TablePolicy::KeepVisitedFileLocal);
    auto start = Clock::now();
    for (int r = 0; r < kRounds; r++) {
      Task task(program);
      task.beginFile(0);
      for (uint32_t k = 0; k < kKeys; k++) {
        task.write(visitedLocal, 0, k, k + 1);
      }
    }
    report("keep-visited-local-write", seconds(start), double{kKeys} * kRounds);
    Task task(program);
    task.beginFile(0);
    for (uint32_t k = 0; k < kKeys; k++) {
      task.write(visitedLocal, 0, k, k + 1);
    }
    uint64_t sum = 0;
    start = Clock::now();
    for (int r = 0; r < kRounds; r++) {
      for (uint32_t k = 0; k < kKeys; k++) {
        sum += task.read(visitedLocal, 0, (k * 2654435761u) % kKeys);
      }
    }
    report("keep-visited-local-read", seconds(start), double{kKeys} * kRounds);
    std::printf("checksum=%llu\n", static_cast<unsigned long long>(sum));
  }
  {
    RecordTable earlyTable(program, kKeys + kFirstRecordId, ValueKind::Plain, EarlyPublish::Allow);
    Task task(program);
    task.beginFile(0);
    auto start = Clock::now();
    for (uint32_t i = 0; i < kKeys; i++) {
      task.writeEarly(earlyTable, kFirstRecordId + i, i + 1);
    }
    report("early-publish-record", seconds(start), kKeys);
  }
  {
    struct BenchRecord {
      uint32_t a;
      uint32_t b;
    };
    struct BenchTraits {
      uint64_t hashKey(const BenchRecord& k) const {
        uint64_t x = (uint64_t{k.a} << 32) | k.b;
        x ^= x >> 33;
        x *= 0xff51afd7ed558ccdull;
        x ^= x >> 33;
        x *= 0xc4ceb9fe1a85ec53ull;
        return x ^ (x >> 33);
      }
      uint64_t hashRecord(const BenchRecord& r) const { return hashKey(r); }
      bool equals(const BenchRecord& k, const BenchRecord& r) const { return k.a == r.a && k.b == r.b; }
      BenchRecord* construct(tspp::core::Arena& arena, const BenchRecord& k, RecordId) const {
        return arena.make<BenchRecord>(k.a, k.b);
      }
    };
    TypedInterner<BenchRecord, BenchRecord, BenchTraits> interner(kKeys + kFirstRecordId + 16);
    auto start = Clock::now();
    for (uint32_t i = 0; i < kKeys; i++) {
      interner.intern(BenchRecord{.a = i, .b = i ^ 0x9e3779b9u});
    }
    report("typed-intern-new", seconds(start), kKeys);
    uint64_t sum = 0;
    start = Clock::now();
    for (uint32_t i = 0; i < kKeys; i++) {
      sum += interner.intern(BenchRecord{.a = i, .b = i ^ 0x9e3779b9u});
    }
    report("typed-intern-existing", seconds(start), kKeys);
    std::printf("checksum=%llu\n", static_cast<unsigned long long>(sum));
  }
}

}  // namespace

int main(int argc, char** argv) {
  std::string params, executor, reportPath;
  int threads = 1;
  for (int i = 1; i < argc; i++) {
    std::string arg = argv[i];
    if (arg == "--microbench") {
      microbench();
      return 0;
    }
    if (i + 1 >= argc) {
      return usage();
    }
    if (arg == "--params") {
      params = argv[++i];
    } else if (arg == "--executor") {
      executor = argv[++i];
    } else if (arg == "--threads") {
      threads = std::stoi(argv[++i]);
    } else if (arg == "--report") {
      reportPath = argv[++i];
    } else {
      return usage();
    }
  }
  if (params.empty() || executor.empty() || threads < 1) {
    return usage();
  }
  Workload w = generate(loadParameters(params));
  Counters counters;
  rusage before{};
  getrusage(RUSAGE_SELF, &before);
  auto start = Clock::now();
  Report report;
  if (executor == "serial") {
    report = runSerial(w, counters);
  } else if (executor == "private") {
    report = runPrivate(w, threads, counters);
  } else if (executor == "store") {
    // Heaviest files first, by statement count, as the design schedules them.
    report =
        runStore(w,
                 StoreOptions{.threads = threads,
                              .weight = [&w](FileId f) { return static_cast<uint64_t>(w.files[f].statements.size()); }},
                 counters);
  } else {
    return usage();
  }
  double wall = seconds(start);
  rusage after{};
  getrusage(RUSAGE_SELF, &after);
  if (!reportPath.empty()) {
    std::ofstream out(reportPath);
    for (const std::string& line : report.lines) {
      out << line << '\n';
    }
  }
  const DriverStats& d = counters.driver;
  std::printf(
      "executor=%s threads=%d wall=%.3f user=%.3f sys=%.3f digest=%s computed=%llu hits=%llu misses=%llu "
      "commits=%llu rejected=%llu rechecks=%llu lastRoundFiles=%llu lockWait=%.3f discarded=%.3f lastRound=%.3f "
      "hiddenMisses=%llu\n",
      executor.c_str(), threads, wall, cpuSeconds(after.ru_utime) - cpuSeconds(before.ru_utime),
      cpuSeconds(after.ru_stime) - cpuSeconds(before.ru_stime), report.digest().c_str(),
      static_cast<unsigned long long>(counters.computed), static_cast<unsigned long long>(counters.hits),
      static_cast<unsigned long long>(counters.misses), static_cast<unsigned long long>(d.commits),
      static_cast<unsigned long long>(d.rejected), static_cast<unsigned long long>(d.rechecks),
      static_cast<unsigned long long>(d.lastRoundFiles), d.lockWaitSeconds, d.discardedSeconds, d.lastRoundSeconds,
      static_cast<unsigned long long>(d.hiddenMisses));
  return 0;
}

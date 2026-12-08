#include <gtest/gtest.h>

#include <atomic>

#include "executors.hpp"
#include "report.hpp"
#include "workload.hpp"

namespace tspp::store::workload {
namespace {

// Two files that both request P, which depends on Q; both live in file 0.
Workload diamond() {
  Workload w;
  w.workPerComputation = 10;
  FileId f0 = w.addFile();
  Key q = w.addKey(f0, KeyKind::Plain, {}, true);
  Key p = w.addKey(f0, KeyKind::Record, {q});
  w.files[f0].statements.push_back(Statement{.queries = {p}});
  FileId f1 = w.addFile();
  w.addKey(f1, KeyKind::Local, {p});
  w.files[f1].statements.push_back(Statement{.queries = {p, w.files[f1].firstKey}, .fileDiagnostic = true});
  return w;
}

std::function<uint64_t(FileId)> firstFile(FileId first) {
  return [first](FileId f) { return f == first ? uint64_t{1} : uint64_t{0}; };
}

TEST(Workload, DiamondGivesOneReportInBothCommitOrders) {
  Workload w = diamond();
  Counters counters;
  Report serial = runSerial(w, counters);
  EXPECT_EQ(runStore(w, StoreOptions{.threads = 1, .weight = firstFile(0)}, counters), serial);
  EXPECT_EQ(runStore(w, StoreOptions{.threads = 1, .weight = firstFile(1)}, counters), serial);
}

TEST(Workload, InvalidCommitThenRecheckGivesSerialReport) {
  Workload w = diamond();
  Counters serialCounters, storeCounters;
  Report serial = runSerial(w, serialCounters);
  std::atomic<bool> rejected{false};
  Validator rejectOnce = [&](std::span<const PreparedEntry> entries) {
    return entries.empty() || rejected.exchange(true);
  };
  EXPECT_EQ(runStore(w, StoreOptions{.threads = 2, .validator = rejectOnce}, storeCounters), serial);
  EXPECT_EQ(storeCounters.driver.rejected, 1u);
}

TEST(Workload, OrderedReachedFirstByLaterFileThroughCachedParent) {
  // O is order-dependent and R depends on it. File 2 reaches R first in the store's schedule, but file 1 comes
  // first in program order, so the serial answer for O is file 1's.
  Workload w;
  w.workPerComputation = 10;
  FileId f0 = w.addFile();
  Key o = w.addKey(f0, KeyKind::Ordered, {});
  Key r = w.addKey(f0, KeyKind::Plain, {o});
  w.files[f0].statements.push_back(Statement{});
  FileId f1 = w.addFile();
  w.files[f1].statements.push_back(Statement{.queries = {r}});
  FileId f2 = w.addFile();
  w.files[f2].statements.push_back(Statement{.queries = {r, o}});
  Counters counters;
  Report serial = runSerial(w, counters);
  Counters storeCounters;
  EXPECT_EQ(runStore(w, StoreOptions{.threads = 1, .weight = firstFile(f2)}, storeCounters), serial);
  EXPECT_EQ(storeCounters.driver.lastRoundFiles, 1u);  // file 2 computed O before file 1 was final
  EXPECT_EQ(runStore(w, StoreOptions{.threads = 4}, counters), serial);
}

Parameters small(uint32_t files) {
  return Parameters{.files = files,
                    .statementsPerFile = 6,
                    .queriesPerStatement = 3,
                    .orderedFraction = 0.05,
                    .diagnosticFraction = 0.1,
                    .sharedKeys = files * 4,
                    .workPerComputation = 20,
                    .seed = 7};
}

TEST(Workload, DeterministicAcrossThreadCounts) {
  Workload w = generate(small(200));
  Counters counters;
  Report serial = runSerial(w, counters);
  for (int threads : {1, 2, 4, 8, 16, 32}) {
    Counters c;
    EXPECT_EQ(runStore(w, threads, c).digest(), serial.digest()) << threads << " threads";
  }
  Workload tiny = generate(small(8));
  Counters c;
  EXPECT_EQ(runStore(tiny, 64, c), runSerial(tiny, c));
}

TEST(Workload, PrivateEqualsSerial) {
  Parameters p = small(50);
  p.orderedFraction = 0;
  Workload w = generate(p);
  Counters a, b;
  EXPECT_EQ(runPrivate(w, 4, a), runSerial(w, b));
}

}  // namespace
}  // namespace tspp::store::workload

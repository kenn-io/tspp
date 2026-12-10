#include "store/records.hpp"
#include "store/ordered.hpp"
#include "store/program.hpp"
#include "store/table.hpp"
#include "store/task.hpp"

#include <gtest/gtest.h>

#include <array>
#include <latch>
#include <memory>
#include <thread>
#include <vector>

namespace tspp::store {
namespace {

Program oneFile() { return Program({FileLayout{.firstKey = 0, .keyCount = 8}}); }

TEST(Records, EqualContentGivesOneId) {
  Program program = oneFile();
  const std::array<uint32_t, 3> words{1, 2, 3};
  RecordId a = 0, b = 0;
  std::latch start(2);
  std::thread ta([&] {
    Task task(program);
    start.arrive_and_wait();
    a = task.intern(words, false);
  });
  std::thread tb([&] {
    Task task(program);
    start.arrive_and_wait();
    b = task.intern(words, false);
  });
  ta.join();
  tb.join();
  EXPECT_EQ(a, b);
  EXPECT_FALSE(isLocal(a));
  EXPECT_EQ(program.records().size(), 1u);
  EXPECT_TRUE(std::ranges::equal(program.records().contents(a), words));
}

TEST(Records, LocalRecordsStayLocal) {
  Program program = oneFile();
  Task task(program);
  const std::array<uint32_t, 2> words{7, 8};
  RecordId id = task.intern(words, true);
  EXPECT_TRUE(isLocal(id));
  EXPECT_EQ(task.intern(words, true), id);
  EXPECT_EQ(program.records().size(), 0u);
  EXPECT_TRUE(std::ranges::equal(task.contents(id), words));
}

TEST(Records, DiagnosticOfALocalRecordResultPublishesWithItsFile) {
  Program program = oneFile();
  RecordTable table(program, 8);
  Task task(program);
  task.beginFile(0);
  const std::array<uint32_t, 2> words{7, 8};
  RecordId id = task.intern(words, true);
  Diagnostic diagnostic{.file = 0, .statement = 0, .code = 300, .payload = 0};
  task.write(table, id, 5, std::span(&diagnostic, 1));
  ASSERT_EQ(task.commit(), CommitResult::Committed);
  std::vector<Diagnostic> published = program.diagnostics();
  ASSERT_EQ(published.size(), 1u);
  EXPECT_EQ(published[0].code, 300u);
}

TEST(Records, RecordKeyedEntriesVisibleInLogOrder) {
  // Paused after the first record-keyed store: a reader finds the first entry, not the second, and no stamped entry
  // of the same commit.
  Program program = oneFile();
  RecordTable table(program, 64);
  SharedTable stamped(program, 8);
  Task a(program);
  a.beginFile(0);
  const std::array<uint32_t, 1> w1{1}, w2{2};
  RecordId r1 = a.intern(w1, false), r2 = a.intern(w2, false);
  a.write(table, r1, 11);
  a.write(table, r2, 22);
  a.write(stamped, 0, 3, 33);
  std::latch firstStored(1), release(1);
  int stores = 0;
  program.setHooksForTest(CommitHooks{.afterRecordStore = [&](const Task&) {
    if (++stores == 1) {
      firstStored.count_down();
      release.wait();
    }
  }});
  std::thread ta([&] { a.commit(); });
  firstStored.wait();
  Task c(program);
  c.beginFile(0);
  EXPECT_EQ(c.read(table, r1), 11u);
  EXPECT_EQ(c.read(table, r2), 0u);
  EXPECT_EQ(c.read(stamped, 0, 3), 0u);
  release.count_down();
  ta.join();
  c.endStatement();
  EXPECT_EQ(c.read(table, r2), 22u);
}

TEST(Records, ValidatorSeesRecordKeyedEntries) {
  Program program = oneFile();
  RecordTable table(program, 64);
  Task a(program);
  a.beginFile(0);
  RecordId r = a.intern(std::array<uint32_t, 1>{5}, false);
  a.write(table, r, 9);
  size_t seen = 0;
  a.commit([&](std::span<const PreparedEntry> entries) {
    for (const PreparedEntry& e : entries) {
      if (e.recordTable == &table && e.record == r && e.value == 9) {
        seen++;
      }
    }
    return true;
  });
  EXPECT_EQ(seen, 1u);
}

TEST(Records, PublishedDataOutlivesWriter) {
  Program program = oneFile();
  RecordTable table(program, 64);
  const std::array<uint32_t, 2> words{4, 5};
  RecordId published = 0;
  {
    auto a = std::make_unique<Task>(program);
    a->beginFile(0);
    published = a->intern(words, false);
    a->write(table, published, 99);
    ASSERT_EQ(a->commit(), CommitResult::Committed);
  }
  Task b(program);
  RecordId local = b.intern(std::array<uint32_t, 1>{6}, true);
  EXPECT_EQ(local, kLocalBit | 0);
  Task c(program);
  c.beginFile(0);
  EXPECT_EQ(c.read(table, published), 99u);
  EXPECT_TRUE(std::ranges::equal(c.contents(published), words));
}

TEST(RecordsDeathTest, LocalIdNeverPublished) {
  Program program = oneFile();
  SharedTable table(program, 8, ValueKind::Record);
  Task task(program);
  task.beginFile(0);
  EXPECT_DEATH(task.write(table, 0, 1, kLocalBit | 3), "");
}

TEST(Records, RecordStoreConcurrentResizeAndReads) {
  constexpr int kThreads = 8;
  // 8,192 distinct records across 64 shards forces multiple lock-free bucket table resizes.
  constexpr uint32_t kDistinct = 8192;
  Program program = oneFile();
  std::vector<std::vector<RecordId>> observed(kThreads, std::vector<RecordId>(kDistinct, 0));
  std::latch start(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t] {
      Task task(program);
      start.arrive_and_wait();
      for (uint32_t step = 0; step < kDistinct; ++step) {
        uint32_t i = (step * 13u + static_cast<uint32_t>(t) * 991u) % kDistinct;
        std::array<uint32_t, 3> words{i, i ^ 0xa5a5a5a5u, (i & 3u) + 1u};
        RecordId id = task.intern(words, false);
        ASSERT_TRUE(std::ranges::equal(task.contents(id), words));
        observed[t][i] = id;
      }
      for (uint32_t i = 0; i < kDistinct; ++i) {
        std::array<uint32_t, 3> words{i, i ^ 0xa5a5a5a5u, (i & 3u) + 1u};
        ASSERT_EQ(task.intern(words, false), observed[t][i]);
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }
  EXPECT_EQ(program.records().size(), kDistinct);
  for (uint32_t i = 0; i < kDistinct; ++i) {
    for (int t = 1; t < kThreads; ++t) {
      EXPECT_EQ(observed[t][i], observed[0][i]);
    }
  }
}

TEST(Records, EarlyPublishPublishesImmediatelyAndFirstWriterWins) {
  Program program = oneFile();
  RecordTable table(program, 256, ValueKind::Plain, EarlyPublish::Allow);
  Task setup(program);
  constexpr uint32_t kCount = 64;
  std::vector<RecordId> ids;
  ids.reserve(kCount);
  for (uint32_t i = 0; i < kCount; ++i) {
    ids.push_back(setup.intern(std::array<uint32_t, 2>{i, 77}, false));
  }

  // Single-thread early publish is immediately visible before commit and leaves loggedCount == 0.
  Task single(program);
  single.beginFile(0);
  EXPECT_EQ(single.writeEarly(table, ids[0], 123), 123u);
  EXPECT_EQ(single.earlyPublishes(), 1u);
  EXPECT_EQ(single.loggedCount(), 0u);
  Task observer(program);
  observer.beginFile(0);
  EXPECT_EQ(observer.read(table, ids[0]), 123u);

  // 8 threads race writeEarly on ids[1..kCount-1]: every thread gets the exact same canonical winner.
  constexpr int kThreads = 8;
  std::vector<std::vector<uint32_t>> winners(kThreads, std::vector<uint32_t>(kCount, 0));
  std::latch start(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t] {
      Task task(program);
      task.beginFile(0);
      start.arrive_and_wait();
      for (uint32_t i = 1; i < kCount; ++i) {
        winners[t][i] = task.writeEarly(table, ids[i], static_cast<uint32_t>(t + 1) * 1000u + i);
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }
  for (uint32_t i = 1; i < kCount; ++i) {
    uint32_t canonical = observer.read(table, ids[i]);
    EXPECT_NE(canonical, 0u);
    for (int t = 0; t < kThreads; ++t) {
      EXPECT_EQ(winners[t][i], canonical);
    }
  }
}

TEST(Records, HoldBackStopEarlyPublishAndDiagnosticsDeferToCommit) {
  Program program({FileLayout{.firstKey = 0, .keyCount = 4}, FileLayout{.firstKey = 4, .keyCount = 4}});
  RecordTable table(program, 64, ValueKind::Plain, EarlyPublish::Allow);
  OrderedTable ordered(program, 8);
  Task task(program);
  task.beginFile(1);
  RecordId r1 = task.intern(std::array<uint32_t, 1>{1}, false);
  RecordId r2 = task.intern(std::array<uint32_t, 1>{2}, false);
  RecordId r3 = task.intern(std::array<uint32_t, 1>{3}, false);
  RecordId r4 = task.intern(std::array<uint32_t, 1>{4}, false);

  // Nested holdBack defers early publish to commit log.
  {
    Task::HoldBackGuard outer(task);
    EXPECT_EQ(task.holdBackDepth(), 1u);
    EXPECT_FALSE(task.mayPublishEarly());
    {
      Task::HoldBackGuard inner(task);
      EXPECT_EQ(task.holdBackDepth(), 2u);
      EXPECT_EQ(task.writeEarly(table, r1, 10), 10u);
    }
    EXPECT_EQ(task.holdBackDepth(), 1u);
    EXPECT_FALSE(task.mayPublishEarly());
  }
  EXPECT_EQ(task.holdBackDepth(), 0u);
  EXPECT_TRUE(task.mayPublishEarly());
  EXPECT_EQ(task.earlyPublishes(), 0u);
  EXPECT_EQ(task.loggedCount(), 1u);

  Task reader(program);
  reader.beginFile(0);
  EXPECT_EQ(reader.read(table, r1), 0u);

  // An entry with a diagnostic never early-publishes even when holdBack == 0.
  Diagnostic d{.file = 1, .statement = 0, .code = 700, .payload = 0};
  task.write(table, r2, 20, std::span(&d, 1));
  EXPECT_EQ(reader.read(table, r2), 0u);
  EXPECT_EQ(task.earlyPublishes(), 0u);
  EXPECT_EQ(task.loggedCount(), 2u);

  // stopEarlyPublish permanently prevents early publication.
  task.stopEarlyPublish();
  EXPECT_FALSE(task.mayPublishEarly());
  EXPECT_EQ(task.writeEarly(table, r3, 30), 30u);
  EXPECT_EQ(reader.read(table, r3), 0u);
  EXPECT_EQ(task.loggedCount(), 3u);

  ASSERT_EQ(task.commit(), CommitResult::Committed);
  EXPECT_EQ(reader.read(table, r1), 10u);
  EXPECT_EQ(reader.read(table, r2), 20u);
  EXPECT_EQ(reader.read(table, r3), 30u);

  // Writing an OrderedTable entry that sets needsLastRound also disables early publish.
  Task orderedTask(program);
  orderedTask.beginFile(1);
  EXPECT_TRUE(orderedTask.mayPublishEarly());
  orderedTask.write(ordered, 0, 0, 5);
  EXPECT_TRUE(orderedTask.needsLastRound());
  EXPECT_FALSE(orderedTask.mayPublishEarly());
  EXPECT_EQ(orderedTask.writeEarly(table, r4, 40), 40u);
  EXPECT_EQ(reader.read(table, r4), 0u);

  // An active provisional placeholder also disables early publish until replaced by a final write.
  SharedTable shared(program, 8);
  RecordId r5 = reader.intern(std::array<uint32_t, 1>{5}, false);
  RecordId r6 = reader.intern(std::array<uint32_t, 1>{6}, false);
  Task provTask(program);
  provTask.beginFile(0);
  provTask.writeProvisional(shared, 0, 1, 99);
  EXPECT_FALSE(provTask.mayPublishEarly());
  EXPECT_EQ(provTask.writeEarly(table, r5, 50), 50u);
  EXPECT_EQ(reader.read(table, r5), 0u);
  provTask.write(shared, 0, 1, 100);
  EXPECT_TRUE(provTask.mayPublishEarly());
  EXPECT_EQ(provTask.writeEarly(table, r6, 60), 60u);
  EXPECT_EQ(reader.read(table, r6), 60u);
}

TEST(Records, EarlyPublishWinsCleanlyAgainstPausedCommit) {
  Program program = oneFile();
  RecordTable table(program, 64, ValueKind::Plain, EarlyPublish::Allow);
  Task committer(program);
  committer.beginFile(0);
  RecordId r = committer.intern(std::array<uint32_t, 1>{9}, false);

  Diagnostic loserDiag{.file = 0, .statement = 0, .code = 801, .payload = 0};
  {
    Task::HoldBackGuard hold(committer);
    committer.write(table, r, 11, std::span(&loserDiag, 1));
  }

  std::latch decided(1), earlyDone(1);
  program.setHooksForTest(CommitHooks{.afterDecide = [&](const Task&) {
    decided.count_down();
    earlyDone.wait();
  }});
  std::thread t([&] { ASSERT_EQ(committer.commit(), CommitResult::Committed); });
  decided.wait();

  // While committer already decided r is empty (under commitMutex_), another task early-publishes r via CAS!
  Task early(program);
  early.beginFile(0);
  EXPECT_EQ(early.writeEarly(table, r, 99), 99u);
  earlyDone.count_down();
  t.join();

  Task reader(program);
  reader.beginFile(0);
  EXPECT_EQ(reader.read(table, r), 99u);
  // Committer lost the CAS, so its diagnostic for r must not be published.
  EXPECT_TRUE(program.diagnostics().empty());
}

}  // namespace
}  // namespace tspp::store

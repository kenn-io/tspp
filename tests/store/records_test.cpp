#include "store/records.hpp"
#include "store/program.hpp"
#include "store/table.hpp"
#include "store/task.hpp"

#include <gtest/gtest.h>

#include <array>
#include <latch>
#include <memory>
#include <thread>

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

}  // namespace
}  // namespace tspp::store

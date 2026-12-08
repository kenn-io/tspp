#include "store/driver.hpp"
#include "store/ordered.hpp"
#include "store/program.hpp"
#include "store/table.hpp"
#include "store/task.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>

namespace tspp::store {
namespace {

// `n` files of four keys each.
Program files(uint32_t n) {
  std::vector<FileLayout> layout;
  for (uint32_t i = 0; i < n; i++) {
    layout.push_back(FileLayout{.firstKey = i * 4, .keyCount = 4});
  }
  return Program(std::move(layout));
}

TEST(Driver, EmptyFileBecomesFinal) {
  Program program = files(3);
  DriverStats stats = runProgram(program, 2, [](Task& task, FileId file) {
    task.beginFile(file);
    return FileOutcome::Done;
  });
  EXPECT_EQ(program.finalPrefix(), 3u);
  EXPECT_EQ(stats.commits, 3u);
}

TEST(Driver, DiscardedTaskLeavesNoEntriesOrDiagnostics) {
  Program program = files(2);
  SharedTable table(program, 8);
  std::atomic<int> attempts{0};
  DriverStats stats = runProgram(program, 2, [&](Task& task, FileId file) {
    task.beginFile(file);
    if (file == 1 && attempts.fetch_add(1) == 0) {
      Diagnostic d{.file = 1, .statement = 0, .code = 500, .payload = 0};
      task.write(table, 1, 5, 9, std::span(&d, 1));
      task.reportInFile(Diagnostic{.file = 1, .statement = 0, .code = 501, .payload = 0});
      return FileOutcome::Recheck;
    }
    return FileOutcome::Done;
  });
  EXPECT_EQ(stats.rechecks, 1u);
  Task reader(program);
  reader.beginFile(1);
  EXPECT_EQ(reader.read(table, 1, 5), 0u);
  EXPECT_TRUE(program.diagnostics().empty());
}

TEST(Driver, OrderedEntryHiddenFromEarlierFile) {
  Program program = files(3);
  OrderedTable table(program, 12);
  program.markFinal(0);
  program.markFinal(1);
  Task later(program);
  later.beginFile(2);
  later.write(table, 0, 1, 42);
  EXPECT_FALSE(later.needsLastRound());
  ASSERT_EQ(later.commit(), CommitResult::Committed);
  Task earlier(program);
  earlier.beginFile(1);
  EXPECT_EQ(earlier.read(table, 0, 1), 0u);
  Task same(program);
  same.beginFile(2);
  EXPECT_EQ(same.read(table, 0, 1), 42u);
}

TEST(Driver, OrderedWriteBeforeFinalPrefixGoesToLastRound) {
  Program program = files(3);
  OrderedTable table(program, 12);
  Task task(program);
  task.beginFile(2);
  task.write(table, 0, 1, 42);
  EXPECT_TRUE(task.needsLastRound());
}

TEST(Driver, LastRoundIsNeverDiscarded) {
  Program program = files(4);
  OrderedTable table(program, 16);
  DriverStats stats = runProgram(program, 4, [&](Task& task, FileId file) {
    task.beginFile(file);
    if (task.read(table, 0, 0) == 0) {
      task.write(table, 0, 0, file + 1);
    }
    return FileOutcome::Done;
  });
  EXPECT_EQ(program.finalPrefix(), 4u);
  // File 0 requests the ordered key first in program order, so the serial answer is file 0's.
  Task reader(program);
  reader.beginFile(3);
  EXPECT_EQ(reader.read(table, 0, 0), 1u);
  EXPECT_LE(stats.lastRoundFiles, 3u);
}

TEST(Driver, RecheckAfterRejectedCommitSucceeds) {
  Program program = files(5);
  SharedTable table(program, 20);
  std::atomic<bool> rejected{false};
  Validator rejectFile3Once = [&](std::span<const PreparedEntry> entries) {
    bool isFile3 = std::ranges::any_of(entries, [](const PreparedEntry& e) { return e.file == 3; });
    return !(isFile3 && !rejected.exchange(true));
  };
  DriverStats stats = runProgram(
      program, 3,
      [&](Task& task, FileId file) {
        task.beginFile(file);
        task.write(table, file, file * 4, file + 1);
        return FileOutcome::Done;
      },
      rejectFile3Once);
  EXPECT_EQ(program.finalPrefix(), 5u);
  EXPECT_EQ(stats.rejected, 1u);
  EXPECT_EQ(stats.rechecks, 1u);
  Task reader(program);
  reader.beginFile(4);
  EXPECT_EQ(reader.read(table, 3, 12), 4u);
}

}  // namespace
}  // namespace tspp::store

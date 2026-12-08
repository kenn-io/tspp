#include "store/driver.hpp"
#include "store/ordered.hpp"
#include "store/program.hpp"
#include "store/table.hpp"
#include "store/task.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <type_traits>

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

// Code written against SharedTable cannot reach an ordered table, so no helper can skip its rank and trust rules.
static_assert(!std::is_convertible_v<OrderedTable&, SharedTable&>);
static_assert(!std::is_convertible_v<const OrderedTable&, const SharedTable&>);

TEST(Driver, OrderedWriteNeedsEarlierFilesFinalBeforeTheTaskStarted) {
  // File 2's task misses the ordered key, then files 0 and 1 finish, file 1 having computed it. The task's snapshot
  // predates file 1's commit, so its own answer is not the serial one even though every earlier file is now final.
  Program program = files(3);
  OrderedTable table(program, 12);
  Task late(program);
  late.beginFile(2);
  EXPECT_EQ(late.read(table, 0, 1), 0u);
  program.markFinal(0);
  Task first(program);
  first.beginFile(1);
  first.write(table, 0, 1, 11);
  ASSERT_EQ(first.commit(), CommitResult::Committed);
  program.markFinal(1);
  late.write(table, 0, 1, 22);
  EXPECT_TRUE(late.needsLastRound());
}

TEST(DriverDeathTest, CommitRefusesATaskThatNeedsTheLastRound) {
  Program program = files(3);
  OrderedTable table(program, 12);
  Task task(program);
  task.beginFile(2);
  task.write(table, 0, 1, 42);
  ASSERT_TRUE(task.needsLastRound());
  EXPECT_DEATH(task.commit(), "");
}

TEST(Driver, ConcurrentOrderedWritesKeepTheSerialAnswer) {
  Program program = files(4);
  OrderedTable table(program, 16);
  runProgram(program, 4, [&](Task& task, FileId file) {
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
}

TEST(Driver, LastRoundIsNeverDiscarded) {
  // A validator that rejects every commit discards each file until it waits for the last round, whose commits
  // bypass the validator: every file still ends final with its results.
  Program program = files(3);
  SharedTable table(program, 12);
  Validator rejectAll = [](std::span<const PreparedEntry>) { return false; };
  DriverStats stats = runProgram(
      program, 2,
      [&](Task& task, FileId file) {
        task.beginFile(file);
        task.write(table, file, file * 4, file + 1);
        return FileOutcome::Done;
      },
      rejectAll);
  EXPECT_EQ(program.finalPrefix(), 3u);
  EXPECT_EQ(stats.lastRoundFiles, 3u);
  EXPECT_EQ(stats.rejected, 9u);
  Task reader(program);
  reader.beginFile(2);
  for (FileId file = 0; file < 3; file++) {
    EXPECT_EQ(reader.read(table, file, file * 4), file + 1);
  }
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

TEST(Driver, RecheckDoesNotStarveOtherFiles) {
  // File 0 waits for file 1 on one thread: its retries must let file 1 run.
  Program program = files(2);
  std::atomic<bool> file1Checked{false};
  int file0Attempts = 0;
  runProgram(program, 1, [&](Task& task, FileId file) {
    task.beginFile(file);
    if (file == 1) {
      file1Checked = true;
      return FileOutcome::Done;
    }
    file0Attempts++;
    return file1Checked ? FileOutcome::Done : FileOutcome::Recheck;
  });
  EXPECT_EQ(file0Attempts, 2);
  EXPECT_EQ(program.finalPrefix(), 2u);
}

TEST(Driver, CheckerRechecksAreBounded) {
  Program program = files(2);
  DriverStats stats = runProgram(program, 2, [](Task& task, FileId file) {
    task.beginFile(file);
    return file == 0 && !task.lastRound() ? FileOutcome::Recheck : FileOutcome::Done;
  });
  EXPECT_EQ(program.finalPrefix(), 2u);
  EXPECT_EQ(stats.lastRoundFiles, 1u);
}

TEST(DriverDeathTest, LastRoundMustComplete) {
  Program program = files(1);
  EXPECT_DEATH(runProgram(program, 1,
                          [](Task& task, FileId file) {
                            task.beginFile(file);
                            return task.lastRound() ? FileOutcome::Recheck : FileOutcome::LastRound;
                          }),
               "");
}

TEST(Driver, FilesStartInProgramOrderWithoutWeight) {
  Program program = files(6);
  std::vector<FileId> started;
  runProgram(program, 1, [&](Task& task, FileId file) {
    task.beginFile(file);
    started.push_back(file);
    return FileOutcome::Done;
  });
  EXPECT_EQ(started, (std::vector<FileId>{0, 1, 2, 3, 4, 5}));
}

TEST(Driver, OneThreadNeverNeedsTheLastRound) {
  // In program order on one thread, every earlier file is final when a file computes an ordered result.
  Program program = files(6);
  OrderedTable table(program, 24);
  DriverStats stats = runProgram(program, 1, [&](Task& task, FileId file) {
    task.beginFile(file);
    if (task.read(table, 0, 0) == 0) {
      task.write(table, 0, 0, file + 1);
    }
    return FileOutcome::Done;
  });
  EXPECT_EQ(stats.lastRoundFiles, 0u);
}

}  // namespace
}  // namespace tspp::store

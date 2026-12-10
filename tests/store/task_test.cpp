#include "store/task.hpp"
#include "store/program.hpp"
#include "store/table.hpp"

#include <gtest/gtest.h>

#include <array>
#include <memory>
#include <vector>

namespace tspp::store {
namespace {

// Two files of eight keys each.
Program twoFiles() {
  return Program({FileLayout{.firstKey = 0, .keyCount = 8}, FileLayout{.firstKey = 8, .keyCount = 8}});
}

TEST(Task, ReadsOwnWritesBeforeCommit) {
  Program program = twoFiles();
  SharedTable table(program, 16);
  Task task(program);
  task.beginFile(0);
  EXPECT_EQ(task.read(table, 1, 9), 0u);
  task.write(table, 1, 9, 7);
  EXPECT_EQ(task.read(table, 1, 9), 7u);
  // Nothing is shared before a commit.
  Task other(program);
  other.beginFile(1);
  EXPECT_EQ(other.read(table, 1, 9), 0u);
}

TEST(Task, ProvisionalWriteIsReadableAndReplaced) {
  Program program = twoFiles();
  SharedTable table(program, 16);
  Task task(program);
  task.beginFile(0);
  task.writeProvisional(table, 0, 3, 1);
  EXPECT_EQ(task.read(table, 0, 3), 1u);
  EXPECT_EQ(task.loggedCount(), 0u);
  task.write(table, 0, 3, 2);
  EXPECT_EQ(task.read(table, 0, 3), 2u);
  EXPECT_EQ(task.loggedCount(), 1u);
}

TEST(Task, SnapshotTakenOnFirstMiss) {
  Program program = twoFiles();
  SharedTable table(program, 16);
  Task task(program);
  task.beginFile(0);
  EXPECT_EQ(task.read(table, 1, 10), 0u);  // the miss takes file 1's snapshot: commit 0
  table.publishForTest(10, 5, 1);
  program.advanceForTest(1);
  EXPECT_EQ(task.read(table, 1, 10), 0u);  // commit 1 does not exist for this statement
  task.endStatement();
  EXPECT_EQ(task.read(table, 1, 10), 5u);
}

TEST(Task, VisitedFileSnapshotHeldUntilNextFile) {
  Program program = twoFiles();
  SharedTable table(program, 16);
  Task task(program);
  task.beginFile(0);
  table.publishForTest(2, 5, 1);
  program.advanceForTest(1);
  EXPECT_EQ(task.read(table, 0, 2), 0u);
  task.endStatement();
  EXPECT_EQ(task.read(table, 0, 2), 0u);  // the visited file does not change during the visit
  task.beginFile(1);
  EXPECT_EQ(task.read(table, 0, 2), 5u);
}

TEST(Task, CountsMissesOnEntriesItsSnapshotHides) {
  Program program = twoFiles();
  SharedTable table(program, 16);
  Task task(program);
  task.beginFile(0);
  EXPECT_EQ(task.read(table, 1, 10), 0u);  // empty: not counted
  table.publishForTest(10, 5, 1);
  program.advanceForTest(1);
  EXPECT_EQ(task.read(table, 1, 10), 0u);  // published after the snapshot: counted
  task.write(table, 1, 10, 6);
  EXPECT_EQ(task.read(table, 1, 10), 6u);  // the task's own answer: not a miss
  EXPECT_EQ(task.hiddenMisses(), 1u);
}

TEST(Task, KeepVisitedFileLocalStaysLocalAndSharesCrossFile) {
  Program program = twoFiles();
  SharedTable table(program, 16, ValueKind::Record, TablePolicy::KeepVisitedFileLocal);
  Task task(program);
  task.beginFile(0);

  // Visited-file entries stay local, allow kLocalBit values, do not log, and publish diagnostics with the file.
  RecordId localRec = task.intern(std::array<uint32_t, 2>{1, 2}, true);
  task.writeProvisional(table, 0, 2, 1);
  EXPECT_EQ(task.read(table, 0, 2), 1u);
  Diagnostic visitedDiag{.file = 0, .statement = 1, .code = 401, .payload = 0};
  DiagnosticPayload visitedPayload = std::make_shared<int>(401);
  task.write(table, 0, 2, localRec, std::span(&visitedDiag, 1), std::span(&visitedPayload, 1));
  EXPECT_EQ(task.read(table, 0, 2), localRec);
  EXPECT_EQ(task.loggedCount(), 0u);

  // Cross-file entries on the same table still share and log normally.
  RecordId sharedRec = task.intern(std::array<uint32_t, 2>{3, 4}, false);
  task.write(table, 1, 9, sharedRec);
  EXPECT_EQ(task.read(table, 1, 9), sharedRec);
  EXPECT_EQ(task.loggedCount(), 1u);

  ASSERT_EQ(task.commit(), CommitResult::Committed);

  Task reader(program);
  reader.beginFile(1);
  // Visited-file entry in file 0 was never published, whereas cross-file entry in file 1 was published and is reused
  // both by a later task visiting file 1 and by another file reading file 1.
  EXPECT_EQ(reader.read(table, 0, 2), 0u);
  EXPECT_EQ(reader.read(table, 1, 9), sharedRec);
  Task crossReader(program);
  crossReader.beginFile(0);
  EXPECT_EQ(crossReader.read(table, 1, 9), sharedRec);

  auto diags = program.diagnostics();
  ASSERT_EQ(diags.size(), 1u);
  EXPECT_EQ(diags[0].code, 401u);
  ASSERT_EQ(program.diagnosticPayloads().size(), 1u);
  EXPECT_EQ(*std::static_pointer_cast<const int>(program.diagnosticPayloads()[0]), 401);
}

TEST(Task, ReuseTaskAcrossCommittedFilesUsesSnapshotWinner) {
  Program program = twoFiles();
  SharedTable table(program, 16, TablePolicy::KeepVisitedFileLocal);
  Task taskA(program), taskB(program);
  taskA.beginFile(0);
  taskB.beginFile(0);

  // Task A computes a cross-file value for file 1/key 9 and a visited-local value for file 0/key 2;
  // task B commits the winning value (22) for file 1/key 9 first.
  taskA.writeProvisional(table, 0, 2, 1);
  taskA.write(table, 0, 2, 77);
  taskA.write(table, 1, 9, 11);
  taskB.write(table, 1, 9, 22);
  ASSERT_EQ(taskB.commit(), CommitResult::Committed);
  ASSERT_EQ(taskA.commit(), CommitResult::Committed);

  // After committing, task A advances cleanly to file 1 and reads the snapshot-visible winner (22).
  taskA.beginFile(1);
  EXPECT_EQ(taskA.read(table, 1, 9), 22u);
  // Task A's visited-local write to file 0 was never published.
  EXPECT_EQ(taskA.read(table, 0, 2), 0u);
}

TEST(TaskDeathTest, BeginFileRejectsPendingWork) {
  Program program = twoFiles();
  SharedTable shared(program, 16);
  SharedTable keepLocal(program, 16, TablePolicy::KeepVisitedFileLocal);
  EXPECT_DEATH(
      {
        Task task(program);
        task.beginFile(0);
        task.write(shared, 0, 2, 11);
        task.beginFile(1);
      },
      "");
  EXPECT_DEATH(
      {
        Task task(program);
        task.beginFile(0);
        task.write(keepLocal, 0, 2, 77);
        task.beginFile(0);
      },
      "");
  EXPECT_DEATH(
      {
        Task task(program);
        task.beginFile(0);
        task.writeProvisional(shared, 1, 9, 7);
        task.beginFile(1);
      },
      "");
}

TEST(Task, ReadsOwnWriteAfterCommitBeforeNextBeginFile) {
  Program program = twoFiles();
  SharedTable table(program, 16);
  Task task(program);
  task.beginFile(0);
  task.write(table, 0, 3, 77);
  ASSERT_EQ(task.commit(), CommitResult::Committed);
  // visitedSnapshot_ is still 0 (predating commit 1), so the task falls back to its local slot.
  EXPECT_EQ(task.read(table, 0, 3), 77u);
}

TEST(Task, LocalRecordInterningGrowsAcrossResizes) {
  Program program = twoFiles();
  Task task(program);
  std::vector<RecordId> ids;
  ids.reserve(200);
  for (uint32_t i = 0; i < 200; ++i) {
    std::array<uint32_t, 3> words{i, i * 3u, i ^ 0x1234u};
    RecordId id = task.intern(words, true);
    EXPECT_TRUE(isLocal(id));
    EXPECT_EQ(id, kLocalBit | i);
    ids.push_back(id);
  }
  for (uint32_t i = 0; i < 200; ++i) {
    std::array<uint32_t, 3> words{i, i * 3u, i ^ 0x1234u};
    EXPECT_EQ(task.intern(words, true), ids[i]);
    EXPECT_TRUE(std::ranges::equal(task.contents(ids[i]), words));
  }
}

}  // namespace
}  // namespace tspp::store

#include "store/task.hpp"
#include "store/program.hpp"
#include "store/table.hpp"

#include <gtest/gtest.h>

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

}  // namespace
}  // namespace tspp::store

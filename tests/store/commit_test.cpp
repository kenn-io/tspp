#include "store/commit.hpp"
#include "store/program.hpp"
#include "store/table.hpp"
#include "store/task.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <latch>
#include <thread>

namespace tspp::store {
namespace {

Program twoFiles() {
  return Program({FileLayout{.firstKey = 0, .keyCount = 8}, FileLayout{.firstKey = 8, .keyCount = 8}});
}

bool hasDiagnostic(const Program& program, uint32_t code) {
  std::vector<Diagnostic> all = program.diagnostics();
  return std::ranges::any_of(all, [&](const Diagnostic& d) { return d.code == code; });
}

TEST(Commit, FirstWriterWins) {
  Program program = twoFiles();
  SharedTable table(program, 16);
  Task a(program), b(program);
  a.beginFile(0);
  b.beginFile(1);
  a.write(table, 1, 9, 1);
  b.write(table, 1, 9, 2);
  EXPECT_EQ(a.commit(), CommitResult::Committed);
  EXPECT_EQ(b.commit(), CommitResult::Committed);
  Task c(program);
  c.beginFile(0);
  EXPECT_EQ(c.read(table, 1, 9), 1u);
}

TEST(Commit, LosingEntryDropsItsDiagnostics) {
  Program program = twoFiles();
  SharedTable table(program, 16);
  Task a(program), b(program);
  a.beginFile(0);
  b.beginFile(1);
  Diagnostic da{.file = 1, .statement = 0, .code = 100, .payload = 0};
  Diagnostic db{.file = 1, .statement = 0, .code = 200, .payload = 0};
  a.write(table, 1, 9, 1, std::span(&da, 1));
  b.write(table, 1, 9, 1, std::span(&db, 1));
  a.commit();
  b.commit();
  EXPECT_TRUE(hasDiagnostic(program, 100));
  EXPECT_FALSE(hasDiagnostic(program, 200));
}

TEST(Commit, TwoPreparedWritersOneWins) {
  Program program = twoFiles();
  SharedTable table(program, 16);
  Task a(program), b(program);
  a.beginFile(0);
  b.beginFile(1);
  Diagnostic da{.file = 1, .statement = 0, .code = 100, .payload = 0};
  Diagnostic db{.file = 1, .statement = 0, .code = 200, .payload = 0};
  a.write(table, 1, 9, 1, std::span(&da, 1));
  b.write(table, 1, 9, 2, std::span(&db, 1));
  std::latch aPrepared(1), bCommitted(1);
  program.setHooksForTest(CommitHooks{.afterPrepare = [&](const Task& t) {
    if (&t == &a) {
      aPrepared.count_down();
      bCommitted.wait();
    }
  }});
  std::thread ta([&] { a.commit(); });
  aPrepared.wait();  // a found the slot empty and has not taken the lock
  b.commit();
  bCommitted.count_down();
  ta.join();
  Task c(program);
  c.beginFile(0);
  EXPECT_EQ(c.read(table, 1, 9), 2u);
  EXPECT_TRUE(hasDiagnostic(program, 200));
  EXPECT_FALSE(hasDiagnostic(program, 100));
}

TEST(Commit, ReaderPausedMidCommitSeesNoStampedEntry) {
  Program program = twoFiles();
  SharedTable table(program, 16);
  Task a(program);
  a.beginFile(1);
  a.write(table, 1, 9, 7);
  std::latch stored(1), release(1);
  program.setHooksForTest(CommitHooks{.beforeAnnounce = [&](const Task&) {
    stored.count_down();
    release.wait();
  }});
  std::thread ta([&] { a.commit(); });
  stored.wait();  // the entry is in its cell, but its commit is not announced
  Task c(program);
  c.beginFile(0);
  EXPECT_EQ(c.read(table, 1, 9), 0u);
  release.count_down();
  ta.join();
  EXPECT_EQ(c.read(table, 1, 9), 0u);  // still the same statement
  c.endStatement();
  EXPECT_EQ(c.read(table, 1, 9), 7u);
}

TEST(Commit, ValidatorRejectsSecondWriter) {
  Program program = twoFiles();
  SharedTable table(program, 16);
  Task a(program), b(program);
  a.beginFile(0);
  b.beginFile(1);
  a.write(table, 1, 9, 1);
  Diagnostic db{.file = 1, .statement = 0, .code = 200, .payload = 0};
  b.write(table, 1, 9, 2, std::span(&db, 1));
  b.write(table, 1, 10, 3);
  Validator rejectFilled = [](std::span<const PreparedEntry> entries) {
    return std::ranges::none_of(
        entries, [](const PreparedEntry& e) { return e.table != nullptr && cellValue(e.table->load(e.key)) != 0; });
  };
  EXPECT_EQ(a.commit(rejectFilled), CommitResult::Committed);
  EXPECT_EQ(b.commit(rejectFilled), CommitResult::Rejected);
  Task c(program);
  c.beginFile(0);
  EXPECT_EQ(c.read(table, 1, 10), 0u);
  EXPECT_FALSE(hasDiagnostic(program, 200));
}

TEST(Commit, ProvisionalWritePinsTheWrittenFilesSnapshot) {
  // A recursive read must see the placeholder even if another task commits the same key meanwhile.
  Program program = twoFiles();
  SharedTable table(program, 16);
  Task a(program), b(program);
  a.beginFile(0);
  b.beginFile(1);
  a.writeProvisional(table, 1, 9, 7);
  b.write(table, 1, 9, 42);
  ASSERT_EQ(b.commit(), CommitResult::Committed);
  EXPECT_EQ(a.read(table, 1, 9), 7u);
}

TEST(Commit, FileDiagnosticsPublishWithFileCommit) {
  Program program = twoFiles();
  Task a(program);
  a.beginFile(0);
  a.reportInFile(Diagnostic{.file = 0, .statement = 3, .code = 300, .payload = 0});
  EXPECT_FALSE(hasDiagnostic(program, 300));
  a.commit();
  EXPECT_TRUE(hasDiagnostic(program, 300));
}

}  // namespace
}  // namespace tspp::store

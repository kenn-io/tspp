#include "store/query_frame.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <vector>

#include "store/driver.hpp"
#include "store/ordered.hpp"
#include "store/program.hpp"
#include "store/table.hpp"
#include "store/task.hpp"

namespace tspp::store {
namespace {

Program twoFiles() {
  return Program({FileLayout{.firstKey = 0, .keyCount = 8}, FileLayout{.firstKey = 8, .keyCount = 8}});
}

std::vector<int> payloadValues(const Program& program) {
  std::vector<int> values;
  for (const DiagnosticPayload& p : program.diagnosticPayloads()) {
    values.push_back(*std::static_pointer_cast<const int>(p));
  }
  std::ranges::sort(values);
  return values;
}

TEST(QueryFrame, NestedFramesCommitBubbleAndDiscard) {
  QueryFrameStack<int> stack;
  stack.emit(1);  // top-level file diagnostic
  {
    QueryFrameStack<int>::Scope outer(stack);
    stack.emit(2);
    {
      QueryFrameStack<int>::Scope cachedInner(stack);
      stack.emit(3);
      stack.emit(4);
      auto peeked = cachedInner.peek();
      ASSERT_EQ(peeked.size(), 2u);
      EXPECT_EQ(peeked[0], 3);
      EXPECT_EQ(peeked[1], 4);
      cachedInner.commitAndDrop();
    }
    {
      QueryFrameStack<int>::Scope speculative(stack);
      stack.emit(99);
      speculative.discard();
    }
    {
      QueryFrameStack<int>::Scope uncachedInner(stack);
      stack.emit(5);
      // Scope exit bubbles 5 into outer.
    }
    auto outerTaken = outer.take();
    EXPECT_EQ(outerTaken, (std::vector<int>{2, 5}));
  }
  stack.emit(6);
  EXPECT_TRUE(stack.empty());
  EXPECT_EQ(stack.drainTopLevel(), (std::vector<int>{1, 6}));
  EXPECT_EQ(stack.bufferedCount(), 0u);
}

TEST(QueryFrame, DiagnosticPayloadWinnerPublishesLoserAndRejectedDrop) {
  Program program = twoFiles();
  SharedTable shared(program, 16);
  RecordTable records(program, 64);

  auto winShared = std::make_shared<int>(10);
  auto loseShared = std::make_shared<int>(20);
  auto winRecord = std::make_shared<int>(30);
  auto loseRecord = std::make_shared<int>(40);
  auto rejectedPayload = std::make_shared<int>(50);
  auto filePayload = std::make_shared<int>(60);

  std::weak_ptr<int> weakLoseShared = loseShared;
  std::weak_ptr<int> weakLoseRecord = loseRecord;
  std::weak_ptr<int> weakRejected = rejectedPayload;

  RecordId rec = 0;
  {
    Task a(program), b(program), c(program);
    a.beginFile(0);
    b.beginFile(1);
    c.beginFile(0);

    rec = a.intern(std::array<uint32_t, 2>{1, 2}, false);
    DiagnosticPayload winSharedP = std::move(winShared);
    DiagnosticPayload loseSharedP = std::move(loseShared);
    DiagnosticPayload winRecordP = std::move(winRecord);
    DiagnosticPayload loseRecordP = std::move(loseRecord);
    DiagnosticPayload rejectedP = std::move(rejectedPayload);

    a.writeWithPayloads(shared, 1, 9, 1, std::span(&winSharedP, 1));
    a.writeWithPayloads(records, rec, 7, std::span(&winRecordP, 1));
    a.reportInFilePayload(std::move(filePayload));
    winSharedP.reset();
    winRecordP.reset();

    b.writeWithPayloads(shared, 1, 9, 2, std::span(&loseSharedP, 1));
    b.writeWithPayloads(records, rec, 8, std::span(&loseRecordP, 1));
    loseSharedP.reset();
    loseRecordP.reset();

    c.writeWithPayloads(shared, 0, 1, 3, std::span(&rejectedP, 1));
    rejectedP.reset();

    ASSERT_EQ(a.commit(), CommitResult::Committed);
    ASSERT_EQ(b.commit(), CommitResult::Committed);
    ASSERT_EQ(c.commit([](std::span<const PreparedEntry>) { return false; }), CommitResult::Rejected);
  }

  EXPECT_TRUE(weakLoseShared.expired());
  EXPECT_TRUE(weakLoseRecord.expired());
  EXPECT_TRUE(weakRejected.expired());
  EXPECT_EQ(payloadValues(program), (std::vector<int>{10, 30, 60}));
}

TEST(QueryFrame, SingleTaskDiscardAndRecheckProducesIdenticalPayloads) {
  auto runAll = [](bool discardFirstAttempt) {
    Program program({FileLayout{.firstKey = 0, .keyCount = 8}, FileLayout{.firstKey = 8, .keyCount = 8},
                     FileLayout{.firstKey = 16, .keyCount = 8}});
    SharedTable decls(program, 24);
    SharedTable exprs(program, 24, TablePolicy::KeepVisitedFileLocal);
    std::vector<int> attempts(3, 0);

    runProgram(program, 1, [&](Task& task, FileId file) {
      task.beginFile(file);
      QueryFrameStack<DiagnosticPayload> frames;

      // Cross-file declaration dependency on file 0 key 1.
      if (task.read(decls, 0, 1) == 0) {
        QueryFrameStack<DiagnosticPayload>::Scope frame(frames);
        frames.emit(std::make_shared<int>(1001));
        task.writeWithPayloads(decls, 0, 1, 42, frame.peek());
        frame.commitAndDrop();
      }
      // Visited-file expression cached locally with a diagnostic.
      Key exprKey = file * 8 + 2;
      if (task.read(exprs, file, exprKey) == 0) {
        QueryFrameStack<DiagnosticPayload>::Scope frame(frames);
        frames.emit(std::make_shared<int>(2000 + static_cast<int>(file)));
        task.writeWithPayloads(exprs, file, exprKey, 77, frame.peek());
        frame.commitAndDrop();
      }
      // Top-level file diagnostic.
      frames.emit(std::make_shared<int>(3000 + static_cast<int>(file)));
      auto topLevel = frames.drainTopLevel();
      task.reportInFilePayloads(topLevel);

      if (discardFirstAttempt && attempts[file]++ == 0) {
        return FileOutcome::Recheck;
      }
      return FileOutcome::Done;
    });

    return payloadValues(program);
  };

  std::vector<int> baseline = runAll(false);
  std::vector<int> rechecked = runAll(true);
  EXPECT_EQ(baseline, (std::vector<int>{1001, 2000, 2001, 2002, 3000, 3001, 3002}));
  EXPECT_EQ(rechecked, baseline);
}

}  // namespace
}  // namespace tspp::store

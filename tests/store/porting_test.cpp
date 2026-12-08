// Three checker patterns written against the store, each in the shape of its Go original, so the API is checked
// against real use before M4 ports the checker onto it.

#include "store/program.hpp"
#include "store/records.hpp"
#include "store/table.hpp"
#include "store/task.hpp"

#include <gtest/gtest.h>

#include <array>

namespace tspp::store {
namespace {

Program oneFile() { return Program({FileLayout{.firstKey = 0, .keyCount = 8}}); }

constexpr uint32_t kCircularConstraintType = 1;
constexpr uint32_t kStringType = 2;

// checkComputedPropertyName: links.resolvedType is set to circularConstraintType before the expression is checked,
// so a recursive request for the same name sees the placeholder; the answer replaces it.
struct ComputedNames {
  Task& task;
  SharedTable& resolvedType;
  int recursiveReads = 0;

  uint32_t checkComputedPropertyName(Key node, bool recurse) {
    if (uint32_t resolved = task.read(resolvedType, 0, node); resolved != 0) {
      return resolved;
    }
    task.writeProvisional(resolvedType, 0, node, kCircularConstraintType);
    if (recurse) {
      EXPECT_EQ(checkComputedPropertyName(node, false), kCircularConstraintType);
      recursiveReads++;
    }
    task.write(resolvedType, 0, node, kStringType);
    return kStringType;
  }
};

TEST(Porting, ProvisionalPlaceholderThenAnswer) {
  Program program = oneFile();
  SharedTable resolvedType(program, 8);
  Task task(program);
  task.beginFile(0);
  ComputedNames names{.task = task, .resolvedType = resolvedType};
  EXPECT_EQ(names.checkComputedPropertyName(3, true), kStringType);
  EXPECT_EQ(names.recursiveReads, 1);
  ASSERT_EQ(task.commit(), CommitResult::Committed);
  Task other(program);
  other.beginFile(0);
  EXPECT_EQ(other.read(resolvedType, 0, 3), kStringType);
}

constexpr uint32_t kInCheckIdentifier = 1;

// getNarrowedTypeOfSymbol: NodeCheckFlags.InCheckIdentifier is set on the parent's links around the recursive call
// to getTypeForBindingElementParent and cleared after, so the recursion does not narrow again.
struct Narrowing {
  Task& task;
  TaskLocalTable& flags;
  int narrowings = 0;

  void getNarrowedTypeOfSymbol(Key parent, int depth) {
    if ((flags.get(parent) & kInCheckIdentifier) == 0) {
      flags.set(parent, flags.get(parent) | kInCheckIdentifier);
      narrowings++;
      if (depth > 0) {
        getNarrowedTypeOfSymbol(parent, depth - 1);
      }
      flags.set(parent, flags.get(parent) & ~kInCheckIdentifier);
    }
  }
};

TEST(Porting, FlagSetAndClearedAroundRecursion) {
  Program program = oneFile();
  Task task(program);
  task.beginFile(0);
  TaskLocalTable flags;
  Narrowing narrowing{.task = task, .flags = flags};
  narrowing.getNarrowedTypeOfSymbol(5, 3);
  EXPECT_EQ(narrowing.narrowings, 1);
  EXPECT_EQ(flags.get(5), 0u);
  EXPECT_EQ(task.loggedCount(), 0u);
}

// Variance links: Go tells a nil slice (not computed) from an empty one (computed, as when a cycle cut the
// measurement short). The value encoding gives the empty list a reserved non-zero value below kFirstRecordId; other
// lists are records.
constexpr uint32_t kEmptyVariances = 1;
static_assert(kEmptyVariances < kFirstRecordId);

TEST(Porting, ComputedEmptyDistinctFromUncomputed) {
  Program program = oneFile();
  SharedTable variances(program, 8, ValueKind::Record);
  Task task(program);
  task.beginFile(0);
  EXPECT_EQ(task.read(variances, 0, 2), 0u);
  task.write(variances, 0, 2, kEmptyVariances);
  RecordId list = task.intern(std::array<uint32_t, 2>{3, 1}, false);
  ASSERT_NE(list, kEmptyVariances);
  task.write(variances, 0, 4, list);
  ASSERT_EQ(task.commit(), CommitResult::Committed);
  Task other(program);
  other.beginFile(0);
  EXPECT_EQ(other.read(variances, 0, 2), kEmptyVariances);
  EXPECT_EQ(other.read(variances, 0, 4), list);
  EXPECT_EQ(other.read(variances, 0, 6), 0u);
}

}  // namespace
}  // namespace tspp::store

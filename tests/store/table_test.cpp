#include "store/table.hpp"
#include "store/cells.hpp"

#include <gtest/gtest.h>

namespace tspp::store {
namespace {

TEST(Table, FrozenTableReadsZeroUntilSet) {
  FrozenTable table(16);
  EXPECT_EQ(table.get(7), 0u);
  table.set(7, 42);
  EXPECT_EQ(table.get(7), 42u);
  EXPECT_EQ(table.get(8), 0u);
}

TEST(Table, CellPacksValueAndStamp) {
  EXPECT_EQ(cellValue(packCell(5, 9)), 5u);
  EXPECT_EQ(cellStamp(packCell(5, 9)), 9u);
  EXPECT_EQ(cellValue(packCell(0xffffffffu, 0xfffffffeu)), 0xffffffffu);
  EXPECT_EQ(cellStamp(packCell(0xffffffffu, 0xfffffffeu)), 0xfffffffeu);
}

TEST(Table, TaskLocalTableSetsAndClears) {
  TaskLocalTable table;
  EXPECT_EQ(table.get(3), 0u);
  table.set(3, 11);
  EXPECT_EQ(table.get(3), 11u);
  table.clear(3);
  EXPECT_EQ(table.get(3), 0u);
}

TEST(Table, LargeTableTouchesOnlyWrittenPages) {
  // A billion cells reserve 8 GiB of address space; only the page written below becomes resident.
  CellArray cells(size_t{1} << 30);
  EXPECT_EQ(cells.capacity(), size_t{1} << 30);
  cells.at(size_t{1} << 29).store(packCell(1, 2));
  EXPECT_EQ(cellValue(cells.at(size_t{1} << 29).load()), 1u);
  EXPECT_EQ(cells.at(0).load(), 0u);
}

TEST(Table, ZeroCapacityTableIsUsable) {
  // A program with no keys still has tables; they hold nothing and map no memory.
  CellArray cells(0);
  EXPECT_EQ(cells.capacity(), 0u);
  FrozenTable table(0);
}

TEST(TableDeathTest, OutOfRangeKeyAsserts) {
  FrozenTable table(4);
  EXPECT_DEATH(table.get(4), "");
  EXPECT_DEATH(table.set(4, 1), "");
}

}  // namespace
}  // namespace tspp::store

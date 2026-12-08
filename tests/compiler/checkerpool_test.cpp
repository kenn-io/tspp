// Ports of the association tests in tsc/internal/compiler/checkerpool_test.go.

#include "compiler/checkerpool.hpp"

#include <gtest/gtest.h>

#include <vector>

namespace tspp::compiler {
namespace {

TEST(CheckerPool, BaseWeightCountsNodesAndHundredsOfBytes) {
  EXPECT_EQ(getCheckerAssociationBaseWeight(100, 2500), 125);
}

TEST(CheckerPool, PrioritizesSourceFilesUpToHalfACheckerOfDeclarations) {
  EXPECT_TRUE(shouldPrioritizeSourceFiles(1000, 100, 4));
  EXPECT_TRUE(shouldPrioritizeSourceFiles(1000, 125, 4));
  EXPECT_FALSE(shouldPrioritizeSourceFiles(1000, 126, 4));
}

TEST(CheckerPool, PolicyPicksOneOfThreeRegimes) {
  auto expect = [](CheckerAssociationPolicy got, CheckerAssociationPolicy want) {
    EXPECT_EQ(got.prioritizeSourceFiles, want.prioritizeSourceFiles);
    EXPECT_EQ(got.sourceFileWeightMultiplier, want.sourceFileWeightMultiplier);
    EXPECT_EQ(got.balancePenaltyMultiplier, want.balancePenaltyMultiplier);
  };
  // Source dominated at any checker count.
  expect(getCheckerAssociationPolicy(1000, 100, 2), {true, 1, 12});
  // Declaration heavy with few checkers.
  expect(getCheckerAssociationPolicy(1000, 400, 2), {false, 1, 1});
  // Source dominated with many checkers.
  expect(getCheckerAssociationPolicy(1000, 50, 8), {true, 1, 12});
  // Declaration heavy with many checkers.
  expect(getCheckerAssociationPolicy(1000, 400, 4), {false, 4, 16});
}

TEST(CheckerPool, OrderPutsHeavierSourceFilesFirst) {
  std::vector<int64_t> weights{5, 10, 7, 2};
  EXPECT_EQ(getCheckerAssociationOrder(weights, {true, false, false, true}, true), (std::vector<int>{1, 2, 0, 3}));
  std::vector<int64_t> one{5};
  EXPECT_EQ(getCheckerAssociationOrder(one, {false}, false), std::vector<int>{});
}

TEST(CheckerPool, WeightsNormalizeImportWorkToSyntaxWork) {
  std::vector<int64_t> base{100, 50, 25};
  std::vector<int64_t> imports{0, 1, 3};
  EXPECT_EQ(getCheckerAssociationWeights(base, imports), (std::vector<int64_t>{100, 93, 154}));
  std::vector<int64_t> none{0, 0, 0};
  EXPECT_EQ(getCheckerAssociationWeights(base, none), (std::vector<int64_t>{100, 50, 25}));
}

TEST(CheckerPool, AssociationsBalanceAndKeepComponentsTogether) {
  EXPECT_EQ(getCheckerAssociationsInOrder({}, {}, nullptr, 4, 16), std::vector<int>{});

  std::vector<int64_t> six(6, 1);
  EXPECT_EQ(getCheckerAssociationsInOrder(six, std::vector<std::vector<int>>(6), nullptr, 3, 1),
            (std::vector<int>{0, 1, 2, 0, 1, 2}));

  std::vector<int64_t> three{1, 3, 2};
  EXPECT_EQ(getCheckerAssociationsInOrder(three, std::vector<std::vector<int>>(3), nullptr, 2, 1),
            (std::vector<int>{0, 1, 0}));

  std::vector<std::vector<int>> twoTriangles{{1, 2}, {0, 2}, {0, 1}, {4, 5}, {3, 5}, {3, 4}};
  EXPECT_EQ(getCheckerAssociationsInOrder(six, twoTriangles, nullptr, 2, 1), (std::vector<int>{0, 0, 0, 1, 1, 1}));

  std::vector<int64_t> weights{8, 7, 6, 5, 4, 3, 2, 1};
  std::vector<int> got =
      getCheckerAssociationsInOrder(weights, std::vector<std::vector<int>>(weights.size()), nullptr, 3, 1);
  std::vector<int64_t> loads(3, 0);
  for (size_t i = 0; i < got.size(); i++) {
    loads[got[i]] += weights[i];
  }
  for (int64_t load : loads) {
    EXPECT_LE(load, 13);
  }
}

}  // namespace
}  // namespace tspp::compiler

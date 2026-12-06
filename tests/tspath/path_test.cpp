// Expected values come from running tsgo's tspath at the pin.

#include <gtest/gtest.h>

#include "tspath/path.hpp"

namespace tspp::tspath {
namespace {

TEST(TspathTest, GetNormalizedAbsolutePath) {
  RootedDirectoryPath cwd = rootedDirectoryPathFromAbsolute("/a/b");
  EXPECT_EQ(getNormalizedAbsolutePath("c/../d/./e", cwd), "/a/b/d/e");
  EXPECT_EQ(getNormalizedAbsolutePath("../../../x", cwd), "/x");
  EXPECT_EQ(getNormalizedAbsolutePath("/x//y/", cwd), "/x/y");
  EXPECT_EQ(getNormalizedAbsolutePath("./", cwd), "/a/b");
  EXPECT_EQ(getNormalizedAbsolutePath("c\\d", cwd), "/a/b/c/d");
  EXPECT_EQ(getNormalizedAbsolutePath("/", cwd), "/");
}

TEST(TspathTest, ToRootedPathAndResolve) {
  RootedDirectoryPath cwd = rootedDirectoryPathFromAbsolute("/a/b");
  EXPECT_EQ(toRootedPath("c/../d", cwd).asString(), "/a/b/d");
  EXPECT_EQ(toRootedPath("/x//y/", cwd).asString(), "/x/y");
  EXPECT_EQ(toRootedPath("./e", cwd).asString(), "/a/b/e");
  EXPECT_EQ(toRootedPath("c\\d", cwd).asString(), "/a/b/c/d");
  EXPECT_EQ(cwd.resolveFile("../c/./d.ts").asString(), "/a/c/d.ts");
  EXPECT_EQ(cwd.resolveDirectory("./x/").asString(), "/a/b/x");
}

TEST(TspathTest, RelativePaths) {
  RelativePath relative;
  ASSERT_TRUE(caseSensitive.relativePathFromFile(rootedFilePathFromNormalized("/a/b/tsconfig.json"),
                                                 rootedFilePathFromNormalized("/a/c/d.ts"), relative));
  EXPECT_EQ(relative.asString(), "../c/d.ts");
  EXPECT_EQ(relative.asModuleSpecifier().asString(), "../c/d.ts");
  EXPECT_EQ(convertToRelativePath("/a/x/y", rootedDirectoryPathFromAbsolute("/a/b"), caseSensitive), "../x/y");
}

TEST(TspathTest, ToFileNameLowerCaseKeepsDottedCapitalI) {
  // U+0130 keeps its case: its lowercase form has its own uppercase.
  EXPECT_EQ(toFileNameLowerCase("/A/\xC4\xB0x/\xC3\x9C"
                                "B"),
            "/a/\xC4\xB0x/\xC3\xBC"
            "b");
}

TEST(TspathTest, DynamicSegmentsRoundTrip) {
  std::string encoded = encodeDynamicRelativeURIPath("a/./b\\c.ts");
  EXPECT_EQ(decodeDynamicURIPath(encoded), "a/./b\\c.ts");
  EXPECT_EQ(encodeDynamicRelativeURIPath("plain/path.ts"), "plain/path.ts");
}

}  // namespace
}  // namespace tspp::tspath

namespace tspp::tspath {
namespace {

// Go TestCommonDirectoryOfFiles.
TEST(TspathTest, CommonDirectoryOfFiles) {
  std::vector<RootedFilePath> fileNames = {
      rootedFilePathFromNormalized("/Project/src/a.ts"),
      rootedFilePathFromNormalized("/project/src/nested/b.ts"),
      rootedFilePathFromNormalized("/project/test/c.ts"),
  };
  EXPECT_EQ(caseInsensitive.commonDirectoryOfFiles(fileNames), rootedDirectoryPathFromNormalized("/Project"));
  EXPECT_EQ(caseSensitive.commonDirectoryOfFiles(fileNames), rootedDirectoryPathFromNormalized("/"));
  std::vector<RootedFilePath> dotted = {
      rootedFilePathFromNormalized("/repo/\xc4\xb0project/a.ts"),
      rootedFilePathFromNormalized("/repo/iproject/b.ts"),
  };
  EXPECT_EQ(caseInsensitive.commonDirectoryOfFiles(dotted), rootedDirectoryPathFromNormalized("/repo"));
}

}  // namespace
}  // namespace tspp::tspath

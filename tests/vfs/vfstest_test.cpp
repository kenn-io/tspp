// Ports of tsc/internal/vfs/vfstest/vfstest_test.go (the read-only file system; writing is not ported).

#include "vfs/vfstest/vfstest.hpp"

#include <gtest/gtest.h>

#include <algorithm>

namespace tspp::vfs::vfstest {
namespace {

std::string read(FS& fs, std::string_view path) {
  std::optional<std::string> content = fs.readFile(tspath::rootedFilePathFromNormalized(path));
  EXPECT_TRUE(content.has_value()) << path;
  return content.value_or("");
}

std::string realpath(FS& fs, std::string_view path) {
  return fs.realpath(tspath::rootedPathFromNormalized(path)).asString();
}

TEST(VFSTest, InsensitiveReadsAndListsUnderAnyCase) {
  auto fs =
      fromMap({{"/foo/bar/baz", "bar"}, {"/foo/bar2/baz2", "bar"}, {"/foo/bar3/baz3", "bar"}}, tspath::caseInsensitive);
  EXPECT_EQ(read(*fs, "/foo/bar/baz"), "bar");
  EXPECT_EQ(read(*fs, "/Foo/Bar/Baz"), "bar");
  EXPECT_EQ(realpath(*fs, "/Foo/Bar/Baz"), "/foo/bar/baz");
  for (std::string_view dir : {"/foo", "/Foo"}) {
    EntriesPtr entries = fs->getAccessibleEntries(tspath::rootedDirectoryPathFromNormalized(dir));
    EXPECT_EQ(entries->directories, (std::vector<std::string>{"bar", "bar2", "bar3"})) << dir;
  }
  EXPECT_FALSE(fs->stat(tspath::rootedPathFromNormalized("/Does/Not/Exist")).has_value());
}

TEST(VFSTest, InsensitiveKeepsTheNamesAsWritten) {
  auto fs =
      fromMap({{"/Foo/Bar/Baz", "bar"}, {"/Foo/Bar2/Baz2", "bar"}, {"/Foo/Bar3/Baz3", "bar"}}, tspath::caseInsensitive);
  EXPECT_EQ(read(*fs, "/foo/bar/baz"), "bar");
  EntriesPtr entries = fs->getAccessibleEntries(tspath::rootedDirectoryPathFromNormalized("/foo"));
  EXPECT_EQ(entries->directories, (std::vector<std::string>{"Bar", "Bar2", "Bar3"}));
}

TEST(VFSTest, SensitiveFindsOnlyTheExactCase) {
  auto fs = fromMap({{"/foo/bar/baz", "bar"}}, tspath::caseSensitive);
  EXPECT_EQ(read(*fs, "/foo/bar/baz"), "bar");
  EXPECT_FALSE(fs->readFile(tspath::rootedFilePathFromNormalized("/Foo/Bar/Baz")).has_value());
}

TEST(VFSTest, SensitiveAllowsPathsDifferingInCase) {
  auto fs = fromMap({{"/foo", "bar"}, {"/Foo", "baz"}}, tspath::caseSensitive);
  EXPECT_EQ(read(*fs, "/foo"), "bar");
  EXPECT_EQ(read(*fs, "/Foo"), "baz");
}

TEST(VFSTest, FromMapPosixAndWindows) {
  auto posix = fromMap({{"/string", "hello, world"}}, tspath::caseInsensitive);
  EXPECT_EQ(read(*posix, "/string"), "hello, world");
  auto windows = fromMap({{"c:/string", "hello, world"}, {"d:/bytes", "hello, world"}}, tspath::caseInsensitive);
  EXPECT_EQ(read(*windows, "c:/string"), "hello, world");
  EXPECT_EQ(read(*windows, "d:/bytes"), "hello, world");
}

TEST(VFSTest, MapFS) {
  for (std::string_view root : {"/", "c:/"}) {
    std::string r(root);
    auto fs = fromMap({{r + "foo.ts", "hello, world"},
                       {r + "dir1/file1.ts", "export const foo = 42;"},
                       {r + "dir1/file2.ts", "export const foo = 42;"},
                       {r + "dir2/file1.ts", "export const foo = 42;"}},
                      tspath::caseInsensitive);
    EXPECT_EQ(read(*fs, r + "foo.ts"), "hello, world");
    EXPECT_FALSE(fs->readFile(tspath::rootedFilePathFromNormalized(r + "does/not/exist.ts")).has_value());
    EXPECT_EQ(realpath(*fs, r + "foo.ts"), r + "foo.ts");
    EXPECT_EQ(realpath(*fs, r + "Foo.ts"), r + "foo.ts");
    EXPECT_EQ(realpath(*fs, r + "does/not/exist.ts"), r + "does/not/exist.ts");
    EXPECT_FALSE(fs->caseSensitivity().isCaseSensitive());
  }
}

TEST(VFSTest, ByteOrderMarks) {
  const std::string expected = "hello, world";
  std::string bigEndian = "\xFE\xFF";
  std::string littleEndian = "\xFF\xFE";
  for (char c : expected) {
    bigEndian += '\0';
    bigEndian += c;
    littleEndian += c;
    littleEndian += '\0';
  }
  auto fs = fromMap({{"/be.ts", bigEndian}, {"/le.ts", littleEndian}, {"/utf8.ts", "\xEF\xBB\xBF" + expected}},
                    tspath::caseSensitive);
  EXPECT_EQ(read(*fs, "/be.ts"), expected);
  EXPECT_EQ(read(*fs, "/le.ts"), expected);
  EXPECT_EQ(read(*fs, "/utf8.ts"), expected);
}

TEST(VFSTest, Symlinks) {
  auto fs = fromMap({{"/foo.ts", "hello, world"},
                     {"/symlink.ts", Symlink{"/foo.ts"}},
                     {"/some/dir/file.ts", "hello, world"},
                     {"/some/dirlink", Symlink{"/some/dir"}},
                     {"/a", Symlink{"/b"}},
                     {"/b", Symlink{"/c"}},
                     {"/c", Symlink{"/d"}},
                     {"/d/existing.ts", "this is existing.ts"}},
                    tspath::caseInsensitive);
  EXPECT_EQ(read(*fs, "/symlink.ts"), "hello, world");
  EXPECT_EQ(read(*fs, "/some/dirlink/file.ts"), "hello, world");
  EXPECT_EQ(read(*fs, "/a/existing.ts"), "this is existing.ts");

  EXPECT_EQ(realpath(*fs, "/symlink.ts"), "/foo.ts");
  EXPECT_EQ(realpath(*fs, "/some/dirlink"), "/some/dir");
  EXPECT_EQ(realpath(*fs, "/some/dirlink/file.ts"), "/some/dir/file.ts");

  for (std::string_view file : {"/symlink.ts", "/some/dirlink/file.ts", "/a/existing.ts"}) {
    EXPECT_TRUE(fs->fileExists(tspath::rootedFilePathFromNormalized(file))) << file;
  }
  for (std::string_view dir : {"/some/dirlink", "/d", "/c", "/b", "/a"}) {
    EXPECT_TRUE(fs->directoryExists(tspath::rootedDirectoryPathFromNormalized(dir))) << dir;
  }
}

// Go asks MapFS for "c:/", which it stores as "c:", so a drive root's real path is the path as given.
TEST(VFSTest, RealpathOfADriveRoot) {
  auto fs = fromMap({{"c:/foo.ts", ""}}, tspath::caseInsensitive);
  EXPECT_EQ(realpath(*fs, "C:/"), "C:/");
  EXPECT_EQ(realpath(*fs, "C:/Foo.ts"), "c:/foo.ts");
}

// These paths are not totally ordered by Go's comparePathsByParts; building from them must still work.
TEST(VFSTest, PathsComparePathsByPartsCannotOrder) {
  auto fs = fromMap({{"/a/b.ts", "1"}, {"/a-b/c.ts", "2"}, {"/a.b.ts", "3"}}, tspath::caseSensitive);
  EXPECT_EQ(read(*fs, "/a/b.ts"), "1");
  EXPECT_EQ(read(*fs, "/a-b/c.ts"), "2");
  EXPECT_EQ(read(*fs, "/a.b.ts"), "3");
}

}  // namespace
}  // namespace tspp::vfs::vfstest

// Port of tsc/internal/vfs/vfsmatch/prefetch_test.go's comparison of the prefetch with the serial walk.

#include <gtest/gtest.h>

#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "vfs/vfsmatch/vfsmatch.hpp"
#include "vfs/vfstest/vfstest.hpp"

namespace tspp::vfs::vfsmatch {
namespace {

using Files = std::map<std::string, vfstest::MapEntry>;
using Reads = std::map<std::string, int>;

// Counts directory reads per path. With reportSymlinks, entries report which child directories are symlinks, like the
// OS file system does; otherwise symlinks is empty and callers must use realpath.
class CountingFS final : public FS {
 public:
  CountingFS(const Files& files, bool reportSymlinks)
      : base_(vfstest::fromMap(files, tspath::caseSensitive)), reportSymlinks_(reportSymlinks) {
    for (const auto& [path, entry] : files) {
      if (std::holds_alternative<vfstest::Symlink>(entry)) {
        symlinks_.insert(path);
      }
    }
  }

  tspath::CaseSensitivity caseSensitivity() override { return base_->caseSensitivity(); }
  bool fileExists(const tspath::RootedFilePath& path) override { return base_->fileExists(path); }
  std::optional<std::string> readFile(const tspath::RootedFilePath& path) override { return base_->readFile(path); }
  bool directoryExists(const tspath::RootedDirectoryPath& path) override { return base_->directoryExists(path); }
  std::optional<FileInfo> stat(const tspath::RootedPath& path) override { return base_->stat(path); }
  tspath::RootedPath realpath(const tspath::RootedPath& path) override { return base_->realpath(path); }

  EntriesPtr getAccessibleEntries(const tspath::RootedDirectoryPath& path) override {
    {
      std::lock_guard lock(mu_);
      reads_[path.asString()]++;
    }
    auto entries = std::make_shared<Entries>(*base_->getAccessibleEntries(path));
    entries->symlinks.reset();
    if (reportSymlinks_) {
      entries->symlinks.emplace();
      for (const std::string& name : entries->directories) {
        if (symlinks_.contains(path.asString() + "/" + name)) {
          entries->symlinks->insert(name);
        }
      }
    }
    return entries;
  }

  const Reads& reads() const { return reads_; }

 private:
  std::unique_ptr<FS> base_;
  bool reportSymlinks_;
  std::set<std::string> symlinks_;
  std::mutex mu_;
  Reads reads_;
};

struct Case {
  const char* name;
  std::string path = "/root";
  Files files;
  std::vector<std::string> includes;
  std::vector<std::string> excludes;
  int depth = unlimitedDepth;
  // The directory reads with the prefetch; each spelling of a directory is read at most once.
  Reads reads;
  // The entries of reads that the serial walk alone does not read.
  std::vector<std::string> prefetchOnly;
};

std::vector<Case> cases() {
  using vfstest::Symlink;
  return {
      {.name = "symlink cycle",
       .files = {{"/root/file.ts", ""}, {"/root/a/file.ts", ""}, {"/root/a/b", Symlink{"/root/a"}}},
       .includes = {"**/*"},
       .reads = {{"/root", 1}, {"/root/a", 1}}},
      // The walk reaches z through the alias a first, so it reads a's subtree itself and skips z. The prefetch does not
      // follow symlinks and has read z's subtree under its real spelling.
      {.name = "alias sorts before target",
       .files = {{"/root/a", Symlink{"/root/z"}},
                 {"/root/z/f.ts", ""},
                 {"/root/z/sub/g.ts", ""},
                 {"/root/z/sub/x/h.ts", ""}},
       .includes = {"**/*"},
       .reads = {{"/root", 1},
                 {"/root/a", 1},
                 {"/root/a/sub", 1},
                 {"/root/a/sub/x", 1},
                 {"/root/z", 1},
                 {"/root/z/sub", 1},
                 {"/root/z/sub/x", 1}},
       .prefetchOnly = {"/root/z", "/root/z/sub", "/root/z/sub/x"}},
      {.name = "alias sorts after target",
       .files = {{"/root/a/f.ts", ""}, {"/root/a/sub/g.ts", ""}, {"/root/b", Symlink{"/root/a"}}},
       .includes = {"**/*"},
       .reads = {{"/root", 1}, {"/root/a", 1}, {"/root/a/sub", 1}}},
      {.name = "depth, excludes, and multiple base paths",
       .files = {{"/root/src/a/b/c/deep.ts", ""},
                 {"/root/src/a/shallow.ts", ""},
                 {"/root/src/skip/x.ts", ""},
                 {"/root/src/node_modules/m.ts", ""},
                 {"/other/lib/l.ts", ""},
                 {"/other/lib/inner/i.ts", ""}},
       .includes = {"src/**/*", "../other/lib/**/*"},
       .excludes = {"src/skip"},
       .depth = 3,
       .reads = {{"/root", 1},
                 {"/root/src", 1},
                 {"/root/src/a", 1},
                 {"/root/src/skip", 1},
                 {"/other/lib", 1},
                 {"/other/lib/inner", 1}}},
      // The base path /root/src is also below the include base path /root.
      {.name = "include in ancestor directory",
       .path = "/root/src",
       .files =
           {{"/root/top.ts", ""}, {"/root/src/a/f.ts", ""}, {"/root/src/a/b/g.ts", ""}, {"/root/lib/sub/h.ts", ""}},
       .includes = {"../**/*"},
       .reads = {{"/root", 1},
                 {"/root/lib", 1},
                 {"/root/lib/sub", 1},
                 {"/root/src", 1},
                 {"/root/src/a", 1},
                 {"/root/src/a/b", 1}}},
      // Base /root/src is read with the full depth even though base /root reaches it with less remaining depth.
      {.name = "include in ancestor directory with depth",
       .path = "/root/src",
       .files = {{"/root/src/a/f.ts", ""}, {"/root/src/a/b/g.ts", ""}, {"/root/src/a/b/c/h.ts", ""}},
       .includes = {"**/*", "../**/*"},
       .depth = 3,
       .reads = {{"/root", 1}, {"/root/src", 1}, {"/root/src/a", 1}, {"/root/src/a/b", 1}}},
  };
}

TEST(Prefetch, MatchesTheSerialWalk) {
  for (const Case& tc : cases()) {
    for (bool reportSymlinks : {false, true}) {
      SCOPED_TRACE(std::string(tc.name) + (reportSymlinks ? ", symlinks reported" : ""));
      tspath::RootedDirectoryPath path = tspath::rootedDirectoryPathFromNormalized(tc.path);
      std::vector<std::string_view> extensions = {".ts"};

      CountingFS serialFS(tc.files, reportSymlinks);
      std::vector<tspath::RootedFilePath> expected =
          readDirectory(serialFS, path, extensions, tc.excludes, tc.includes, tc.depth, true /*singleThreaded*/);
      EXPECT_FALSE(expected.empty());
      Reads serialReads = tc.reads;
      for (const std::string& directory : tc.prefetchOnly) {
        serialReads.erase(directory);
      }
      EXPECT_EQ(serialFS.reads(), serialReads);

      CountingFS fs(tc.files, reportSymlinks);
      EXPECT_EQ(readDirectory(fs, path, extensions, tc.excludes, tc.includes, tc.depth, false /*singleThreaded*/),
                expected);
      EXPECT_EQ(fs.reads(), tc.reads);
    }
  }
}

}  // namespace
}  // namespace tspp::vfs::vfsmatch

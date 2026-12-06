// module.GetAutomaticTypeDirectiveNames over the OS file system, whose directory listings nothing else holds.

#include <gtest/gtest.h>
#include <stdlib.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "module/module.hpp"
#include "vfs/osvfs/os.hpp"

namespace tspp::module {
namespace {

TEST(AutomaticTypeDirectiveNames, WildcardListsTypeRootPackages) {
  std::string pattern = ::testing::TempDir() + "tspp-types-XXXXXX";
  ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
  std::filesystem::path root = std::filesystem::canonical(pattern);
  for (const char* dir : {"a", "b", ".hidden", "notneeded"}) {
    std::filesystem::create_directories(root / "node_modules/@types" / dir);
  }
  // types-publisher's "not needed" packages say `"typings": null`.
  std::ofstream(root / "node_modules/@types/notneeded/package.json") << R"({"typings": null})";

  core::CompilerOptions options;
  options.types = core::Slice<std::string>{"x", "*", "a"};
  std::vector<std::string> names =
      getAutomaticTypeDirectiveNames(options, tspath::rootedDirectoryPathFromAbsolute(root.string()), vfs::osvfs::fs());
  EXPECT_EQ(names, (std::vector<std::string>{"x", "a", "b"}));
  std::filesystem::remove_all(root);
}

}  // namespace
}  // namespace tspp::module

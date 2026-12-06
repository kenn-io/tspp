// Declaration output names, from Go's outputpaths_test.go cases that do not involve content mappers.

#include "outputpaths/outputpaths.hpp"

#include <gtest/gtest.h>

namespace tspp::outputpaths {
namespace {

class Host final : public OutputPathsHost {
 public:
  explicit Host(std::string commonSourceDirectory) : commonSourceDirectory_(std::move(commonSourceDirectory)) {}
  tspath::RootedDirectoryPath commonSourceDirectory() override { return commonSourceDirectory_; }
  tspath::CaseSensitivity caseSensitivity() const override { return tspath::caseInsensitive; }

 private:
  tspath::RootedDirectoryPath commonSourceDirectory_;
};

// Go TestGetOutputFileNameAcrossRoots.
TEST(OutputPathsTest, DeclarationFileNameAcrossRoots) {
  Host host("c:/src");
  core::CompilerOptions options;
  options.outDir = tspath::RootedDirectoryPath("c:/dist");
  EXPECT_EQ(getOutputDeclarationFileNameWorker(tspath::RootedFilePath("d:/shared.ts"), options, host),
            tspath::RootedFilePath("d:/shared.d.ts"));
}

// Go TestOutputFileNamesPreserveEmptyAndDotStems.
TEST(OutputPathsTest, DeclarationFileNamesPreserveEmptyAndDotStems) {
  Host host("/project/src");
  core::CompilerOptions options;
  options.outDir = tspath::RootedDirectoryPath("/project/out");
  struct Case {
    const char* input;
    const char* declaration;
  };
  for (const Case& c :
       {Case{"/project/src/.ts", "/project/out/.d.ts"}, Case{"/project/src/..ts", "/project/out/..d.ts"},
        Case{"/project/src/...ts", "/project/out/...d.ts"}, Case{"/project/src/.mts", "/project/out/.d.mts"},
        Case{"/project/src/.d.ts", "/project/out/.d.ts"}}) {
    EXPECT_EQ(getOutputDeclarationFileNameWorker(tspath::RootedFilePath(c.input), options, host),
              tspath::RootedFilePath(c.declaration))
        << c.input;
  }
}

}  // namespace
}  // namespace tspp::outputpaths

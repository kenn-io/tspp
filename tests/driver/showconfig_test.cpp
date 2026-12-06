// tsc -p <config> --showConfig on a small project; the expected output is what tsgo prints for the same files.

#include <gtest/gtest.h>
#include <stdlib.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "driver/tsc.hpp"
#include "vfs/cachedvfs/cachedvfs.hpp"
#include "vfs/osvfs/os.hpp"

namespace tspp::driver {
namespace {

class ShowConfigTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string pattern = ::testing::TempDir() + "tspp-showconfig-XXXXXX";
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    root_ = pattern;
  }
  void TearDown() override { std::filesystem::remove_all(root_); }

  void write(const std::string& relative, const std::string& text) {
    std::filesystem::path path = root_ / relative;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path) << text;
  }

  // Runs tsc with args from the project directory; returns the exit status and fills output and diagnostics.
  ExitStatus run(std::vector<std::string> args, std::string& output, std::vector<std::string>& diagnostics) {
    vfs::cachedvfs::CachedFS fs(vfs::osvfs::fs());
    System sys{
        .fs = fs,
        .currentDirectory = tspath::rootedDirectoryPathFromAbsolute((root_ / "proj").string()),
        .reportDiagnostic =
            [&](const ast::DiagnosticPtr& d) {
              diagnostics.push_back(std::to_string(d->code()) + " " + d->toString());
            },
        .write = [&](std::string_view text) { output += text; },
    };
    return tscCompilation(sys, args);
  }

  std::filesystem::path root_;
};

TEST_F(ShowConfigTest, ExtendsRelativeAndPackageConfigs) {
  write("proj/base.json",
        "{\n  // comments are allowed\n  \"compilerOptions\": { \"strict\": true, \"outDir\": \"out\", \"paths\": "
        "{\"@x/*\": [\"./src/lib/*\"]} },\n  \"compileOnSave\": true,\n  \"include\": [\"src\"],\n}\n");
  write("proj/tsconfig.json",
        "{ \"extends\": [\"./base.json\", \"@scope/cfg/tsconfig.json\"], \"compilerOptions\": { \"target\": "
        "\"es2022\", \"module\": \"nodenext\", \"lib\": [\"ES2020\", \"dom\"], \"plugins\": [{\"name\": \"p\"}] } }\n");
  write("proj/node_modules/@scope/cfg/tsconfig.json", "{ \"compilerOptions\": { \"noEmit\": true } }\n");
  write("proj/node_modules/@scope/cfg/package.json",
        "{ \"name\": \"@scope/cfg\", \"exports\": { \"./tsconfig.json\": \"./tsconfig.json\" } }\n");
  for (const char* file : {"proj/src/a.ts", "proj/src/b.d.ts", "proj/src/b.ts", "proj/src/lib/c.tsx",
                           "proj/src/lib/d.min.js", "proj/src/e.js", "proj/.hidden/f.ts"}) {
    write(file, "");
  }
  std::string output;
  std::vector<std::string> diagnostics;
  EXPECT_EQ(run({"-p", "tsconfig.json", "--showConfig"}, output, diagnostics), ExitStatus::Success);
  EXPECT_TRUE(diagnostics.empty());
  std::string expected = R"({
    "compilerOptions": {
        "lib": [
            "es2020",
            "dom"
        ],
        "module": "nodenext",
        "noEmit": true,
        "outDir": "./out",
        "paths": {
            "@x/*": [
                "./src/lib/*"
            ]
        },
        "plugins": [
            {
                "name": "p"
            }
        ],
        "strict": true,
        "target": "es2022",
        "moduleResolution": "nodenext",
        "moduleDetection": "force"
    },
    "files": [
        "./src/a.ts",
        "./src/b.ts",
        "./src/lib/c.tsx"
    ],
    "include": [
        "src"
    ],
    "exclude": [
        "ROOT/proj/out"
    ],
    "compileOnSave": true
})";
  expected.replace(expected.find("ROOT"), 4, root_.string());
  EXPECT_EQ(output, expected);
}

TEST_F(ShowConfigTest, ReportsConfigErrorsInsteadOfTheConfig) {
  write("proj/tsconfig.json", "{ \"compilerOptions\": { \"unknownOpt\": 1, \"strictt\": true }, \"files\": [] }\n");
  std::string output;
  std::vector<std::string> diagnostics;
  EXPECT_EQ(run({"-p", "tsconfig.json", "--showConfig"}, output, diagnostics),
            ExitStatus::DiagnosticsPresentOutputsSkipped);
  EXPECT_EQ(output, "");
  ASSERT_EQ(diagnostics.size(), 3u);
  EXPECT_EQ(diagnostics[0], "5023 Unknown compiler option 'unknownOpt'.");
  EXPECT_EQ(diagnostics[1], "5025 Unknown compiler option 'strictt'. Did you mean 'strict'?");
  EXPECT_EQ(diagnostics[2].substr(0, 5), "18002");
}

}  // namespace
}  // namespace tspp::driver

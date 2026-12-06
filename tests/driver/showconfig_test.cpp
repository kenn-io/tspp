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
              std::string location;
              if (d->file() != nullptr) {
                location = d->file()->fileName().asString() + ":" + std::to_string(d->pos()) + " ";
              }
              diagnostics.push_back(location + std::to_string(d->code()) + " " + d->toString());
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
  std::string file = (root_ / "proj/tsconfig.json").string();
  ASSERT_EQ(diagnostics.size(), 3u);
  EXPECT_EQ(diagnostics[0], file + ":23 5023 Unknown compiler option 'unknownOpt'.");
  EXPECT_EQ(diagnostics[1], file + ":40 5025 Unknown compiler option 'strictt'. Did you mean 'strict'?");
  EXPECT_EQ(diagnostics[2].substr(0, file.size() + 5), file + ":68 1");
}

// ${configDir} in a later, long paths key: substituting it replaces the options' paths map while its keys are in use.
TEST_F(ShowConfigTest, SubstitutesConfigDirInPaths) {
  write("proj/tsconfig.json",
        "{ \"compilerOptions\": { \"paths\": { \"@first/*\": [\"./x/*\"], "
        "\"@a-rather-long-second-key-that-is-not-small/*\": [\"${configDir}/src/*\"] } }, \"files\": [\"m.ts\"] }\n");
  write("proj/m.ts", "");
  std::string output;
  std::vector<std::string> diagnostics;
  EXPECT_EQ(run({"-p", "tsconfig.json", "--showConfig"}, output, diagnostics), ExitStatus::Success);
  EXPECT_TRUE(diagnostics.empty());
  std::string expected = R"({
    "compilerOptions": {
        "paths": {
            "@first/*": [
                "./x/*"
            ],
            "@a-rather-long-second-key-that-is-not-small/*": [
                "ROOT/proj/src/*"
            ]
        }
    },
    "files": [
        "./m.ts"
    ]
})";
  expected.replace(expected.find("ROOT"), 4, root_.string());
  EXPECT_EQ(output, expected);
}

// A config that extends itself is parsed again outside the extended-config cache; the syntax errors of that parse
// must keep their file alive until they are reported.
TEST_F(ShowConfigTest, ReportsSyntaxErrorsOfASelfExtendingConfig) {
  write("proj/tsconfig.json", "{ 'extends': './tsconfig.json', 'files': ['m.ts'] }\n");
  write("proj/m.ts", "");
  std::string output;
  std::vector<std::string> diagnostics;
  EXPECT_EQ(run({"-p", "tsconfig.json", "--showConfig"}, output, diagnostics),
            ExitStatus::DiagnosticsPresentOutputsSkipped);
  EXPECT_EQ(output, "");
  std::string file = (root_ / "proj/tsconfig.json").string();
  std::vector<std::string> expected;
  for (int pos : {2, 13, 32, 42}) {
    expected.push_back(file + ":" + std::to_string(pos) + " 1327 String literal with double quotes expected.");
  }
  EXPECT_EQ(diagnostics, expected);
}

// --version false is a boolean option set to false, so the configuration still prints.
TEST_F(ShowConfigTest, VersionFalseStillShowsTheConfig) {
  write("proj/tsconfig.json", "{ \"files\": [\"m.ts\"] }\n");
  write("proj/m.ts", "");
  std::string output;
  std::vector<std::string> diagnostics;
  EXPECT_EQ(run({"-p", "tsconfig.json", "--showConfig", "--version", "false"}, output, diagnostics),
            ExitStatus::Success);
  EXPECT_TRUE(diagnostics.empty());
  EXPECT_EQ(output, "{\n    \"compilerOptions\": {},\n    \"files\": [\n        \"./m.ts\"\n    ]\n}");
}

// --quiet reports no diagnostics; the exit status still says there were some.
TEST_F(ShowConfigTest, QuietReportsNoDiagnostics) {
  write("proj/tsconfig.json", "{ \"compilerOptions\": { \"unknownOpt\": 1 } }\n");
  write("proj/m.ts", "");
  std::string output;
  std::vector<std::string> diagnostics;
  EXPECT_EQ(run({"--quiet", "-p", "tsconfig.json", "--showConfig"}, output, diagnostics),
            ExitStatus::DiagnosticsPresentOutputsSkipped);
  EXPECT_TRUE(diagnostics.empty());
  EXPECT_EQ(output, "");
}

}  // namespace
}  // namespace tspp::driver

// tsc -p <config> --listFilesOnly on a small project; the expected file list is what tsgo prints for the same files.

#include <gtest/gtest.h>
#include <stdlib.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include <tbb/global_control.h>

#include "bundled/bundled.hpp"
#include "core/stack.hpp"
#include "driver/tsc.hpp"
#include "vfs/osvfs/os.hpp"

namespace tspp::driver {
namespace {

class ListFilesTest : public ::testing::Test {
 protected:
  void SetUp() override {
    std::string pattern = ::testing::TempDir() + "tspp-listfiles-XXXXXX";
    ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
    root_ = std::filesystem::canonical(pattern);
  }
  void TearDown() override { std::filesystem::remove_all(root_); }

  void write(const std::string& relative, const std::string& text) {
    std::filesystem::path path = root_ / relative;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream(path) << text;
  }

  // Runs tsc with args from the project directory; returns the exit status and fills output and diagnostics.
  ExitStatus run(std::vector<std::string> args, std::string& output, std::vector<std::string>& diagnostics,
                 bool disableFree = false) {
    std::unique_ptr<vfs::FS> fs = bundled::wrapFS(vfs::osvfs::fs());
    System sys{
        .fs = *fs,
        .currentDirectory = tspath::rootedDirectoryPathFromAbsolute((root_ / "proj").string()),
        .defaultLibraryPath = bundled::libPath(),
        .reportDiagnostic =
            [&](const ast::DiagnosticPtr& d) {
              diagnostics.push_back(std::to_string(d->code()) + " " + d->toString());
            },
        .write = [&](std::string_view text) { output += text; },
        .disableFree = disableFree,
    };
    ExitStatus status = ExitStatus::Success;
    tbb::global_control stack(tbb::global_control::thread_stack_size, core::goMaxStackSize);
    core::callWithStack(core::goMaxStackSize, [&] { status = tscCompilation(sys, args); });
    return status;
  }

  std::filesystem::path root_;
};

TEST_F(ListFilesTest, ReferencesImportsAndPackages) {
  write("proj/tsconfig.json",
        R"({ "compilerOptions": { "module": "nodenext", "lib": ["es2020"], "types": ["foo"], "allowJs": true,
             "jsx": "react-jsx", "noEmit": true }, "include": ["src"] })");
  write("proj/src/index.ts",
        "/// <reference path=\"./ref.d.ts\" />\n/// <reference types=\"foo\" />\n/// <reference lib=\"es2017.string\" "
        "/>\nimport { u } from \"./util.js\";\nimport type { P } from \"pkg\";\nimport cjs = require(\"cjs\");\nexport "
        "const x = u + cjs;\n");
  write("proj/src/util.ts", "export const u = 1;\n");
  write("proj/src/ref.d.ts", "declare const ref: number;\n");
  write("proj/src/comp.tsx", "export default function C() { return <div/>; }\n");
  write("proj/src/legacy.js", "module.exports = 1;\n");
  write("proj/node_modules/pkg/package.json",
        R"({"name":"pkg","version":"1.2.3","type":"module","exports":{".":{"types":"./dist/index.d.ts"}}})");
  write("proj/node_modules/pkg/dist/index.d.ts", "export interface P {}\n");
  write("proj/node_modules/@types/foo/index.d.ts", "declare const foo: string;\n");
  write("proj/node_modules/cjs/package.json", R"({"name":"cjs","version":"0.1.0","main":"index.js"})");
  write("proj/node_modules/cjs/index.js", "module.exports = 2;\n");
  write("proj/node_modules/cjs/index.d.ts", "declare const c: number; export = c;\n");

  std::string output;
  std::vector<std::string> diagnostics;
  EXPECT_EQ(run({"-p", "tsconfig.json", "--listFilesOnly"}, output, diagnostics), ExitStatus::Success);
  EXPECT_TRUE(diagnostics.empty());

  std::vector<std::string> libs;
  std::vector<std::string> files;
  std::istringstream lines(output);
  for (std::string line; std::getline(lines, line);) {
    if (line.starts_with("bundled:///libs/")) {
      libs.push_back(line.substr(std::string_view("bundled:///libs/").size()));
    } else {
      ASSERT_TRUE(line.starts_with(root_.string() + "/")) << line;
      files.push_back(line.substr(root_.string().size() + 1));
    }
  }
  // es2020's libs in load order, with lib.es2017.string.d.ts (from the reference) in its place, then decorators.
  ASSERT_EQ(libs.size(), 45u);
  EXPECT_EQ(libs.front(), "lib.es5.d.ts");
  EXPECT_EQ(libs[22], "lib.es2017.string.d.ts");
  EXPECT_EQ(libs.back(), "lib.decorators.legacy.d.ts");
  std::vector<std::string> expected = {
      "proj/src/comp.tsx",
      "proj/src/ref.d.ts",
      "proj/node_modules/@types/foo/index.d.ts",
      "proj/src/util.ts",
      "proj/node_modules/pkg/dist/index.d.ts",
      "proj/node_modules/cjs/index.d.ts",
      "proj/src/index.ts",
      "proj/src/legacy.js",
  };
  EXPECT_EQ(files, expected);
}

TEST_F(ListFilesTest, ReportsSyntaxErrors) {
  write("proj/tsconfig.json", R"({ "compilerOptions": { "noLib": true }, "files": ["a.ts"] })");
  write("proj/a.ts", "let x = ;\n");
  std::string output;
  std::vector<std::string> diagnostics;
  EXPECT_EQ(run({"-p", "tsconfig.json", "--listFilesOnly"}, output, diagnostics),
            ExitStatus::DiagnosticsPresentOutputsSkipped);
  EXPECT_EQ(diagnostics, std::vector<std::string>{"1109 Expression expected."});
  EXPECT_EQ(output, (root_ / "proj/a.ts").string() + "\n");
}

// With disableFree the program outlives the compilation, as the command line runs it; the results are the same, and
// in sanitizer builds the leak checker does not report the program at exit.
TEST_F(ListFilesTest, DisableFreeKeepsResults) {
  write("proj/tsconfig.json", R"({ "compilerOptions": { "lib": ["es2020"], "noEmit": true }, "files": ["a.ts"] })");
  write("proj/a.ts", "const n: number = \"s\";\nexport {};\n");
  std::string output;
  std::vector<std::string> diagnostics;
  EXPECT_EQ(run({"-p", "tsconfig.json"}, output, diagnostics, /*disableFree=*/true),
            ExitStatus::DiagnosticsPresentOutputsGenerated);
  EXPECT_EQ(diagnostics, std::vector<std::string>{"2322 Type 'string' is not assignable to type 'number'."});
}

// The symbol count --diagnostics reports, as tsgo reports it for the same project. With a syntax error the program
// never binds, so tsgo counts only the checker's symbols; tspp binds files while loading them and must not count them.
TEST_F(ListFilesTest, DiagnosticsCountsSymbolsOfBoundProgramsOnly) {
  write("proj/tsconfig.json", R"({ "compilerOptions": { "noLib": true, "noEmit": true }, "files": ["a.ts", "b.ts"] })");
  write("proj/b.ts", "export function f(a: number) { return a; }\nclass C { m() {} }\n");
  // The count only: the table's padding depends on the widest value in other rows, such as memory used.
  auto symbols = [&] {
    std::string output;
    std::vector<std::string> diagnostics;
    run({"-p", "tsconfig.json", "--diagnostics"}, output, diagnostics);
    std::istringstream lines(output);
    for (std::string line; std::getline(lines, line);) {
      if (line.starts_with("Symbols:")) {
        return std::stoi(line.substr(line.find_first_not_of(' ', std::string_view("Symbols:").size())));
      }
    }
    return -1;
  };
  write("proj/a.ts", "export const x = 1;\nlet y = ;\n");
  EXPECT_EQ(symbols(), 12);
  write("proj/a.ts", "let y = 2;\n");
  EXPECT_EQ(symbols(), 20);
}

// --quiet reports no diagnostics, here a syntax error; the file list and exit status are as without it.
TEST_F(ListFilesTest, QuietReportsNoDiagnostics) {
  write("proj/tsconfig.json", R"({ "compilerOptions": { "noLib": true }, "files": ["a.ts"] })");
  write("proj/a.ts", "let x = ;\n");
  std::string output;
  std::vector<std::string> diagnostics;
  EXPECT_EQ(run({"--quiet", "-p", "tsconfig.json", "--listFilesOnly"}, output, diagnostics),
            ExitStatus::DiagnosticsPresentOutputsSkipped);
  EXPECT_TRUE(diagnostics.empty());
  EXPECT_EQ(output, (root_ / "proj/a.ts").string() + "\n");
}

// The program's option and file-inclusion diagnostics, in the order tsc reports them (tsgo's output for the same
// project; the oracle also compares their message chains and related information).
// Files that never load have different paths, so they do not count as one file spelled with different casing.
TEST_F(ListFilesTest, ReportsEachMissingRootFile) {
  write("proj/tsconfig.json",
        R"({ "compilerOptions": { "noLib": true }, "files": ["a.ts", "missing.ts", "gone.ts", "data.txt"] })");
  write("proj/a.ts", "");
  write("proj/data.txt", "");
  for (const char* threads : {"--checkers", "--singleThreaded"}) {
    std::vector<std::string> args = {"-p", "tsconfig.json", "--listFilesOnly", threads};
    if (args.back() == "--checkers") {
      args.emplace_back("4");
    }
    std::string output;
    std::vector<std::string> diagnostics;
    run(args, output, diagnostics);
    ASSERT_EQ(diagnostics.size(), 3u) << threads;
    EXPECT_TRUE(diagnostics[0].starts_with("6053 ")) << diagnostics[0];
    EXPECT_TRUE(diagnostics[1].starts_with("6053 ")) << diagnostics[1];
    EXPECT_TRUE(diagnostics[2].starts_with("6054 ")) << diagnostics[2];
    EXPECT_EQ(output, (root_ / "proj/a.ts").string() + "\n");
  }
}

#ifdef __linux__
// Two files whose names differ only in casing. Which name the error calls the included one depends on whether an import
// or the config reached the first file (tsgo's results).
TEST_F(ListFilesTest, ReportsCasingByHowTheFirstFileWasIncluded) {
  write("proj/main.ts", "import { x } from \"./a\";\nexport const y = x;\n");
  write("proj/a.ts", "export const x = 1;\n");
  write("proj/A.ts", "export const z = 1;\n");
  auto casingError = [&](const std::string& files) {
    write("proj/tsconfig.json",
          R"({ "compilerOptions": { "module": "esnext", "moduleResolution": "bundler", "types": [], "noEmit": true },
               "files": [)" +
              files + "] }");
    std::string output;
    std::vector<std::string> diagnostics;
    run({"-p", "tsconfig.json"}, output, diagnostics);
    return diagnostics.empty() ? "" : diagnostics[0];
  };
  std::string lower = (root_ / "proj/a.ts").string();
  std::string upper = (root_ / "proj/A.ts").string();
  EXPECT_EQ(casingError(R"("main.ts", "A.ts")"),
            "1261 Already included file name '" + lower + "' differs from file name '" + upper + "' only in casing.");
  EXPECT_EQ(casingError(R"("A.ts", "main.ts")"),
            "1149 File name '" + lower + "' differs from already included file name '" + upper + "' only in casing.");
}
#endif

TEST_F(ListFilesTest, ReportsProgramDiagnostics) {
  write("proj/tsconfig.json",
        R"({ "compilerOptions": { "rootDir": "src", "outDir": "out", "composite": true, "lib": ["es5"],
             "jsxFactory": "1bad" }, "files": ["src/a.ts", "other/b.ts", "missing.ts"] })");
  write("proj/src/a.ts", "import { c } from \"../other/c\"; export const a = c;\n");
  write("proj/other/b.ts", "export const b = 1;\n");
  write("proj/other/c.ts", "export const c = 1;\n");
  std::string output;
  std::vector<std::string> diagnostics;
  EXPECT_EQ(run({"-p", "tsconfig.json", "--listFilesOnly"}, output, diagnostics),
            ExitStatus::DiagnosticsPresentOutputsSkipped);
  std::string proj = (root_ / "proj").string();
  EXPECT_EQ(diagnostics, (std::vector<std::string>{
                             "6053 File '" + proj + "/missing.ts' not found.",
                             "6059 File '" + proj + "/other/b.ts' is not under 'rootDir' '" + proj +
                                 "/src'. 'rootDir' is expected to contain all source files.",
                             "5067 Invalid value for 'jsxFactory'. '1bad' is not a valid identifier or qualified-name.",
                         }));
}

// --explainFiles lists each file, relative to the current directory, with why it is in the program.
TEST_F(ListFilesTest, ExplainsFiles) {
  write("proj/tsconfig.json", R"({ "compilerOptions": { "noLib": true }, "files": ["a.ts"] })");
  write("proj/a.ts", "import \"./b\";\n");
  write("proj/b.ts", "export {};\n");
  std::string output;
  std::vector<std::string> diagnostics;
  EXPECT_EQ(run({"-p", "tsconfig.json", "--listFilesOnly", "--explainFiles"}, output, diagnostics),
            ExitStatus::Success);
  EXPECT_TRUE(diagnostics.empty());
  EXPECT_EQ(output, "b.ts\n   Imported via \"./b\" from file 'a.ts'\na.ts\n   Part of 'files' list in tsconfig.json\n");
}

// maxNodeModuleJsDepth is a Go int, so a depth beyond 32 bits still admits JavaScript from node_modules.
TEST_F(ListFilesTest, KeepsMaxNodeModuleJsDepthWide) {
  write("proj/tsconfig.json",
        R"({ "compilerOptions": { "noLib": true, "allowJs": true, "maxNodeModuleJsDepth": 2147483648 },
             "files": ["a.ts"] })");
  write("proj/a.ts", "import foo from \"foo\";\n");
  write("proj/node_modules/foo/index.js", "module.exports = 1;\n");
  std::string output;
  std::vector<std::string> diagnostics;
  EXPECT_EQ(run({"-p", "tsconfig.json", "--listFilesOnly"}, output, diagnostics), ExitStatus::Success);
  EXPECT_EQ(output, (root_ / "proj/node_modules/foo/index.js").string() + "\n" + (root_ / "proj/a.ts").string() + "\n");
}

// A project that emits declarations also gets their diagnostics, once it has no others (tsgo's results).
TEST_F(ListFilesTest, NoEmitReportsDeclarationDiagnostics) {
  write("proj/tsconfig.json",
        R"({ "compilerOptions": { "strict": true, "declaration": true, "noEmit": true }, "include": ["src"] })");
  write("proj/src/a.ts", "export const a: number = 1;\n");
  for (const char* mode : {"--singleThreaded", "--store"}) {
    std::string output;
    std::vector<std::string> diagnostics;
    EXPECT_EQ(run({"-p", "tsconfig.json", mode}, output, diagnostics), ExitStatus::Success);
    EXPECT_EQ(output, "");
    EXPECT_TRUE(diagnostics.empty());
  }

  // Files of several checkers each report theirs, in file order.
  std::vector<std::string> expected;
  for (const char* name : {"b", "c", "d"}) {
    write(std::string("proj/src/") + name + ".ts",
          std::string("export const ") + name + " = class { private p = 1; };\n");
    expected.push_back("4094 Property 'p' of exported anonymous class type may not be private or protected.");
  }
  for (std::vector<std::string> flags : {std::vector<std::string>{"--singleThreaded"},
                                         {"--checkers", "4"},
                                         {"--store"},
                                         {"--store", "--checkers", "2"},
                                         {"--store", "--singleThreaded"}}) {
    std::vector<std::string> args = {"-p", "tsconfig.json"};
    args.insert(args.end(), flags.begin(), flags.end());
    std::string output;
    std::vector<std::string> diagnostics;
    EXPECT_EQ(run(args, output, diagnostics), ExitStatus::DiagnosticsPresentOutputsGenerated);
    EXPECT_EQ(output, "");
    EXPECT_EQ(diagnostics, expected);
  }

  // A type error hides them.
  write("proj/src/a.ts", "export const a: number = 's';\n");
  std::string output;
  std::vector<std::string> diagnostics;
  EXPECT_EQ(run({"-p", "tsconfig.json"}, output, diagnostics), ExitStatus::DiagnosticsPresentOutputsGenerated);
  EXPECT_EQ(diagnostics, (std::vector<std::string>{"2322 Type 'string' is not assignable to type 'number'."}));
}

// An import of a referenced project's source file means the declaration file built from it (tsgo's results).
TEST_F(ListFilesTest, ImportsReferencedProjectSourcesThroughTheirOutputs) {
  write("proj/lib/tsconfig.json",
        R"({ "compilerOptions": { "composite": true, "outDir": "./dist", "rootDir": "./src" }, "include": ["src"] })");
  write("proj/lib/src/api.ts", "export const id: number = 1;\n");
  write("proj/tsconfig.json",
        R"({ "compilerOptions": { "module": "esnext", "moduleResolution": "bundler", "strict": true, "noEmit": true,
             "paths": { "@lib/*": ["./lib/src/*"] } }, "include": ["src"], "references": [{ "path": "./lib" }] })");
  write("proj/src/relative.ts", "import { id } from \"../lib/src/api\";\nexport const a: string = id;\n");
  write("proj/src/alias.ts", "import { id } from \"@lib/api\";\nexport const b: string = id;\n");

  // Not built yet.
  std::string output;
  std::vector<std::string> diagnostics;
  std::string notBuilt = "6305 Output file '" + (root_ / "proj/lib/dist/api.d.ts").string() +
                         "' has not been built from source file '" + (root_ / "proj/lib/src/api.ts").string() + "'.";
  EXPECT_EQ(run({"-p", "tsconfig.json"}, output, diagnostics), ExitStatus::DiagnosticsPresentOutputsGenerated);
  EXPECT_EQ(diagnostics, (std::vector<std::string>{notBuilt, notBuilt}));

  // Built: the imports have the declared type.
  write("proj/lib/dist/api.d.ts", "export declare const id: number;\n");
  diagnostics.clear();
  std::string mismatch = "2322 Type 'number' is not assignable to type 'string'.";
  EXPECT_EQ(run({"-p", "tsconfig.json"}, output, diagnostics), ExitStatus::DiagnosticsPresentOutputsGenerated);
  EXPECT_EQ(diagnostics, (std::vector<std::string>{mismatch, mismatch}));
}

TEST_F(ListFilesTest, StoreAndStoreRecheckFlagsMatchSingleThreadedDiagnostics) {
  write("proj/tsconfig.json", R"({ "compilerOptions": { "strict": true, "noEmit": true }, "include": ["src"] })");
  write("proj/src/a.ts", "import { x } from \"./b\";\nexport const y: string = x;\n");
  write("proj/src/b.ts", "export const x = 42;\n");

  std::string outBase, outStore, outRecheck;
  std::vector<std::string> diagBase, diagStore, diagRecheck;
  EXPECT_EQ(run({"-p", "tsconfig.json", "--noEmit", "--singleThreaded"}, outBase, diagBase),
            ExitStatus::DiagnosticsPresentOutputsGenerated);
  EXPECT_EQ(run({"-p", "tsconfig.json", "--noEmit", "--store"}, outStore, diagStore),
            ExitStatus::DiagnosticsPresentOutputsGenerated);
  EXPECT_EQ(run({"-p", "tsconfig.json", "--noEmit", "--store-recheck"}, outRecheck, diagRecheck),
            ExitStatus::DiagnosticsPresentOutputsGenerated);

  ASSERT_EQ(diagBase.size(), 1U);
  EXPECT_TRUE(diagBase[0].starts_with("2322 "));
  EXPECT_EQ(diagStore, diagBase);
  EXPECT_EQ(diagRecheck, diagBase);
}

TEST_F(ListFilesTest, StoreTracesPackageLookupsInSingleCheckerOrder) {
  write("proj/tsconfig.json", R"({
    "compilerOptions": { "module": "nodenext", "traceResolution": true, "noEmit": true, "types": [], "lib": ["es5"] },
    "files": ["a/a.ts", "b/b.ts"]
  })");
  write("proj/node_modules/pkg/package.json", R"({"name":"pkg","version":"1.0.0","types":"index.d.ts"})");
  write("proj/node_modules/pkg/index.d.ts", "export declare const value: number;\n");
  write("proj/a/a.ts", "import { value } from 'pkg'; export const a = value;\n");
  write("proj/b/b.ts", "import { value } from 'pkg'; export const b = value;\n");

  std::string reference, threaded;
  std::vector<std::string> diagnostics;
  ASSERT_EQ(run({"-p", "tsconfig.json", "--singleThreaded"}, reference, diagnostics), ExitStatus::Success);
  ASSERT_NE(reference.find("Resolving module 'pkg'"), std::string::npos);
  ASSERT_EQ(run({"-p", "tsconfig.json", "--store", "--checkers", "2"}, threaded, diagnostics), ExitStatus::Success);
  EXPECT_EQ(threaded, reference);
}

// Each store task creates its own checker, so the statistics must add up the tasks that checked the files.
TEST_F(ListFilesTest, StoreStatisticsCountEveryTask) {
  write("proj/tsconfig.json", R"({ "compilerOptions": { "noEmit": true }, "files": ["a.ts", "b.ts"] })");
  for (const char* name : {"a", "b"}) {
    std::string text;
    for (int i = 0; i < 2000; i++) {
      text += "export const " + std::string(name) + std::to_string(i) + ": \"" + name + std::to_string(i) + "\" = \"" +
              name + std::to_string(i) + "\";\n";
    }
    write(std::string("proj/") + name + ".ts", text);
  }
  std::string output;
  std::vector<std::string> diagnostics;
  run({"-p", "tsconfig.json", "--store", "--checkers", "2", "--extendedDiagnostics"}, output, diagnostics);
  size_t types = output.find("Types:");
  ASSERT_NE(types, std::string::npos) << output;
  // One string literal type for each of the 4,000 constants.
  EXPECT_GE(std::stoi(output.substr(types + std::string("Types:").size())), 4000);
}

TEST_F(ListFilesTest, StoreAndStoreRecheckFlagsWorkInResponseFiles) {
  write("proj/tsconfig.json", R"({ "compilerOptions": { "strict": true, "noEmit": true }, "include": ["src"] })");
  write("proj/src/a.ts", "import { x } from \"./b\";\nexport const y: string = x;\n");
  write("proj/src/b.ts", "export const x = 42;\n");
  write("proj/store.rsp", "-p tsconfig.json\n--noEmit\n--store\n");
  write("proj/recheck.rsp", "-p tsconfig.json\n--noEmit\n--store-recheck\n");

  std::string outBase, outStore, outRecheck, outOptVal;
  std::vector<std::string> diagBase, diagStore, diagRecheck, diagOptVal;
  EXPECT_EQ(run({"-p", "tsconfig.json", "--noEmit", "--singleThreaded"}, outBase, diagBase),
            ExitStatus::DiagnosticsPresentOutputsGenerated);
  EXPECT_EQ(run({"@store.rsp"}, outStore, diagStore), ExitStatus::DiagnosticsPresentOutputsGenerated);
  EXPECT_EQ(run({"@recheck.rsp"}, outRecheck, diagRecheck), ExitStatus::DiagnosticsPresentOutputsGenerated);

  ASSERT_EQ(diagBase.size(), 1U);
  EXPECT_EQ(diagStore, diagBase);
  EXPECT_EQ(diagRecheck, diagBase);

  // --store in an option-value position (after -p) stays the argument to -p rather than being stripped.
  EXPECT_EQ(run({"-p", "--store"}, outOptVal, diagOptVal), ExitStatus::DiagnosticsPresentOutputsSkipped);
  ASSERT_EQ(diagOptVal.size(), 1U);
  EXPECT_TRUE(diagOptVal[0].starts_with("5058 "));
}

}  // namespace
}  // namespace tspp::driver

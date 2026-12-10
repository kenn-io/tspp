#include <gtest/gtest.h>

#include <sys/wait.h>

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>

namespace {

std::string runAndCapture(const std::string& command, int* status = nullptr) {
  FILE* pipe = popen(command.c_str(), "r");
  std::string output;
  std::array<char, 256> buffer{};
  while (size_t n = fread(buffer.data(), 1, buffer.size(), pipe)) {
    output.append(buffer.data(), n);
  }
  int result = pclose(pipe);
  if (status != nullptr) {
    *status = WIFEXITED(result) ? WEXITSTATUS(result) : -1;
  }
  return output;
}

TEST(Driver, VersionNamesTheTypeScriptPin) {
  std::string expected = std::string("tspp 0.0.0 (TypeScript ") + TSPP_TS_VERSION + ", microsoft/TypeScript@" +
                         std::string(TSPP_TS_COMMIT).substr(0, 10) + ")\n";
  EXPECT_EQ(runAndCapture(std::string(TSPP_BINARY) + " --version"), expected);
}

// --version takes a boolean like any other option: with false, the command line goes on to show the config.
TEST(Driver, VersionFalseStillShowsTheConfig) {
  std::string pattern = ::testing::TempDir() + "tspp-version-XXXXXX";
  ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
  std::filesystem::path root = pattern;
  std::ofstream(root / "tsconfig.json") << R"({ "files": ["m.ts"] })";
  std::ofstream(root / "m.ts") << "";
  int status = -1;
  std::string output = runAndCapture(
      std::string(TSPP_BINARY) + " -p " + (root / "tsconfig.json").string() + " --showConfig --version false", &status);
  EXPECT_EQ(status, 0);
  EXPECT_EQ(output, "{\n    \"compilerOptions\": {},\n    \"files\": [\n        \"./m.ts\"\n    ]\n}");
  std::filesystem::remove_all(root);
}

// Diagnostics print with their message chains, as tsc prints them without --pretty.
TEST(Driver, ListFilesOnlyPrintsMessageChains) {
  std::string pattern = ::testing::TempDir() + "tspp-chain-XXXXXX";
  ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
  std::filesystem::path root = std::filesystem::canonical(pattern);
  std::ofstream(root / "tsconfig.json") << R"({ "compilerOptions": { "noLib": true, "baseUrl": "." },
    "files": ["a.ts", "missing.ts"] })";
  std::ofstream(root / "a.ts") << "";
  int status = -1;
  std::string output = runAndCapture(
      "cd " + root.string() + " && " + std::string(TSPP_BINARY) + " -p tsconfig.json --listFilesOnly", &status);
  EXPECT_EQ(status, 1);
  EXPECT_EQ(output,
            "error TS6053: File '" + root.string() +
                "/missing.ts' not found.\n  The file is in the program because:\n    Part of 'files' list in "
                "tsconfig.json\ntsconfig.json(1,39): error TS5102: Option 'baseUrl' has been removed. Please remove "
                "it from your configuration.\n  Use '\"paths\": {\"*\": [\"./*\"]}' instead.\n" +
                root.string() + "/a.ts\n");
  std::filesystem::remove_all(root);
}

TEST(Driver, NoEmitReportsSemanticErrorsAndLeavesNoOutputFiles) {
  std::string pattern = ::testing::TempDir() + "tspp-noemit-XXXXXX";
  ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
  std::filesystem::path root = pattern;
  std::ofstream(root / "tsconfig.json") << R"({ "compilerOptions": { "skipLibCheck": true }, "files": ["a.ts"] })";
  std::string command = "cd " + root.string() + " && " + std::string(TSPP_BINARY) + " -p . --noEmit --pretty false";
  std::ofstream(root / "a.ts") << "const x: number = 's';\n";
  int status = -1;
  EXPECT_EQ(runAndCapture(command, &status),
            "a.ts(1,7): error TS2322: Type 'string' is not assignable to type 'number'.\n");
  EXPECT_EQ(status, 2);
  std::ofstream(root / "a.ts") << "const x: number = 1;\n";
  EXPECT_EQ(runAndCapture(command, &status), "");
  EXPECT_EQ(status, 0);
  EXPECT_FALSE(std::filesystem::exists(root / "a.js"));
  std::filesystem::remove_all(root);
}

}  // namespace

namespace {

// The rows of a --diagnostics table, by name, with values trimmed.
std::map<std::string, std::string> statisticsRows(const std::string& output) {
  std::map<std::string, std::string> rows;
  size_t pos = 0;
  while (pos < output.size()) {
    size_t end = output.find('\n', pos);
    std::string line = output.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    pos = end == std::string::npos ? output.size() : end + 1;
    if (size_t colon = line.find(':'); colon != std::string::npos && line.rfind("error", 0) != 0) {
      rows[line.substr(0, colon)] = line.substr(line.find_first_not_of(' ', colon + 1));
    }
  }
  return rows;
}

}  // namespace

// --diagnostics reports the program's counts and phase times. The counts are tsgo's for the same project.
TEST(Driver, DiagnosticsReportsTheProgramCountsAsTsgoDoes) {
  std::string pattern = ::testing::TempDir() + "tspp-stats-XXXXXX";
  ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
  std::filesystem::path root = pattern;
  std::ofstream(root / "tsconfig.json") << R"({ "compilerOptions": { "noLib": true, "noEmit": true },
    "files": ["a.ts"] })";
  std::ofstream(root / "a.ts") << "interface Array<T> {}\ninterface Boolean {}\ninterface Function {}\n"
                                  "interface IArguments {}\ninterface Number {}\ninterface Object {}\n"
                                  "interface RegExp {}\ninterface String {}\n"
                                  "function id<T>(x: T): T { return x; }\nexport const n = id(1);\n";
  int status = -1;
  std::string output = runAndCapture(
      "cd " + root.string() + " && " + std::string(TSPP_BINARY) + " -p tsconfig.json --diagnostics", &status);
  EXPECT_EQ(status, 2) << output;
  std::map<std::string, std::string> rows = statisticsRows(output);
  EXPECT_EQ(rows["Files"], "1");
  EXPECT_EQ(rows["Lines"], "11");
  EXPECT_EQ(rows["Identifiers"], "18");
  EXPECT_EQ(rows["Symbols"], "21");
  EXPECT_EQ(rows["Types"], "64");
  EXPECT_EQ(rows["Instantiations"], "0");
  EXPECT_TRUE(rows.contains("Parse time")) << output;
  EXPECT_TRUE(rows.contains("Total time")) << output;
  std::filesystem::remove_all(root);
}

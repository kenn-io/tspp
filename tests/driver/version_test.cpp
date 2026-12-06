#include <gtest/gtest.h>

#include <sys/wait.h>

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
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

}  // namespace

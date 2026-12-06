#include <gtest/gtest.h>

#include <array>
#include <cstdio>
#include <memory>
#include <string>

namespace {

std::string runAndCapture(const std::string& command) {
  std::unique_ptr<FILE, int (*)(FILE*)> pipe(popen(command.c_str(), "r"), pclose);
  std::string output;
  std::array<char, 256> buffer{};
  while (size_t n = fread(buffer.data(), 1, buffer.size(), pipe.get())) {
    output.append(buffer.data(), n);
  }
  return output;
}

TEST(Driver, VersionNamesTheTypeScriptPin) {
  std::string expected = std::string("tspp 0.0.0 (TypeScript ") + TSPP_TS_VERSION + ", microsoft/TypeScript@" +
                         std::string(TSPP_TS_COMMIT).substr(0, 10) + ")\n";
  EXPECT_EQ(runAndCapture(std::string(TSPP_BINARY) + " --version"), expected);
}

}  // namespace

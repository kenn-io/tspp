#include <cstdio>
#include <string_view>

namespace {

constexpr std::string_view kTsppVersion = "0.0.0";
constexpr std::string_view kTypeScriptVersion = TSPP_TS_VERSION;
constexpr std::string_view kTypeScriptCommit = TSPP_TS_COMMIT;

void printVersion() {
  std::printf("tspp %.*s (TypeScript %.*s, microsoft/TypeScript@%.*s)\n", static_cast<int>(kTsppVersion.size()),
              kTsppVersion.data(), static_cast<int>(kTypeScriptVersion.size()), kTypeScriptVersion.data(), 10,
              kTypeScriptCommit.data());
}

}  // namespace

int main(int argc, char** argv) {
  for (int i = 1; i < argc; ++i) {
    std::string_view arg = argv[i];
    if (arg == "--version" || arg == "-v") {
      printVersion();
      return 0;
    }
  }
  std::fprintf(stderr, "usage: tspp --version\n");
  return 1;
}

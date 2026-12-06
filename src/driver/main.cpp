// The tspp command line: tsc's flags, handled by the ported execute/tsc.go (tsc.cpp) as far as it goes.

#include <unistd.h>

#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "core/stack.hpp"
#include "driver/tsc.hpp"
#include "gostd/utf8.hpp"
#include "scanner/scanner.hpp"
#include "vfs/cachedvfs/cachedvfs.hpp"
#include "vfs/osvfs/os.hpp"

namespace {

constexpr std::string_view kTsppVersion = "0.0.0";
constexpr std::string_view kTypeScriptVersion = TSPP_TS_VERSION;
constexpr std::string_view kTypeScriptCommit = TSPP_TS_COMMIT;

void printVersion() {
  std::printf("tspp %.*s (TypeScript %.*s, microsoft/TypeScript@%.*s)\n", static_cast<int>(kTsppVersion.size()),
              kTsppVersion.data(), static_cast<int>(kTypeScriptVersion.size()), kTypeScriptVersion.data(), 10,
              kTypeScriptCommit.data());
}

// diagnosticwriter.WriteFormatDiagnostic (tsc's output without --pretty): "<file>(<line>,<column>): " for a
// diagnostic in a file, then "<category> TS<code>: <message>". Columns count UTF-16 code units, as tsc's do.
std::string formatDiagnostic(const tspp::ast::Diagnostic& diagnostic, const tspp::tspath::RootedDirectoryPath& cwd,
                             tspp::tspath::CaseSensitivity caseSensitivity) {
  std::string out;
  if (tspp::ast::SourceFile* file = diagnostic.file()) {
    int32_t line = tspp::scanner::getECMALineOfPosition(file, diagnostic.pos());
    int32_t lineStart = tspp::scanner::getECMALineStarts(file)[static_cast<size_t>(line)];
    int32_t character = 0;
    for (std::string_view text = file->text.substr(static_cast<size_t>(lineStart),
                                                   static_cast<size_t>(diagnostic.pos() - lineStart));
         !text.empty();) {
      auto [r, size] = tspp::gostd::utf8::decodeRuneInString(text);
      character += r >= 0x10000 ? 2 : 1;
      text.remove_prefix(static_cast<size_t>(size));
    }
    out += tspp::tspath::convertToRelativePath(file->fileName().asString(), cwd, caseSensitivity) + "(" +
           std::to_string(line + 1) + "," + std::to_string(character + 1) + "): ";
  }
  out += std::string(tspp::diagnostics::categoryName(diagnostic.category())) + " TS" +
         std::to_string(diagnostic.code()) + ": " + diagnostic.toString() + "\n";
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> args(argv + 1, argv + argc);
  for (const std::string& arg : args) {
    if (arg == "--version" || arg == "-v") {
      printVersion();
      return 0;
    }
  }
  std::string cwd(4096, '\0');
  if (::getcwd(cwd.data(), cwd.size()) == nullptr) {
    std::perror("tspp: getcwd");
    return 1;
  }
  cwd.resize(cwd.find('\0'));
  tspp::vfs::cachedvfs::CachedFS fs(tspp::vfs::osvfs::fs());
  tspp::tspath::RootedDirectoryPath currentDirectory = tspp::tspath::rootedDirectoryPathFromAbsolute(cwd);
  tspp::driver::System sys{
      .fs = fs,
      .currentDirectory = currentDirectory,
      .reportDiagnostic =
          [&](const tspp::ast::DiagnosticPtr& d) {
            std::string text = formatDiagnostic(*d, currentDirectory, fs.caseSensitivity());
            std::fwrite(text.data(), 1, text.size(), stdout);
          },
      .write = [](std::string_view text) { std::fwrite(text.data(), 1, text.size(), stdout); },
  };
  auto status = tspp::driver::ExitStatus::Success;
  tspp::core::callWithStack(tspp::core::goMaxStackSize,
                            [&] { status = tspp::driver::tscCompilation(sys, args); });
  return static_cast<int>(status);
}

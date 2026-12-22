// The tspp command line: tsc's flags, handled by the ported execute/tsc.go (tsc.cpp) as far as it goes.

#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <tbb/global_control.h>

#include "bundled/bundled.hpp"
#include "checker/census.hpp"
#include "core/cpuprofile.hpp"
#include "core/stack.hpp"
#include "driver/output.hpp"
#include "driver/tsc.hpp"
#include "gostd/utf8.hpp"
#include "scanner/scanner.hpp"
#include "vfs/osvfs/os.hpp"

namespace {

constexpr std::string_view kTsppVersion = "0.0.0";
constexpr std::string_view kTypeScriptVersion = TSPP_TS_VERSION;
constexpr std::string_view kTypeScriptCommit = TSPP_TS_COMMIT;

std::string versionBanner() {
  return "tspp " + std::string(kTsppVersion) + " (TypeScript " + std::string(kTypeScriptVersion) +
         ", microsoft/TypeScript@" + std::string(kTypeScriptCommit.substr(0, 10)) + ")\n";
}

// diagnosticwriter.flattenDiagnosticMessageChain: each message of the chain on its own line, indented two spaces
// per level.
void writeMessageChain(std::string& out, const tspp::ast::Diagnostic& chain, int level) {
  out += "\n";
  out.append(static_cast<size_t>(2 * level), ' ');
  out += chain.toString();
  for (const tspp::ast::DiagnosticPtr& child : chain.messageChain()) {
    writeMessageChain(out, *child, level + 1);
  }
}

// diagnosticwriter.WriteFormatDiagnostic (tsc's output without --pretty): "<file>(<line>,<column>): " for a
// diagnostic in a file, then "<category> TS<code>: <message>" and its message chain. Columns count UTF-16 code
// units, as tsc's do.
std::string formatDiagnostic(const tspp::ast::Diagnostic& diagnostic, const tspp::tspath::RootedDirectoryPath& cwd,
                             tspp::tspath::CaseSensitivity caseSensitivity) {
  std::string out;
  if (tspp::ast::SourceFile* file = diagnostic.file()) {
    int32_t line = tspp::scanner::getECMALineOfPosition(file, diagnostic.pos());
    int32_t lineStart = tspp::scanner::getECMALineStarts(file)[static_cast<size_t>(line)];
    int32_t character = 0;
    for (std::string_view text =
             file->text.substr(static_cast<size_t>(lineStart), static_cast<size_t>(diagnostic.pos() - lineStart));
         !text.empty();) {
      auto [r, size] = tspp::gostd::utf8::decodeRuneInString(text);
      character += r >= 0x10000 ? 2 : 1;
      text.remove_prefix(static_cast<size_t>(size));
    }
    out += tspp::tspath::convertToRelativePath(file->fileName().asString(), cwd, caseSensitivity) + "(" +
           std::to_string(line + 1) + "," + std::to_string(character + 1) + "): ";
  }
  out += std::string(tspp::diagnostics::categoryName(diagnostic.category())) + " TS" +
         std::to_string(diagnostic.code()) + ": " + diagnostic.toString();
  for (const tspp::ast::DiagnosticPtr& chain : diagnostic.messageChain()) {
    writeMessageChain(out, *chain, 1);
  }
  out += "\n";
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  tspp::core::ScopedCpuProfile cpuProfile;
  std::vector<std::string> args(argv + 1, argv + argc);
  std::string cwd(4096, '\0');
  if (::getcwd(cwd.data(), cwd.size()) == nullptr) {
    std::perror("tspp: cannot read current directory");
    return 1;
  }
  cwd.resize(cwd.find('\0'));
  std::unique_ptr<tspp::vfs::FS> fs = tspp::bundled::wrapFS(tspp::vfs::osvfs::fs());
  tspp::tspath::RootedDirectoryPath currentDirectory = tspp::tspath::rootedDirectoryPathFromAbsolute(cwd);
  tspp::driver::Output output(STDOUT_FILENO);
  tspp::driver::System sys{
      .fs = *fs,
      .currentDirectory = currentDirectory,
      .defaultLibraryPath = tspp::bundled::libPath(),
      .reportDiagnostic =
          [&](const tspp::ast::DiagnosticPtr& d) {
            output.write(formatDiagnostic(*d, currentDirectory, fs->caseSensitivity()));
          },
      .versionBanner = versionBanner(),
      .write = [&](std::string_view text) { output.write(text); },
      .disableFree = true,
  };
  auto status = tspp::driver::ExitStatus::Success;
  // Parsing recurses as deep as the input nests; every worker gets a stack as large as Go's limit.
  tbb::global_control stack(tbb::global_control::thread_stack_size, tspp::core::goMaxStackSize);
  tspp::core::callWithStack(tspp::core::goMaxStackSize, [&] { status = tspp::driver::tscCompilation(sys, args); });
  if (int error = output.flush(); error != 0) {
    std::fprintf(stderr, "tspp: cannot write output: %s\n", std::strerror(error));
    if (status == tspp::driver::ExitStatus::Success) {
      status = tspp::driver::ExitStatus::DiagnosticsPresentOutputsSkipped;
    }
  }
#ifdef TSPP_CENSUS
  tspp::checker::census::writeReport();
#endif
  return static_cast<int>(status);
}

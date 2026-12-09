// tspp-dump: prints tspp's intermediate results in the formats the Go oracles in tools/oracle print, so the two
// can be compared byte for byte.
//
//   tspp-dump tokens [--trivia] [--rescan] [--entry=scan|jsx|jsdoc|jsdoc-text] <file>...
//                                   (see tools/oracle/scan/main.go for the format)
//   tspp-dump ast <manifest>        parse and dump each unit of an oracle manifest (see tools/oracle/parse/main.go)
//   tspp-dump bind <manifest>       the same, after binding, with symbols and the flow graph
//   tspp-dump jsdoc <manifest>      the same as ast, with every node's JSDoc, parsed lazily in TypeScript files
//   tspp-dump astnav <manifest>     the token each astnav lookup finds at every position of each unit
//   tspp-dump parse-tree <dir> [--threads N] [--bind] parse (and bind) every TypeScript/JavaScript file under dir
//                                                      in parallel; print files, bytes, nodes, arena bytes, seconds
//   tspp-dump scan-tree <dir> [--threads N]           scan every TypeScript/JavaScript file under dir in parallel
//                                                      and print files, bytes, tokens and seconds
//   tspp-dump config <config-list>  run `tsc -p <config> --showConfig` on each listed config and print the
//                                   diagnostics or the configuration (see tools/oracle/config/main.go)
//   tspp-dump program <config-list> build each listed config's program and print its files and resolutions (see
//                                   tools/oracle/program/main.go)

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <tbb/combinable.h>
#include <tbb/global_control.h>
#include <tbb/parallel_for_each.h>
#include <tbb/task_arena.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ast/kind.gen.hpp"
#include "astdump.hpp"
#include "binder/binder.hpp"
#include "core/cpuprofile.hpp"
#include "core/stack.hpp"
#include "diagnostics/diagnostics.hpp"
#include "driver/tsc.hpp"
#include "parser/parser.hpp"
#include "programdump.hpp"
#include "scanner/scanner.hpp"
#include "vfs/cachedvfs/cachedvfs.hpp"
#include "vfs/osvfs/os.hpp"

namespace {

using tspp::ast::Kind;

std::string escape(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char raw : s) {
    auto c = static_cast<unsigned char>(raw);
    if (c > ' ' && c < 0x7f && c != '\\') {
      out.push_back(static_cast<char>(c));
    } else {
      char buf[5];
      std::snprintf(buf, sizeof buf, "\\x%02x", c);
      out.append(buf);
    }
  }
  return out;
}

bool readFile(const std::string& path, std::string& out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return false;
  }
  out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return true;
}

int dumpTokens(std::span<char*> args) {
  bool trivia = false;
  bool rescan = false;
  std::string_view entry = "scan";
  std::vector<std::string> files;
  for (std::string_view arg : args) {
    if (arg == "--trivia") {
      trivia = true;
    } else if (arg == "--rescan") {
      rescan = true;
    } else if (arg.starts_with("--entry=")) {
      entry = arg.substr(8);
    } else {
      files.emplace_back(arg);
    }
  }
  std::string out;
  for (const std::string& file : files) {
    std::string text;
    if (!readFile(file, text)) {
      std::fprintf(stderr, "tspp-dump: cannot read %s\n", file.c_str());
      return 1;
    }
    out.append("# ").append(file).append("\n");
    tspp::scanner::Scanner s;
    s.setText(text);
    s.setSkipTrivia(!trivia);
    if (file.ends_with(".tsx") || file.ends_with(".jsx")) {
      s.setLanguageVariant(tspp::core::LanguageVariant::JSX);
    }
    s.setOnError([&out](const tspp::diagnostics::Message& m, int32_t start, int32_t length,
                        std::span<const std::string> errorArgs) {
      std::string message = tspp::diagnostics::format(m.text, errorArgs);
      out.append("! ")
          .append(std::to_string(m.code))
          .append(" ")
          .append(std::to_string(start))
          .append(" ")
          .append(std::to_string(length))
          .append(" ")
          .append(escape(message))
          .append("\n");
    });
    auto print = [&out, &s](std::string_view prefix) {
      char flags[16];
      std::snprintf(flags, sizeof flags, "%x", static_cast<unsigned>(s.tokenFlags()));
      out.append(prefix)
          .append(tspp::ast::kindName(s.token()))
          .append(" ")
          .append(std::to_string(s.tokenFullStart()))
          .append(" ")
          .append(std::to_string(s.tokenStart()))
          .append(" ")
          .append(std::to_string(s.tokenEnd()))
          .append(" ")
          .append(flags)
          .append(" ")
          .append(escape(s.tokenValue()))
          .append("\n");
    };
    for (;;) {
      Kind kind;
      if (entry == "jsx") {
        kind = s.scanJsxToken();
      } else if (entry == "jsdoc") {
        kind = s.scanJSDocToken();
      } else if (entry == "jsdoc-text") {
        kind = s.scanJSDocCommentTextToken(false);
      } else {
        kind = s.scan();
      }
      print("");
      if (rescan) {
        if (kind == Kind::SlashToken || kind == Kind::SlashEqualsToken) {
          auto state = s.mark();
          s.reScanSlashToken(true);
          print("R ");
          s.rewind(std::move(state));
        } else if (kind == Kind::CloseBraceToken) {
          auto state = s.mark();
          s.reScanTemplateToken(false);
          print("R ");
          s.rewind(std::move(state));
        } else if (kind == Kind::GreaterThanToken) {
          auto state = s.mark();
          s.reScanGreaterThanToken();
          print("R ");
          s.rewind(std::move(state));
        }
      }
      if (kind == Kind::EndOfFile) {
        break;
      }
    }
    for (const auto& d : s.commentDirectives()) {
      out.append("D ")
          .append(std::to_string(d.loc.pos()))
          .append(" ")
          .append(std::to_string(d.loc.end()))
          .append(" ")
          .append(std::to_string(static_cast<int>(d.kind)))
          .append("\n");
    }
  }
  std::fwrite(out.data(), 1, out.size(), stdout);
  return 0;
}

bool isSourceFile(const std::filesystem::path& path) {
  static constexpr std::string_view extensions[] = {".ts", ".tsx", ".mts", ".cts", ".js", ".jsx", ".mjs", ".cjs"};
  std::string ext = path.extension().string();
  for (std::string_view e : extensions) {
    if (ext == e) {
      return true;
    }
  }
  return false;
}

// A read-only memory mapping of a whole file; empty if the file cannot be mapped.
class MappedFile {
 public:
  explicit MappedFile(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
      return;
    }
    struct stat st{};
    if (::fstat(fd, &st) == 0 && st.st_size > 0) {
      void* p = ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
      if (p != MAP_FAILED) {
        data_ = static_cast<const char*>(p);
        size_ = static_cast<size_t>(st.st_size);
      }
    }
    ::close(fd);
  }
  MappedFile(const MappedFile&) = delete;
  MappedFile& operator=(const MappedFile&) = delete;
  ~MappedFile() {
    if (data_ != nullptr) {
      ::munmap(const_cast<char*>(data_), size_);
    }
  }
  std::string_view text() const { return {data_, size_}; }

 private:
  const char* data_ = nullptr;
  size_t size_ = 0;
};

int scanTree(std::span<char*> args) {
  std::string dir;
  int threads = static_cast<int>(tbb::this_task_arena::max_concurrency());
  for (size_t i = 0; i < args.size(); ++i) {
    std::string_view arg = args[i];
    if (arg == "--threads" && i + 1 < args.size()) {
      threads = std::stoi(args[++i]);
    } else {
      dir = arg;
    }
  }
  std::vector<std::string> files;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(dir, std::filesystem::directory_options::skip_permission_denied)) {
    if (entry.is_regular_file() && isSourceFile(entry.path())) {
      files.push_back(entry.path().string());
    }
  }
  struct Totals {
    uint64_t bytes = 0;
    uint64_t tokens = 0;
  };
  tbb::combinable<Totals> totals;
  tbb::global_control limit(tbb::global_control::max_allowed_parallelism, static_cast<size_t>(threads));
  tbb::task_arena arena(threads);
  auto start = std::chrono::steady_clock::now();
  arena.execute([&] {
    tbb::parallel_for_each(files.begin(), files.end(), [&totals](const std::string& file) {
      MappedFile mapped(file);
      tspp::scanner::Scanner s;
      s.setText(mapped.text());
      if (file.ends_with("x")) {
        s.setLanguageVariant(tspp::core::LanguageVariant::JSX);
      }
      uint64_t tokens = 0;
      while (s.scan() != Kind::EndOfFile) {
        tokens++;
      }
      Totals& t = totals.local();
      t.bytes += mapped.text().size();
      t.tokens += tokens;
    });
  });
  double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  Totals sum = totals.combine([](Totals a, Totals b) { return Totals{a.bytes + b.bytes, a.tokens + b.tokens}; });
  std::printf("files %zu bytes %llu tokens %llu threads %d seconds %.3f MB/s %.1f\n", files.size(),
              static_cast<unsigned long long>(sum.bytes), static_cast<unsigned long long>(sum.tokens), threads, seconds,
              static_cast<double>(sum.bytes) / 1e6 / seconds);
  return 0;
}

tspp::core::ScriptKind scriptKindOf(std::string_view file) {
  using tspp::core::ScriptKind;
  if (file.ends_with(".tsx")) {
    return ScriptKind::TSX;
  }
  if (file.ends_with(".jsx")) {
    return ScriptKind::JSX;
  }
  if (file.ends_with(".js") || file.ends_with(".mjs") || file.ends_with(".cjs")) {
    return ScriptKind::JS;
  }
  return ScriptKind::TS;
}

// Parses every TypeScript/JavaScript file under a directory in parallel and prints totals.
int parseTree(std::span<char*> args) {
  std::string dir;
  int threads = static_cast<int>(tbb::this_task_arena::max_concurrency());
  bool bind = false;
  for (size_t i = 0; i < args.size(); ++i) {
    std::string_view arg = args[i];
    if (arg == "--threads" && i + 1 < args.size()) {
      threads = std::stoi(args[++i]);
    } else if (arg == "--bind") {
      bind = true;
    } else {
      dir = arg;
    }
  }
  std::vector<std::string> files;
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(dir, std::filesystem::directory_options::skip_permission_denied)) {
    if (entry.is_regular_file() && isSourceFile(entry.path())) {
      files.push_back(entry.path().string());
    }
  }
  struct Totals {
    uint64_t bytes = 0;
    uint64_t nodes = 0;
    uint64_t arenaBytes = 0;
  };
  tbb::combinable<Totals> totals;
  // Parsing recurses as deep as the input nests; every worker gets a stack as large as Go's limit.
  tbb::global_control limit(tbb::global_control::max_allowed_parallelism, static_cast<size_t>(threads));
  tbb::global_control stack(tbb::global_control::thread_stack_size, tspp::core::goMaxStackSize);
  double seconds = 0;
  tspp::core::callWithStack(tspp::core::goMaxStackSize, [&] {
    tbb::task_arena arena(threads);
    auto start = std::chrono::steady_clock::now();
    arena.execute([&] {
      tbb::parallel_for_each(files.begin(), files.end(), [&totals, bind](const std::string& file) {
        MappedFile mapped(file);
        tspp::ast::SourceFileParseOptions opts;
        opts.fileName = tspp::tspath::RootedFilePath(file);
        std::unique_ptr<tspp::ast::SourceFile> sourceFile =
            tspp::parser::parseSourceFile(opts, mapped.text(), scriptKindOf(file));
        if (bind) {
          tspp::binder::bindSourceFile(sourceFile.get());
        }
        Totals& t = totals.local();
        t.bytes += mapped.text().size();
        t.nodes += static_cast<uint64_t>(sourceFile->nodeCount);
        t.arenaBytes += sourceFile->factory->arena().bytesUsed();
      });
    });
    seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  });
  Totals sum = totals.combine(
      [](Totals a, Totals b) { return Totals{a.bytes + b.bytes, a.nodes + b.nodes, a.arenaBytes + b.arenaBytes}; });
  std::printf("files %zu bytes %llu nodes %llu arena %llu threads %d seconds %.3f MB/s %.1f\n", files.size(),
              static_cast<unsigned long long>(sum.bytes), static_cast<unsigned long long>(sum.nodes),
              static_cast<unsigned long long>(sum.arenaBytes), threads, seconds,
              static_cast<double>(sum.bytes) / 1e6 / seconds);
  return 0;
}

}  // namespace

void printConfigDiagnostic(std::string& out, const std::string& prefix, const tspp::ast::Diagnostic& d) {
  std::string file = d.file() == nullptr ? "-" : d.file()->fileName().asString();
  out += "= " + prefix + " " + std::to_string(d.code()) + " " + escape(file) + " " + std::to_string(d.pos()) + " " +
         std::to_string(d.end()) + " " + escape(d.toString()) + "\n";
}

int dumpConfigs(const char* listFile) {
  std::string list;
  if (!readFile(listFile, list)) {
    std::fprintf(stderr, "tspp-dump: cannot read %s\n", listFile);
    return 1;
  }
  std::string out;
  for (std::string_view rest = list; !rest.empty();) {
    size_t newline = rest.find('\n');
    std::string config(rest.substr(0, newline));
    rest.remove_prefix(newline == std::string_view::npos ? rest.size() : newline + 1);
    if (config.empty()) {
      continue;
    }
    // A fresh file system per config, as each tsc run has.
    tspp::vfs::cachedvfs::CachedFS fs(tspp::vfs::osvfs::fs());
    out += "# " + config + "\n";
    std::string written;
    tspp::driver::System sys{
        .fs = fs,
        .currentDirectory = tspp::tspath::rootedDirectoryPathFromAbsolute(tspp::tspath::getDirectoryPath(config)),
        .reportDiagnostic =
            [&](const tspp::ast::DiagnosticPtr& d) {
              printConfigDiagnostic(out, "diag", *d);
              for (const tspp::ast::DiagnosticPtr& related : d->relatedInformation()) {
                printConfigDiagnostic(out, "diag>", *related);
              }
            },
        .write = [&](std::string_view text) { written += text; },
    };
    std::vector<std::string> args = {"-p", config, "--showConfig"};
    if (tspp::driver::tscCompilation(sys, args) == tspp::driver::ExitStatus::Success) {
      out += written + "\n";
    }
    if (out.size() > (1 << 20)) {
      std::fwrite(out.data(), 1, out.size(), stdout);
      out.clear();
    }
  }
  std::fwrite(out.data(), 1, out.size(), stdout);
  return 0;
}

int main(int argc, char** argv) {
  tspp::core::ScopedCpuProfile cpuProfile;
  std::span<char*> args(argv, static_cast<size_t>(argc));
  if (args.size() >= 2 && std::string_view(args[1]) == "tokens") {
    return dumpTokens(args.subspan(2));
  }
  if (args.size() >= 3 && std::string_view(args[1]) == "scan-tree") {
    return scanTree(args.subspan(2));
  }
  if (args.size() >= 3 && std::string_view(args[1]) == "parse-tree") {
    return parseTree(args.subspan(2));
  }
  if (args.size() == 3 && std::string_view(args[1]) == "ast") {
    return tspp::dump::dumpAst(args[2], false);
  }
  if (args.size() == 3 && std::string_view(args[1]) == "bind") {
    return tspp::dump::dumpAst(args[2], true);
  }
  if (args.size() == 3 && std::string_view(args[1]) == "jsdoc") {
    return tspp::dump::dumpAst(args[2], false, true);
  }
  if (args.size() == 3 && std::string_view(args[1]) == "astnav") {
    return tspp::dump::dumpAst(args[2], false, false, true);
  }
  if (args.size() == 3 && std::string_view(args[1]) == "program") {
    int status = 0;
    tbb::global_control stack(tbb::global_control::thread_stack_size, tspp::core::goMaxStackSize);
    tspp::core::callWithStack(tspp::core::goMaxStackSize, [&] { status = tspp::dump::dumpPrograms(args[2]); });
    return status;
  }
  if (args.size() == 3 && std::string_view(args[1]) == "config") {
    int status = 0;
    tspp::core::callWithStack(tspp::core::goMaxStackSize, [&] { status = dumpConfigs(args[2]); });
    return status;
  }
  std::fprintf(stderr,
               "usage: tspp-dump tokens [--trivia] [--rescan] <file>... | scan-tree <dir> [--threads N] | "
               "ast <manifest> | bind <manifest> | jsdoc <manifest> | astnav <manifest> | parse-tree <dir> [--threads "
               "N] [--bind] | config "
               "<config-list> | "
               "program <config-list>\n");
  return 2;
}

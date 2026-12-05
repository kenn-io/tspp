// tspp-dump: prints tspp's intermediate results in the formats the Go oracles in tools/oracle print, so the two
// can be compared byte for byte.
//
//   tspp-dump tokens [--trivia] [--rescan] <file>...   (see tools/oracle/scan/main.go for the format)

#include <cstdio>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ast/kind.gen.hpp"
#include "diagnostics/diagnostics.hpp"
#include "scanner/scanner.hpp"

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
  std::vector<std::string> files;
  for (std::string_view arg : args) {
    if (arg == "--trivia") {
      trivia = true;
    } else if (arg == "--rescan") {
      rescan = true;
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
      Kind kind = s.scan();
      print("");
      if (rescan) {
        if (kind == Kind::SlashToken || kind == Kind::SlashEqualsToken) {
          auto state = s.mark();
          s.reScanSlashToken(true);
          print("R ");
          s.rewind(state);
        } else if (kind == Kind::CloseBraceToken) {
          auto state = s.mark();
          s.reScanTemplateToken(false);
          print("R ");
          s.rewind(state);
        } else if (kind == Kind::GreaterThanToken) {
          auto state = s.mark();
          s.reScanGreaterThanToken();
          print("R ");
          s.rewind(state);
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

}  // namespace

int main(int argc, char** argv) {
  std::span<char*> args(argv, static_cast<size_t>(argc));
  if (args.size() >= 2 && std::string_view(args[1]) == "tokens") {
    return dumpTokens(args.subspan(2));
  }
  std::fprintf(stderr, "usage: tspp-dump tokens [--trivia] [--rescan] <file>...\n");
  return 2;
}

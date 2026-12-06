// Port of tsc/internal/testrunner/test_case_parser.go (compiler tests; the fourslash options are not ported). Its
// regular expressions are matched by hand, with RE2's \w and \s classes.

#include <algorithm>

#include "core/compileroptions.hpp"
#include "gostd/strings.hpp"
#include "parser/parser.hpp"
#include "scanner/scanner.hpp"
#include "testrunner/testrunner.hpp"
#include "testutil/harnessutil/harnessutil.hpp"
#include "vfs/vfstest/vfstest.hpp"

namespace tspp::testrunner {

namespace {

bool isWordChar(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

// RE2's \s: [\t\n\f\r ].
bool isSpaceChar(char c) { return c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == ' '; }

size_t skipSpaces(std::string_view s, size_t i) {
  while (i < s.size() && isSpaceChar(s[i])) {
    i++;
  }
  return i;
}

// Go lineDelimiter.Split(code, -1) with lineDelimiter `\r?\n`.
std::vector<std::string_view> splitLines(std::string_view code) {
  std::vector<std::string_view> lines;
  size_t start = 0;
  for (size_t i = 0; i < code.size(); ++i) {
    if (code[i] == '\n') {
      size_t end = i > start && code[i - 1] == '\r' ? i - 1 : i;
      lines.push_back(code.substr(start, end - start));
      start = i + 1;
    }
  }
  lines.push_back(code.substr(start));
  return lines;
}

// optionRegex, `^\/{2}\s*@(\w+)\s*:\s*([^\r\n]*)`, at the start of line: the name and the value.
bool matchOption(std::string_view line, std::string_view& name, std::string_view& value) {
  if (!line.starts_with("//")) {
    return false;
  }
  size_t i = skipSpaces(line, 2);
  if (i >= line.size() || line[i] != '@') {
    return false;
  }
  size_t nameStart = ++i;
  while (i < line.size() && isWordChar(line[i])) {
    i++;
  }
  if (i == nameStart) {
    return false;
  }
  name = line.substr(nameStart, i - nameStart);
  i = skipSpaces(line, i);
  if (i >= line.size() || line[i] != ':') {
    return false;
  }
  i = skipSpaces(line, i + 1);
  size_t end = line.find_first_of("\r\n", i);
  value = line.substr(i, end == std::string_view::npos ? std::string_view::npos : end - i);
  return true;
}

// linkRegex, `^\/{2}\s*@link\s*:\s*([^\r\n]*)\s*->\s*([^\r\n]*)`: the greedy first group ends at the last "->".
bool parseSymlinkFromTest(std::string_view line, std::map<std::string, std::string>& symlinks) {
  if (!line.starts_with("//")) {
    return false;
  }
  size_t i = skipSpaces(line, 2);
  if (!line.substr(i).starts_with("@link")) {
    return false;
  }
  i = skipSpaces(line, i + 5);
  if (i >= line.size() || line[i] != ':') {
    return false;
  }
  i = skipSpaces(line, i + 1);
  std::string_view rest = line.substr(i);
  rest = rest.substr(0, rest.find_first_of("\r\n"));
  size_t arrow = rest.rfind("->");
  if (arrow == std::string_view::npos) {
    return false;
  }
  std::string target(gostd::strings::trimSpace(rest.substr(0, arrow)));
  std::string link(gostd::strings::trimSpace(rest.substr(arrow + 2)));
  symlinks[link] = target;
  return true;
}

}  // namespace

TestCaseContent makeUnitsFromTest(std::string_view code, std::string_view fileName) {
  ParsedTestFiles parsed = parseTestFilesAndSymlinks(code, fileName);
  if (!parsed.error.empty()) {
    return TestCaseContent{.error = std::move(parsed.error)};
  }

  tspath::RootedDirectoryPath currentDirectory = srcFolder();
  if (!parsed.currentDirectory.empty()) {
    currentDirectory = tspath::toRootedDirectoryPath(parsed.currentDirectory, srcFolder());
  }

  // unit tests always list files explicitly
  std::map<std::string, vfs::vfstest::MapEntry> allFiles;
  for (const TestUnit& data : parsed.units) {
    allFiles[tspath::toRootedFilePath(data.name, currentDirectory).asString()] = data.content;
  }
  // Go tsoptionstest.NewVFSWithSymlinks.
  for (const auto& [link, target] : parsed.symlinks) {
    allFiles[tspath::getNormalizedAbsolutePath(link, currentDirectory)] =
        vfs::vfstest::Symlink{tspath::getNormalizedAbsolutePath(target, currentDirectory)};
  }
  std::unique_ptr<vfs::FS> configFS = vfs::vfstest::fromMap(allFiles, tspath::caseSensitive);

  // Content mappers are gated behind --runExternalCode, a command-line-only option. tspp runs no content mappers;
  // Go passes the option through when a test sets it, which only registers mappers.
  std::optional<core::CompilerOptions> existingOptions;
  if (auto it = parsed.globalOptions.find("runexternalcode"); it != parsed.globalOptions.end() && it->second == "true") {
    existingOptions.emplace();
    existingOptions->runExternalCode = core::Tristate::True;
  }

  // check if project has tsconfig.json in the list of files
  TestCaseContent result;
  for (size_t i = 0; i < parsed.units.size(); ++i) {
    const TestUnit& data = parsed.units[i];
    if (!testutil::harnessutil::getConfigNameFromFileName(data.name).empty()) {
      tspath::RootedFilePath configFileName = tspath::toRootedFilePath(data.name, currentDirectory);
      tspath::PathKey path = configFS->caseSensitivity().pathKey(configFileName.asPath());
      auto tsConfigSourceFile = std::make_shared<tsoptions::TsConfigSourceFile>();
      tsConfigSourceFile->text = std::make_shared<const std::string>(data.content);
      tsConfigSourceFile->sourceFile = parser::parseSourceFile(
          ast::SourceFileParseOptions{.fileName = configFileName, .pathKey = path}, *tsConfigSourceFile->text,
          core::ScriptKind::JSON);
      tspath::RootedDirectoryPath configDir = configFileName.directory();
      tsoptions::DefaultParseConfigHost host(*configFS);
      result.tsConfig = tsoptions::parseJsonSourceFileConfigFileContent(
          tsConfigSourceFile, host, configDir, existingOptions.has_value() ? &*existingOptions : nullptr,
          nullptr /*existingOptionsRaw*/, {} /*resolutionStack*/, nullptr /*extendedConfigCache*/);
      result.tsConfigFileUnitData = data;
      // delete tsconfig file entry from the list
      parsed.units.erase(parsed.units.begin() + static_cast<ptrdiff_t>(i));
      break;
    }
  }
  result.testUnitData = std::move(parsed.units);
  result.symlinks = std::move(parsed.symlinks);
  return result;
}

ParsedTestFiles parseTestFilesAndSymlinks(std::string_view code, std::string_view fileName) {
  ParsedTestFiles result;
  // Stuff related to the subfile we're parsing
  std::string currentFileContent;
  std::string currentFileName;
  std::map<std::string, std::string> currentFileOptions;

  for (std::string_view line : splitLines(code)) {
    if (parseSymlinkFromTest(line, result.symlinks)) {
      continue;
    }
    if (std::string_view rawName, rawValue; matchOption(line, rawName, rawValue)) {
      // Comment line, check for global/file @options and record them
      std::string metaDataName = gostd::strings::toLower(rawName);
      std::string metaDataValue(gostd::strings::trimSpace(rawValue));
      if (metaDataName == "currentdirectory") {
        result.currentDirectory = metaDataValue;
      }
      if (metaDataName != "filename") {
        if (metaDataName == "symlink" && !currentFileName.empty()) {
          for (std::string_view link : gostd::strings::split(metaDataValue, ",")) {
            std::string trimmed(gostd::strings::trimSpace(link));
            if (!trimmed.empty()) {
              result.symlinks[trimmed] = currentFileName;
            }
          }
        } else {
          // Global option (the fourslash file-specific options are not ported).
          result.globalOptions[metaDataName] = metaDataValue;
        }
        continue;
      }

      // New metadata statement after having collected some code to go with the previous metadata
      if (!currentFileName.empty()) {
        // Store result file
        result.units.push_back(TestUnit{.content = currentFileContent, .name = currentFileName});
        // Reset local data
        currentFileContent.clear();
        currentFileName = metaDataValue;
        currentFileOptions.clear();
      } else {
        // First metadata marker in the file
        bool hasContentBeforeFirstFilename =
            !currentFileContent.empty() &&
            scanner::skipTrivia(currentFileContent, 0) != static_cast<int32_t>(currentFileContent.size());
        if (hasContentBeforeFirstFilename) {
          result.error = "Non-comment test content appears before the first '// @Filename' directive";
          return result;
        }
        // Reset for the new file
        currentFileContent.clear();
        currentFileName = std::string(gostd::strings::trimSpace(rawValue));
        currentFileOptions.clear();
      }
    } else {
      // Subfile content line. Compiler tests drop leading blank lines (matching TS's harness behavior).
      if (!currentFileContent.empty()) {
        currentFileContent += '\n';
      }
      currentFileContent += line;
    }
  }

  // normalize the fileName for the single file case
  if (result.units.empty() && currentFileName.empty()) {
    currentFileName = tspath::getBaseFileName(fileName);
  }

  // EOF, push whatever remains
  result.units.push_back(TestUnit{.content = currentFileContent, .name = currentFileName});
  return result;
}

RawCompilerSettings extractCompilerSettings(std::string_view content) {
  RawCompilerSettings opts;
  // Go matches optionRegex with (?m) over the whole content: at the start of each line, where lines end at '\n'.
  size_t start = 0;
  for (;;) {
    size_t newline = content.find('\n', start);
    std::string_view line = content.substr(start, newline == std::string_view::npos ? std::string_view::npos
                                                                                    : newline - start);
    if (std::string_view name, value; matchOption(line, name, value)) {
      std::string trimmed(gostd::strings::trimSpace(value));
      if (trimmed.ends_with(';')) {
        trimmed.pop_back();
      }
      opts[gostd::strings::toLower(name)] = trimmed;
    }
    if (newline == std::string_view::npos) {
      break;
    }
    start = newline + 1;
  }
  return opts;
}

}  // namespace tspp::testrunner

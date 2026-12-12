#include "testutil/harnessutil/harnessutil.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string_view>

#include "bundled/bundled.hpp"
#include "collections/syncmap.hpp"
#include "core/assert.hpp"
#include "core/core.hpp"
#include "gostd/strings.hpp"
#include "ls/languageservice.hpp"
#include "lsutil/userpreferences.hpp"
#include "parser/parser.hpp"
#include "repo/repo.hpp"
#include "vfs/vfstest/vfstest.hpp"

namespace tspp::testutil::harnessutil {

bool parseBoolEnv(const char* name, bool defaultValue) {
  const char* v = std::getenv(name);
  if (v != nullptr && *v != '\0') {
    std::string_view value(v);
    if (value == "0" || value == "f" || value == "F" || value == "false" || value == "FALSE" || value == "False") {
      return false;
    }
    if (value == "1" || value == "t" || value == "T" || value == "true" || value == "TRUE" || value == "True") {
      return true;
    }
  }
  return defaultValue;
}

// Go testutil.TestProgramIsSingleThreaded: test programs check on one checker unless TS_TEST_PROGRAM_SINGLE_THREADED
// says otherwise. (Go also uses its checker pool under the race detector.)
bool testProgramIsSingleThreaded() {
  static const bool singleThreaded = parseBoolEnv("TS_TEST_PROGRAM_SINGLE_THREADED", true);
  return singleThreaded;
}

bool testProgramStoreRecheck() {
  static const bool recheck = parseBoolEnv("TS_TEST_STORE_RECHECK", false);
  return recheck;
}

bool testProgramUsesStore() {
  static const bool useStore = parseBoolEnv("TS_TEST_USE_STORE", false) || testProgramStoreRecheck();
  return useStore;
}

bool testProgramStoreTaskThreads() {
  static const bool threads = std::getenv("TS_TEST_STORE_THREADS") != nullptr;
  return threads;
}

int testProgramStoreTasks() {
  static const int tasks = [] {
    const char* s = std::getenv("TS_TEST_STORE_TASKS");
    return s != nullptr ? std::atoi(s) : 0;
  }();
  return tasks;
}

namespace {

// Posix-style path to additional test libraries
constexpr std::string_view testLibFolder = "/.lib";

// Go testLibFolderMap: testdata/tests/lib, read once.
const std::map<std::string, std::string>& testLibFolderMap() {
  static const std::map<std::string, std::string> files = [] {
    std::map<std::string, std::string> result;
    std::filesystem::path libDir = std::filesystem::path(repo::testDataPath()) / "tests" / "lib";
    for (const auto& entry : std::filesystem::recursive_directory_iterator(libDir)) {
      if (entry.is_directory()) {
        continue;
      }
      std::ifstream in(entry.path(), std::ios::binary);
      if (!in) {
        core::fatal("Failed to read lib dir: " + entry.path().string());
      }
      std::ostringstream content;
      content << in.rdbuf();
      result[std::string(testLibFolder) + "/" + std::filesystem::relative(entry.path(), libDir).generic_string()] =
          std::move(content).str();
    }
    return result;
  }();
  return files;
}

// compilerOptions: the declarations plus the internal options tests may set.
const std::vector<const tsoptions::CommandLineOption*>& testCompilerOptions() {
  static const tsoptions::CommandLineOption internalOptions[] = {
      {.name = "allowNonTsExtensions", .kind = tsoptions::CommandLineOptionKind::Boolean},
      {.name = "noErrorTruncation", .kind = tsoptions::CommandLineOptionKind::Boolean},
      {.name = "suppressOutputPathCheck", .kind = tsoptions::CommandLineOptionKind::Boolean},
      {.name = "noCheck", .kind = tsoptions::CommandLineOptionKind::Boolean},
  };
  static const std::vector<const tsoptions::CommandLineOption*> options = [] {
    std::vector<const tsoptions::CommandLineOption*> result = tsoptions::optionsDeclarations();
    for (const tsoptions::CommandLineOption& option : internalOptions) {
      result.push_back(&option);
    }
    return result;
  }();
  return options;
}

const tsoptions::CommandLineOption harnessCommandLineOptions[] = {
    {.name = "useCaseSensitiveFileNames", .kind = tsoptions::CommandLineOptionKind::Boolean},
    {.name = "baselineFile", .kind = tsoptions::CommandLineOptionKind::String},
    {.name = "includeBuiltFile", .kind = tsoptions::CommandLineOptionKind::String},
    {.name = "fileName", .kind = tsoptions::CommandLineOptionKind::String},
    {.name = "libFiles", .kind = tsoptions::CommandLineOptionKind::List},
    {.name = "noImplicitReferences", .kind = tsoptions::CommandLineOptionKind::Boolean},
    {.name = "currentDirectory", .kind = tsoptions::CommandLineOptionKind::String},
    {.name = "symlink", .kind = tsoptions::CommandLineOptionKind::String},
    {.name = "link", .kind = tsoptions::CommandLineOptionKind::String},
    {.name = "noTypesAndSymbols", .kind = tsoptions::CommandLineOptionKind::Boolean},
    // Emitted js baseline will print full paths for every output file
    {.name = "fullEmitPaths", .kind = tsoptions::CommandLineOptionKind::Boolean},
    // used to enable error collection in `transpile` baselines
    {.name = "reportDiagnostics", .kind = tsoptions::CommandLineOptionKind::Boolean},
    // Adds suggestion diagnostics to error baselines
    {.name = "captureSuggestions", .kind = tsoptions::CommandLineOptionKind::Boolean},
    // Changes the order in which the checker is queried; see checkOrders
    {.name = "checkOrder", .kind = tsoptions::CommandLineOptionKind::String},
};

// Checker results should not depend on the order in which files and locations are queried. tspp parses the orders
// but has no checker to query yet.
constexpr std::string_view checkOrders[] = {"default", "reverse", "isolated", "typesfirst", "editorfirst"};

const tsoptions::CommandLineOption* getHarnessOption(std::string_view name) {
  for (const tsoptions::CommandLineOption& option : harnessCommandLineOptions) {
    if (gostd::strings::equalFold(option.name, name)) {
      return &option;
    }
  }
  return nullptr;
}

bool parseHarnessOption(std::string_view key, const tsoptions::Any& value, HarnessOptions& harnessOptions,
                        std::string& error) {
  if (key == "useCaseSensitiveFileNames") {
    harnessOptions.caseSensitivity = *value.asBool() ? tspath::caseSensitive : tspath::caseInsensitive;
  } else if (key == "baselineFile") {
    harnessOptions.baselineFile = *value.asString();
  } else if (key == "includeBuiltFile") {
    harnessOptions.includeBuiltFile = *value.asString();
  } else if (key == "fileName") {
    harnessOptions.fileName = *value.asString();
  } else if (key == "libFiles") {
    harnessOptions.libFiles.clear();
    for (const tsoptions::Any& v : *value.asSlice()) {
      harnessOptions.libFiles.push_back(*v.asString());
    }
  } else if (key == "noImplicitReferences") {
    harnessOptions.noImplicitReferences = *value.asBool();
  } else if (key == "currentDirectory") {
    harnessOptions.currentDirectory = tspath::toRootedDirectoryPath(*value.asString(), harnessOptions.currentDirectory);
  } else if (key == "symlink") {
    harnessOptions.symlink = *value.asString();
  } else if (key == "link") {
    harnessOptions.link = *value.asString();
  } else if (key == "noTypesAndSymbols") {
    harnessOptions.noTypesAndSymbols = *value.asBool();
  } else if (key == "fullEmitPaths") {
    harnessOptions.fullEmitPaths = *value.asBool();
  } else if (key == "reportDiagnostics") {
    harnessOptions.reportDiagnostics = *value.asBool();
  } else if (key == "captureSuggestions") {
    harnessOptions.captureSuggestions = *value.asBool();
  } else if (key == "typescriptVersion") {
    harnessOptions.typescriptVersion = *value.asString();
  } else if (key == "checkOrder") {
    std::string order = gostd::strings::toLower(*value.asString());
    if (std::ranges::find(checkOrders, order) == std::end(checkOrders)) {
      error = "Unknown check order '" + *value.asString() + "'.";
      return false;
    }
    harnessOptions.checkOrder = order;
  } else {
    error = "Unknown harness option '" + std::string(key) + "'.";
    return false;
  }
  return true;
}

// Go strings.Join(slices.Collect(option.EnumMap().Keys()), ",").
std::string joinEnumKeys(const tsoptions::CommandLineOption& option) {
  std::string result;
  for (const std::string& key : option.enumMap()->keys()) {
    if (!result.empty()) {
      result += ',';
    }
    result += key;
  }
  return result;
}

bool getOptionValue(const tsoptions::CommandLineOption& option, const std::string& value,
                    const tspath::RootedDirectoryPath& cwd, tsoptions::Any& result, std::string& error) {
  switch (option.kind) {
    case tsoptions::CommandLineOptionKind::String:
      if (tsoptions::isRooted(option.pathKind)) {
        result = tspath::getNormalizedAbsolutePath(value, cwd);
      } else {
        result = value;
      }
      return true;
    case tsoptions::CommandLineOptionKind::Number: {
      // Go strconv.Atoi: an optional sign and decimal digits.
      std::string_view digits = value;
      if (digits.starts_with('+')) {
        digits.remove_prefix(1);
      }
      int64_t number = 0;
      auto [end, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), number);
      if (digits.empty() || digits.starts_with('-') != value.starts_with('-') || ec != std::errc() ||
          end != digits.data() + digits.size()) {
        error = "Value for option '" + std::string(option.name) + "' must be a number, got: " + value;
        return false;
      }
      result = tsoptions::Any::goInt(number);
      return true;
    }
    case tsoptions::CommandLineOptionKind::Boolean: {
      std::string lower = gostd::strings::toLower(value);
      if (lower == "true") {
        result = true;
      } else if (lower == "false") {
        result = false;
      } else {
        error = "Value for option '" + std::string(option.name) + "' must be a boolean, got: " + value;
        return false;
      }
      return true;
    }
    case tsoptions::CommandLineOptionKind::Enum: {
      const tsoptions::Any* enumValue = option.enumMap()->get(gostd::strings::toLower(value));
      if (enumValue == nullptr) {
        error = "Value for option '" + std::string(option.name) + "' must be one of " + joinEnumKeys(option) +
                ", got: " + value;
        return false;
      }
      result = *enumValue;
      return true;
    }
    case tsoptions::CommandLineOptionKind::List:
    case tsoptions::CommandLineOptionKind::ListOrElement: {
      const tsoptions::CommandLineOption* elements = option.elements();
      if (elements == nullptr) {
        // Go dereferences the missing element declaration and panics.
        error = "Option '" + std::string(option.name) + "' has no element type";
        return false;
      }
      auto [listValue, errors] = tsoptions::parseListTypeOption(&option, value);
      if (tsoptions::isRooted(elements->pathKind)) {
        // Go core.Map keeps a nil slice nil and an empty one empty; an empty typeRoots turns off @types lookup.
        core::Slice<tsoptions::Any> absolute =
            listValue.isNil() ? core::Slice<tsoptions::Any>{} : core::Slice<tsoptions::Any>::make();
        for (const tsoptions::Any& item : listValue) {
          absolute.push_back(tspath::getNormalizedAbsolutePath(*item.asString(), cwd));
        }
        result = std::move(absolute);
        return true;
      }
      if (!errors.empty()) {
        error = "Unknown value '" + value + "' for compiler option '" + std::string(option.name) + "'";
        return false;
      }
      result = std::move(listValue);
      return true;
    }
    case tsoptions::CommandLineOptionKind::Object:
      error = "Object type options like '" + std::string(option.name) + "' are not supported";
      return false;
  }
  return true;
}

const tsoptions::CommandLineOption* getCommandLineOption(std::string_view option) {
  for (const tsoptions::CommandLineOption* optionDecl : testCompilerOptions()) {
    if (gostd::strings::equalFold(optionDecl->name, option)) {
      return optionDecl;
    }
  }
  return nullptr;
}

std::string getFileBasedTestConfigurationDescription(const TestConfiguration& config) {
  std::string output;
  for (const auto& [key, value] : config) {
    if (!output.empty()) {
      output += ',';
    }
    output += key + "=" + gostd::strings::toLower(value);
  }
  return output;
}

// Go tryGetValueOfOptionString, with the value as a key that compares as Go's CompilerOptionsValue interface does.
bool tryGetValueOfOptionString(std::string_view option, const std::string& value, std::string& key) {
  const tsoptions::CommandLineOption* optionDecl = getCommandLineOption(option);
  if (optionDecl == nullptr) {
    optionDecl = getHarnessOption(option);
  }
  if (optionDecl == nullptr) {
    return false;
  }
  switch (optionDecl->kind) {
    case tsoptions::CommandLineOptionKind::Enum: {
      const tsoptions::Any* enumValue = optionDecl->enumMap()->get(gostd::strings::toLower(value));
      if (enumValue == nullptr) {
        return false;
      }
      const tsoptions::EnumValue* v = enumValue->asEnumValue();
      TSPP_ASSERT(v != nullptr, "enum option values are enums");
      key = "enum:" + std::to_string(v->value);
      return true;
    }
    case tsoptions::CommandLineOptionKind::Boolean: {
      std::string lower = gostd::strings::toLower(value);
      if (lower == "true" || lower == "false") {
        key = "bool:" + lower;
        return true;
      }
      return false;
    }
    default:
      key = "string:" + value;
      return true;
  }
}

bool getValueOfOptionString(std::string_view option, const std::string& value, std::string& key, std::string& error) {
  if (!tryGetValueOfOptionString(option, value, key)) {
    error = "Unknown value '" + value + "' for option '" + std::string(option) + "'";
    return false;
  }
  return true;
}

std::vector<std::string> getAllValuesForOption(std::string_view option) {
  const tsoptions::CommandLineOption* optionDecl = getCommandLineOption(option);
  if (optionDecl == nullptr) {
    return {};
  }
  switch (optionDecl->kind) {
    case tsoptions::CommandLineOptionKind::Enum:
      return optionDecl->enumMap()->keys();
    case tsoptions::CommandLineOptionKind::Boolean:
      return {"true", "false"};
    default:
      return {};
  }
}

// Splits a string value into the values it names for the option, handling `*` (every value of the option) and
// exclusions with `-` or `!`. Go returns the values in map order; the configurations they make are named by their
// values, so the order is not observable in baselines. These are in the order they were first named.
bool splitOptionValues(const std::string& value, std::string_view option, std::vector<std::string>& result,
                       std::string& error) {
  result.clear();
  if (value.empty()) {
    return true;
  }

  bool star = false;
  std::vector<std::string> includes;
  std::vector<std::string> excludes;
  for (std::string_view part : gostd::strings::split(value, ",")) {
    std::string_view s = gostd::strings::trimSpace(part);
    if (s.empty()) {
      continue;
    }
    if (s == "*") {
      star = true;
    } else if (s.starts_with('-') || s.starts_with('!')) {
      excludes.emplace_back(s.substr(1));
    } else {
      includes.emplace_back(s);
    }
  }

  if (includes.empty() && !star && excludes.empty()) {
    return true;
  }

  // Dedupe the variations by their normalized values
  std::vector<std::pair<std::string, std::string>> variations;
  auto add = [&](const std::string& include) {
    std::string key;
    if (!getValueOfOptionString(option, include, key, error)) {
      return false;
    }
    if (std::ranges::find(variations, key, &std::pair<std::string, std::string>::first) == variations.end()) {
      variations.emplace_back(key, include);
    }
    return true;
  };

  // add (and deduplicate) all included entries
  for (const std::string& include : includes) {
    if (!add(include)) {
      return false;
    }
  }

  std::vector<std::string> allValues = getAllValuesForOption(option);
  if (star && !allValues.empty()) {
    // add all entries
    for (const std::string& include : allValues) {
      if (!add(include)) {
        return false;
      }
    }
  }

  // remove all excluded entries
  for (const std::string& exclude : excludes) {
    std::string key;
    if (!tryGetValueOfOptionString(option, exclude, key)) {
      // The excluded value is not recognized (e.g., a removed option like "es3").
      // Just skip it since there's nothing to remove.
      continue;
    }
    std::erase_if(variations, [&](const auto& variation) { return variation.first == key; });
  }

  if (variations.empty()) {
    error = "Variations in test option '@" + std::string(option) + "' resulted in an empty set.";
    return false;
  }
  for (auto& [key, include] : variations) {
    result.push_back(std::move(include));
  }
  return true;
}

void computeFileBasedTestConfigurationVariationsWorker(std::vector<TestConfiguration>& configurations,
                                                       const std::vector<std::vector<std::string>>& optionEntries,
                                                       size_t index, TestConfiguration& variationState) {
  if (index >= optionEntries.size()) {
    configurations.push_back(variationState);
    return;
  }

  const std::string& optionKey = optionEntries[index][0];
  for (size_t i = 1; i < optionEntries[index].size(); ++i) {
    // set or overwrite the variation, then compute the next variation
    variationState[optionKey] = optionEntries[index][i];
    computeFileBasedTestConfigurationVariationsWorker(configurations, optionEntries, index + 1, variationState);
  }
}

std::vector<TestConfiguration> computeFileBasedTestConfigurationVariations(
    size_t variationCount, const std::vector<std::vector<std::string>>& optionEntries) {
  std::vector<TestConfiguration> configurations;
  configurations.reserve(variationCount);
  TestConfiguration variationState;
  computeFileBasedTestConfigurationVariationsWorker(configurations, optionEntries, 0, variationState);
  return configurations;
}

void listFilesWorker(bool recursive, const std::filesystem::path& folder, std::vector<std::string>& paths) {
  // Go os.ReadDir: entries sorted by file name.
  std::vector<std::filesystem::directory_entry> entries(std::filesystem::directory_iterator(folder), {});
  std::ranges::sort(entries, [](const auto& a, const auto& b) {
    return a.path().filename().string() < b.path().filename().string();
  });
  for (const auto& entry : entries) {
    if (entry.is_directory()) {
      if (recursive) {
        listFilesWorker(recursive, entry.path(), paths);
      }
      continue;
    }
    std::string path = entry.path().generic_string();
    if (path.ends_with(".ts") || path.ends_with(".tsx")) {
      paths.push_back(std::move(path));
    }
  }
}

// Go keys the cache by the parse options, the text and the script kind. Hashing and comparing whole lib texts under
// the cache's lock serializes the test run, so the key holds the text's hash, and a hit is checked against the text
// outside the lock.
struct SourceFileCacheKey {
  std::string fileName;
  std::string pathKey;
  ast::ExternalModuleIndicatorOptions externalModuleIndicatorOptions;
  size_t textHash;
  core::ScriptKind scriptKind;

  bool operator==(const SourceFileCacheKey& other) const {
    return fileName == other.fileName && pathKey == other.pathKey &&
           externalModuleIndicatorOptions.jsx == other.externalModuleIndicatorOptions.jsx &&
           externalModuleIndicatorOptions.force == other.externalModuleIndicatorOptions.force &&
           textHash == other.textHash && scriptKind == other.scriptKind;
  }
};

struct SourceFileCacheKeyHash {
  size_t operator()(const SourceFileCacheKey& key) const noexcept {
    size_t h = std::hash<std::string>{}(key.fileName);
    h = h * 31 + std::hash<std::string>{}(key.pathKey);
    h = h * 31 + key.textHash;
    return h * 31 + static_cast<size_t>(key.scriptKind) * 4 + (key.externalModuleIndicatorOptions.jsx ? 2 : 0) +
           (key.externalModuleIndicatorOptions.force ? 1 : 0);
  }
};

// Go sourceFileCache: the library files parsed so far, shared by every test's programs.
collections::SyncMap<SourceFileCacheKey, std::shared_ptr<ast::SourceFile>, SourceFileCacheKeyHash>& sourceFileCache() {
  static collections::SyncMap<SourceFileCacheKey, std::shared_ptr<ast::SourceFile>, SourceFileCacheKeyHash> cache;
  return cache;
}

// Go cachedCompilerHost: a compiler host that shares parsed library files between compilations. (Go's also records
// resolution traces for the module resolution baselines, which tspp does not produce.)
class CachedCompilerHost final : public compiler::CompilerHost {
 public:
  explicit CachedCompilerHost(std::unique_ptr<compiler::CompilerHost> host) : host_(std::move(host)) {}

  vfs::FS& fs() override { return host_->fs(); }
  tspath::RootedDirectoryPath defaultLibraryPath() override { return host_->defaultLibraryPath(); }
  void trace(const diagnostics::Message& message, std::span<const std::string> args) override {
    host_->trace(message, args);
  }
  tsoptions::ParsedCommandLinePtr getResolvedProjectReference(const tspath::RootedFilePath& fileName,
                                                              const tspath::PathKey& path) override {
    return host_->getResolvedProjectReference(fileName, path);
  }

  std::shared_ptr<ast::SourceFile> getSourceFile(const ast::SourceFileParseOptions& opts) override {
    std::optional<std::string> text = fs().readFile(opts.fileName);
    if (!text.has_value()) {
      return nullptr;
    }

    core::ScriptKind scriptKind = core::getScriptKindFromFileName(opts.fileName.asString());
    if (scriptKind == core::ScriptKind::Unknown) {
      core::fatal("Unknown script kind for file  " + opts.fileName.asString());
    }

    // Only library files are shared across tests; caching test files would retain every test's ASTs.
    tspath::CaseSensitivity caseSensitivity = fs().caseSensitivity();
    static const tspath::RootedDirectoryPath testLibDirectory =
        tspath::rootedDirectoryPathFromNormalized(testLibFolder);
    if (!caseSensitivity.containsPath(defaultLibraryPath(), opts.fileName.asPath()) &&
        !caseSensitivity.containsPath(testLibDirectory, opts.fileName.asPath())) {
      return parse(opts, std::move(*text), scriptKind);
    }

    SourceFileCacheKey key{.fileName = opts.fileName.asString(),
                           .pathKey = opts.pathKey.asString(),
                           .externalModuleIndicatorOptions = opts.externalModuleIndicatorOptions,
                           .textHash = std::hash<std::string>{}(*text),
                           .scriptKind = scriptKind};
    if (std::optional<std::shared_ptr<ast::SourceFile>> cached = sourceFileCache().load(key)) {
      if ((*cached)->text == *text) {
        return *cached;
      }
      // Another text with the same hash: parse this one on its own.
      return parse(opts, std::move(*text), scriptKind);
    }

    std::shared_ptr<ast::SourceFile> sourceFile = parse(opts, std::move(*text), scriptKind);
    std::shared_ptr<ast::SourceFile> result = sourceFileCache().loadOrStore(key, sourceFile).first;
    return result->text == sourceFile->text ? result : sourceFile;
  }

 private:
  static std::shared_ptr<ast::SourceFile> parse(const ast::SourceFileParseOptions& opts, std::string text,
                                                core::ScriptKind scriptKind) {
    auto storage = std::make_shared<const std::string>(std::move(text));
    std::shared_ptr<ast::SourceFile> file = parser::parseSourceFile(opts, *storage, scriptKind);
    file->textStorage = std::move(storage);
    return file;
  }

  std::unique_ptr<compiler::CompilerHost> host_;
};

// queryNodes asks the checker, innermost and last first, for the type, contextual type, symbol and resolved signature
// of every node of file that has them, as the typesfirst check order does. The answers are discarded; what they
// leave in the checker's caches is what the order tests.
void queryNodes(checker::Checker& c, ast::SourceFile* file) {
  std::vector<ast::Node*> nodes;
  std::function<bool(ast::Node*)> visit = [&](ast::Node* n) -> bool {
    if (!core::hasFlag(n->flags, ast::NodeFlags::Reparsed)) {
      nodes.push_back(n);
    }
    n->forEachChild(visit);
    return false;
  };
  file->forEachChild(visit);
  for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
    ast::Node* n = *it;
    if (!(ast::isExpressionNode(n) || n->kind == ast::Kind::Identifier || ast::isDeclarationName(n))) {
      continue;
    }
    // Go fuzzBasicQueryKinds.
    if (!ast::isOmittedExpression(n)) {
      c.typeToString(c.getTypeAtLocation(n));
      if (ast::isExpression(n)) {
        if (checker::Type* t = c.getContextualType(n, checker::ContextFlags::None); t != nullptr) {
          c.typeToString(t);
        }
      }
    }
    if (ast::Symbol* symbol = c.getSymbolAtLocation(n); symbol != nullptr) {
      c.symbolToString(symbol);
    }
    if (ast::isCallLikeExpression(n)) {
      if (checker::Signature* signature = c.getResolvedSignature(n, nullptr, checker::CheckMode::Normal);
          signature != nullptr) {
        c.signatureToString(signature);
      }
    }
  }
}

// Go checkorderfuzz.go fuzzNodes: the nodes of file that queryNodes queries.
std::vector<ast::Node*> fuzzNodes(ast::SourceFile* file) {
  std::vector<ast::Node*> nodes;
  std::function<bool(ast::Node*)> visit = [&](ast::Node* n) -> bool {
    if (!core::hasFlag(n->flags, ast::NodeFlags::Reparsed) &&
        (ast::isExpressionNode(n) || n->kind == ast::Kind::Identifier || ast::isDeclarationName(n))) {
      nodes.push_back(n);
    }
    n->forEachChild(visit);
    return false;
  };
  file->forEachChild(visit);
  return nodes;
}

// Go checkorderfuzz_ls.go fuzzLanguageService: a language service for program, with the preferences of Go's
// fuzzLSHost. Requests take the byte offsets Go converts to LSP positions and back. Go skips a file whose name a
// document URI does not preserve; no editorfirst test has one, and that check is not ported.
ls::LanguageService fuzzLanguageService(compiler::Program& program) {
  lsutil::UserPreferences preferences;
  preferences.inlayHintsPreferences = lsutil::InlayHintsPreferences{
      .includeInlayParameterNameHints = lsutil::IncludeInlayParameterNameHints::All,
      .includeInlayFunctionParameterTypeHints = core::Tristate::True,
      .includeInlayVariableTypeHints = core::Tristate::True,
      .includeInlayPropertyDeclarationTypeHints = core::Tristate::True,
      .includeInlayFunctionLikeReturnTypeHints = core::Tristate::True,
      .includeInlayEnumMemberValueHints = core::Tristate::True,
  };
  return ls::LanguageService(&program, preferences);
}

// makeEditorRequests asks for signature help at every argument of each of files, its inlay hints, then hover over
// every name, innermost and last first. The answers are discarded; what the requests leave in the checker's caches
// is what the editorfirst order tests.
void makeEditorRequests(compiler::Program& program, std::span<ast::SourceFile* const> files) {
  ls::LanguageService lang = fuzzLanguageService(program);
  for (auto fileIt = files.rbegin(); fileIt != files.rend(); ++fileIt) {
    ast::SourceFile* file = *fileIt;
    std::vector<ast::Node*> nodes;
    for (ast::Node* n : fuzzNodes(file)) {
      if (!ast::positionIsSynthesized(n->pos())) {
        nodes.push_back(n);
      }
    }
    for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
      ast::Node* n = *it;
      if (ast::Node* parent = n->parent;
          parent != nullptr && ast::isCallOrNewExpression(parent) && n != parent->expression()) {
        lang.provideSignatureHelp(file, scanner::getTokenPosOfNode(n, file, false));
      }
    }
    lang.provideInlayHint(file);
    for (auto it = nodes.rbegin(); it != nodes.rend(); ++it) {
      ast::Node* n = *it;
      if (ast::isIdentifier(n)) {
        lang.provideHover(file, scanner::getTokenPosOfNode(n, file, false));
      }
    }
  }
}

// getCheckerDiagnostics returns the semantic and global diagnostics of program, querying the checker in the given
// order. Under isolated, each file is checked in a program of its own, kept in compilation.
std::vector<ast::DiagnosticPtr> getCheckerDiagnostics(CompilationResult& compilation, compiler::Program& program,
                                                      const tsoptions::ParsedCommandLinePtr& config,
                                                      std::string_view order) {
  std::vector<ast::DiagnosticPtr> result;
  if (order == "isolated") {
    for (ast::SourceFile* file : program.getSourceFiles()) {
      if (program.skipTypeChecking(file, false)) {
        continue;
      }
      std::unique_ptr<compiler::Program> isolated = compiler::Program::newProgram(compiler::ProgramOptions{
          .config = config,
          .singleThreaded = testProgramIsSingleThreaded() ? core::Tristate::True : core::Tristate::Unknown,
          .useStore = testProgramUsesStore(),
          .storeDiscardAndRecheck = testProgramStoreRecheck(),
          .storeTasks = testProgramStoreTasks(),
          .storeTaskThreads = testProgramStoreTaskThreads(),
          .host = &*compilation.host});
      ast::SourceFile* isolatedFile = isolated->getSourceFileByPath(isolated->pathKeyForFileName(file->fileName()));
      std::ranges::move(isolated->getSemanticDiagnostics(isolatedFile), std::back_inserter(result));
      std::ranges::move(isolated->getGlobalDiagnostics(), std::back_inserter(result));
      for (std::string_view fn : isolated->checkerUnportedFunctions()) {
        compilation.unported.emplace_back(fn);
      }
      compilation.isolatedPrograms.push_back(std::move(isolated));
    }
  } else if (order == "reverse") {
    std::span<ast::SourceFile* const> files = program.getSourceFiles();
    for (auto it = files.rbegin(); it != files.rend(); ++it) {
      if (!program.skipTypeChecking(*it, false)) {
        std::ranges::move(program.getSemanticDiagnostics(*it), std::back_inserter(result));
      }
    }
    std::ranges::move(program.getGlobalDiagnostics(), std::back_inserter(result));
  } else if (order == "typesfirst") {
    std::span<ast::SourceFile* const> files = program.getSourceFiles();
    for (auto it = files.rbegin(); it != files.rend(); ++it) {
      if (!program.skipTypeChecking(*it, false)) {
        queryNodes(program.getTypeCheckerForFile(*it), *it);
      }
    }
    result = program.getSemanticDiagnostics(nullptr);
    std::ranges::move(program.getGlobalDiagnostics(), std::back_inserter(result));
  } else if (order == "editorfirst") {
    std::vector<ast::SourceFile*> files;
    for (ast::SourceFile* file : program.getSourceFiles()) {
      if (!program.skipTypeChecking(file, false)) {
        files.push_back(file);
      }
    }
    makeEditorRequests(program, files);
    result = program.getSemanticDiagnostics(nullptr);
    std::ranges::move(program.getGlobalDiagnostics(), std::back_inserter(result));
  } else if (order.empty() || order == "default") {
    result = program.getSemanticDiagnostics(nullptr);
    std::ranges::move(program.getGlobalDiagnostics(), std::back_inserter(result));
  } else {
    core::fatal("unknown check order " + std::string(order));
  }
  return compiler::sortAndDeduplicateDiagnostics(std::move(result));
}

// emitInOrder emits program, querying the checker in the given order: each file emitted separately, in reverse or
// in a program of its own, or after querying every node of every file in reverse.
void emitInOrder(CompilationResult& compilation, compiler::Program& program,
                 const tsoptions::ParsedCommandLinePtr& config, std::string_view order) {
  const core::CompilerOptions& options = program.options();
  if (order.empty() || order == "default" || !options.outFile.empty() || core::isTrue(options.noEmitOnError)) {
    // Emitting files separately would change what a bundle or an emit blocked by errors contains.
    program.emit(nullptr);
    return;
  }
  std::span<ast::SourceFile* const> files = program.getSourceFiles();
  if (order == "typesfirst") {
    for (auto it = files.rbegin(); it != files.rend(); ++it) {
      if (!program.skipTypeChecking(*it, false)) {
        queryNodes(program.getTypeCheckerForFile(*it), *it);
      }
    }
    program.emit(nullptr);
    return;
  }
  if (order == "editorfirst") {
    std::vector<ast::SourceFile*> checked;
    for (ast::SourceFile* file : files) {
      if (!program.skipTypeChecking(file, false)) {
        checked.push_back(file);
      }
    }
    makeEditorRequests(program, checked);
    program.emit(nullptr);
    return;
  }
  if (order == "reverse") {
    for (auto it = files.rbegin(); it != files.rend(); ++it) {
      std::vector<ast::SourceFile*> target{*it};
      program.emit(&target);
    }
  } else if (order == "isolated") {
    for (ast::SourceFile* file : files) {
      std::unique_ptr<compiler::Program> isolated = compiler::Program::newProgram(compiler::ProgramOptions{
          .config = config,
          .singleThreaded = testProgramIsSingleThreaded() ? core::Tristate::True : core::Tristate::Unknown,
          .useStore = testProgramUsesStore(),
          .storeDiscardAndRecheck = testProgramStoreRecheck(),
          .storeTasks = testProgramStoreTasks(),
          .storeTaskThreads = testProgramStoreTaskThreads(),
          .host = &*compilation.host});
      std::vector<ast::SourceFile*> target{
          isolated->getSourceFileByPath(isolated->pathKeyForFileName(file->fileName()))};
      isolated->emit(&target);
      for (std::string_view fn : isolated->checkerUnportedFunctions()) {
        compilation.unported.emplace_back(fn);
      }
      compilation.isolatedPrograms.push_back(std::move(isolated));
    }
  } else {
    core::fatal("unknown check order " + std::string(order));
  }
}

}  // namespace

std::unique_ptr<CompilationResult> compileFiles(const std::vector<TestFile>& inputFiles,
                                                const std::vector<TestFile>& otherFiles,
                                                const TestConfiguration* testConfig,
                                                const tsoptions::ParsedCommandLinePtr& tsconfig,
                                                const tspath::RootedDirectoryPath& currentDirectory,
                                                const std::map<std::string, std::string>& symlinks) {
  std::shared_ptr<core::CompilerOptions> compilerOptions;
  if (tsconfig != nullptr && tsconfig->compilerOptions() != nullptr) {
    compilerOptions = std::make_shared<core::CompilerOptions>(*tsconfig->compilerOptions());
  }
  if (compilerOptions == nullptr) {
    compilerOptions = std::make_shared<core::CompilerOptions>();
  }
  // Set default options for tests
  if (compilerOptions->newLine == core::NewLineKind::None) {
    compilerOptions->newLine = core::NewLineKind::CRLF;
  }
  if (compilerOptions->skipDefaultLibCheck == core::Tristate::Unknown) {
    compilerOptions->skipDefaultLibCheck = core::Tristate::True;
  }
  compilerOptions->noErrorTruncation = core::Tristate::True;
  HarnessOptions harnessOptions{.caseSensitivity = tspath::caseSensitive, .currentDirectory = currentDirectory};

  // Parse harness and compiler options from the test configuration
  if (testConfig != nullptr) {
    std::string error;
    if (!setOptionsFromTestConfig(*testConfig, *compilerOptions, harnessOptions, currentDirectory,
                                  false /*allowUnknownOptions*/, error)) {
      auto result = std::make_unique<CompilationResult>();
      result->error = std::move(error);
      return result;
    }
  }

  return compileFilesEx(inputFiles, otherFiles, harnessOptions, std::move(compilerOptions), currentDirectory, symlinks,
                        tsconfig);
}

std::unique_ptr<CompilationResult> compileFilesEx(const std::vector<TestFile>& inputFiles,
                                                  const std::vector<TestFile>& otherFiles,
                                                  const HarnessOptions& harnessOptions,
                                                  std::shared_ptr<core::CompilerOptions> compilerOptions,
                                                  const tspath::RootedDirectoryPath& currentDirectory,
                                                  const std::map<std::string, std::string>& symlinks,
                                                  const tsoptions::ParsedCommandLinePtr& tsconfig) {
  auto result = std::make_unique<CompilationResult>();
  result->options = compilerOptions;
  result->harnessOptions = harnessOptions;

  std::vector<tspath::RootedFilePath> programFileNames;
  for (const TestFile& file : inputFiles) {
    tspath::RootedFilePath fileName = tspath::toRootedFilePath(file.unitName, currentDirectory);
    if (!fileName.extensionIs(tspath::extensionJson) && !fileName.extensionIs(tspath::extensionTsBuildInfo)) {
      programFileNames.push_back(std::move(fileName));
    }
  }

  // Performance optimization; avoid copying in the /.lib folder if the test doesn't need it.
  std::string libFolderPrefix = std::string(testLibFolder) + "/";
  bool includeLibDir = std::ranges::any_of(
      inputFiles, [&](const TestFile& file) { return file.content.find(libFolderPrefix) != std::string::npos; });

  // Files from testdata\lib that are requested by "@libFiles"
  for (const std::string& libFile : harnessOptions.libFiles) {
    if (libFile == "lib.d.ts" && compilerOptions->noLib != core::Tristate::True) {
      // We used to override lib with a custom lib.d.ts for some reason. Skip this unless it becomes necessary.
      continue;
    }
    programFileNames.push_back(currentDirectory.resolveFile(std::string(testLibFolder) + "/" + libFile));
    includeLibDir = true;
  }

  // Create fake FS for testing
  std::map<std::string, vfs::vfstest::MapEntry> testfs;
  for (const TestFile& file : inputFiles) {
    testfs[tspath::getNormalizedAbsolutePath(file.unitName, currentDirectory)] = file.content;
  }
  for (const TestFile& file : otherFiles) {
    testfs[tspath::getNormalizedAbsolutePath(file.unitName, currentDirectory)] = file.content;
  }
  for (const auto& [src, target] : symlinks) {
    testfs[tspath::getNormalizedAbsolutePath(src, currentDirectory)] =
        vfs::vfstest::Symlink{tspath::getNormalizedAbsolutePath(target, currentDirectory)};
  }
  if (includeLibDir) {
    for (const auto& [path, content] : testLibFolderMap()) {
      testfs[path] = content;
    }
  }

  result->testFS = vfs::vfstest::fromMap(testfs, harnessOptions.caseSensitivity);
  result->fs = bundled::wrapFS(*result->testFS);

  tsoptions::TsConfigSourceFilePtr configFile;
  std::vector<ast::DiagnosticPtr> errors;
  if (tsconfig != nullptr) {
    configFile = tsconfig->configFile;
    errors = tsconfig->errors;
  }
  tspath::RootedDirectoryPath baseDirectory = currentDirectory;
  if (tsconfig != nullptr && !tsconfig->baseDirectory().empty()) {
    baseDirectory = tsconfig->baseDirectory();
  }
  tsoptions::ParsedCommandLinePtr config = tsoptions::newParsedCommandLine(
      compilerOptions, std::move(programFileNames), {}, baseDirectory, harnessOptions.caseSensitivity);
  config->configFile = configFile;
  config->errors = std::move(errors);

  // Go's host also records resolution traces for the module resolution baselines, which tspp does not produce.
  result->host = std::make_unique<CachedCompilerHost>(
      compiler::newCompilerHost(*result->fs, bundled::libPath(), nullptr, nullptr));

  // Go checks one program, then emits a fresh one before checking it, and reports the second program's diagnostics
  // when the two agree in number. Emit queries the checker (aliases, enum values, declaration types) before it
  // checks, so an error that depends on the order types resolve in can land elsewhere.
  auto collectDiagnostics = [&](compiler::Program& program, bool suggestionsBeforeDeclarations) {
    std::vector<ast::DiagnosticPtr> collected = program.getConfigFileParsingDiagnostics();
    std::ranges::move(program.getProgramDiagnostics(), std::back_inserter(collected));
    std::ranges::move(program.getSyntacticDiagnostics(nullptr), std::back_inserter(collected));
    std::ranges::move(getCheckerDiagnostics(*result, program, config, result->harnessOptions.checkOrder),
                      std::back_inserter(collected));
    auto suggestions = [&] {
      if (!result->harnessOptions.captureSuggestions) {
        return;
      }
      std::ranges::move(program.getSuggestionDiagnostics(nullptr), std::back_inserter(collected));
    };
    if (suggestionsBeforeDeclarations) {
      suggestions();
    }
    if (core::getEmitDeclarations(program.options())) {
      std::ranges::move(program.getDeclarationDiagnostics(nullptr), std::back_inserter(collected));
    }
    if (!suggestionsBeforeDeclarations) {
      suggestions();
    }
    for (std::string_view fn : program.checkerUnportedFunctions()) {
      result->unported.emplace_back(fn);
    }
    return compiler::sortAndDeduplicateDiagnostics(std::move(collected));
  };
  result->preProgram = compiler::Program::newProgram(compiler::ProgramOptions{
      .config = config,
      .singleThreaded = testProgramIsSingleThreaded() ? core::Tristate::True : core::Tristate::Unknown,
      .useStore = testProgramUsesStore(),
      .storeDiscardAndRecheck = testProgramStoreRecheck(),
      .storeTasks = testProgramStoreTasks(),
      .storeTaskThreads = testProgramStoreTaskThreads(),
      .host = &*result->host});
  std::vector<ast::DiagnosticPtr> preErrors = collectDiagnostics(*result->preProgram, true);
  result->program = compiler::Program::newProgram(compiler::ProgramOptions{
      .config = config,
      .singleThreaded = testProgramIsSingleThreaded() ? core::Tristate::True : core::Tristate::Unknown,
      .useStore = testProgramUsesStore(),
      .storeDiscardAndRecheck = testProgramStoreRecheck(),
      .storeTasks = testProgramStoreTasks(),
      .storeTaskThreads = testProgramStoreTaskThreads(),
      .host = &*result->host});
  emitInOrder(*result, *result->program, config, result->harnessOptions.checkOrder);
  std::vector<ast::DiagnosticPtr> postErrors = collectDiagnostics(*result->program, false);
  std::vector<ast::DiagnosticPtr> reported = std::move(postErrors);
  if (reported.size() != preErrors.size()) {
    std::vector<ast::DiagnosticPtr>& longerErrors = reported.size() > preErrors.size() ? reported : preErrors;
    std::vector<ast::DiagnosticPtr>& shorterErrors = reported.size() > preErrors.size() ? preErrors : reported;
    static constexpr diagnostics::Message adHoc{.code = -1,
                                                .category = diagnostics::Category::Error,
                                                .key = "-1",
                                                .text = "{0}",
                                                .reportsUnnecessary = false,
                                                .elidedInCompatibilityPyramid = false,
                                                .reportsDeprecated = false};
    ast::DiagnosticPtr diag = ast::newCompilerDiagnostic(
        adHoc,
        {"Pre-emit (" + std::to_string(preErrors.size()) + ") and post-emit (" + std::to_string(reported.size()) +
         ") diagnostic counts do not match! This can indicate that a semantic _error_ was added by the emit "
         "resolver - such an error may not be reflected on the command line or in the editor, but may be "
         "captured in a baseline here!"});
    diag->addRelatedInfo(ast::newCompilerDiagnostic(adHoc, {"The excess diagnostics are:"}));
    for (const ast::DiagnosticPtr& d : longerErrors) {
      if (std::ranges::none_of(shorterErrors,
                               [&](const ast::DiagnosticPtr& d2) { return ast::compareDiagnostics(*d, *d2) == 0; })) {
        diag->addRelatedInfo(d);
      }
    }
    std::vector<ast::DiagnosticPtr> withExcess = std::move(shorterErrors);
    withExcess.push_back(std::move(diag));
    reported = std::move(withExcess);
  }
  // Both programs reach the same unported code; list each function once, in the order first reached.
  std::vector<std::string> unported;
  for (std::string& fn : result->unported) {
    if (std::ranges::find(unported, fn) == unported.end()) {
      unported.push_back(std::move(fn));
    }
  }
  result->unported = std::move(unported);
  result->diagnostics = compiler::sortAndDeduplicateDiagnostics(std::move(reported));
  result->options = config->compilerOptions();
  return result;
}

bool setOptionsFromTestConfig(const TestConfiguration& testConfig, core::CompilerOptions& compilerOptions,
                              HarnessOptions& harnessOptions, const tspath::RootedDirectoryPath& currentDirectory,
                              bool allowUnknownOptions, std::string& error) {
  for (const auto& [name, value] : testConfig) {
    if (name == "typescriptversion") {
      continue;
    }

    if (const tsoptions::CommandLineOption* commandLineOption = getCommandLineOption(name)) {
      tsoptions::Any parsedValue;
      if (!getOptionValue(*commandLineOption, value, currentDirectory, parsedValue, error)) {
        return false;
      }
      tsoptions::parseCompilerOptions(commandLineOption->name, parsedValue, &compilerOptions);
      continue;
    }
    if (const tsoptions::CommandLineOption* harnessOption = getHarnessOption(name)) {
      tsoptions::Any parsedValue;
      if (!getOptionValue(*harnessOption, value, currentDirectory, parsedValue, error) ||
          !parseHarnessOption(harnessOption->name, parsedValue, harnessOptions, error)) {
        return false;
      }
      continue;
    }
    if (!allowUnknownOptions) {
      error = "Unknown compiler option '" + name + "'.";
      return false;
    }
  }
  return true;
}

std::vector<std::string> enumerateTestFiles(std::string_view folder, bool recursive) {
  std::vector<std::string> paths;
  listFilesWorker(recursive, std::filesystem::path(repo::testDataPath()) / folder, paths);
  return paths;
}

std::vector<NamedTestConfiguration> getFileBasedTestConfigurations(
    const std::map<std::string, std::string>& settings, const std::set<std::string, std::less<>>& varyByOptions,
    std::string& error) {
  // Each element has the option name as the first element, and the values as the rest
  std::vector<std::vector<std::string>> optionEntries;
  size_t variationCount = 1;
  TestConfiguration nonVaryingOptions;
  for (const auto& [option, value] : settings) {
    if (varyByOptions.contains(option)) {
      std::vector<std::string> entries;
      if (!splitOptionValues(value, option, entries, error)) {
        return {};
      }
      if (entries.size() > 1) {
        variationCount *= entries.size();
        if (variationCount > 25) {
          error = "Provided test options exceeded the maximum number of variations";
          return {};
        }
        entries.insert(entries.begin(), option);
        optionEntries.push_back(std::move(entries));
      } else if (entries.size() == 1) {
        nonVaryingOptions[option] = entries[0];
      }
    } else {
      // Variation is not supported for the option
      nonVaryingOptions[option] = value;
    }
  }

  std::vector<NamedTestConfiguration> configurations;
  if (!optionEntries.empty()) {
    // Merge varying and non-varying options
    for (TestConfiguration& varyingConfig :
         computeFileBasedTestConfigurationVariations(variationCount, optionEntries)) {
      std::string description = getFileBasedTestConfigurationDescription(varyingConfig);
      for (const auto& [key, value] : nonVaryingOptions) {
        varyingConfig[key] = value;
      }
      configurations.push_back(NamedTestConfiguration{std::move(description), std::move(varyingConfig)});
    }
  } else if (!nonVaryingOptions.empty()) {
    // Only non-varying options
    configurations.push_back(NamedTestConfiguration{"", std::move(nonVaryingOptions)});
  }
  return configurations;
}

std::string getConfigNameFromFileName(std::string_view filename) {
  std::string basenameLower = gostd::strings::toLower(tspath::getBaseFileName(filename));
  if (basenameLower == "tsconfig.json" || basenameLower == "jsconfig.json") {
    return basenameLower;
  }
  return "";
}

std::string skipUnsupportedCompilerOptions(const core::CompilerOptions& options, std::string& error) {
  // failOnUnsupportedCompilerOptions
  if (options.module == core::ModuleKind::AMD) {
    error = "unsupported module kind " + core::toString(options.module);
    return "";
  }
  if (!options.outFile.empty()) {
    error = "unsupported outFile " + options.outFile.asString();
    return "";
  }
  switch (options.module) {
    case core::ModuleKind::UMD:
    case core::ModuleKind::System:
      return "unsupported module kind " + core::toString(options.module);
    default:
      break;
  }
  switch (options.moduleResolution) {
    case core::ModuleResolutionKind::Node10:
    case core::ModuleResolutionKind::Classic:
      return "unsupported module resolution kind " + std::to_string(static_cast<int32_t>(options.moduleResolution));
    default:
      break;
  }
  if (options.esModuleInterop == core::Tristate::False) {
    return "esModuleInterop=false is unsupported";
  }
  if (options.allowSyntheticDefaultImports == core::Tristate::False) {
    return "allowSyntheticDefaultImports=false is unsupported";
  }
  if (!options.baseUrl.empty()) {
    return "unsupported baseUrl " + options.baseUrl.asString();
  }
  if (options.target == core::ScriptTarget::ES5) {
    return "unsupported target " + core::toString(options.target);
  }
  if (options.alwaysStrict == core::Tristate::False) {
    return "alwaysStrict=false is unsupported";
  }
  return "";
}

}  // namespace tspp::testutil::harnessutil

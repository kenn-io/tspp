// Port of tsc/internal/tsoptions/commandlineparser.go (the compiler command line; --build's arrives with --build).

#include <charconv>
#include <set>

#include "core/assert.hpp"
#include "diagnostics/messages.gen.hpp"
#include "gostd/strings.hpp"
#include "gostd/unicode.hpp"
#include "gostd/utf8.hpp"
#include "stringutil/util.hpp"
#include "tsoptions/tsoptions.hpp"

namespace tspp::tsoptions {

namespace {

class CommandLineParser {
 public:
  CommandLineParser(const ParseCommandLineWorkerDiagnostics& workerDiagnostics, vfs::FS* fs,
                    tspath::RootedDirectoryPath currentDirectory,
                    const std::function<bool(std::string_view)>& extraFlag = {})
      : workerDiagnostics_(workerDiagnostics),
        options_(std::make_shared<AnyMap>()),
        optionsMap_(*workerDiagnostics.didYouMean.optionDeclarations),
        fs_(fs),
        currentDirectory_(std::move(currentDirectory)),
        extraFlag_(extraFlag) {}

  const AlternateModeDiagnostics* alternateMode() const { return workerDiagnostics_.didYouMean.alternateMode; }
  const std::vector<const CommandLineOption*>& optionsDeclarations() const {
    return *workerDiagnostics_.didYouMean.optionDeclarations;
  }
  const diagnostics::Message* unknownOptionDiagnostic() const {
    return workerDiagnostics_.didYouMean.unknownOptionDiagnostic;
  }
  const diagnostics::Message* unknownDidYouMeanDiagnostic() const {
    return workerDiagnostics_.didYouMean.unknownDidYouMeanDiagnostic;
  }

  void parseStrings(std::span<const std::string> args);

  const ParseCommandLineWorkerDiagnostics& workerDiagnostics_;
  AnyMapPtr options_;
  std::vector<std::string> fileNames_;
  Diagnostics errors_;

 private:
  void parseResponseFile(std::string_view fileName);
  size_t parseOptionValue(std::span<const std::string> args, size_t i, const CommandLineOption* opt,
                          const diagnostics::Message* diag);
  DiagnosticPtr createUnknownOptionError(std::string_view unknownOption, std::string_view unknownOptionErrorText,
                                         ast::Node* node, ast::SourceFile* sourceFile);

  NameMap optionsMap_;
  vfs::FS* fs_;
  tspath::RootedDirectoryPath currentDirectory_;
  std::set<tspath::PathKey> responseFileStack_;
  const std::function<bool(std::string_view)>& extraFlag_;
};

// errors.go's method on commandLineParser.
DiagnosticPtr CommandLineParser::createUnknownOptionError(std::string_view unknownOption,
                                                          std::string_view unknownOptionErrorText, ast::Node* node,
                                                          ast::SourceFile* sourceFile) {
  CommandLineOptionNameMap optionsNameMap = commandLineOptionsToMap(optionsDeclarations());
  return tsoptions::createUnknownOptionError(unknownOption, unknownOptionDiagnostic(), unknownOptionErrorText, node,
                                             sourceFile, alternateMode(), unknownDidYouMeanDiagnostic(),
                                             &optionsNameMap);
}

// Go strings.TrimFunc(s, stringutil.IsWhiteSpaceLike).
std::string_view trimWhiteSpaceLike(std::string_view s) {
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeRuneInString(s);
    if (!stringutil::isWhiteSpaceLike(r)) {
      break;
    }
    s.remove_prefix(static_cast<size_t>(size));
  }
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeLastRuneInString(s);
    if (!stringutil::isWhiteSpaceLike(r)) {
      break;
    }
    s.remove_suffix(static_cast<size_t>(size));
  }
  return s;
}

// Go strings.TrimSpace: trims ASCII and Unicode white space (unicode.IsSpace).
std::string_view trimSpace(std::string_view s) {
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeRuneInString(s);
    if (!gostd::unicode::isSpace(r)) {
      break;
    }
    s.remove_prefix(static_cast<size_t>(size));
  }
  while (!s.empty()) {
    auto [r, size] = gostd::utf8::decodeLastRuneInString(s);
    if (!gostd::unicode::isSpace(r)) {
      break;
    }
    s.remove_suffix(static_cast<size_t>(size));
  }
  return s;
}

// Go strconv.Atoi on 64-bit platforms.
bool atoi(std::string_view s, int64_t& result) {
  std::string_view digits = s;
  bool negative = false;
  if (!digits.empty() && (digits[0] == '+' || digits[0] == '-')) {
    negative = digits[0] == '-';
    digits.remove_prefix(1);
  }
  if (digits.empty()) {
    return false;
  }
  uint64_t value = 0;
  for (char c : digits) {
    if (c < '0' || c > '9') {
      return false;
    }
    if (value > (UINT64_MAX - static_cast<uint64_t>(c - '0')) / 10) {
      return false;
    }
    value = value * 10 + static_cast<uint64_t>(c - '0');
  }
  if (negative) {
    if (value > static_cast<uint64_t>(INT64_MAX) + 1) {
      return false;
    }
    result = static_cast<int64_t>(0 - value);
  } else {
    if (value > static_cast<uint64_t>(INT64_MAX)) {
      return false;
    }
    result = static_cast<int64_t>(value);
  }
  return true;
}

std::string getInputOptionName(std::string_view input) {
  // removes at most two leading '-' from the input string
  if (input.starts_with('-')) {
    input.remove_prefix(1);
  }
  if (input.starts_with('-')) {
    input.remove_prefix(1);
  }
  return std::string(input);
}

void CommandLineParser::parseStrings(std::span<const std::string> args) {
  size_t i = 0;
  while (i < args.size()) {
    const std::string& s = args[i];
    ++i;
    if (s.empty()) {
      continue;
    }
    switch (s[0]) {
      case '@':
        parseResponseFile(std::string_view(s).substr(1));
        break;
      case '-': {
        if (extraFlag_ && extraFlag_(s)) {
          break;
        }
        std::string inputOptionName = getInputOptionName(s);
        const CommandLineOption* opt = optionsMap_.getOptionDeclarationFromName(inputOptionName, true /*allowShort*/);
        if (opt != nullptr) {
          i = parseOptionValue(args, i, opt, workerDiagnostics_.optionTypeMismatchDiagnostic);
        } else {
          errors_.push_back(createUnknownOptionError(inputOptionName, s, nullptr, nullptr));
        }
        break;
      }
      default:
        fileNames_.push_back(s);
    }
  }
}

void CommandLineParser::parseResponseFile(std::string_view fileName) {
  tspath::RootedFilePath typedFileName = tspath::rootedFilePathFromPath(currentDirectory_.asPath());
  if (!fileName.empty()) {
    typedFileName = tspath::toRootedFilePath(fileName, currentDirectory_);
  }
  tspath::PathKey path = fs_->caseSensitivity().pathKey(typedFileName.asPath());
  if (responseFileStack_.contains(path)) {
    return;
  }
  responseFileStack_.insert(path);

  auto [fileContents, errors] = tryReadFile(typedFileName, fs_, std::move(errors_));
  errors_ = std::move(errors);
  if (!fileContents.empty()) {
    std::vector<std::string> args;
    // Go []rune(fileContents): invalid bytes become U+FFFD.
    std::vector<Rune> text;
    for (std::string_view rest = fileContents; !rest.empty();) {
      auto [r, size] = gostd::utf8::decodeRuneInString(rest);
      text.push_back(r);
      rest.remove_prefix(static_cast<size_t>(size));
    }
    auto runesToString = [&](size_t start, size_t end) {
      std::string result;
      for (size_t k = start; k < end; ++k) {
        gostd::utf8::appendRune(result, text[k]);
      }
      return result;
    };
    size_t textLength = text.size();
    size_t pos = 0;
    while (pos < textLength) {
      while (pos < textLength && text[pos] <= ' ') {
        ++pos;
      }
      if (pos >= textLength) {
        break;
      }
      size_t start = pos;
      if (text[pos] == '"') {
        ++pos;
        while (pos < textLength && text[pos] != '"') {
          ++pos;
        }
        if (pos < textLength) {
          args.push_back(runesToString(start + 1, pos));
          ++pos;
        } else {
          errors_.push_back(ast::newCompilerDiagnostic(diagnostics::Unterminated_quoted_string_in_response_file_0,
                                                       {std::string(fileName)}));
        }
      } else {
        while (pos < textLength && text[pos] > ' ') {
          ++pos;
        }
        args.push_back(runesToString(start, pos));
      }
    }
    parseStrings(args);
  }
  responseFileStack_.erase(path);
}

size_t CommandLineParser::parseOptionValue(std::span<const std::string> args, size_t i, const CommandLineOption* opt,
                                           const diagnostics::Message* diag) {
  if (opt->isTSConfigOnly && i <= args.size()) {
    std::string optValue;
    if (i < args.size()) {
      optValue = args[i];
    }
    if (optValue == "null") {
      options_->set(std::string(opt->name), Any());
      ++i;
    } else if (opt->kind == CommandLineOptionKind::Boolean) {
      if (optValue == "false") {
        options_->set(std::string(opt->name), Any(false));
        ++i;
      } else {
        if (optValue == "true") {
          ++i;
        }
        errors_.push_back(ast::newCompilerDiagnostic(
            diagnostics::Option_0_can_only_be_specified_in_tsconfig_json_file_or_set_to_false_or_null_on_command_line,
            {std::string(opt->name)}));
      }
    } else {
      errors_.push_back(ast::newCompilerDiagnostic(
          diagnostics::Option_0_can_only_be_specified_in_tsconfig_json_file_or_set_to_null_on_command_line,
          {std::string(opt->name)}));
      if (!optValue.empty() && !optValue.starts_with("-")) {
        ++i;
      }
    }
    return i;
  }
  // Check to see if no argument was provided (e.g. "--locale" is the last command-line argument).
  if (i >= args.size()) {
    if (opt->kind != CommandLineOptionKind::Boolean) {
      errors_.push_back(
          ast::newCompilerDiagnostic(*diag, {std::string(opt->name), getCompilerOptionValueTypeString(opt)}));
      if (opt->kind == CommandLineOptionKind::List) {
        options_->set(std::string(opt->name), Any(core::Slice<std::string>::make()));
      } else if (opt->kind == CommandLineOptionKind::Enum) {
        errors_.push_back(createDiagnosticForInvalidEnumType(opt, nullptr, nullptr));
      }
    } else {
      options_->set(std::string(opt->name), Any(true));
    }
    return i;
  }
  if (args[i] != "null") {
    switch (opt->kind) {
      case CommandLineOptionKind::Number: {
        // !!! Make sure this parseInt matches JS parseInt
        if (int64_t num; atoi(args[i], num)) {
          if (num >= opt->minValue) {
            options_->set(std::string(opt->name), Any::goInt(num));
          } else {
            errors_.push_back(ast::newCompilerDiagnostic(diagnostics::Option_0_requires_value_to_be_greater_than_1,
                                                         {std::string(opt->name), std::to_string(opt->minValue)}));
          }
        } else {
          errors_.push_back(ast::newCompilerDiagnostic(*diag, {std::string(opt->name), "number"}));
        }
        ++i;
        break;
      }
      case CommandLineOptionKind::Boolean: {
        // boolean flag has optional value true, false, others
        const std::string& optValue = args[i];
        // check next argument as boolean flag value
        options_->set(std::string(opt->name), Any(optValue != "false"));
        // try to consume next argument as value for boolean flag; do not consume argument if it is not "true" or
        // "false"
        if (optValue == "false" || optValue == "true") {
          ++i;
        }
        break;
      }
      case CommandLineOptionKind::String: {
        auto [val, err] = validateJsonOptionValue(opt, Any(args[i]), nullptr, nullptr);
        if (const std::string* path = val.asString();
            path != nullptr && err.empty() && isRooted(opt->pathKind) && isNetworkPathValue(*path, currentDirectory_)) {
          errors_.push_back(ast::newCompilerDiagnostic(diagnostics::Network_path_0_is_not_supported, {*path}));
        } else if (err.empty()) {
          options_->set(std::string(opt->name), std::move(val));
        } else {
          errors_.insert(errors_.end(), err.begin(), err.end());
        }
        ++i;
        break;
      }
      case CommandLineOptionKind::List: {
        auto [result, err] = parseListTypeOption(opt, args[i]);
        bool consumed = !result.empty() || !err.empty();
        options_->set(std::string(opt->name), Any(std::move(result)));
        errors_.insert(errors_.end(), err.begin(), err.end());
        if (consumed) {
          ++i;
        }
        break;
      }
      case CommandLineOptionKind::ListOrElement:
        // If not a primitive, the possible types are specified in what is effectively a map of options.
        core::fatal("listOrElement not supported here");
      default: {
        auto [val, err] = convertJsonOptionOfEnumType(opt, trimWhiteSpaceLike(args[i]), nullptr, nullptr);
        options_->set(std::string(opt->name), std::move(val));
        errors_.insert(errors_.end(), err.begin(), err.end());
        ++i;
      }
    }
  } else {
    options_->set(std::string(opt->name), Any());
    ++i;
  }
  return i;
}

}  // namespace

std::pair<core::Slice<Any>, Diagnostics> parseListTypeOption(const CommandLineOption* opt, std::string_view value) {
  value = trimSpace(value);
  Diagnostics errors;
  if (value.starts_with("-")) {
    return {core::Slice<Any>::make(), std::move(errors)};
  }
  if (opt->kind == CommandLineOptionKind::ListOrElement && value.find(',') == std::string_view::npos) {
    auto [val, err] = validateJsonOptionValue(opt, Any(std::string(value)), nullptr, nullptr);
    if (!err.empty()) {
      return {core::Slice<Any>::make(), std::move(err)};
    }
    return {core::Slice<Any>{val}, std::move(errors)};
  }
  if (value.empty()) {
    return {core::Slice<Any>::make(), std::move(errors)};
  }
  std::vector<std::string_view> values;
  for (;;) {
    size_t comma = value.find(',');
    if (comma == std::string_view::npos) {
      values.push_back(value);
      break;
    }
    values.push_back(value.substr(0, comma));
    value.remove_prefix(comma + 1);
  }
  const CommandLineOption* elements = opt->elements();
  // Go core.MapFiltered: a non-nil slice of the kept values.
  core::Slice<Any> result = core::Slice<Any>::make();
  switch (elements->kind) {
    case CommandLineOptionKind::String:
      for (std::string_view v : values) {
        auto [val, err] = validateJsonOptionValue(elements, Any(std::string(v)), nullptr, nullptr);
        if (const std::string* s = val.asString(); s != nullptr && err.empty() && !s->empty()) {
          result.push_back(val);
          continue;
        }
        errors.insert(errors.end(), err.begin(), err.end());
      }
      return {std::move(result), std::move(errors)};
    case CommandLineOptionKind::Boolean:
    case CommandLineOptionKind::Object:
    case CommandLineOptionKind::Number:
      // do nothing: only string and enum/object types currently allowed as list entries
      // !!! we don't actually have number list options, so I didn't implement number list parsing
      core::fatal("List of " + std::string(kindName(elements->kind)) + " is not yet supported.");
    default:
      for (std::string_view v : values) {
        auto [val, err] = convertJsonOptionOfEnumType(elements, trimWhiteSpaceLike(v), nullptr, nullptr);
        if (const std::string* s = val.asString(); s != nullptr && err.empty() && !s->empty()) {
          result.push_back(val);
          continue;
        }
        errors.insert(errors.end(), err.begin(), err.end());
      }
      return {std::move(result), std::move(errors)};
  }
}

ParsedCommandLinePtr parseCommandLine(std::span<const std::string> commandLine, vfs::FS* fs,
                                      const tspath::RootedDirectoryPath& currentDirectory,
                                      const std::function<bool(std::string_view)>& extraFlag) {
  CommandLineParser parser(compilerOptionsDidYouMeanDiagnostics(), fs, currentDirectory, extraFlag);
  parser.parseStrings(commandLine);
  AnyMapPtr options =
      convertToOptionsWithAbsolutePaths(parser.options_->clone(), commandLineCompilerOptionsMap(), currentDirectory);
  // Go convertMapToOptions: values have already been validated and converted.
  ParsedCompilerOptions compilerOptions{std::make_shared<core::CompilerOptions>(), nullptr};
  for (size_t i = 0; i < options->size(); ++i) {
    const std::string& key = options->keys()[i];
    compilerOptions.parseOption(key, options->valueAt(key));
  }
  std::vector<tspath::RootedFilePath> rootFileNames;
  rootFileNames.reserve(parser.fileNames_.size());
  for (const std::string& fileName : parser.fileNames_) {
    rootFileNames.push_back(tspath::toRootedFilePath(fileName, currentDirectory));
  }
  ParsedCommandLinePtr result = newParsedCommandLine(compilerOptions.compilerOptions, std::move(rootFileNames), {},
                                                     currentDirectory, fs->caseSensitivity());
  result->rootFileNamesForDiagnostics_ = parser.fileNames_;
  result->errors = std::move(parser.errors_);
  result->raw = Any(parser.options_);
  return result;
}

std::pair<std::string, Diagnostics> tryReadFile(const tspath::RootedFilePath& fileName, vfs::FS* fs,
                                                Diagnostics errors) {
  // this function adds a compiler diagnostic if the file cannot be read
  std::optional<std::string> text;
  if (fs != nullptr) {
    text = fs->readFile(fileName);
  }
  if (!text.has_value()) {
    // !!! Divergence: the returned error will not give a useful message
    errors.push_back(ast::newCompilerDiagnostic(diagnostics::Cannot_read_file_0, {fileName.asString()}));
    return {"", std::move(errors)};
  }
  return {std::move(*text), std::move(errors)};
}

std::pair<Any, Diagnostics> convertJsonOptionOfEnumType(const CommandLineOption* opt, std::string_view value,
                                                        ast::Node* valueExpression, ast::SourceFile* sourceFile) {
  if (value.empty()) {
    return {Any(), {}};
  }
  std::string key = gostd::strings::toLower(value);
  const AnyMap* typeMap = opt->enumMap();
  if (typeMap == nullptr) {
    return {Any(), {}};
  }
  if (const Any* val = typeMap->get(key)) {
    return validateJsonOptionValue(opt, *val, valueExpression, sourceFile);
  }
  return {Any(), {createDiagnosticForInvalidEnumType(opt, sourceFile, valueExpression)}};
}

}  // namespace tspp::tsoptions

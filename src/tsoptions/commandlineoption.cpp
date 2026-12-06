// Port of tsc/internal/tsoptions/commandlineoption.go (the functions ported so far).

#include "tsoptions/tsoptions.hpp"

namespace tspp::tsoptions {

std::string_view kindName(CommandLineOptionKind kind) {
  switch (kind) {
    case CommandLineOptionKind::String:
      return "string";
    case CommandLineOptionKind::Number:
      return "number";
    case CommandLineOptionKind::Boolean:
      return "boolean";
    case CommandLineOptionKind::Object:
      return "object";
    case CommandLineOptionKind::List:
      return "list";
    case CommandLineOptionKind::ListOrElement:
      return "listOrElement";
    case CommandLineOptionKind::Enum:
      return "enum";
  }
  return "";
}

bool isRooted(CommandLineOptionPathKind k) {
  switch (k) {
    case CommandLineOptionPathKind::File:
    case CommandLineOptionPathKind::Directory:
    case CommandLineOptionPathKind::FileOrDirectory:
    case CommandLineOptionPathKind::ResolvedPathPattern:
      return true;
    default:
      return false;
  }
}

bool isFileSystemPath(CommandLineOptionPathKind k) {
  switch (k) {
    case CommandLineOptionPathKind::File:
    case CommandLineOptionPathKind::Directory:
    case CommandLineOptionPathKind::FileOrDirectory:
      return true;
    default:
      return false;
  }
}

const std::unordered_set<std::string_view>* CommandLineOption::deprecatedKeys() const {
  if (kind != CommandLineOptionKind::Enum) {
    return nullptr;
  }
  return commandLineOptionDeprecated(name);
}

const AnyMap* CommandLineOption::enumMap() const {
  if (kind != CommandLineOptionKind::Enum) {
    return nullptr;
  }
  return commandLineOptionEnumMap(name);
}

const CommandLineOption* CommandLineOption::elements() const {
  if (kind != CommandLineOptionKind::List && kind != CommandLineOptionKind::ListOrElement) {
    return nullptr;
  }
  return commandLineOptionElements(name);
}

}  // namespace tspp::tsoptions

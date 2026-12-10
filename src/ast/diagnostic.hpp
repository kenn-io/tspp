#pragma once

// Port of the Diagnostic type in tsc/internal/ast/diagnostic.go. Diagnostics are shared: one can sit in a file's
// list, a message chain and a related-information list at once, as Go's *Diagnostic does, so they are held by
// shared_ptr. They are rare enough that the reference counts cost nothing measurable.

#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/text.hpp"
#include "diagnostics/diagnostics.hpp"

namespace tspp::ast {

struct SourceFile;
class Diagnostic;
using DiagnosticPtr = std::shared_ptr<Diagnostic>;

class Diagnostic {
 public:
  Diagnostic(SourceFile* file, core::TextRange loc, const diagnostics::Message& message, std::vector<std::string> args);

  SourceFile* file() const { return file_; }
  int32_t pos() const { return loc_.pos(); }
  int32_t end() const { return loc_.end(); }
  int32_t len() const { return loc_.len(); }
  core::TextRange loc() const { return loc_; }
  int32_t code() const { return code_; }
  diagnostics::Category category() const { return category_; }
  const diagnostics::Message* message() const { return message_; }
  std::string_view messageKey() const { return messageKey_; }
  std::span<const std::string> messageArgs() const { return messageArgs_; }
  std::span<const DiagnosticPtr> messageChain() const { return messageChain_; }
  std::span<const DiagnosticPtr> relatedInformation() const { return relatedInformation_; }
  bool reportsUnnecessary() const { return reportsUnnecessary_; }
  bool reportsDeprecated() const { return reportsDeprecated_; }
  bool skippedOnNoEmit() const { return skippedOnNoEmit_; }

  void setFile(SourceFile* file) { file_ = file; }
  void setLocation(core::TextRange loc) { loc_ = loc; }
  void setCategory(diagnostics::Category category) { category_ = category; }
  void setSkippedOnNoEmit() { skippedOnNoEmit_ = true; }
  Diagnostic& setMessageChain(std::vector<DiagnosticPtr> messageChain);
  Diagnostic& addMessageChain(DiagnosticPtr messageChain);
  Diagnostic& setRelatedInfo(std::vector<DiagnosticPtr> relatedInformation);
  Diagnostic& addRelatedInfo(DiagnosticPtr relatedInformation);
  DiagnosticPtr clone() const;

  // The formatted message (Go's String, in the default locale).
  std::string toString() const;

 private:
  SourceFile* file_;
  core::TextRange loc_;
  int32_t code_;
  diagnostics::Category category_;
  const diagnostics::Message* message_;
  std::string_view messageKey_;
  std::vector<std::string> messageArgs_;
  std::vector<DiagnosticPtr> messageChain_;
  std::vector<DiagnosticPtr> relatedInformation_;
  bool reportsUnnecessary_;
  bool reportsDeprecated_;
  bool skippedOnNoEmit_ = false;
};

// Converts diagnostic arguments to strings, as Go's diagnostics.StringifyArgs does with fmt's %v.
inline std::string stringifyArg(std::string_view s) { return std::string(s); }
inline std::string stringifyArg(const std::string& s) { return s; }
inline std::string stringifyArg(const char* s) { return s; }
inline std::string stringifyArg(int32_t n) { return std::to_string(n); }
inline std::string stringifyArg(int64_t n) { return std::to_string(n); }
inline std::string stringifyArg(size_t n) { return std::to_string(n); }

DiagnosticPtr newDiagnostic(SourceFile* file, core::TextRange loc, const diagnostics::Message& message,
                            std::vector<std::string> args = {});

DiagnosticPtr newDiagnosticChain(const DiagnosticPtr& chain, const diagnostics::Message& message,
                                 std::vector<std::string> args = {});
// Go NewCompilerDiagnostic: a diagnostic with no file or location.
DiagnosticPtr newCompilerDiagnostic(const diagnostics::Message& message, std::vector<std::string> args = {});

// Go DiagnosticsCollection: diagnostics deduplicated by equality, kept per file, each list sorted when read.
// Thread-safe.
class DiagnosticsCollection {
 public:
  DiagnosticPtr add(DiagnosticPtr diagnostic);
  std::vector<DiagnosticPtr> getGlobalDiagnostics();
  std::vector<DiagnosticPtr> getDiagnosticsForFile(const SourceFile* file);
  void copyInto(DiagnosticsCollection& dst) const;

 private:
  struct LocationKey {
    std::string path;
    int32_t pos;
    int32_t end;
    int32_t code;
    friend bool operator==(const LocationKey&, const LocationKey&) = default;
  };
  struct LocationKeyHash {
    size_t operator()(const LocationKey& key) const noexcept;
  };

  mutable std::mutex mu_;
  std::unordered_map<std::string, std::vector<DiagnosticPtr>> fileDiagnostics_;
  std::unordered_set<std::string> fileDiagnosticsSorted_;
  std::vector<DiagnosticPtr> nonFileDiagnostics_;
  bool nonFileDiagnosticsSorted_ = false;
  std::unordered_map<LocationKey, DiagnosticPtr, LocationKeyHash> diagnosticIndex_;
  std::unordered_map<LocationKey, std::vector<DiagnosticPtr>, LocationKeyHash> diagnosticCollisions_;
};

bool equalDiagnostics(const Diagnostic& d1, const Diagnostic& d2);
bool equalDiagnosticsNoRelatedInfo(const Diagnostic& d1, const Diagnostic& d2);
int compareDiagnostics(const Diagnostic& d1, const Diagnostic& d2);

}  // namespace tspp::ast

#include "ast/diagnostic.hpp"

#include <algorithm>
#include <utility>

#include "ast/sourcefile.hpp"

namespace tspp::ast {

Diagnostic::Diagnostic(SourceFile* file, core::TextRange loc, const diagnostics::Message& message,
                       std::vector<std::string> args)
    : file_(file),
      loc_(loc),
      code_(message.code),
      category_(message.category),
      message_(&message),
      messageKey_(message.key),
      messageArgs_(std::move(args)),
      reportsUnnecessary_(message.reportsUnnecessary),
      reportsDeprecated_(message.reportsDeprecated) {}

Diagnostic& Diagnostic::setMessageChain(std::vector<DiagnosticPtr> messageChain) {
  messageChain_ = std::move(messageChain);
  return *this;
}

Diagnostic& Diagnostic::addMessageChain(DiagnosticPtr messageChain) {
  if (messageChain != nullptr) {
    messageChain_.push_back(std::move(messageChain));
  }
  return *this;
}

Diagnostic& Diagnostic::setRelatedInfo(std::vector<DiagnosticPtr> relatedInformation) {
  relatedInformation_ = std::move(relatedInformation);
  return *this;
}

Diagnostic& Diagnostic::addRelatedInfo(DiagnosticPtr relatedInformation) {
  if (relatedInformation != nullptr) {
    relatedInformation_.push_back(std::move(relatedInformation));
  }
  return *this;
}

std::string Diagnostic::toString() const { return diagnostics::format(message_->text, messageArgs_); }

DiagnosticPtr newDiagnostic(SourceFile* file, core::TextRange loc, const diagnostics::Message& message,
                            std::vector<std::string> args) {
  return std::make_shared<Diagnostic>(file, loc, message, std::move(args));
}

// Go NewDiagnosticChain: a diagnostic with message at chain's location, whose message chain and related information
// are chain's, or a diagnostic with no file when chain is null.
DiagnosticPtr newDiagnosticChain(const DiagnosticPtr& chain, const diagnostics::Message& message,
                                 std::vector<std::string> args) {
  if (chain != nullptr) {
    DiagnosticPtr result = newDiagnostic(chain->file(), chain->loc(), message, std::move(args));
    result->addMessageChain(chain);
    result->setRelatedInfo(
        std::vector<DiagnosticPtr>(chain->relatedInformation().begin(), chain->relatedInformation().end()));
    return result;
  }
  return newDiagnostic(nullptr, core::TextRange{}, message, std::move(args));
}

DiagnosticPtr newCompilerDiagnostic(const diagnostics::Message& message, std::vector<std::string> args) {
  return newDiagnostic(nullptr, core::undefinedTextRange(), message, std::move(args));
}

namespace {

std::string_view getDiagnosticPath(const Diagnostic& d) {
  if (d.file() != nullptr) {
    return d.file()->fileName().asString();
  }
  return "";
}

// Go getDiagnosticMessageIdentity. tspp has no external diagnostics (messageText) and no code -1 messages.
std::string_view getDiagnosticMessageIdentity(const Diagnostic& diagnostic) { return diagnostic.messageKey(); }

int compareStrings(std::string_view a, std::string_view b) { return a.compare(b) < 0 ? -1 : a.compare(b) > 0 ? 1 : 0; }

// Go slices.Compare on []string.
int compareStringSlices(std::span<const std::string> a, std::span<const std::string> b) {
  for (size_t i = 0; i < a.size() && i < b.size(); ++i) {
    if (int c = compareStrings(a[i], b[i]); c != 0) {
      return c;
    }
  }
  if (a.size() < b.size()) {
    return -1;
  }
  if (a.size() > b.size()) {
    return 1;
  }
  return 0;
}

bool equalStringSlices(std::span<const std::string> a, std::span<const std::string> b) {
  return std::equal(a.begin(), a.end(), b.begin(), b.end());
}

bool equalMessageChain(const DiagnosticPtr& c1, const DiagnosticPtr& c2) {
  if (c1 == c2) {
    return true;
  }
  return c1->code() == c2->code() && equalStringSlices(c1->messageArgs(), c2->messageArgs()) &&
         std::equal(c1->messageChain().begin(), c1->messageChain().end(), c2->messageChain().begin(),
                    c2->messageChain().end(), equalMessageChain);
}

int compareMessageChainSize(std::span<const DiagnosticPtr> c1, std::span<const DiagnosticPtr> c2) {
  int c = static_cast<int>(c2.size()) - static_cast<int>(c1.size());
  if (c != 0) {
    return c;
  }
  for (size_t i = 0; i < c1.size(); ++i) {
    c = compareMessageChainSize(c1[i]->messageChain(), c2[i]->messageChain());
    if (c != 0) {
      return c;
    }
  }
  return 0;
}

int compareMessageChainContent(std::span<const DiagnosticPtr> c1, std::span<const DiagnosticPtr> c2) {
  for (size_t i = 0; i < c1.size(); ++i) {
    int c = compareStringSlices(c1[i]->messageArgs(), c2[i]->messageArgs());
    if (c != 0) {
      return c;
    }
    if (!c1[i]->messageChain().empty()) {
      c = compareMessageChainContent(c1[i]->messageChain(), c2[i]->messageChain());
      if (c != 0) {
        return c;
      }
    }
  }
  return 0;
}

int compareRelatedInfo(std::span<const DiagnosticPtr> r1, std::span<const DiagnosticPtr> r2) {
  int c = static_cast<int>(r2.size()) - static_cast<int>(r1.size());
  if (c != 0) {
    return c;
  }
  for (size_t i = 0; i < r1.size(); ++i) {
    c = compareDiagnostics(*r1[i], *r2[i]);
    if (c != 0) {
      return c;
    }
  }
  return 0;
}

}  // namespace

bool equalDiagnostics(const Diagnostic& d1, const Diagnostic& d2) {
  if (&d1 == &d2) {
    return true;
  }
  return equalDiagnosticsNoRelatedInfo(d1, d2) &&
         std::equal(d1.relatedInformation().begin(), d1.relatedInformation().end(), d2.relatedInformation().begin(),
                    d2.relatedInformation().end(),
                    [](const DiagnosticPtr& a, const DiagnosticPtr& b) { return equalDiagnostics(*a, *b); });
}

bool equalDiagnosticsNoRelatedInfo(const Diagnostic& d1, const Diagnostic& d2) {
  if (&d1 == &d2) {
    return true;
  }
  return getDiagnosticPath(d1) == getDiagnosticPath(d2) && d1.pos() == d2.pos() && d1.end() == d2.end() &&
         d1.code() == d2.code() && d1.category() == d2.category() &&
         getDiagnosticMessageIdentity(d1) == getDiagnosticMessageIdentity(d2) &&
         equalStringSlices(d1.messageArgs(), d2.messageArgs()) &&
         std::equal(d1.messageChain().begin(), d1.messageChain().end(), d2.messageChain().begin(),
                    d2.messageChain().end(), equalMessageChain);
}

int compareDiagnostics(const Diagnostic& d1, const Diagnostic& d2) {
  if (&d1 == &d2) {
    return 0;
  }
  int c = compareStrings(getDiagnosticPath(d1), getDiagnosticPath(d2));
  if (c != 0) {
    return c;
  }
  c = d1.pos() - d2.pos();
  if (c != 0) {
    return c;
  }
  c = d1.end() - d2.end();
  if (c != 0) {
    return c;
  }
  c = d1.code() - d2.code();
  if (c != 0) {
    return c;
  }
  c = static_cast<int>(d1.category()) - static_cast<int>(d2.category());
  if (c != 0) {
    return c;
  }
  c = compareStrings(getDiagnosticMessageIdentity(d1), getDiagnosticMessageIdentity(d2));
  if (c != 0) {
    return c;
  }
  c = compareStringSlices(d1.messageArgs(), d2.messageArgs());
  if (c != 0) {
    return c;
  }
  c = compareMessageChainSize(d1.messageChain(), d2.messageChain());
  if (c != 0) {
    return c;
  }
  c = compareMessageChainContent(d1.messageChain(), d2.messageChain());
  if (c != 0) {
    return c;
  }
  return compareRelatedInfo(d1.relatedInformation(), d2.relatedInformation());
}

namespace {

std::string pathKeyOf(const Diagnostic& diagnostic) {
  if (diagnostic.file() != nullptr) {
    return diagnostic.file()->parseOptions.pathKey.asString();
  }
  return "";
}

void sortDiagnostics(std::vector<DiagnosticPtr>& diagnostics) {
  std::stable_sort(diagnostics.begin(), diagnostics.end(),
                   [](const DiagnosticPtr& a, const DiagnosticPtr& b) { return compareDiagnostics(*a, *b) < 0; });
}

}  // namespace

size_t DiagnosticsCollection::LocationKeyHash::operator()(const LocationKey& key) const noexcept {
  size_t h = std::hash<std::string>{}(key.path);
  for (int32_t v : {key.pos, key.end, key.code}) {
    h ^= std::hash<int32_t>{}(v) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  }
  return h;
}

DiagnosticPtr DiagnosticsCollection::add(DiagnosticPtr diagnostic) {
  std::lock_guard lock(mu_);
  LocationKey key{pathKeyOf(*diagnostic), diagnostic->pos(), diagnostic->end(), diagnostic->code()};
  if (auto existing = diagnosticIndex_.find(key); existing != diagnosticIndex_.end()) {
    if (equalDiagnostics(*existing->second, *diagnostic)) {
      return existing->second;
    }
    if (auto collisions = diagnosticCollisions_.find(key); collisions != diagnosticCollisions_.end()) {
      for (const DiagnosticPtr& collision : collisions->second) {
        if (equalDiagnostics(*collision, *diagnostic)) {
          return collision;
        }
      }
    }
    diagnosticCollisions_[key].push_back(diagnostic);
  } else {
    diagnosticIndex_.emplace(key, diagnostic);
  }
  if (diagnostic->file() != nullptr) {
    fileDiagnostics_[key.path].push_back(diagnostic);
    fileDiagnosticsSorted_.erase(key.path);
  } else {
    nonFileDiagnostics_.push_back(diagnostic);
    nonFileDiagnosticsSorted_ = false;
  }
  return diagnostic;
}

std::vector<DiagnosticPtr> DiagnosticsCollection::getGlobalDiagnostics() {
  std::lock_guard lock(mu_);
  if (!nonFileDiagnosticsSorted_) {
    sortDiagnostics(nonFileDiagnostics_);
    nonFileDiagnosticsSorted_ = true;
  }
  return nonFileDiagnostics_;
}

std::vector<DiagnosticPtr> DiagnosticsCollection::getDiagnosticsForFile(const SourceFile* file) {
  std::lock_guard lock(mu_);
  const std::string& path = file->parseOptions.pathKey.asString();
  std::vector<DiagnosticPtr>& diagnostics = fileDiagnostics_[path];
  if (!fileDiagnosticsSorted_.contains(path)) {
    sortDiagnostics(diagnostics);
    fileDiagnosticsSorted_.insert(path);
  }
  return diagnostics;
}

DiagnosticPtr Diagnostic::clone() const {
  auto copy = std::make_shared<Diagnostic>(*this);
  copy->messageChain_.clear();
  copy->messageChain_.reserve(messageChain_.size());
  for (const DiagnosticPtr& child : messageChain_) {
    copy->messageChain_.push_back(child != nullptr ? child->clone() : nullptr);
  }
  copy->relatedInformation_.clear();
  copy->relatedInformation_.reserve(relatedInformation_.size());
  for (const DiagnosticPtr& rel : relatedInformation_) {
    copy->relatedInformation_.push_back(rel != nullptr ? rel->clone() : nullptr);
  }
  return copy;
}

void DiagnosticsCollection::copyInto(DiagnosticsCollection& dst) const {
  std::lock_guard lock(mu_);
  for (const DiagnosticPtr& d : nonFileDiagnostics_) {
    dst.add(d->clone());
  }
  for (const auto& [path, list] : fileDiagnostics_) {
    for (const DiagnosticPtr& d : list) {
      dst.add(d->clone());
    }
  }
}

}  // namespace tspp::ast

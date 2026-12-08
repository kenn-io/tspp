#include "astdump.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "astnav/tokens.hpp"
#include "binder/binder.hpp"
#include "core/stack.hpp"
#include "parser/parser.hpp"

namespace tspp::dump {

namespace {

std::string describe(ast::Node* n) {
  if (n == nullptr) {
    return "-";
  }
  return ast::kindName(n->kind) + " " + std::to_string(n->pos()) + " " + std::to_string(n->end());
}

std::string hexString(uint64_t v) {
  char buf[24];
  std::snprintf(buf, sizeof buf, "%llx", static_cast<unsigned long long>(v));
  return buf;
}

const char* boolText(bool v) { return v ? "true" : "false"; }

}  // namespace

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

void AstDumper::line(std::string_view text) {
  buffer_.append(static_cast<size_t>(depth_) * 2, ' ');
  buffer_.append(text);
  buffer_.push_back('\n');
  if (buffer_.size() >= bufferLimit) {
    flush();
  }
}

void AstDumper::flush() {
  std::fwrite(buffer_.data(), 1, buffer_.size(), out_);
  buffer_.clear();
}

void AstDumper::str(std::string_view name, std::string_view v) { line("." + std::string(name) + " = " + escape(v)); }

void AstDumper::boolean(std::string_view name, bool v) { line("." + std::string(name) + (v ? " = 1" : " = 0")); }

void AstDumper::kind(std::string_view name, ast::Kind k) { line("." + std::string(name) + " = " + ast::kindName(k)); }

void AstDumper::hex(std::string_view name, int64_t v) {
  // Go's %x prints a negative value with a minus sign.
  std::string text = v < 0 ? "-" + hexString(static_cast<uint64_t>(-v)) : hexString(static_cast<uint64_t>(v));
  line("." + std::string(name) + " = " + text);
}

void AstDumper::node(std::string_view name, ast::Node* child, ast::Node* parent) {
  if (child == nullptr) {
    line("." + std::string(name) + " -");
    return;
  }
  line("." + std::string(name));
  depth_++;
  visit(child, parent);
  depth_--;
}

void AstDumper::elements(std::span<ast::Node* const> nodes, ast::Node* parent) {
  depth_++;
  for (ast::Node* n : nodes) {
    visit(n, parent);
  }
  depth_--;
}

void AstDumper::nodeList(std::string_view name, ast::NodeList* list, ast::Node* parent) {
  if (list == nullptr) {
    line("." + std::string(name) + " -");
    return;
  }
  line("." + std::string(name) + " [" + std::to_string(list->pos()) + " " + std::to_string(list->end()) + "] " +
       std::to_string(list->nodes.size()));
  elements(list->nodes, parent);
}

void AstDumper::modifiers(std::string_view name, ast::ModifierList* list, ast::Node* parent) {
  if (list == nullptr) {
    line("." + std::string(name) + " -");
    return;
  }
  line("." + std::string(name) + " {" + std::to_string(list->pos()) + " " + std::to_string(list->end()) + " " +
       hexString(static_cast<uint32_t>(list->modifierFlags)) + "} " + std::to_string(list->nodes.size()));
  elements(list->nodes, parent);
}

void AstDumper::nodes(std::string_view name, std::span<ast::Node* const> nodes, ast::Node* parent) {
  line("." + std::string(name) + " <" + std::to_string(nodes.size()) + ">");
  elements(nodes, parent);
}

void AstDumper::visit(ast::Node* n, ast::Node* parent) {
  line(ast::kindName(n->kind) + " " + std::to_string(n->pos()) + " " + std::to_string(n->end()) + " " +
       hexString(static_cast<uint32_t>(n->flags)));
  depth_++;
  if (n->parent != parent) {
    line("^ " + describe(n->parent));
  }
  if (std::span<ast::Node* const> jsdoc = lazyJSDoc_ ? n->jsDoc(file_) : n->eagerJSDoc(file_); !jsdoc.empty()) {
    line("@jsdoc " + std::to_string(jsdoc.size()));
    elements(jsdoc, n);
  }
  if (binder_ != nullptr) {
    binderFields(n);
  }
  if (n->kind == ast::Kind::SourceFile) {
    auto* f = n->asSourceFile();
    nodeList("Statements", f->statements, n);
    node("EndOfFileToken", f->endOfFileToken, n);
  } else {
    dumpFields(*this, n);
  }
  depth_--;
}

void AstDumper::diagnostics(std::string_view prefix, std::span<const ast::DiagnosticPtr> diags) {
  auto one = [this](const std::string& p, const ast::Diagnostic& d) {
    line("= " + p + " " + std::to_string(d.code()) + " " + std::to_string(d.pos()) + " " + std::to_string(d.end()) +
         " " + escape(d.toString()));
  };
  for (const ast::DiagnosticPtr& d : diags) {
    one(std::string(prefix), *d);
    for (const ast::DiagnosticPtr& related : d->relatedInformation()) {
      one(std::string(prefix) + ">", *related);
    }
  }
}

void AstDumper::references(std::string_view prefix, std::span<const ast::FileReference> refs) {
  for (const ast::FileReference& r : refs) {
    line("= " + std::string(prefix) + " " + std::to_string(r.pos()) + " " + std::to_string(r.end()) + " " +
         escape(r.fileName) + " " + std::to_string(static_cast<int>(r.resolutionMode)) + " " + boolText(r.preserve));
  }
}

void AstDumper::sourceFile(ast::SourceFile* f) {
  visit(f, nullptr);
  line("= variant " + std::to_string(static_cast<int>(f->languageVariant)) + " kind " +
       std::to_string(static_cast<int>(f->scriptKind)) + " declaration " + boolText(f->isDeclarationFile) + " uri " +
       std::to_string(static_cast<int>(f->usesUriStyleNodeCoreModules)) + " identifiers " +
       std::to_string(f->identifierCount) + " nodes " + std::to_string(f->nodeCount) + " texts " +
       std::to_string(f->textCount));
  std::string external = f->externalModuleIndicator == f ? "file" : describe(f->externalModuleIndicator);
  line("= external " + external);
  line("= commonjs " + describe(f->commonJSModuleIndicator));
  diagnostics("diag", f->diagnostics);
  diagnostics("jsdiag", f->jsDiagnostics);
  diagnostics("jsdocdiag", f->jsdocDiagnostics);
  for (ast::Node* n : f->imports) {
    line("= import " + describe(n) + " " + escape(n->text()));
  }
  for (ast::Node* n : f->moduleAugmentations) {
    line("= augmentation " + describe(n));
  }
  for (std::string_view name : f->ambientModuleNames) {
    line("= ambient " + escape(name));
  }
  for (const ast::CommentDirective& c : f->commentDirectives) {
    line("= directive " + std::to_string(c.loc.pos()) + " " + std::to_string(c.loc.end()) + " " +
         std::to_string(static_cast<int>(c.kind)));
  }
  for (const ast::Pragma& p : f->pragmas) {
    std::string args;
    for (const auto& [argName, a] : p.args) {  // std::map iterates in sorted order, as the oracle sorts
      args +=
          " " + escape(argName) + "=" + escape(a.value) + "@" + std::to_string(a.pos()) + "-" + std::to_string(a.end());
    }
    line("= pragma " + escape(p.name) + " " + std::to_string(p.pos()) + " " + std::to_string(p.end()) + " " +
         ast::kindName(p.kind) + " " + boolText(p.hasTrailingNewLine) + args);
  }
  references("path", f->referencedFiles);
  references("types", f->typeReferenceDirectives);
  references("lib", f->libReferenceDirectives);
  if (f->checkJsDirective) {
    line(std::string("= checkjs ") + boolText(f->checkJsDirective->enabled) + " " +
         std::to_string(f->checkJsDirective->range.pos()) + " " + std::to_string(f->checkJsDirective->range.end()));
  }
  for (ast::Node* n : f->reparsedClones) {
    line("= clone " + describe(n));
  }
}

std::string BinderState::symbolRef(ast::Symbol* s) {
  if (s == nullptr) {
    return "-";
  }
  auto [it, inserted] = symbols.try_emplace(s, static_cast<int>(symbols.size()) + 1);
  if (inserted) {
    symbolQueue.push_back(s);
  }
  return "#" + std::to_string(it->second);
}

std::string BinderState::flowRef(ast::FlowNode* f) {
  if (f == nullptr) {
    return "-";
  }
  auto [it, inserted] = flows.try_emplace(f, static_cast<int>(flows.size()) + 1);
  if (inserted) {
    flowQueue.push_back(f);
  }
  return "@" + std::to_string(it->second);
}

std::string BinderState::tableRef(ast::SymbolTable* t) {
  if (t == nullptr) {
    return "-";
  }
  std::string out = "{";
  for (size_t i = 0; i < t->size(); i++) {
    if (i > 0) {
      out += " ";
    }
    out += escape(t->keyAt(i)) + ":" + symbolRef(t->symbolAt(i));
  }
  return out + "}";
}

void AstDumper::binderFields(ast::Node* n) {
  BinderState& b = *binder_;
  if (ast::DeclarationBase* data = n->declarationData(); data != nullptr && data->symbol != nullptr) {
    line("$ symbol " + b.symbolRef(data->symbol));
  }
  if (ast::ExportableBase* data = n->exportableData(); data != nullptr && data->localSymbol != nullptr) {
    line("$ localSymbol " + b.symbolRef(data->localSymbol));
  }
  if (ast::LocalsContainerBase* data = n->localsContainerData(); data != nullptr) {
    if (data->locals != nullptr) {
      line("$ locals " + b.tableRef(data->locals));
    }
    if (data->nextContainer != nullptr) {
      line("$ nextContainer " + describe(data->nextContainer));
    }
  }
  if (ast::FlowNodeBase* data = n->flowNodeData(); data != nullptr && data->flowNode != nullptr) {
    line("$ flowNode " + b.flowRef(data->flowNode));
  }
  if (ast::BodyBase* data = n->bodyData(); data != nullptr && data->endFlowNode != nullptr) {
    line("$ endFlowNode " + b.flowRef(data->endFlowNode));
  }
  ast::FlowNode* returnFlowNode = nullptr;
  switch (n->kind) {
    case ast::Kind::Constructor:
      returnFlowNode = n->asConstructorDeclaration()->returnFlowNode;
      break;
    case ast::Kind::FunctionDeclaration:
      returnFlowNode = n->asFunctionDeclaration()->returnFlowNode;
      break;
    case ast::Kind::FunctionExpression:
      returnFlowNode = n->asFunctionExpression()->returnFlowNode;
      break;
    case ast::Kind::ClassStaticBlockDeclaration:
      returnFlowNode = n->asClassStaticBlockDeclaration()->returnFlowNode;
      break;
    default:
      break;
  }
  if (returnFlowNode != nullptr) {
    line("$ returnFlowNode " + b.flowRef(returnFlowNode));
  }
  if (ast::CaseOrDefaultClauseBase* data = n->caseOrDefaultClauseData();
      data != nullptr && data->fallthroughFlowNode != nullptr) {
    line("$ fallthroughFlowNode " + b.flowRef(data->fallthroughFlowNode));
  }
}

std::string AstDumper::flowNodeTarget(ast::Node* n) {
  if (n->kind == ast::kindFlowSwitchClauseData) {
    ast::FlowSwitchClauseData* data = ast::asFlowSwitchClauseData(n);
    return "switch(" + describe(data->switchStatement) + " " + std::to_string(data->clauseStart) + " " +
           std::to_string(data->clauseEnd) + ")";
  }
  if (n->kind == ast::kindFlowReduceLabelData) {
    ast::FlowReduceLabelData* data = ast::asFlowReduceLabelData(n);
    std::string antecedents;
    for (ast::FlowList* list = data->antecedents; list != nullptr; list = list->next) {
      antecedents += (antecedents.empty() ? "" : " ") + binder_->flowRef(list->flow);
    }
    return "reduce(" + binder_->flowRef(data->target) + " [" + antecedents + "])";
  }
  return describe(n);
}

void AstDumper::binderResults(ast::SourceFile* f) {
  BinderState& b = *binder_;
  line("= bound symbols " + std::to_string(f->symbolCount) + " globalExports " + b.tableRef(f->globalExports));
  for (const ast::PatternAmbientModule& p : f->patternAmbientModules) {
    line("= pattern " + escape(p.pattern.text) + " " + std::to_string(p.pattern.starIndex) + " " +
         b.symbolRef(p.symbol));
  }
  diagnostics("binddiag", f->bindDiagnostics);
  while (!b.symbolQueue.empty() || !b.flowQueue.empty()) {
    while (!b.symbolQueue.empty()) {
      ast::Symbol* s = b.symbolQueue.front();
      b.symbolQueue.pop_front();
      std::string decls;
      for (ast::Node* decl : s->declarations()) {
        decls += (decls.empty() ? "" : "; ") + describe(decl);
      }
      line("= symbol " + b.symbolRef(s) + " " + hexString(static_cast<uint32_t>(s->flags())) + " " +
           hexString(static_cast<uint32_t>(s->checkFlags())) + " " + escape(s->name()) +
           " parent=" + b.symbolRef(s->parent()) + " value=" + describe(s->valueDeclaration()) +
           " export=" + b.symbolRef(s->exportSymbol()) + " decls=[" + decls + "] members=" + b.tableRef(s->members()) +
           " exports=" + b.tableRef(s->exports()));
    }
    while (!b.flowQueue.empty()) {
      ast::FlowNode* fl = b.flowQueue.front();
      b.flowQueue.pop_front();
      std::string antecedents;
      for (ast::FlowList* list = fl->antecedents; list != nullptr; list = list->next) {
        antecedents += (antecedents.empty() ? "" : " ") + b.flowRef(list->flow);
      }
      std::string target = fl->node == nullptr ? "-" : flowNodeTarget(fl->node);
      line("= flow " + b.flowRef(fl) + " " + hexString(static_cast<uint32_t>(fl->flags)) + " " + target +
           " antecedent=" + b.flowRef(fl->antecedent) + " antecedents=[" + antecedents + "]");
    }
  }
}

namespace {

using AstnavLookup = ast::Node* (*)(ast::SourceFile*, int32_t);
constexpr AstnavLookup astnavLookupFns[] = {astnav::getTouchingPropertyName, astnav::getTouchingToken,
                                            astnav::getTokenAtPosition, astnav::findPrecedingToken};

// Runs produce in a forked child and returns what it printed, or nothing if the child did not exit normally. Go's
// lookups panic on some inputs, which tspp turns into an abort; the child keeps an abort from ending the dump.
std::optional<std::string> runIsolated(const std::function<std::string()>& produce) {
  int fds[2];
  if (pipe(fds) != 0) {
    std::perror("tspp-dump: pipe");
    std::exit(1);
  }
  std::fflush(stdout);
  pid_t pid = fork();
  if (pid < 0) {
    std::perror("tspp-dump: fork");
    std::exit(1);
  }
  if (pid == 0) {
    close(fds[0]);
    // The abort's message is expected; keep it off the comparison's stderr.
    if (FILE* devNull = std::freopen("/dev/null", "w", stderr); devNull == nullptr) {
      _exit(2);
    }
    std::string out = produce();
    for (size_t written = 0; written < out.size();) {
      ssize_t n = write(fds[1], out.data() + written, out.size() - written);
      if (n <= 0) {
        _exit(2);
      }
      written += static_cast<size_t>(n);
    }
    _exit(0);
  }
  close(fds[1]);
  std::string out;
  char buf[65536];
  for (ssize_t n; (n = read(fds[0], buf, sizeof buf)) > 0;) {
    out.append(buf, static_cast<size_t>(n));
  }
  close(fds[0]);
  int status = 0;
  waitpid(pid, &status, 0);
  if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
    return out;
  }
  return std::nullopt;
}

// tools/oracle/parse/astnav.go astnavStride: 1 for files up to 4096 bytes, and about 2048 positions in larger ones.
int32_t astnavStride(int32_t length) { return length <= 4096 ? 1 : length / 2048; }

// Whether the oracle compares the lookups at pos.
bool astnavCompared(ast::SourceFile* file, int32_t pos) {
  int32_t end = static_cast<int32_t>(file->text.size());
  return pos % astnavStride(end) == 0 || pos == end;
}

// The lines for the compared positions in [begin, end) of file: "<pos> <lookup> | <lookup> | <lookup> | <lookup>".
std::string astnavLines(ast::SourceFile* file, int32_t begin, int32_t end) {
  std::string out;
  for (int32_t pos = begin; pos < end; pos++) {
    if (!astnavCompared(file, pos)) {
      continue;
    }
    out += std::to_string(pos);
    for (size_t i = 0; i < std::size(astnavLookupFns); i++) {
      out += i == 0 ? " " : " | ";
      out += describe(astnavLookupFns[i](file, pos));
    }
    out += '\n';
  }
  return out;
}

// The lines for positions [begin, end), each computed in a child process. A range whose child aborts is split in
// half until one position remains, whose lookups then run one child each; an aborting lookup prints "panic".
std::string astnavLinesIsolated(ast::SourceFile* file, int32_t begin, int32_t end) {
  if (std::optional<std::string> out = runIsolated([&] { return astnavLines(file, begin, end); })) {
    return *out;
  }
  if (end - begin > 1) {
    int32_t mid = begin + (end - begin) / 2;
    return astnavLinesIsolated(file, begin, mid) + astnavLinesIsolated(file, mid, end);
  }
  if (!astnavCompared(file, begin)) {
    return "";
  }
  std::string out = std::to_string(begin);
  for (size_t i = 0; i < std::size(astnavLookupFns); i++) {
    out += i == 0 ? " " : " | ";
    std::optional<std::string> one = runIsolated([&] { return describe(astnavLookupFns[i](file, begin)); });
    out += one ? *one : "panic";
  }
  out += '\n';
  return out;
}

// Prints, for the compared positions of file (every one in a file up to 4096 bytes), the token that each astnav
// lookup finds there, as tools/oracle/parse/astnav.go does: "panic" where a lookup aborts, as Go's panics.
void astnavLookups(ast::SourceFile* file) {
  std::string out = astnavLinesIsolated(file, 0, static_cast<int32_t>(file->text.size()) + 1);
  std::fwrite(out.data(), 1, out.size(), stdout);
}

}  // namespace

int dumpAst(std::string_view manifest, bool bind, bool lazyJSDoc, bool astnavMode) {
  std::ifstream in{std::string(manifest)};
  if (!in) {
    std::fprintf(stderr, "tspp-dump: cannot read %s\n", std::string(manifest).c_str());
    return 1;
  }
  std::string entry;
  while (std::getline(in, entry)) {
    std::vector<std::string> fields;
    std::stringstream ss(entry);
    for (std::string field; std::getline(ss, field, '\t');) {
      fields.push_back(field);
    }
    if (fields.size() != 4) {
      std::fprintf(stderr, "tspp-dump: bad manifest line %s\n", entry.c_str());
      return 1;
    }
    std::ifstream file(fields[0], std::ios::binary);
    if (!file) {
      std::fprintf(stderr, "tspp-dump: cannot read %s\n", fields[0].c_str());
      return 1;
    }
    std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    ast::SourceFileParseOptions opts;
    opts.fileName = tspath::RootedFilePath(fields[0]);
    opts.externalModuleIndicatorOptions.jsx = fields[2] == "1";
    opts.externalModuleIndicatorOptions.force = fields[3] == "1";
    std::fprintf(stdout, "# %s\n", fields[0].c_str());
    // Parsing and dumping recurse as deep as the input nests, so both run on a stack as large as Go's limit.
    core::callWithStack(core::goMaxStackSize, [&] {
      std::unique_ptr<ast::SourceFile> sourceFile =
          parser::parseSourceFile(opts, text, static_cast<core::ScriptKind>(std::stoi(fields[1])));
      if (astnavMode) {
        astnavLookups(sourceFile.get());
        return;
      }
      AstDumper d(stdout, sourceFile.get());
      d.setLazyJSDoc(lazyJSDoc);
      BinderState binderState;
      if (bind) {
        binder::bindSourceFile(sourceFile.get());
        d.setBinder(&binderState);
      }
      d.sourceFile(sourceFile.get());
      if (bind) {
        d.binderResults(sourceFile.get());
      }
    });
  }
  return 0;
}

}  // namespace tspp::dump

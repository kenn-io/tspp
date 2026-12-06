#include "astdump.hpp"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <sstream>
#include <vector>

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
  if (std::span<ast::Node* const> jsdoc = n->eagerJSDoc(file_); !jsdoc.empty()) {
    line("@jsdoc " + std::to_string(jsdoc.size()));
    elements(jsdoc, n);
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

int dumpAst(std::string_view manifest) {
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
    opts.fileName = fields[0];
    opts.externalModuleIndicatorOptions.jsx = fields[2] == "1";
    opts.externalModuleIndicatorOptions.force = fields[3] == "1";
    std::fprintf(stdout, "# %s\n", fields[0].c_str());
    // Parsing and dumping recurse as deep as the input nests, so both run on a stack as large as Go's limit.
    core::callWithStack(core::goMaxStackSize, [&] {
      std::unique_ptr<ast::SourceFile> sourceFile =
          parser::parseSourceFile(opts, text, static_cast<core::ScriptKind>(std::stoi(fields[1])));
      AstDumper d(stdout, sourceFile.get());
      d.sourceFile(sourceFile.get());
    });
  }
  return 0;
}

}  // namespace tspp::dump

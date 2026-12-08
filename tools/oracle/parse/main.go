// Command tspp-oracle-parse prints tsgo's parse results in the format tspp-dump ast prints.
// scripts/ts-ref.sh go-build parse builds it inside ts-ref/ (it imports tsgo's internal packages).
//
// Usage:
//
//	tspp-oracle-parse split <test-list> <outdir>  split each listed compiler test into its units, as tsgo's
//	                                               test runner does, write each unit under outdir and print a
//	                                               manifest line per unit
//	tspp-oracle-parse files <file-list>           print a manifest line for each listed source file (absolute
//	                                               paths), with default module detection
//	tspp-oracle-parse dump <manifest>             parse and dump every unit in the manifest
//	tspp-oracle-parse bind <manifest>             parse and bind every unit, and dump it with its symbols and flow
//	                                               graph (bind.go)
//	tspp-oracle-parse jsdoc <manifest>            parse and dump every unit with every node's JSDoc, parsing the
//	                                               JSDoc that TypeScript files parse on first use
//	tspp-oracle-parse astnav <manifest>           parse every unit and print the tokens astnav finds at each of
//	                                               its positions (astnav.go)
//
// A manifest line is "<path>\t<scriptKind>\t<jsx>\t<force>": the unit's file, its ScriptKind, and the
// ExternalModuleIndicatorOptions the parser gets (0 or 1 each).
//
// The dump of a unit starts with "# <path>". Each node prints as "<Kind> <pos> <end> <flags>" indented two spaces
// per level, then, one level deeper: "^ <parent>" when its Parent is not the node it was reached from, "@jsdoc" and
// its JSDoc nodes when it has eagerly parsed JSDoc (any JSDoc in jsdoc mode), and one line per schema member (fields.gen.go): ".<Name> = <v>"
// for scalars, ".<Name>" followed by the child for nodes, ".<Name> [<pos> <end>] <n>" followed by the elements for
// node lists and ".<Name> {<pos> <end> <modifierFlags>} <n>" for modifier lists; "-" marks a nil. After the tree
// come the SourceFile's parse results, one per line, each starting with "= ".
package main

import (
	"bufio"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"

	"github.com/microsoft/TypeScript/tsc/internal/ast"
	"github.com/microsoft/TypeScript/tsc/internal/binder"
	"github.com/microsoft/TypeScript/tsc/internal/core"
	"github.com/microsoft/TypeScript/tsc/internal/parser"
	"github.com/microsoft/TypeScript/tsc/internal/testrunner"
	"github.com/microsoft/TypeScript/tsc/internal/tspath"
)

// escape writes printable ASCII as is and every other byte, backslash and space as \xNN.
func escape(s string) string {
	var b strings.Builder
	for i := 0; i < len(s); i++ {
		c := s[i]
		if c > ' ' && c < 0x7f && c != '\\' {
			b.WriteByte(c)
		} else {
			fmt.Fprintf(&b, "\\x%02x", c)
		}
	}
	return b.String()
}

type dumper struct {
	out    *bufio.Writer
	file   *ast.SourceFile
	depth  int
	binder *binderState // set when dumping a bound file
	lazy   bool         // dump JSDoc with Node.JSDoc, parsing it lazily in TypeScript files
}

func (d *dumper) line(format string, args ...any) {
	for range d.depth {
		d.out.WriteString("  ")
	}
	fmt.Fprintf(d.out, format, args...)
	d.out.WriteByte('\n')
}

func describe(n *ast.Node) string {
	if n == nil {
		return "-"
	}
	return fmt.Sprintf("%s %d %d", n.Kind.String(), n.Pos(), n.End())
}

func (d *dumper) str(name string, v string) { d.line(".%s = %s", name, escape(v)) }

func (d *dumper) boolean(name string, v bool) {
	if v {
		d.line(".%s = 1", name)
	} else {
		d.line(".%s = 0", name)
	}
}

func (d *dumper) kind(name string, k ast.Kind) { d.line(".%s = %s", name, k.String()) }

func (d *dumper) hex(name string, v int64) { d.line(".%s = %x", name, v) }

func (d *dumper) node(name string, child *ast.Node, parent *ast.Node) {
	if child == nil {
		d.line(".%s -", name)
		return
	}
	d.line(".%s", name)
	d.depth++
	d.visit(child, parent)
	d.depth--
}

func (d *dumper) elements(nodes []*ast.Node, parent *ast.Node) {
	d.depth++
	for _, n := range nodes {
		d.visit(n, parent)
	}
	d.depth--
}

func (d *dumper) nodeList(name string, list *ast.NodeList, parent *ast.Node) {
	if list == nil {
		d.line(".%s -", name)
		return
	}
	d.line(".%s [%d %d] %d", name, list.Pos(), list.End(), len(list.Nodes))
	d.elements(list.Nodes, parent)
}

func (d *dumper) modifiers(name string, list *ast.ModifierList, parent *ast.Node) {
	if list == nil {
		d.line(".%s -", name)
		return
	}
	d.line(".%s {%d %d %x} %d", name, list.Pos(), list.End(), uint32(list.ModifierFlags), len(list.Nodes))
	d.elements(list.Nodes, parent)
}

// nodes dumps a raw slice; nil and empty slices print alike.
func (d *dumper) nodes(name string, nodes []*ast.Node, parent *ast.Node) {
	d.line(".%s <%d>", name, len(nodes))
	d.elements(nodes, parent)
}

func (d *dumper) visit(n *ast.Node, parent *ast.Node) {
	d.line("%s %d %d %x", n.Kind.String(), n.Pos(), n.End(), uint32(n.Flags))
	d.depth++
	if n.Parent != parent {
		d.line("^ %s", describe(n.Parent))
	}
	jsdoc := n.EagerJSDoc(d.file)
	if d.lazy {
		jsdoc = n.JSDoc(d.file)
	}
	if len(jsdoc) > 0 {
		d.line("@jsdoc %d", len(jsdoc))
		d.elements(jsdoc, n)
	}
	if d.binder != nil {
		d.binderFields(n)
	}
	if n.Kind == ast.KindSourceFile {
		f := n.AsSourceFile()
		d.nodeList("Statements", f.Statements, n)
		d.node("EndOfFileToken", f.EndOfFileToken, n)
	} else {
		dumpFields(d, n)
	}
	d.depth--
}

func (d *dumper) diagnostics(prefix string, diags []*ast.Diagnostic) {
	for _, diag := range diags {
		d.line("= %s %d %d %d %s", prefix, diag.Code(), diag.Pos(), diag.End(), escape(diag.String()))
		for _, related := range diag.RelatedInformation() {
			d.line("= %s> %d %d %d %s", prefix, related.Code(), related.Pos(), related.End(), escape(related.String()))
		}
	}
}

func (d *dumper) references(prefix string, refs []*ast.FileReference) {
	for _, r := range refs {
		d.line("= %s %d %d %s %d %t", prefix, r.Pos(), r.End(), escape(r.FileName), int(r.ResolutionMode), r.Preserve)
	}
}

func (d *dumper) sourceFile(f *ast.SourceFile) {
	d.visit(f.AsNode(), nil)
	d.line("= variant %d kind %d declaration %t uri %d identifiers %d nodes %d texts %d", int(f.LanguageVariant),
		int(f.ScriptKind), f.IsDeclarationFile, int(f.UsesUriStyleNodeCoreModules), f.IdentifierCount, f.NodeCount,
		f.TextCount)
	external := describe(f.ExternalModuleIndicator)
	if f.ExternalModuleIndicator == f.AsNode() {
		external = "file"
	}
	d.line("= external %s", external)
	d.line("= commonjs %s", describe(f.CommonJSModuleIndicator))
	d.diagnostics("diag", f.Diagnostics())
	d.diagnostics("jsdiag", f.JSDiagnostics())
	d.diagnostics("jsdocdiag", f.JSDocDiagnostics())
	for _, n := range f.Imports() {
		d.line("= import %s %s", describe(n), escape(n.Text()))
	}
	for _, n := range f.ModuleAugmentations {
		d.line("= augmentation %s", describe(n))
	}
	for _, name := range f.AmbientModuleNames {
		d.line("= ambient %s", escape(name))
	}
	for _, c := range f.CommentDirectives {
		d.line("= directive %d %d %d", c.Loc.Pos(), c.Loc.End(), int(c.Kind))
	}
	for _, p := range f.Pragmas {
		names := make([]string, 0, len(p.Args))
		for name := range p.Args {
			names = append(names, name)
		}
		sort.Strings(names)
		var args strings.Builder
		for _, name := range names {
			a := p.Args[name]
			fmt.Fprintf(&args, " %s=%s@%d-%d", escape(name), escape(a.Value), a.Pos(), a.End())
		}
		d.line("= pragma %s %d %d %s %t%s", escape(p.Name), p.Pos(), p.End(), p.Kind.String(), p.HasTrailingNewLine,
			args.String())
	}
	d.references("path", f.ReferencedFiles)
	d.references("types", f.TypeReferenceDirectives)
	d.references("lib", f.LibReferenceDirectives)
	if c := f.CheckJsDirective; c != nil {
		d.line("= checkjs %t %d %d", c.Enabled, c.Range.Pos(), c.Range.End())
	}
	for _, n := range f.ReparsedClones {
		d.line("= clone %s", describe(n))
	}
}

func fail(err error) {
	fmt.Fprintln(os.Stderr, err)
	os.Exit(1)
}

// firstValue is the first of a test directive's comma-separated values, lowercased.
func firstValue(options map[string]string, name string) string {
	value, _, _ := strings.Cut(options[name], ",")
	return strings.ToLower(strings.TrimSpace(value))
}

func split(listFile string, outDir string) {
	list, err := os.ReadFile(listFile)
	if err != nil {
		fail(err)
	}
	out := bufio.NewWriter(os.Stdout)
	defer out.Flush()
	for i, testFile := range strings.Fields(string(list)) {
		code, err := os.ReadFile(testFile)
		if err != nil {
			fail(err)
		}
		type unit struct{ name, content string }
		units, _, _, options, err := testrunner.ParseTestFilesAndSymlinks(string(code), filepath.Base(testFile),
			func(name string, content string, _ map[string]string) (unit, error) { return unit{name, content}, nil })
		if err != nil {
			fail(err)
		}
		jsx := firstValue(options, "jsx")
		jsxOption := jsx == "react-jsx" || jsx == "react-jsxdev"
		force := firstValue(options, "moduledetection") == "force"
		for j, u := range units {
			dir := filepath.Join(outDir, strconv.Itoa(i), strconv.Itoa(j))
			if err := os.MkdirAll(dir, 0o755); err != nil {
				fail(err)
			}
			base := filepath.Base(u.name)
			if base == "." || base == "/" || base == "" {
				base = "unit"
			}
			path, err := filepath.Abs(filepath.Join(dir, base))
			if err != nil {
				fail(err)
			}
			if err := os.WriteFile(path, []byte(u.content), 0o644); err != nil {
				fail(err)
			}
			rooted := tspath.RootedFilePathFromAbsolute(path)
			kind := core.GetScriptKindFromFileName(rooted)
			if kind == core.ScriptKindUnknown {
				continue // not a source file (the parser panics on an unknown ScriptKind)
			}
			unitJSX, unitForce := jsxOption, force
			if rooted.IsDeclarationFile() {
				unitJSX, unitForce = false, false
			}
			b := func(v bool) int {
				if v {
					return 1
				}
				return 0
			}
			fmt.Fprintf(out, "%s\t%d\t%d\t%d\n", path, int(kind), b(unitJSX), b(unitForce))
		}
	}
}

func files(listFile string) {
	list, err := os.ReadFile(listFile)
	if err != nil {
		fail(err)
	}
	out := bufio.NewWriter(os.Stdout)
	defer out.Flush()
	for line := range strings.Lines(string(list)) {
		path := strings.TrimRight(line, "\n")
		kind := core.GetScriptKindFromFileName(tspath.RootedFilePathFromAbsolute(path))
		if kind == core.ScriptKindUnknown {
			continue
		}
		fmt.Fprintf(out, "%s\t%d\t0\t0\n", path, int(kind))
	}
}

func dump(manifest string, bind bool, lazy bool, nav bool) {
	data, err := os.ReadFile(manifest)
	if err != nil {
		fail(err)
	}
	out := bufio.NewWriter(os.Stdout)
	defer out.Flush()
	for line := range strings.Lines(string(data)) {
		fields := strings.Split(strings.TrimRight(line, "\n"), "\t")
		if len(fields) != 4 {
			fail(fmt.Errorf("bad manifest line %q", line))
		}
		path := fields[0]
		kind, _ := strconv.Atoi(fields[1])
		text, err := os.ReadFile(path)
		if err != nil {
			fail(err)
		}
		opts := ast.SourceFileParseOptions{
			FileName: tspath.RootedFilePathFromAbsolute(path),
			ExternalModuleIndicatorOptions: ast.ExternalModuleIndicatorOptions{
				JSX:   fields[2] == "1",
				Force: fields[3] == "1",
			},
		}
		file := parser.ParseSourceFile(opts, string(text), core.ScriptKind(kind))
		fmt.Fprintf(out, "# %s\n", path)
		if nav {
			astnavLookups(out, file)
			continue
		}
		d := &dumper{out: out, file: file, lazy: lazy}
		if bind {
			binder.BindSourceFile(file)
			d.binder = newBinderState()
		}
		d.sourceFile(file)
		if bind {
			d.binderResults(file)
		}
	}
}

func main() {
	if len(os.Args) == 4 && os.Args[1] == "split" {
		split(os.Args[2], os.Args[3])
		return
	}
	if len(os.Args) == 3 && os.Args[1] == "files" {
		files(os.Args[2])
		return
	}
	if len(os.Args) == 3 && os.Args[1] == "dump" {
		dump(os.Args[2], false, false, false)
		return
	}
	if len(os.Args) == 3 && os.Args[1] == "bind" {
		dump(os.Args[2], true, false, false)
		return
	}
	if len(os.Args) == 3 && os.Args[1] == "jsdoc" {
		dump(os.Args[2], false, true, false)
		return
	}
	if len(os.Args) == 3 && os.Args[1] == "astnav" {
		dump(os.Args[2], false, false, true)
		return
	}
	fmt.Fprintln(os.Stderr, "usage: tspp-oracle-parse split <test-list> <outdir> | files <file-list> | dump <manifest> | bind <manifest> | jsdoc <manifest> | astnav <manifest>")
	os.Exit(2)
}

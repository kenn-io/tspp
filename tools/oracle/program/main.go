// Command tspp-oracle-program prints the program tsgo builds for `tsc -p <config> --listFilesOnly`, in the format
// tspp-dump program prints. scripts/ts-ref.sh go-build program builds it inside ts-ref/ (it imports tsgo's internal
// packages).
//
// Usage:
//
//	tspp-oracle-program split <test-list> <outdir>  write the units and symlinks of each listed compiler test under
//	                                                outdir/<n>/ and print the path of a config for it: the test's
//	                                                own tsconfig.json or jsconfig.json, or else a generated
//	                                                tsconfig.tspp.json with the test's compiler option directives
//	                                                and, as "files", the units the compiler test runner would make
//	                                                roots
//	tspp-oracle-program dump <config-list>          build the program of each listed config (absolute paths) and
//	                                                print it
//
// The dump of a config starts with "# <path>". When the config has errors that stop tsc, "= config-error <code>"
// lines follow. Otherwise the program prints as:
//
//	file <name>                   each source file, in program order
//	meta <path> <format> <type> <dir>   each file's implied node format, package.json type and directory
//	module <file> <name> <mode> <result>   each module resolution, sorted by file, then name, then mode
//	specifiers <from> <to> <kind> <names...>   generated imports from a project source to each other non-library file
//	typeref <file> <name> <mode> <result>  each type reference resolution, sorted the same way
//	syntactic <code> <file> <pos> <end>    each syntactic diagnostic, in the order tsc reports them
//	explain <line>                each line --explainFiles prints, relative to the config's directory
//	trace <message>               each --traceResolution line, in the order tsc prints them
//	program <diagnostic>          each program diagnostic (options and file inclusion), in the order tsc reports them
//
// A diagnostic prints as "<code> <file> <pos> <end> <message>" ("-" for no file). Its message chain follows on
// "  chain<depth> <code> <message>" lines, depth-first, and its related information on "  related <diagnostic>" lines.
//
// A resolution's result is "-" when unresolved, else its fields separated by spaces (see printModule and
// printTypeRef). Strings print with escape.
package main

import (
	"bufio"
	"cmp"
	"context"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strings"

	"github.com/microsoft/TypeScript/tsc/internal/ast"
	"github.com/microsoft/TypeScript/tsc/internal/bundled"
	"github.com/microsoft/TypeScript/tsc/internal/collections"
	"github.com/microsoft/TypeScript/tsc/internal/compiler"
	"github.com/microsoft/TypeScript/tsc/internal/core"
	"github.com/microsoft/TypeScript/tsc/internal/diagnostics"
	"github.com/microsoft/TypeScript/tsc/internal/execute/tsc"
	"github.com/microsoft/TypeScript/tsc/internal/locale"
	"github.com/microsoft/TypeScript/tsc/internal/module"
	"github.com/microsoft/TypeScript/tsc/internal/modulespecifiers"
	"github.com/microsoft/TypeScript/tsc/internal/testrunner"
	"github.com/microsoft/TypeScript/tsc/internal/tsoptions"
	"github.com/microsoft/TypeScript/tsc/internal/tspath"
	"github.com/microsoft/TypeScript/tsc/internal/vfs/osvfs"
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
	if b.Len() == 0 {
		return "\"\""
	}
	return b.String()
}

func fail(err error) {
	fmt.Fprintln(os.Stderr, "tspp-oracle-program:", err)
	os.Exit(1)
}

func boolText(b bool) string {
	if b {
		return "1"
	}
	return "0"
}

func printModule(r *module.ResolvedModule) string {
	if r == nil {
		return "nil"
	}
	if !r.IsResolved() {
		return fmt.Sprintf("- alt=%s diags=%d", escape(r.AlternateResult.AsString()), len(r.ResolutionDiagnostics))
	}
	return fmt.Sprintf("%s path=%s orig=%s ext=%s ts=%s extra=%s external=%s pkg=%s alt=%s diags=%d",
		escape(r.ResolvedFileName.AsString()), escape(string(r.ResolvedPath)), escape(r.OriginalPath.AsString()),
		escape(r.Extension), boolText(r.ResolvedUsingTsExtension), boolText(r.ResolvedUsingExtraExtensions),
		boolText(r.IsExternalLibraryImport), escape(r.PackageId.String()), escape(r.AlternateResult.AsString()),
		len(r.ResolutionDiagnostics))
}

func printTypeRef(r *module.ResolvedTypeReferenceDirective) string {
	if r == nil {
		return "nil"
	}
	if !r.IsResolved() {
		return fmt.Sprintf("- diags=%d", len(r.ResolutionDiagnostics))
	}
	return fmt.Sprintf("%s path=%s orig=%s primary=%s external=%s pkg=%s diags=%d",
		escape(r.ResolvedFileName.AsString()), escape(string(r.ResolvedPath)), escape(r.OriginalPath.AsString()),
		boolText(r.Primary), boolText(r.IsExternalLibraryImport), escape(r.PackageId.String()),
		len(r.ResolutionDiagnostics))
}

func diagnosticText(d *ast.Diagnostic) string {
	file := "-"
	if d.File() != nil {
		file = d.File().FileName().AsString()
	}
	return fmt.Sprintf("%d %s %d %d %s", d.Code(), escape(file), d.Pos(), d.End(), escape(d.String()))
}

func printChain(out *bufio.Writer, chain []*ast.Diagnostic, depth int) {
	for _, c := range chain {
		fmt.Fprintf(out, "  chain%d %d %s\n", depth, c.Code(), escape(c.String()))
		printChain(out, c.MessageChain(), depth+1)
	}
}

func printDiagnostic(out *bufio.Writer, prefix string, d *ast.Diagnostic) {
	fmt.Fprintf(out, "%s%s\n", prefix, diagnosticText(d))
	printChain(out, d.MessageChain(), 1)
	for _, related := range d.RelatedInformation() {
		fmt.Fprintf(out, "  related %s\n", diagnosticText(related))
		printChain(out, related.MessageChain(), 1)
	}
}

func sortedKeys[V any](m map[tspath.PathKey]V) []tspath.PathKey {
	keys := make([]tspath.PathKey, 0, len(m))
	for k := range m {
		keys = append(keys, k)
	}
	slices.Sort(keys)
	return keys
}

func sortedCacheKeys[V any](m module.ModeAwareCache[V]) []module.ModeAwareCacheKey {
	keys := make([]module.ModeAwareCacheKey, 0, len(m))
	for k := range m {
		keys = append(keys, k)
	}
	slices.SortFunc(keys, func(a, b module.ModeAwareCacheKey) int {
		return cmp.Or(strings.Compare(a.Name, b.Name), cmp.Compare(a.Mode, b.Mode))
	})
	return keys
}

// program follows execute/tsc.go's tscCompilation for `-p <config> --listFilesOnly` up to the program.
func program(out *bufio.Writer, config string) {
	fs := bundled.WrapFS(osvfs.FS())
	currentDirectory := tspath.RootedDirectoryPathFromAbsolute(filepath.Dir(config))
	commandLine := tsoptions.ParseCommandLine([]string{"-p", config, "--listFilesOnly"}, fs, currentDirectory)
	var commandLineRaw *collections.OrderedMap[string, any]
	if raw, ok := commandLine.Raw.(*collections.OrderedMap[string, any]); ok {
		wrapped := &collections.OrderedMap[string, any]{}
		wrapped.Set("compilerOptions", raw)
		commandLineRaw = wrapped
	}
	configFileName := tspath.RootedFilePathFromPath(commandLine.CompilerOptions().Project)
	path := fs.CaseSensitivity().PathKey(tspath.RootedPath(configFileName))
	extendedConfigCache := &tsc.ExtendedConfigCache{}
	configParseResult, errors := tsoptions.GetParsedCommandLineOfConfigFilePath(configFileName, path,
		commandLine.CompilerOptions(), commandLineRaw, tsoptions.NewDefaultParseConfigHost(fs), extendedConfigCache)
	if len(errors) != 0 {
		for _, e := range errors {
			fmt.Fprintf(out, "= config-error %d\n", e.Code())
		}
		return
	}
	var traces []string
	trace := func(msg *diagnostics.Message, args ...any) {
		traces = append(traces, msg.Localize(locale.Default, args...))
	}
	host := compiler.NewCachedFSCompilerHost(fs, bundled.LibPath(), extendedConfigCache, trace, nil)
	// Which resolution first finds a package.json, and so which trace says it was cached, depends on the order the
	// parse tasks run; a traced program is built on one thread, which runs them in a fixed order.
	singleThreaded := core.TSUnknown
	if configParseResult.CompilerOptions().TraceResolution.IsTrue() {
		singleThreaded = core.TSTrue
	}
	p, err := compiler.NewProgram(context.Background(), compiler.ProgramOptions{
		ProgramConfig: compiler.ProgramConfig{Config: configParseResult, SingleThreaded: singleThreaded},
		ProgramHosts:  compiler.ProgramHosts{Host: host},
	})
	if err != nil {
		fail(err)
	}
	for _, file := range p.GetSourceFiles() {
		fmt.Fprintf(out, "file %s\n", escape(file.FileName().AsString()))
	}
	for _, file := range p.GetSourceFiles() {
		meta := p.GetSourceFileMetaData(file.PathKey())
		fmt.Fprintf(out, "meta %s %d %s %s\n", escape(string(file.PathKey())), meta.ImpliedNodeFormat,
			escape(meta.PackageJsonType), escape(meta.PackageJsonDirectory.AsString()))
	}
	resolvedModules := p.GetResolvedModules()
	for _, file := range sortedKeys(resolvedModules) {
		cache := resolvedModules[file]
		for _, key := range sortedCacheKeys(cache) {
			fmt.Fprintf(out, "module %s %s %d %s\n", escape(string(file)), escape(key.Name), key.Mode,
				printModule(cache[key]))
		}
	}
	typeRefs := p.GetResolvedTypeReferenceDirectives()
	for _, file := range sortedKeys(typeRefs) {
		cache := typeRefs[file]
		for _, key := range sortedCacheKeys(cache) {
			fmt.Fprintf(out, "typeref %s %s %d %s\n", escape(string(file)), escape(key.Name), key.Mode,
				printTypeRef(cache[key]))
		}
	}
	for _, d := range p.GetSyntacticDiagnostics(context.Background(), nil) {
		file := "-"
		if d.File() != nil {
			file = d.File().FileName().AsString()
		}
		fmt.Fprintf(out, "syntactic %d %s %d %d\n", d.Code(), escape(file), d.Pos(), d.End())
	}
	for _, d := range p.GetProgramDiagnostics() {
		printDiagnostic(out, "program ", d)
	}
	var explained strings.Builder
	p.ExplainFiles(context.Background(), &explained, locale.Default, currentDirectory)
	for line := range strings.Lines(explained.String()) {
		fmt.Fprintf(out, "explain %s\n", escape(strings.TrimSuffix(line, "\n")))
	}
	for _, t := range traces {
		fmt.Fprintf(out, "trace %s\n", escape(t))
	}
	// One importer per project keeps large project dumps linear in the file count.
	for _, from := range p.GetSourceFiles() {
		if from.IsDeclarationFile || p.IsSourceFileFromExternalLibrary(from) {
			continue
		}
		prefs := modulespecifiers.UserPreferences{ImportModuleSpecifierPreference: modulespecifiers.ImportModuleSpecifierPreferenceProjectRelative}
		if p.GetDefaultResolutionModeForFile(from) == core.ResolutionModeESM {
			prefs.ImportModuleSpecifierEnding = modulespecifiers.ImportModuleSpecifierEndingPreferenceJs
		}
		for _, to := range p.GetSourceFiles() {
			if from == to || p.IsSourceFileDefaultLibrary(to.PathKey()) {
				continue
			}
			names, kind := modulespecifiers.GetModuleSpecifiersForFileWithInfo(from, p.GetSourceOfProjectReferenceIfOutputIncluded(to), p.Options(), p, prefs, modulespecifiers.ModuleSpecifierOptions{}, false)
			fmt.Fprintf(out, "specifiers %s %s %d", escape(from.FileName().AsString()), escape(to.FileName().AsString()), kind)
			for _, name := range names {
				fmt.Fprintf(out, " %s", escape(name.AsString()))
			}
			fmt.Fprintln(out)
		}
		break
	}

}

var referencesRegex = regexp.MustCompile(`reference\spath`)

// optionValue converts a test's option directive to its tsconfig.json name and value, or false when the directive is
// not a compiler option. A directive listing several values for a non-list option names test variations; the first is
// used.
func optionValue(name string, value string) (string, any, bool) {
	option := tsoptions.CommandLineCompilerOptionsMap.Get(name)
	if option == nil {
		return "", nil, false
	}
	name = option.Name
	first := strings.TrimSpace(strings.Split(value, ",")[0])
	switch option.Kind {
	case tsoptions.CommandLineOptionTypeBoolean:
		return name, strings.ToLower(first) == "true", true
	case tsoptions.CommandLineOptionTypeNumber:
		var n float64
		if _, err := fmt.Sscan(first, &n); err != nil {
			return "", nil, false
		}
		return name, n, true
	case tsoptions.CommandLineOptionTypeList, tsoptions.CommandLineOptionTypeListOrElement:
		var items []string
		for item := range strings.SplitSeq(value, ",") {
			if item = strings.TrimSpace(item); item != "" {
				items = append(items, item)
			}
		}
		if items == nil {
			items = []string{}
		}
		return name, items, true
	case tsoptions.CommandLineOptionTypeObject:
		var object any
		if err := json.Unmarshal([]byte(value), &object); err != nil {
			return "", nil, false
		}
		return name, object, true
	default:
		return name, first, true
	}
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
		units, symlinks, _, globalOptions, err := testrunner.ParseTestFilesAndSymlinks(string(code),
			filepath.Base(testFile),
			func(name string, content string, _ map[string]string) (unit, error) { return unit{name, content}, nil })
		if err != nil {
			continue
		}
		dir, err := filepath.Abs(filepath.Join(outDir, fmt.Sprint(i)))
		if err != nil {
			fail(err)
		}
		// inside returns name's path under dir, or false for a name that would leave it.
		inside := func(name string) (string, bool) {
			name = strings.TrimLeft(filepath.ToSlash(name), "/")
			if name == "" || strings.Contains(name, "..") || strings.Contains(name, ":") {
				return "", false
			}
			return filepath.Join(dir, name), true
		}
		var configs, paths []string
		for _, u := range units {
			path, ok := inside(u.name)
			if !ok {
				continue
			}
			if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
				fail(err)
			}
			if err := os.WriteFile(path, []byte(u.content), 0o644); err != nil {
				fail(err)
			}
			base := strings.ToLower(filepath.Base(u.name))
			if base == "tsconfig.json" || base == "jsconfig.json" {
				configs = append(configs, path)
			}
			paths = append(paths, path)
		}
		for link, target := range symlinks {
			linkPath, ok1 := inside(link)
			targetPath, ok2 := inside(target)
			if !ok1 || !ok2 {
				continue
			}
			if err := os.MkdirAll(filepath.Dir(linkPath), 0o755); err != nil {
				fail(err)
			}
			_ = os.Symlink(targetPath, linkPath)
		}
		if len(configs) > 0 {
			for _, config := range configs {
				fmt.Fprintln(out, config)
			}
			continue
		}
		if len(units) == 0 || len(paths) != len(units) {
			continue
		}
		// The roots the compiler test runner picks (compiler_runner.go): only the last unit when the test says
		// @noImplicitReferences or that unit uses require or a reference path, else every unit.
		roots := paths
		last := units[len(units)-1].content
		if globalOptions["noimplicitreferences"] != "" || strings.Contains(last, "require(") ||
			referencesRegex.MatchString(last) {
			roots = paths[len(paths)-1:]
		}
		compilerOptions := map[string]any{}
		for name, value := range globalOptions {
			if optionName, v, ok := optionValue(name, value); ok {
				compilerOptions[optionName] = v
			}
		}
		config, err := json.MarshalIndent(map[string]any{"compilerOptions": compilerOptions, "files": roots}, "", "  ")
		if err != nil {
			fail(err)
		}
		configPath := filepath.Join(dir, "tsconfig.tspp.json")
		if err := os.WriteFile(configPath, config, 0o644); err != nil {
			fail(err)
		}
		fmt.Fprintln(out, configPath)
	}
}

func dump(listFile string) {
	list, err := os.ReadFile(listFile)
	if err != nil {
		fail(err)
	}
	out := bufio.NewWriter(os.Stdout)
	defer out.Flush()
	for line := range strings.Lines(string(list)) {
		config := strings.TrimRight(line, "\n")
		if config == "" {
			continue
		}
		fmt.Fprintf(out, "# %s\n", config)
		program(out, config)
	}
}

func main() {
	if len(os.Args) == 4 && os.Args[1] == "split" {
		split(os.Args[2], os.Args[3])
		return
	}
	if len(os.Args) == 3 && os.Args[1] == "dump" {
		dump(os.Args[2])
		return
	}
	fmt.Fprintln(os.Stderr, "usage: tspp-oracle-program split <test-list> <outdir> | dump <config-list>")
	os.Exit(2)
}

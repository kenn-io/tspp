// Command tspp-oracle-config prints tsgo's result of `tsc -p <config> --showConfig` in the format tspp-dump config
// prints. scripts/ts-ref.sh go-build config builds it inside ts-ref/ (it imports tsgo's internal packages).
//
// Usage:
//
//	tspp-oracle-config split <test-list> <outdir>  write the units of each listed compiler test that has a
//	                                               tsconfig.json or jsconfig.json under outdir/<n>/, keeping the
//	                                               units' paths, and print the path of each config unit
//	tspp-oracle-config dump <config-list>          run tsc's --showConfig flow on each listed config (absolute
//	                                               paths) and print the result
//
// The dump of a config starts with "# <path>". Each diagnostic tsc would report prints as
// "= diag <code> <file> <pos> <end> <message>" ("-" for no file), each of its related diagnostics as "= diag> ...".
// When tsc would print the configuration instead, the JSON follows as tsc writes it, then a newline.
package main

import (
	"bufio"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/microsoft/TypeScript/tsc/internal/ast"
	"github.com/microsoft/TypeScript/tsc/internal/collections"
	"github.com/microsoft/TypeScript/tsc/internal/diagnostics"
	"github.com/microsoft/TypeScript/tsc/internal/execute/tsc"
	"github.com/microsoft/TypeScript/tsc/internal/json"
	"github.com/microsoft/TypeScript/tsc/internal/testrunner"
	"github.com/microsoft/TypeScript/tsc/internal/tsoptions"
	"github.com/microsoft/TypeScript/tsc/internal/tspath"
	"github.com/microsoft/TypeScript/tsc/internal/vfs"
	"github.com/microsoft/TypeScript/tsc/internal/vfs/cachedvfs"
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
	return b.String()
}

func fail(err error) {
	fmt.Fprintln(os.Stderr, "tspp-oracle-config:", err)
	os.Exit(1)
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
		units, _, _, _, err := testrunner.ParseTestFilesAndSymlinks(string(code), filepath.Base(testFile),
			func(name string, content string, _ map[string]string) (unit, error) { return unit{name, content}, nil })
		if err != nil {
			fail(err)
		}
		isConfig := func(name string) bool {
			base := strings.ToLower(filepath.Base(name))
			return base == "tsconfig.json" || base == "jsconfig.json"
		}
		hasConfig := false
		for _, u := range units {
			hasConfig = hasConfig || isConfig(u.name)
		}
		if !hasConfig {
			continue
		}
		dir := filepath.Join(outDir, strconv.Itoa(i))
		var configs []string
		for _, u := range units {
			name := strings.TrimLeft(filepath.ToSlash(u.name), "/")
			if name == "" || strings.Contains(name, "..") || strings.Contains(name, ":") {
				continue // keep every unit inside its test's directory
			}
			path, err := filepath.Abs(filepath.Join(dir, name))
			if err != nil {
				fail(err)
			}
			if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
				fail(err)
			}
			if err := os.WriteFile(path, []byte(u.content), 0o644); err != nil {
				fail(err)
			}
			if isConfig(u.name) {
				configs = append(configs, path)
			}
		}
		for _, config := range configs {
			fmt.Fprintln(out, config)
		}
	}
}

func printDiagnostics(out *bufio.Writer, diags []*ast.Diagnostic) {
	one := func(prefix string, d *ast.Diagnostic) {
		file := "-"
		if d.File() != nil {
			file = d.File().FileName().AsString()
		}
		fmt.Fprintf(out, "= %s %d %s %d %d %s\n", prefix, d.Code(), escape(file), d.Pos(), d.End(), escape(d.String()))
	}
	for _, d := range diags {
		one("diag", d)
		for _, related := range d.RelatedInformation() {
			one("diag>", related)
		}
	}
}

// showConfig follows execute/tsc.go's tscCompilation for `-p <config> --showConfig` up to the configuration's output.
func showConfig(out *bufio.Writer, fs vfs.FS, config string) {
	currentDirectory := tspath.RootedDirectoryPathFromAbsolute(filepath.Dir(config))
	commandLine := tsoptions.ParseCommandLine([]string{"-p", config, "--showConfig"}, fs, currentDirectory)
	if len(commandLine.Errors) > 0 {
		printDiagnostics(out, commandLine.Errors)
		return
	}
	var configFileName tspath.RootedFilePath
	fileOrDirectory := commandLine.CompilerOptions().Project
	directory := tspath.RootedDirectoryPathFromPath(fileOrDirectory)
	if fs.DirectoryExists(directory) {
		configFileName = directory.ResolveFile("tsconfig.json")
		if !fs.FileExists(configFileName) {
			printDiagnostics(out, []*ast.Diagnostic{ast.NewCompilerDiagnostic(diagnostics.Cannot_find_a_tsconfig_json_file_at_the_current_directory_Colon_0, configFileName)})
			return
		}
	} else {
		configFileName = tspath.RootedFilePathFromPath(fileOrDirectory)
		if !fs.FileExists(configFileName) {
			printDiagnostics(out, []*ast.Diagnostic{ast.NewCompilerDiagnostic(diagnostics.The_specified_path_does_not_exist_Colon_0, fileOrDirectory)})
			return
		}
	}
	var commandLineRaw *collections.OrderedMap[string, any]
	if raw, ok := commandLine.Raw.(*collections.OrderedMap[string, any]); ok {
		wrapped := &collections.OrderedMap[string, any]{}
		wrapped.Set("compilerOptions", raw)
		commandLineRaw = wrapped
	}
	path := fs.CaseSensitivity().PathKey(tspath.RootedPath(configFileName))
	configParseResult, errors := tsoptions.GetParsedCommandLineOfConfigFilePath(configFileName, path,
		commandLine.CompilerOptions(), commandLineRaw, tsoptions.NewDefaultParseConfigHost(fs), &tsc.ExtendedConfigCache{})
	if len(errors) != 0 {
		printDiagnostics(out, errors)
		return
	}
	if len(configParseResult.Errors) != 0 {
		printDiagnostics(out, configParseResult.Errors)
		return
	}
	tsConfig := tsoptions.ConvertToTSConfig(configParseResult, configFileName)
	_ = json.MarshalIndentWrite(out, tsConfig, "", "    ")
	fmt.Fprintln(out)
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
		// A fresh file system per config, as each tsc run has.
		fs := cachedvfs.From(osvfs.FS())
		fmt.Fprintf(out, "# %s\n", config)
		showConfig(out, fs, config)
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
	fmt.Fprintln(os.Stderr, "usage: tspp-oracle-config split <test-list> <outdir> | dump <config-list>")
	os.Exit(2)
}

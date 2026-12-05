// Command tspp-oracle-scan prints tsgo's scanner output for each file, in the format tspp-dump tokens prints.
// scripts/ts-ref.sh go-build scan builds it inside ts-ref/ (it imports tsgo's internal packages).
//
// Usage: tspp-oracle-scan [--trivia] [--rescan] [--entry=scan|jsx|jsdoc|jsdoc-text] <file>...
//
// For each file: "# <path>", then per token "<Kind> <fullStart> <start> <end> <flags-hex> <value>", and per scan
// error "! <code> <start> <length> <message>". With --rescan, after each '/', '/=', '}' and '>' token the scanner
// also rescans it as a regular expression (with errors), template continuation, or compound '>' token, prints the
// result prefixed with "R ", and rewinds. --entry picks the scanning function called in the loop: Scan (default),
// ScanJsxToken, ScanJSDocToken or ScanJSDocCommentTextToken(false), so the oracle also covers the JSX and JSDoc
// scanners over arbitrary text.
package main

import (
	"fmt"
	"os"
	"strings"

	"github.com/microsoft/TypeScript/tsc/internal/ast"
	"github.com/microsoft/TypeScript/tsc/internal/core"
	"github.com/microsoft/TypeScript/tsc/internal/diagnostics"
	"github.com/microsoft/TypeScript/tsc/internal/scanner"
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

func main() {
	trivia := false
	rescan := false
	entry := "scan"
	var files []string
	for _, arg := range os.Args[1:] {
		switch arg {
		case "--trivia":
			trivia = true
		case "--rescan":
			rescan = true
		case "--entry=scan", "--entry=jsx", "--entry=jsdoc", "--entry=jsdoc-text":
			entry = strings.TrimPrefix(arg, "--entry=")
		default:
			files = append(files, arg)
		}
	}
	out := os.Stdout
	for _, file := range files {
		data, err := os.ReadFile(file)
		if err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
		fmt.Fprintf(out, "# %s\n", file)
		s := scanner.NewScanner()
		s.SetText(string(data))
		s.SetSkipTrivia(!trivia)
		if strings.HasSuffix(file, ".tsx") || strings.HasSuffix(file, ".jsx") {
			s.SetLanguageVariant(core.LanguageVariantJSX)
		}
		s.SetOnError(func(m *diagnostics.Message, start, length int, args ...any) {
			text := diagnostics.Format(m.String(), diagnostics.StringifyArgs(args))
			fmt.Fprintf(out, "! %d %d %d %s\n", m.Code(), start, length, escape(text))
		})
		print := func(prefix string) {
			fmt.Fprintf(out, "%s%s %d %d %d %x %s\n", prefix, s.Token().String(), s.TokenFullStart(), s.TokenStart(),
				s.TokenEnd(), int32(s.TokenFlags()), escape(s.TokenValue()))
		}
		for {
			var kind ast.Kind
			switch entry {
			case "jsx":
				kind = s.ScanJsxToken()
			case "jsdoc":
				kind = s.ScanJSDocToken()
			case "jsdoc-text":
				kind = s.ScanJSDocCommentTextToken(false)
			default:
				kind = s.Scan()
			}
			print("")
			if rescan {
				switch kind {
				case ast.KindSlashToken, ast.KindSlashEqualsToken:
					state := s.Mark()
					s.ReScanSlashToken(true)
					print("R ")
					s.Rewind(state)
				case ast.KindCloseBraceToken:
					state := s.Mark()
					s.ReScanTemplateToken(false)
					print("R ")
					s.Rewind(state)
				case ast.KindGreaterThanToken:
					state := s.Mark()
					s.ReScanGreaterThanToken()
					print("R ")
					s.Rewind(state)
				}
			}
			if kind == ast.KindEndOfFile {
				break
			}
		}
		for _, d := range s.CommentDirectives() {
			fmt.Fprintf(out, "D %d %d %d\n", d.Loc.Pos(), d.Loc.End(), int32(d.Kind))
		}
	}
}

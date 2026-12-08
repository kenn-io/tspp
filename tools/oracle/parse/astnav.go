package main

import (
	"bufio"
	"fmt"

	"github.com/microsoft/TypeScript/tsc/internal/ast"
	"github.com/microsoft/TypeScript/tsc/internal/astnav"
)

// astnavLookups prints, for every byte position of file and its end, the token that each astnav lookup finds there:
// "<pos> <touching property name> | <touching token> | <token at position> | <preceding token>", each as
// describe prints it. A lookup that panics prints "panic".
func astnavLookups(out *bufio.Writer, file *ast.SourceFile) {
	lookups := []func(*ast.SourceFile, int) *ast.Node{
		astnav.GetTouchingPropertyName,
		astnav.GetTouchingToken,
		astnav.GetTokenAtPosition,
		astnav.FindPrecedingToken,
	}
	for pos := 0; pos <= len(file.Text()); pos++ {
		fmt.Fprintf(out, "%d", pos)
		for i, lookup := range lookups {
			if i == 0 {
				out.WriteString(" ")
			} else {
				out.WriteString(" | ")
			}
			out.WriteString(tryDescribe(func() *ast.Node { return lookup(file, pos) }))
		}
		out.WriteByte('\n')
	}
}

func tryDescribe(lookup func() *ast.Node) (result string) {
	defer func() {
		if recover() != nil {
			result = "panic"
		}
	}()
	return describe(lookup())
}

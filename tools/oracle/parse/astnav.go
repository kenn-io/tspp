package main

import (
	"bufio"
	"fmt"

	"github.com/microsoft/TypeScript/tsc/internal/ast"
	"github.com/microsoft/TypeScript/tsc/internal/astnav"
)

// astnavLookups prints, for byte positions of file and its end, the token that each astnav lookup finds there:
// "<pos> <touching property name> | <touching token> | <token at position> | <preceding token>", each as
// describe prints it. A lookup that panics prints "panic". Files up to 4096 bytes get every position; larger ones
// every stride-th position (astnavStride) and their end, since a lookup costs as much as the tree is deep and
// stress tests nest thousands deep.
func astnavLookups(out *bufio.Writer, file *ast.SourceFile) {
	lookups := []func(*ast.SourceFile, int) *ast.Node{
		astnav.GetTouchingPropertyName,
		astnav.GetTouchingToken,
		astnav.GetTokenAtPosition,
		astnav.FindPrecedingToken,
	}
	end := len(file.Text())
	stride := astnavStride(end)
	for pos := 0; pos <= end; pos++ {
		if pos%stride != 0 && pos != end {
			continue
		}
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

// astnavStride is 1 for files up to 4096 bytes and keeps about 2048 positions in larger ones.
func astnavStride(length int) int {
	if length <= 4096 {
		return 1
	}
	return length / 2048
}

func tryDescribe(lookup func() *ast.Node) (result string) {
	defer func() {
		if recover() != nil {
			result = "panic"
		}
	}()
	return describe(lookup())
}

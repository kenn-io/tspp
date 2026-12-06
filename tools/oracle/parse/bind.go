package main

import (
	"fmt"
	"strings"

	"github.com/microsoft/TypeScript/tsc/internal/ast"
)

// binderState numbers symbols and flow nodes in the order the dump first reaches them, so both dumpers print the
// same numbers, and queues them so each is printed once after the tree.
type binderState struct {
	symbols     map[*ast.Symbol]int
	symbolQueue []*ast.Symbol
	flows       map[*ast.FlowNode]int
	flowQueue   []*ast.FlowNode
}

func newBinderState() *binderState {
	return &binderState{symbols: map[*ast.Symbol]int{}, flows: map[*ast.FlowNode]int{}}
}

func (b *binderState) symbolRef(s *ast.Symbol) string {
	if s == nil {
		return "-"
	}
	id, ok := b.symbols[s]
	if !ok {
		id = len(b.symbols) + 1
		b.symbols[s] = id
		b.symbolQueue = append(b.symbolQueue, s)
	}
	return fmt.Sprintf("#%d", id)
}

func (b *binderState) flowRef(f *ast.FlowNode) string {
	if f == nil {
		return "-"
	}
	id, ok := b.flows[f]
	if !ok {
		id = len(b.flows) + 1
		b.flows[f] = id
		b.flowQueue = append(b.flowQueue, f)
	}
	return fmt.Sprintf("@%d", id)
}

// tableRef prints a table's keys (which can differ from the symbols' names) and symbols in insertion order.
func (b *binderState) tableRef(t ast.SymbolTable) string {
	if t == nil {
		return "-"
	}
	var sb strings.Builder
	sb.WriteString("{")
	for i := range t.Len() {
		if i > 0 {
			sb.WriteString(" ")
		}
		fmt.Fprintf(&sb, "%s:%s", escape(t.KeyAt(i)), b.symbolRef(t.SymbolAt(i)))
	}
	sb.WriteString("}")
	return sb.String()
}

func (d *dumper) binderFields(n *ast.Node) {
	b := d.binder
	if data := n.DeclarationData(); data != nil && data.Symbol != nil {
		d.line("$ symbol %s", b.symbolRef(data.Symbol))
	}
	if data := n.ExportableData(); data != nil && data.LocalSymbol != nil {
		d.line("$ localSymbol %s", b.symbolRef(data.LocalSymbol))
	}
	if data := n.LocalsContainerData(); data != nil {
		if data.Locals != nil {
			d.line("$ locals %s", b.tableRef(data.Locals))
		}
		if data.NextContainer != nil {
			d.line("$ nextContainer %s", describe(data.NextContainer))
		}
	}
	if data := n.FlowNodeData(); data != nil && data.FlowNode != nil {
		d.line("$ flowNode %s", b.flowRef(data.FlowNode))
	}
	if data := n.BodyData(); data != nil && data.EndFlowNode != nil {
		d.line("$ endFlowNode %s", b.flowRef(data.EndFlowNode))
	}
	var returnFlowNode *ast.FlowNode
	switch n.Kind {
	case ast.KindConstructor:
		returnFlowNode = n.AsConstructorDeclaration().ReturnFlowNode
	case ast.KindFunctionDeclaration:
		returnFlowNode = n.AsFunctionDeclaration().ReturnFlowNode
	case ast.KindFunctionExpression:
		returnFlowNode = n.AsFunctionExpression().ReturnFlowNode
	case ast.KindClassStaticBlockDeclaration:
		returnFlowNode = n.AsClassStaticBlockDeclaration().ReturnFlowNode
	}
	if returnFlowNode != nil {
		d.line("$ returnFlowNode %s", b.flowRef(returnFlowNode))
	}
	if data := n.CaseOrDefaultClauseData(); data != nil && data.FallthroughFlowNode != nil {
		d.line("$ fallthroughFlowNode %s", b.flowRef(data.FallthroughFlowNode))
	}
}

// flowNodeTarget describes a flow node's node; the binder's synthetic nodes (unexported kinds) print their data.
func flowNodeTarget(b *binderState, n *ast.Node) string {
	switch n.Kind.String() {
	case "kindFlowSwitchClauseData":
		data := n.AsFlowSwitchClauseData()
		return fmt.Sprintf("switch(%s %d %d)", describe(data.SwitchStatement), data.ClauseStart, data.ClauseEnd)
	case "kindFlowReduceLabelData":
		data := n.AsFlowReduceLabelData()
		var antecedents []string
		for list := data.Antecedents; list != nil; list = list.Next {
			antecedents = append(antecedents, b.flowRef(list.Flow))
		}
		return fmt.Sprintf("reduce(%s [%s])", b.flowRef(data.Target), strings.Join(antecedents, " "))
	}
	return describe(n)
}

func (d *dumper) binderResults(f *ast.SourceFile) {
	b := d.binder
	d.line("= bound symbols %d globalExports %s", f.SymbolCount, b.tableRef(f.GlobalExports))
	for _, p := range f.PatternAmbientModules {
		d.line("= pattern %s %d %s", escape(p.Pattern.Text), p.Pattern.StarIndex, b.symbolRef(p.Symbol))
	}
	d.diagnostics("binddiag", f.BindDiagnostics())
	for len(b.symbolQueue) > 0 || len(b.flowQueue) > 0 {
		for len(b.symbolQueue) > 0 {
			s := b.symbolQueue[0]
			b.symbolQueue = b.symbolQueue[1:]
			decls := make([]string, 0, len(s.Declarations()))
			for _, decl := range s.Declarations() {
				decls = append(decls, describe(decl))
			}
			d.line("= symbol %s %x %x %s parent=%s value=%s export=%s decls=[%s] members=%s exports=%s",
				b.symbolRef(s), uint32(s.Flags()), uint32(s.CheckFlags()), escape(s.Name()), b.symbolRef(s.Parent()),
				describe(s.ValueDeclaration()), b.symbolRef(s.ExportSymbol()), strings.Join(decls, "; "),
				b.tableRef(s.Members()), b.tableRef(s.Exports()))
		}
		for len(b.flowQueue) > 0 {
			fl := b.flowQueue[0]
			b.flowQueue = b.flowQueue[1:]
			var antecedents []string
			for list := fl.Antecedents; list != nil; list = list.Next {
				antecedents = append(antecedents, b.flowRef(list.Flow))
			}
			target := "-"
			if fl.Node != nil {
				target = flowNodeTarget(b, fl.Node)
			}
			d.line("= flow %s %x %s antecedent=%s antecedents=[%s]", b.flowRef(fl), uint32(fl.Flags), target,
				b.flowRef(fl.Antecedent), strings.Join(antecedents, " "))
		}
	}
}

// goo0_types prints what go/types decides about a Go source file, in the dump
// format of `stage1 types FILE` (stage1/main.goo). It is the reference the
// Goo-0 type checker is measured against: every Goo-0 program is a Go
// program, so go/types is a correct checker for it that shares no code with
// stage 1 or with the C compiler.
//
// The files given are one package, checked together. One line per fact, the
// files in the order given and each in source order (an identifier's facts
// before those of the expression it starts), each line starting FILE:LINE:COL:
//
//	POS def NAME KIND TYPE [= VALUE]  a declared name: var, const (with its
//	                                  exact value), func, type or field
//	POS use NAME -> KIND WHERE        a name's object: WHERE is the object's
//	                                  FILE:LINE:COL, or universe, or os
//	POS expr KIND MODE TYPE [= VALUE] an expression's type (KIND is go/ast's),
//	                                  with MODE one of type, builtin, void,
//	                                  const, nil, var (addressable) or value,
//	                                  and a constant's exact value
//
// An untyped constant expression records the type go/types finally gives it:
// `i := 0` records 0 as int, and `if i < n` leaves i < n untyped bool. Types
// are printed as go/types spells them, unqualified (Node, not main.Node), and
// a multi-value call's type is its tuple, (int, bool).
//
// One go/types artifact is left out: an implicitly repeated const spec
// (`b` after `a = iota`) shares its expression with the spec it repeats, and
// go/types records that expression's value once, for the last repetition. So
// an expression inside a const declaration prints no value; each constant's
// own value is on its def line.
//
// Usage: go run tools/goo0_types.go FILE... Exit 1 on a parse or type error,
// printing each error as FILE:LINE:COL: MESSAGE on stderr.
package main

import (
	"bufio"
	"fmt"
	"go/ast"
	"go/importer"
	"go/parser"
	"go/token"
	"go/types"
	"os"
	"sort"
)

func main() {
	if len(os.Args) < 2 {
		fmt.Fprintln(os.Stderr, "usage: goo0_types FILE...")
		os.Exit(2)
	}
	fset := token.NewFileSet()
	var files []*ast.File
	for _, name := range os.Args[1:] {
		f, err := parser.ParseFile(fset, name, nil, parser.SkipObjectResolution)
		if err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
		files = append(files, f)
	}
	failed := false
	conf := types.Config{
		Importer: importer.Default(),
		Error: func(err error) {
			te := err.(types.Error)
			p := fset.Position(te.Pos)
			fmt.Fprintf(os.Stderr, "%s:%d:%d: %s\n", p.Filename, p.Line, p.Column, te.Msg)
			failed = true
		},
	}
	info := &types.Info{
		Types: map[ast.Expr]types.TypeAndValue{},
		Defs:  map[*ast.Ident]types.Object{},
		Uses:  map[*ast.Ident]types.Object{},
	}
	pkg, _ := conf.Check("main", fset, files, info)
	if failed {
		os.Exit(1)
	}

	qual := types.RelativeTo(pkg)
	pos := func(p token.Pos) string {
		ps := fset.Position(p)
		return fmt.Sprintf("%s:%d:%d", ps.Filename, ps.Line, ps.Column)
	}
	where := func(obj types.Object) string {
		switch {
		case obj.Pkg() == nil:
			return "universe"
		case obj.Pkg() != pkg:
			return obj.Pkg().Name()
		case !obj.Pos().IsValid():
			return "-"
		}
		return pos(obj.Pos())
	}
	kind := func(obj types.Object) string {
		switch o := obj.(type) {
		case *types.Var:
			if o.IsField() {
				return "field"
			}
			return "var"
		case *types.Const:
			return "const"
		case *types.TypeName:
			return "type"
		case *types.Func:
			return "func"
		case *types.Builtin:
			return "builtin"
		case *types.PkgName:
			return "package"
		case *types.Nil:
			return "nil"
		}
		return fmt.Sprintf("%T", obj)
	}

	// Facts are keyed by position and printed in source order. At one
	// position an outer expression starts with its first operand, so the
	// innermost node (the identifier) prints first: shorter extent first.
	type fact struct {
		at, end token.Pos
		line    string
	}
	var facts []fact
	add := func(n ast.Node, line string) {
		facts = append(facts, fact{n.Pos(), n.End(), pos(n.Pos()) + " " + line})
	}
	// The extent of each const declaration, whose expressions print no value.
	var constDecls [][2]token.Pos
	inConst := func(n ast.Node) bool {
		for _, d := range constDecls {
			if n.Pos() >= d[0] && n.End() <= d[1] {
				return true
			}
		}
		return false
	}
	visit := func(n ast.Node) bool {
		if g, ok := n.(*ast.GenDecl); ok && g.Tok == token.CONST {
			constDecls = append(constDecls, [2]token.Pos{g.Pos(), g.End()})
		}
		if id, ok := n.(*ast.Ident); ok {
			if obj := info.Defs[id]; obj != nil {
				line := fmt.Sprintf("def %s %s %s", id.Name, kind(obj), types.TypeString(obj.Type(), qual))
				if c, ok := obj.(*types.Const); ok {
					line += " = " + c.Val().ExactString()
				}
				add(id, line)
			} else if obj := info.Uses[id]; obj != nil {
				add(id, fmt.Sprintf("use %s -> %s %s", id.Name, kind(obj), where(obj)))
			}
		}
		e, ok := n.(ast.Expr)
		if !ok {
			return true
		}
		tv, ok := info.Types[e]
		if !ok {
			return true
		}
		mode := "value"
		switch {
		case tv.IsType():
			mode = "type"
		case tv.IsBuiltin():
			mode = "builtin"
		case tv.IsVoid():
			mode = "void"
		case tv.Value != nil:
			mode = "const"
		case tv.IsNil():
			mode = "nil"
		case tv.Addressable():
			mode = "var"
		}
		line := fmt.Sprintf("expr %s %s %s", fmt.Sprintf("%T", e)[5:], mode, types.TypeString(tv.Type, qual))
		if tv.Value != nil && !inConst(e) {
			line += " = " + tv.Value.ExactString()
		}
		add(e, line)
		return true
	}
	for _, f := range files {
		ast.Inspect(f, visit)
	}
	// Stable, so two facts of one node (an identifier's use and its type)
	// keep the order they were added in.
	sort.SliceStable(facts, func(i, j int) bool {
		if facts[i].at != facts[j].at {
			return facts[i].at < facts[j].at
		}
		return facts[i].end < facts[j].end
	})
	w := bufio.NewWriter(os.Stdout)
	for _, fc := range facts {
		fmt.Fprintln(w, fc.line)
	}
	if err := w.Flush(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

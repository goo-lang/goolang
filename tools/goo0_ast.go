// goo0_ast prints a Go source file's syntax tree as go/parser builds it, in
// the dump format of `stage1 ast FILE` (stage1/main.goo). It is the reference
// the Goo-0 parser is measured against: every Goo-0 program is a Go program,
// so go/parser is a correct parser for it that shares no code with stage 1 or
// with the C compiler.
//
// One node per line, children indented two spaces under their parent:
//
//	ROLE: KIND LINE:COL [ATTR]
//
// ROLE names the child's slot in its parent (x, lhs, body, ...); a list slot
// repeats its role once per element and prints nothing when empty. An absent
// optional child prints `ROLE: -`. LINE:COL is go/ast's node.Pos(). A
// FieldList prints no position: go/ast gives it its opening parenthesis when
// it has one and its first field when it has none, which says nothing about
// the program. ATTR is the identifier, the literal kind and its source text,
// or the operator, keyword or token.
//
// Only the node types a Goo-0 program can contain are printed. Any other node
// is an error, so a file outside Goo-0 can never yield a golden.
//
// Usage: go run tools/goo0_ast.go FILE. Exit 1 on a parse error or an
// unprintable node.
//
// With -syntax FILE it prints nothing and exits 0 when go/parser parses FILE
// at all, Goo-0 or not. scripts/goo0_goldens_fresh.sh uses it to prove each
// parse-reject fixture is real Go, so stage 1 refuses it for leaving Goo-0
// and not because it is a syntax error.
package main

import (
	"bufio"
	"fmt"
	"go/ast"
	"go/parser"
	"go/token"
	"os"
	"strings"
)

type printer struct {
	fset *token.FileSet
	w    *bufio.Writer
	err  error
}

func (p *printer) line(depth int, role string, kind string, pos token.Pos, attr string) {
	ps := p.fset.Position(pos)
	s := fmt.Sprintf("%s%s: %s %d:%d", strings.Repeat("  ", depth), role, kind, ps.Line, ps.Column)
	if attr != "" {
		s += " " + attr
	}
	fmt.Fprintln(p.w, s)
}

func (p *printer) absent(depth int, role string) {
	fmt.Fprintf(p.w, "%s%s: -\n", strings.Repeat("  ", depth), role)
}

func (p *printer) fail(format string, args ...any) {
	if p.err == nil {
		p.err = fmt.Errorf(format, args...)
	}
}

// fieldList prints a struct's fields or a function's parameters or results.
// A struct field always has a name in Goo-0; a parameter or result need not.
func (p *printer) fieldList(depth int, role string, fl *ast.FieldList, inStruct bool) {
	if fl == nil {
		p.absent(depth, role)
		return
	}
	fmt.Fprintf(p.w, "%s%s: FieldList\n", strings.Repeat("  ", depth), role)
	for _, f := range fl.List {
		if inStruct && len(f.Names) == 0 {
			p.fail("%s: embedded fields are not in Goo-0", p.fset.Position(f.Pos()))
		}
		p.line(depth+1, "field", "Field", f.Pos(), "")
		for _, n := range f.Names {
			p.expr(depth+2, "name", n)
		}
		p.typ(depth+2, "type", f.Type)
		if f.Tag != nil {
			p.fail("%s: struct tags are not in Goo-0", p.fset.Position(f.Tag.Pos()))
		}
	}
}

// typ prints an expression in a type's position. Every Goo-0 type is declared
// in the one package, so a qualified name (os.File) is refused anywhere in it.
func (p *printer) typ(depth int, role string, e ast.Expr) {
	switch x := e.(type) {
	case *ast.SelectorExpr:
		p.fail("%s: qualified types are not in Goo-0", p.fset.Position(x.Pos()))
	case *ast.StarExpr:
		p.line(depth, role, "StarExpr", x.Pos(), "")
		p.typ(depth+1, "x", x.X)
	default:
		p.expr(depth, role, e)
	}
}

func (p *printer) expr(depth int, role string, e ast.Expr) {
	if e == nil {
		p.absent(depth, role)
		return
	}
	switch x := e.(type) {
	case *ast.Ident:
		p.line(depth, role, "Ident", x.Pos(), x.Name)
	case *ast.BasicLit:
		p.line(depth, role, "BasicLit", x.Pos(), x.Kind.String()+" "+x.Value)
	case *ast.CompositeLit:
		p.line(depth, role, "CompositeLit", x.Pos(), "")
		p.expr(depth+1, "type", x.Type)
		for _, el := range x.Elts {
			p.expr(depth+1, "elt", el)
		}
	case *ast.KeyValueExpr:
		p.line(depth, role, "KeyValueExpr", x.Pos(), "")
		p.expr(depth+1, "key", x.Key)
		p.expr(depth+1, "value", x.Value)
	case *ast.ParenExpr:
		p.line(depth, role, "ParenExpr", x.Pos(), "")
		p.expr(depth+1, "x", x.X)
	case *ast.SelectorExpr:
		p.line(depth, role, "SelectorExpr", x.Pos(), "")
		p.expr(depth+1, "x", x.X)
		p.expr(depth+1, "sel", x.Sel)
	case *ast.IndexExpr:
		p.line(depth, role, "IndexExpr", x.Pos(), "")
		p.expr(depth+1, "x", x.X)
		p.expr(depth+1, "index", x.Index)
	case *ast.SliceExpr:
		if x.Slice3 {
			p.fail("%s: three-index slices are not in Goo-0", p.fset.Position(x.Pos()))
		}
		p.line(depth, role, "SliceExpr", x.Pos(), "")
		p.expr(depth+1, "x", x.X)
		p.expr(depth+1, "low", x.Low)
		p.expr(depth+1, "high", x.High)
	case *ast.CallExpr:
		if x.Ellipsis.IsValid() {
			p.fail("%s: ... arguments are not in Goo-0", p.fset.Position(x.Ellipsis))
		}
		p.line(depth, role, "CallExpr", x.Pos(), "")
		p.expr(depth+1, "fun", x.Fun)
		for _, a := range x.Args {
			p.expr(depth+1, "arg", a)
		}
	case *ast.StarExpr:
		p.line(depth, role, "StarExpr", x.Pos(), "")
		p.expr(depth+1, "x", x.X)
	case *ast.UnaryExpr:
		p.line(depth, role, "UnaryExpr", x.Pos(), x.Op.String())
		p.expr(depth+1, "x", x.X)
	case *ast.BinaryExpr:
		p.line(depth, role, "BinaryExpr", x.Pos(), x.Op.String())
		p.expr(depth+1, "x", x.X)
		p.expr(depth+1, "y", x.Y)
	case *ast.ArrayType:
		if x.Len != nil {
			p.fail("%s: arrays are not in Goo-0", p.fset.Position(x.Pos()))
		}
		p.line(depth, role, "ArrayType", x.Pos(), "")
		p.typ(depth+1, "elt", x.Elt)
	case *ast.StructType:
		p.line(depth, role, "StructType", x.Pos(), "")
		p.fieldList(depth+1, "fields", x.Fields, true)
	default:
		p.fail("%s: %T is not in Goo-0", p.fset.Position(e.Pos()), e)
	}
}

func (p *printer) stmt(depth int, role string, s ast.Stmt) {
	if s == nil {
		p.absent(depth, role)
		return
	}
	switch x := s.(type) {
	case *ast.BlockStmt:
		p.block(depth, role, x)
	case *ast.ExprStmt:
		p.line(depth, role, "ExprStmt", x.Pos(), "")
		p.expr(depth+1, "x", x.X)
	case *ast.AssignStmt:
		p.line(depth, role, "AssignStmt", x.Pos(), x.Tok.String())
		for _, e := range x.Lhs {
			p.expr(depth+1, "lhs", e)
		}
		for _, e := range x.Rhs {
			p.expr(depth+1, "rhs", e)
		}
	case *ast.IncDecStmt:
		p.line(depth, role, "IncDecStmt", x.Pos(), x.Tok.String())
		p.expr(depth+1, "x", x.X)
	case *ast.DeclStmt:
		p.line(depth, role, "DeclStmt", x.Pos(), "")
		p.decl(depth+1, "decl", x.Decl)
	case *ast.ReturnStmt:
		p.line(depth, role, "ReturnStmt", x.Pos(), "")
		for _, e := range x.Results {
			p.expr(depth+1, "result", e)
		}
	case *ast.BranchStmt:
		if x.Label != nil {
			p.fail("%s: labels are not in Goo-0", p.fset.Position(x.Label.Pos()))
		}
		p.line(depth, role, "BranchStmt", x.Pos(), x.Tok.String())
	case *ast.IfStmt:
		p.line(depth, role, "IfStmt", x.Pos(), "")
		p.stmt(depth+1, "init", x.Init)
		p.expr(depth+1, "cond", x.Cond)
		p.block(depth+1, "body", x.Body)
		p.stmt(depth+1, "else", x.Else)
	case *ast.ForStmt:
		p.line(depth, role, "ForStmt", x.Pos(), "")
		p.stmt(depth+1, "init", x.Init)
		p.expr(depth+1, "cond", x.Cond)
		p.stmt(depth+1, "post", x.Post)
		p.block(depth+1, "body", x.Body)
	case *ast.SwitchStmt:
		p.line(depth, role, "SwitchStmt", x.Pos(), "")
		p.stmt(depth+1, "init", x.Init)
		p.expr(depth+1, "tag", x.Tag)
		p.line(depth+1, "body", "BlockStmt", x.Body.Pos(), "")
		for _, c := range x.Body.List {
			cc := c.(*ast.CaseClause)
			kind := "case"
			if cc.List == nil {
				kind = "default"
			}
			p.line(depth+2, "clause", "CaseClause", cc.Pos(), kind)
			for _, e := range cc.List {
				p.expr(depth+3, "value", e)
			}
			for _, b := range cc.Body {
				p.stmt(depth+3, "stmt", b)
			}
		}
	case *ast.EmptyStmt:
		p.line(depth, role, "EmptyStmt", x.Pos(), "")
	default:
		p.fail("%s: %T is not in Goo-0", p.fset.Position(s.Pos()), s)
	}
}

func (p *printer) block(depth int, role string, b *ast.BlockStmt) {
	if b == nil {
		p.absent(depth, role)
		return
	}
	p.line(depth, role, "BlockStmt", b.Pos(), "")
	for _, s := range b.List {
		p.stmt(depth+1, "stmt", s)
	}
}

func (p *printer) decl(depth int, role string, d ast.Decl) {
	switch x := d.(type) {
	case *ast.GenDecl:
		p.line(depth, role, "GenDecl", x.Pos(), x.Tok.String())
		for _, sp := range x.Specs {
			switch s := sp.(type) {
			case *ast.ImportSpec:
				if s.Name != nil {
					p.fail("%s: import names are not in Goo-0", p.fset.Position(s.Pos()))
				}
				p.line(depth+1, "spec", "ImportSpec", s.Pos(), s.Path.Value)
			case *ast.ValueSpec:
				p.line(depth+1, "spec", "ValueSpec", s.Pos(), "")
				for _, n := range s.Names {
					p.expr(depth+2, "name", n)
				}
				p.typ(depth+2, "type", s.Type)
				for _, v := range s.Values {
					p.expr(depth+2, "value", v)
				}
			case *ast.TypeSpec:
				if s.TypeParams != nil || s.Assign.IsValid() {
					p.fail("%s: generic types and aliases are not in Goo-0", p.fset.Position(s.Pos()))
				}
				p.line(depth+1, "spec", "TypeSpec", s.Pos(), "")
				p.expr(depth+2, "name", s.Name)
				p.typ(depth+2, "type", s.Type)
			}
		}
	case *ast.FuncDecl:
		if x.Recv != nil || x.Type.TypeParams != nil {
			p.fail("%s: methods and generic functions are not in Goo-0", p.fset.Position(x.Pos()))
		}
		p.line(depth, role, "FuncDecl", x.Pos(), "")
		p.expr(depth+1, "name", x.Name)
		p.fieldList(depth+1, "params", x.Type.Params, false)
		p.fieldList(depth+1, "results", x.Type.Results, false)
		p.block(depth+1, "body", x.Body)
	default:
		p.fail("%s: %T is not in Goo-0", p.fset.Position(d.Pos()), d)
	}
}

func main() {
	syntaxOnly := len(os.Args) == 3 && os.Args[1] == "-syntax"
	if len(os.Args) != 2 && !syntaxOnly {
		fmt.Fprintln(os.Stderr, "usage: goo0_ast [-syntax] FILE")
		os.Exit(2)
	}
	fset := token.NewFileSet()
	f, err := parser.ParseFile(fset, os.Args[len(os.Args)-1], nil, parser.SkipObjectResolution)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	if syntaxOnly {
		return
	}
	p := &printer{fset: fset, w: bufio.NewWriter(os.Stdout)}
	p.line(0, "file", "File", f.Pos(), f.Name.Name)
	for _, d := range f.Decls {
		p.decl(1, "decl", d)
	}
	if p.err != nil {
		fmt.Fprintln(os.Stderr, p.err)
		os.Exit(1)
	}
	if err := p.w.Flush(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

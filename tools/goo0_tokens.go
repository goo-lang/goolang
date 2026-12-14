// goo0_tokens prints a Go source file's tokens as go/scanner produces them, in
// the dump format of `stage1 tokens FILE` (stage1/main.goo):
//
//	LINE:COL<TAB>KIND<TAB>LIT
//
// It is the reference the Goo-0 lexer is measured against: every Goo-0 program
// is a Go program, so go/scanner is a correct lexer for it that shares no code
// with stage 1 or with the C compiler. Comments are skipped (mode 0), as stage
// 1 skips them. An inserted semicolon's literal "\n" is written as \n.
//
// Usage: go run tools/goo0_tokens.go FILE. Exit 1 if go/scanner reports an
// error, with each error on stderr.
package main

import (
	"bufio"
	"fmt"
	"go/scanner"
	"go/token"
	"os"
	"strings"
)

func main() {
	if len(os.Args) != 2 {
		fmt.Fprintln(os.Stderr, "usage: goo0_tokens FILE")
		os.Exit(2)
	}
	src, err := os.ReadFile(os.Args[1])
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	fset := token.NewFileSet()
	file := fset.AddFile(os.Args[1], fset.Base(), len(src))
	errs := 0
	var s scanner.Scanner
	s.Init(file, src, func(pos token.Position, msg string) {
		fmt.Fprintf(os.Stderr, "%s: %s\n", pos, msg)
		errs++
	}, 0)
	w := bufio.NewWriter(os.Stdout)
	for {
		pos, tok, lit := s.Scan()
		p := fset.Position(pos)
		fmt.Fprintf(w, "%d:%d\t%s\t%s\n", p.Line, p.Column, tok, strings.ReplaceAll(lit, "\n", `\n`))
		if tok == token.EOF {
			break
		}
	}
	if err := w.Flush(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	if errs > 0 {
		os.Exit(1)
	}
}

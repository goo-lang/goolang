// Copyright 2009 The Go Authors. All rights reserved.
// Use of this source code is governed by a BSD-style
// license that can be found in the LICENSE file.

// Cut, split and field functions of Go 1.27.5 (src/strings/strings.go and
// src/internal/stringslite/strings.go). Split itself is a function of the C
// runtime and is not here.
package strings

import "unicode/utf8"

// Cut slices s around the first instance of sep,
// returning the text before and after sep.
// The found result reports whether sep appears in s.
// If sep does not appear in s, cut returns s, "", false.
func Cut(s, sep string) (before, after string, found bool) {
	if i := Index(s, sep); i >= 0 {
		return s[:i], s[i+len(sep):], true
	}
	return s, "", false
}

// CutLast slices s around the last instance of sep,
// returning the text before and after sep.
// The found result reports whether sep appears in s.
// If sep does not appear in s, CutLast returns s, "", false.
func CutLast(s, sep string) (before, after string, found bool) {
	if i := LastIndex(s, sep); i >= 0 {
		return s[:i], s[i+len(sep):], true
	}
	return s, "", false
}

// CutPrefix returns s without the provided leading prefix string
// and reports whether it found the prefix.
// If s doesn't start with prefix, CutPrefix returns s, false.
// If prefix is the empty string, CutPrefix returns s, true.
func CutPrefix(s, prefix string) (after string, found bool) {
	if !HasPrefix(s, prefix) {
		return s, false
	}
	return s[len(prefix):], true
}

// CutSuffix returns s without the provided ending suffix string
// and reports whether it found the suffix.
// If s doesn't end with suffix, CutSuffix returns s, false.
// If suffix is the empty string, CutSuffix returns s, true.
func CutSuffix(s, suffix string) (before string, found bool) {
	if !HasSuffix(s, suffix) {
		return s, false
	}
	return s[:len(s)-len(suffix)], true
}

// explode splits s into a slice of UTF-8 strings,
// one string per Unicode character up to a maximum of n (n < 0 means no limit).
// Invalid UTF-8 bytes are sliced individually.
func explode(s string, n int) []string {
	// Not utf8.RuneCountInString: it uses `for range`, which counts a surrogate
	// half as one rune in Goo and as three in Go.
	l := 0
	for i := 0; i < len(s); l++ {
		_, size := utf8.DecodeRuneInString(s[i:])
		i += size
	}
	if n < 0 || n > l {
		n = l
	}
	a := make([]string, n)
	for i := 0; i < n-1; i++ {
		_, size := utf8.DecodeRuneInString(s)
		a[i] = s[:size]
		s = s[size:]
	}
	if n > 0 {
		a[n-1] = s
	}
	return a
}

// Generic split: splits after each instance of sep,
// including sepSave bytes of sep in the subarrays.
func genSplit(s, sep string, sepSave, n int) []string {
	if n == 0 {
		return nil
	}
	if sep == "" {
		return explode(s, n)
	}
	if n < 0 {
		n = Count(s, sep) + 1
	}

	n = min(n, len(s)+1)
	a := make([]string, n)
	n--
	i := 0
	for i < n {
		m := Index(s, sep)
		if m < 0 {
			break
		}
		a[i] = s[:m+sepSave]
		s = s[m+len(sep):]
		i++
	}
	a[i] = s
	return a[:i+1]
}

// SplitN slices s into substrings separated by sep and returns a slice of
// the substrings between those separators.
//
// The count determines the number of substrings to return:
//   - n > 0: at most n substrings; the last substring will be the unsplit remainder;
//   - n == 0: the result is nil (zero substrings);
//   - n < 0: all substrings.
func SplitN(s, sep string, n int) []string { return genSplit(s, sep, 0, n) }

// SplitAfterN slices s into substrings after each instance of sep and
// returns a slice of those substrings. The count n has the meaning that it
// has for SplitN.
func SplitAfterN(s, sep string, n int) []string {
	return genSplit(s, sep, len(sep), n)
}

// SplitAfter slices s into all substrings after each instance of sep and
// returns a slice of those substrings.
func SplitAfter(s, sep string) []string {
	return genSplit(s, sep, len(sep), -1)
}

// A fieldSpan is used to record a slice of s of the form s[start:end].
// The start index is inclusive and the end index is exclusive.
//
// Go declares this type inside FieldsFunc, and Goo has no type declaration
// inside a function.
type fieldSpan struct {
	start int
	end   int
}

// nextField returns the bounds of the first field of s at or after pos, and the
// position after the rune that ends the field. start is -1 if no field is left.
func nextField(s string, pos int, f func(rune) bool) (start, end, next int) {
	start = -1
	for pos < len(s) {
		r, size := utf8.DecodeRuneInString(s[pos:])
		if f(r) {
			if start >= 0 {
				return start, pos, pos + size
			}
		} else if start < 0 {
			start = pos
		}
		pos += size
	}
	// Last field might end at EOF.
	return start, pos, pos
}

// FieldsFunc splits the string s at each run of Unicode code points c satisfying f(c)
// and returns an array of slices of s. If all code points in s satisfy f(c) or the
// string is empty, an empty slice is returned. Every element of the returned slice is
// non-empty.
//
// FieldsFunc makes no guarantees about the order in which it calls f(c)
// and assumes that f always returns the same value for a given c.
func FieldsFunc(s string, f func(rune) bool) []string {
	// Go collects the field bounds in a slice, and Goo does not free a local
	// slice of a package function. An array on the stack holds the first 32
	// fields. A second scan finds the fields after them, so f runs twice on that
	// part of s only.
	var spans [32]fieldSpan
	n := 0
	resume := 0 // where the second scan starts
	pos := 0
	for pos < len(s) {
		start, end, next := nextField(s, pos, f)
		if start < 0 {
			break
		}
		if n < len(spans) {
			spans[n] = fieldSpan{start, end}
			resume = next
		}
		n++
		pos = next
	}

	// Create strings from recorded field indices.
	a := make([]string, n)
	i := 0
	for i < n && i < len(spans) {
		span := spans[i]
		a[i] = s[span.start:span.end]
		i++
	}
	for i < n {
		start, end, next := nextField(s, resume, f)
		a[i] = s[start:end]
		resume = next
		i++
	}

	return a
}

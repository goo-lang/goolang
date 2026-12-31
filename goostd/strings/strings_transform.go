// Copyright 2009 The Go Authors. All rights reserved.
// Use of this source code is governed by a BSD-style
// license that can be found in the LICENSE file.

// Map, ToValidUTF8 and the trim functions of Go 1.27.5 (src/strings/strings.go).
// Builder of Goo has no Grow, Cap, WriteByte or WriteRune, so Map and
// ToValidUTF8 append to a byte slice. TrimLeft, TrimRight and TrimSpace exist
// already and are not here.
package strings

import "unicode/utf8"

// Map returns a copy of the string s with all its characters modified
// according to the mapping function. If mapping returns a negative value, the character is
// dropped from the string with no replacement.
func Map(mapping func(rune) rune, s string) string {
	// In the worst case, the string can grow when mapped, making
	// things unpleasant. But it's so rare we barge in assuming it's
	// fine. It could also shrink but that falls out naturally.

	// The output buffer b is initialized on demand, the first
	// time a character differs.
	var b []byte

	for i := 0; i < len(s); {
		c, size := utf8.DecodeRuneInString(s[i:])
		r := mapping(c)
		if r == c && c != utf8.RuneError {
			i += size
			continue
		}

		// A literal U+FFFD that maps to itself is no change. An invalid byte
		// also decodes to U+FFFD, but it has the size 1.
		if c == utf8.RuneError && size != 1 && r == c {
			i += size
			continue
		}

		b = make([]byte, 0, len(s)+utf8.UTFMax)
		b = append(b, s[:i]...)
		if r >= 0 {
			b = appendRune(b, r)
		}

		s = s[i+size:]
		break
	}

	// Fast path for unchanged input
	if cap(b) == 0 { // didn't call make above
		return s
	}

	for i := 0; i < len(s); {
		c, size := utf8.DecodeRuneInString(s[i:])
		i += size
		r := mapping(c)

		if r >= 0 {
			b = appendRune(b, r)
		}
	}

	return string(b)
}

// From unicode/utf8 (utf8.go), AppendRune. goostd/utf8 does not have it yet.
func appendRune(p []byte, r rune) []byte {
	i := uint32(r)
	if i < 0x80 {
		return append(p, byte(r))
	}
	if i <= 0x7FF {
		p = append(p, 0xC0|byte(r>>6))
		return append(p, 0x80|byte(r)&0x3F)
	}
	if i > 0x10FFFF || (0xD800 <= i && i <= 0xDFFF) {
		r = utf8.RuneError
		i = uint32(r)
	}
	if i <= 0xFFFF {
		p = append(p, 0xE0|byte(r>>12))
		p = append(p, 0x80|byte(r>>6)&0x3F)
		return append(p, 0x80|byte(r)&0x3F)
	}
	p = append(p, 0xF0|byte(r>>18))
	p = append(p, 0x80|byte(r>>12)&0x3F)
	p = append(p, 0x80|byte(r>>6)&0x3F)
	return append(p, 0x80|byte(r)&0x3F)
}

// ToValidUTF8 returns a copy of the string s with each run of invalid UTF-8 byte sequences
// replaced by the replacement string, which may be empty.
func ToValidUTF8(s, replacement string) string {
	var b []byte

	for i := 0; i < len(s); {
		c, size := utf8.DecodeRuneInString(s[i:])
		if c == utf8.RuneError && size == 1 {
			b = make([]byte, 0, len(s)+len(replacement))
			b = append(b, s[:i]...)
			s = s[i:]
			break
		}
		i += size
	}

	// Fast path for unchanged input
	if cap(b) == 0 { // didn't call make above
		return s
	}

	invalid := false // previous byte was from an invalid UTF-8 sequence
	for i := 0; i < len(s); {
		c := s[i]
		if c < utf8.RuneSelf {
			i++
			invalid = false
			b = append(b, c)
			continue
		}
		_, wid := utf8.DecodeRuneInString(s[i:])
		if wid == 1 {
			i++
			if !invalid {
				invalid = true
				b = append(b, replacement...)
			}
			continue
		}
		invalid = false
		b = append(b, s[i:i+wid]...)
		i += wid
	}

	return string(b)
}

// TrimLeftFunc returns a slice of the string s with all leading
// Unicode code points c satisfying f(c) removed.
func TrimLeftFunc(s string, f func(rune) bool) string {
	i := indexFunc(s, f, false)
	if i == -1 {
		return ""
	}
	return s[i:]
}

// TrimRightFunc returns a slice of the string s with all trailing
// Unicode code points c satisfying f(c) removed.
func TrimRightFunc(s string, f func(rune) bool) string {
	i := lastIndexFunc(s, f, false)
	if i >= 0 {
		_, wid := utf8.DecodeRuneInString(s[i:])
		i += wid
	} else {
		i++
	}
	return s[0:i]
}

// TrimFunc returns a slice of the string s with all leading
// and trailing Unicode code points c satisfying f(c) removed.
func TrimFunc(s string, f func(rune) bool) string {
	return TrimRightFunc(TrimLeftFunc(s, f), f)
}

// Trim returns a slice of the string s with all leading and
// trailing Unicode code points contained in cutset removed.
func Trim(s, cutset string) string {
	if s == "" || cutset == "" {
		return s
	}
	if len(cutset) == 1 && cutset[0] < utf8.RuneSelf {
		return trimLeftByte(trimRightByte(s, cutset[0]), cutset[0])
	}
	if lo, hi, ok := makeASCIIBits(cutset); ok {
		return trimLeftASCII(trimRightASCII(s, lo, hi), lo, hi)
	}
	return trimLeftUnicode(trimRightUnicode(s, cutset), cutset)
}

// The set of a cutset of ASCII characters, in two integers: lo holds the bytes
// 0 to 63, hi holds the bytes 64 to 127. Go passes a *asciiSet to the trim
// loops. Goo moves a local array to the heap when its address is taken (also
// when it is passed by value to these loops) and never frees it.
func makeASCIIBits(chars string) (lo, hi uint64, ok bool) {
	for i := 0; i < len(chars); i++ {
		c := chars[i]
		if c >= utf8.RuneSelf {
			return 0, 0, false
		}
		if c < 64 {
			lo |= uint64(1) << c
		} else {
			hi |= uint64(1) << (c - 64)
		}
	}
	return lo, hi, true
}

// inASCIIBits reports whether c is in the set of makeASCIIBits.
func inASCIIBits(lo, hi uint64, c byte) bool {
	if c < 64 {
		return lo&(uint64(1)<<c) != 0
	}
	return c < 128 && hi&(uint64(1)<<(c-64)) != 0
}

func trimLeftByte(s string, c byte) string {
	for len(s) > 0 && s[0] == c {
		s = s[1:]
	}
	return s
}

func trimLeftASCII(s string, lo, hi uint64) string {
	for len(s) > 0 {
		if !inASCIIBits(lo, hi, s[0]) {
			break
		}
		s = s[1:]
	}
	return s
}

func trimLeftUnicode(s, cutset string) string {
	for len(s) > 0 {
		r, n := utf8.DecodeRuneInString(s)
		if !ContainsRune(cutset, r) {
			break
		}
		s = s[n:]
	}
	return s
}

func trimRightByte(s string, c byte) string {
	for len(s) > 0 && s[len(s)-1] == c {
		s = s[:len(s)-1]
	}
	return s
}

func trimRightASCII(s string, lo, hi uint64) string {
	for len(s) > 0 {
		if !inASCIIBits(lo, hi, s[len(s)-1]) {
			break
		}
		s = s[:len(s)-1]
	}
	return s
}

func trimRightUnicode(s, cutset string) string {
	for len(s) > 0 {
		r, n := rune(s[len(s)-1]), 1
		if r >= utf8.RuneSelf {
			r, n = decodeLastRuneInString(s)
		}
		if !ContainsRune(cutset, r) {
			break
		}
		s = s[:len(s)-n]
	}
	return s
}

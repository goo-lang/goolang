package limits

import "errors"

const prefix = "limits: "

var ErrFull = errors.New(prefix + "full")

var ErrEmpty = errors.New(prefix + "empty")

var ErrSame = errors.New(prefix + "full")

func Check(n int) error {
	if n > 9 {
		return ErrFull
	}
	if n == 0 {
		return ErrEmpty
	}
	return nil
}

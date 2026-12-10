package cpkg
func Fill(comptime n int, s int) int { return s }
func GenFill[T any](comptime n int, x T) T { return x }

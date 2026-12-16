// Package decimal converts exchange decimal strings to scaled integers.
package decimal

import (
	"fmt"
	"strconv"
	"strings"
)

// Scaled returns s multiplied by 10^scale, e.g. Scaled("0.5", 8) is 50000000.
// Extra decimals are truncated.
func Scaled(s string, scale int) (int64, error) {
	if s == "" {
		return 0, fmt.Errorf("bad decimal %q", s)
	}
	whole, frac, _ := strings.Cut(s, ".")
	if len(frac) < scale {
		frac += strings.Repeat("0", scale-len(frac))
	}
	v, err := strconv.ParseInt(whole+frac[:scale], 10, 64)
	if err != nil {
		return 0, fmt.Errorf("bad decimal %q: %w", s, err)
	}
	return v, nil
}

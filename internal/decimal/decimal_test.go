package decimal

import "testing"

func TestScaled(t *testing.T) {
	for _, c := range []struct {
		in      string
		want    int64
		wantErr bool
	}{
		{"0.00066413", 66413, false},
		{"44329.50", 4432950000000, false},
		{"5", 500000000, false},
		{"0", 0, false},
		{"1.123456789", 112345678, false},
		{"", 0, true},
		{"abc", 0, true},
	} {
		got, err := Scaled(c.in, 8)
		if (err != nil) != c.wantErr || got != c.want {
			t.Errorf("Scaled(%q) = %d, %v; want %d, err=%v", c.in, got, err, c.want, c.wantErr)
		}
	}
}

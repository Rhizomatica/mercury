package main

import "testing"

func TestParseTCPPortsAccepts(t *testing.T) {
	cases := []struct {
		arq, bcast         string
		wantARQ, wantBcast int
	}{
		{"8300", "8100", 8300, 8100}, // the defaults
		{"8400", "8200", 8400, 8200}, // a second modem beside VARA
		{" 8400 ", "\t8200\n", 8400, 8200},
		{"1", "3", 1, 3},         // lowest
		{"65534", "1", 65534, 1}, // highest base: data on 65535
		{"8300", "65535", 8300, 65535},
		{"8300", "8302", 8300, 8302}, // right after the data port
		{"8300", "8299", 8300, 8299}, // right before the control port
	}
	for _, c := range cases {
		arq, bcast, err := parseTCPPorts(c.arq, c.bcast)
		if err != nil {
			t.Errorf("parseTCPPorts(%q, %q): unexpected error %v", c.arq, c.bcast, err)
			continue
		}
		if arq != c.wantARQ || bcast != c.wantBcast {
			t.Errorf("parseTCPPorts(%q, %q) = %d, %d; want %d, %d",
				c.arq, c.bcast, arq, bcast, c.wantARQ, c.wantBcast)
		}
	}
}

func TestParseTCPPortsRefuses(t *testing.T) {
	cases := []struct{ arq, bcast, why string }{
		{"", "8100", "empty ARQ"},
		{"8300", "", "empty broadcast"},
		{"abc", "8100", "not a number"},
		{"8300x", "8100", "trailing junk"},
		{"83.5", "8100", "not an integer"},
		{"0", "8100", "ARQ zero"},
		{"-8300", "8100", "ARQ negative"},
		{"65535", "8100", "no room for the data port"},
		{"99999999999999999999", "8100", "overflow"},
		{"8300", "0", "broadcast zero"},
		{"8300", "65536", "broadcast too high"},
		{"8300", "8300", "broadcast on the control port"},
		{"8300", "8301", "broadcast on the data port"},
	}
	for _, c := range cases {
		if _, _, err := parseTCPPorts(c.arq, c.bcast); err == nil {
			t.Errorf("parseTCPPorts(%q, %q) accepted (%s)", c.arq, c.bcast, c.why)
		}
	}
}

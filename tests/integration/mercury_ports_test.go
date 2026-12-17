package integration

import (
	"fmt"
	"net"
	"testing"
)

// The harness hands Mercury ports from below the kernel's ephemeral range, so an
// outgoing connection's source port (the harness's own dial loops, a station's)
// cannot take one in the gap between the harness checking it free and Mercury
// binding it (see mercury_control_test.go: the random-seed job on #803).  Where the
// window is not available the allocator falls back to the kernel's pick, and this
// test says so.
func TestHarnessPortsAreBelowTheEphemeralRange(t *testing.T) {
	lo, hi, ok := harnessPortWindow()
	ephLo, ephHi := ephemeralPortRange()
	if !ok {
		t.Skipf("no window below the ephemeral range %d-%d: the allocator falls back to the kernel's pick", ephLo, ephHi)
	}
	seen := map[int]string{}
	check := func(port int, what string) {
		t.Helper()
		if port < lo || port > hi+harnessPortSpan {
			t.Errorf("%s %d is outside the harness window %d-%d", what, port, lo, hi+harnessPortSpan)
		}
		if port >= ephLo && port <= ephHi {
			t.Errorf("%s %d is in the ephemeral range %d-%d", what, port, ephLo, ephHi)
		}
		if prev, dup := seen[port]; dup {
			t.Errorf("%s %d was already handed out as %s", what, port, prev)
		}
		seen[port] = what
	}
	for i := 0; i < 200; i++ {
		base := freePortPair(t)
		check(base, "base")
		check(base+1, "data port")
		check(base+100, "broadcast port")
		check(freePort(t), "single port")
	}
}

// A handed-out port is free to bind on every address Mercury binds (0.0.0.0).
func TestHarnessPortsAreBindable(t *testing.T) {
	for i := 0; i < 20; i++ {
		base := freePortPair(t)
		for _, p := range []int{base, base + 1, base + 100} {
			ln, err := net.Listen("tcp4", fmt.Sprintf("0.0.0.0:%d", p))
			if err != nil {
				t.Fatalf("port %d of pair %d is not bindable: %v", p, base, err)
			}
			_ = ln.Close()
		}
	}
}

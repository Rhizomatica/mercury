package integration

import (
	"bufio"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"strconv"
	"strings"
	"testing"
	"time"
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
		if port < lo || port > hi {
			t.Errorf("%s %d is outside the harness window %d-%d", what, port, lo, hi)
		}
		if port >= ephLo && port <= ephHi {
			t.Errorf("%s %d is in the ephemeral range %d-%d", what, port, ephLo, ephHi)
		}
		if prev, dup := seen[port]; dup {
			t.Errorf("%s %d was already handed out as %s", what, port, prev)
		}
		seen[port] = what
	}
	// Every port handed out stays out of the window for the rest of the run,
	// so this takes few: enough to see the edges kept and nothing handed twice.
	for i := 0; i < 50; i++ {
		base := freePortPair(t)
		check(base, "base")
		check(base+1, "data port")
		check(base+harnessPortSpan, "broadcast port")
		check(freePort(t), "single port")
		check(freeUDPPort(t), "UDP port")
	}
}

// The check sees a port held on any address and family: on 0.0.0.0 (what
// Mercury binds), on loopback only, on IPv6 only, and for UDP.  An IPv4-only
// check misses a holder on IPv6 alone (the IPv6 cases skip on a host without
// IPv6, where the check is IPv4-only too).
func TestHarnessPortCheckSeesHeldPorts(t *testing.T) {
	type holder struct {
		name, proto, network, addr string
		ipv6                       bool
	}
	holders := []holder{
		{"tcp 0.0.0.0", "tcp", "tcp4", "0.0.0.0:0", false},
		{"tcp 127.0.0.1", "tcp", "tcp4", "127.0.0.1:0", false},
		{"tcp [::1]", "tcp", "tcp6", "[::1]:0", true},
		{"udp 0.0.0.0", "udp", "udp4", "0.0.0.0:0", false},
		{"udp [::1]", "udp", "udp6", "[::1]:0", true},
	}
	for _, h := range holders {
		t.Run(h.name, func(t *testing.T) {
			if h.ipv6 && !hasIPv6() {
				t.Skip("no IPv6 on this host")
			}
			var c io.Closer
			var port int
			if h.proto == "udp" {
				pc, err := net.ListenPacket(h.network, h.addr)
				if err != nil {
					t.Fatal(err)
				}
				c, port = pc, pc.LocalAddr().(*net.UDPAddr).Port
			} else {
				ln, err := net.Listen(h.network, h.addr)
				if err != nil {
					t.Fatal(err)
				}
				c, port = ln, ln.Addr().(*net.TCPAddr).Port
			}
			if portFree(h.proto, port) {
				t.Errorf("port %d is held on %s, but the check says it is free", port, h.name)
			}
			_ = c.Close()
			if !portFree(h.proto, port) {
				t.Errorf("port %d was let go on %s, but the check says it is held", port, h.name)
			}
		})
	}
}

// A port another process has claimed is not handed out here, and is once that
// process has gone.  The other process is this test binary again, which claims
// the port, says so, and holds it until its stdin closes.
const portClaimHelperEnv = "MERCURY_HARNESS_PORT_CLAIM_HELPER"

func TestHarnessPortClaimIsSeenByAnotherProcess(t *testing.T) {
	if v := os.Getenv(portClaimHelperEnv); v != "" {
		// Returns rather than exits, so TestMain removes its state dir.
		p, _ := strconv.Atoi(v)
		if !claimPort(p) {
			fmt.Println("busy")
			t.Fatalf("port %d: already claimed", p)
		}
		fmt.Println("claimed")
		_, _ = io.Copy(io.Discard, os.Stdin)
		return
	}
	if portLockFile() == nil {
		t.Skip("no port lock file: claims are not shared across processes here")
	}
	lo, hi, ok := harnessPortWindow()
	if !ok {
		t.Skip("no window below the ephemeral range")
	}
	// A port this process has not claimed (fcntl locks are the process's, so
	// one claimed here would always be granted here again).
	portAllocMu.Lock()
	var port int
	for i := 0; i < 1000 && port == 0; i++ {
		p := lo + portRand.Intn(hi-lo+1)
		if _, used := usedPorts[p]; !used {
			port = p
			usedPorts[p] = struct{}{} // never handed out by this run
		}
	}
	portAllocMu.Unlock()
	if port == 0 {
		t.Fatal("no unused port in the window")
	}

	cmd := exec.Command(os.Args[0], "-test.run=^TestHarnessPortClaimIsSeenByAnotherProcess$")
	cmd.Env = append(os.Environ(), fmt.Sprintf("%s=%d", portClaimHelperEnv, port))
	stdin, err := cmd.StdinPipe()
	if err != nil {
		t.Fatal(err)
	}
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	defer func() { _ = cmd.Process.Kill(); _ = cmd.Wait() }()
	line := make(chan string, 1)
	go func() {
		s, _ := bufio.NewReader(stdout).ReadString('\n')
		line <- strings.TrimSpace(s)
	}()
	select {
	case got := <-line:
		if got != "claimed" {
			t.Fatalf("helper process: %q, want \"claimed\" (port %d)", got, port)
		}
	case <-time.After(30 * time.Second):
		t.Fatal("helper process never claimed its port")
	}

	if claimPort(port) {
		t.Fatalf("port %d is claimed by process %d, but this one got it too", port, cmd.Process.Pid)
	}
	_ = stdin.Close()
	if err := cmd.Wait(); err != nil {
		t.Fatalf("helper process: %v", err)
	}
	if !claimPort(port) {
		t.Errorf("port %d is still claimed after its process has gone", port)
	}
}

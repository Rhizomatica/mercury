package integration

import (
	"bufio"
	"context"
	"fmt"
	"math/rand"
	"net"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

// A's host writes 4000 bytes and B's host hangs up before they are through.
// A's host must hear DISCONNECTED while BUFFER is still above 0: BUFFER 0
// means that the peer has acknowledged every byte, and a host that waits for
// it gave up data that never arrived (#834).
//
// B hangs up 6 s in, with A's data on the air, so it is B's DISCONNECT that
// ends the session: A replies to it first, and its host hears DISCONNECTED
// about a second later.
func TestPeerHangupDoesNotReportBufferZero(t *testing.T) {
	repoRoot := mustRepoRoot(t)
	bin := locateOrBuildMercury(t, repoRoot)
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Minute)
	defer cancel()

	dir := t.TempDir()
	fifo := func(name string) string {
		p := filepath.Join(dir, name)
		if err := syscall.Mkfifo(p, 0600); err != nil {
			t.Fatalf("mkfifo %s: %v", p, err)
		}
		return p
	}
	aRX, aTX, bRX, bTX := fifo("a_rx"), fifo("a_tx"), fifo("b_rx"), fifo("b_tx")

	type station struct {
		ctl, data net.Conn
		rw        *bufio.ReadWriter
	}
	var logs []func()
	fail := func(format string, args ...any) {
		t.Helper()
		for _, l := range logs {
			l()
		}
		t.Fatalf(format, args...)
	}
	start := func(name, rx, tx string) station {
		stdout, stderr := tempLogFilesNamed(t, name)
		port := freePortPair(t)
		cmd := exec.CommandContext(ctx, bin, "-x", "fifo", "-i", rx, "-o", tx,
			"-p", fmt.Sprint(port), "-b", fmt.Sprint(port+100), "-m", "1",
			"-C", filepath.Join(dir, "missing-mercury.ini"))
		cmd.Dir = repoRoot
		cmd.Stdout, cmd.Stderr = stdout, stderr
		if err := startChild(cmd); err != nil {
			t.Fatalf("start mercury %s: %v", name, err)
		}
		proc := waitForProcess(cmd)
		t.Cleanup(func() { _ = stopProcess(t, cmd, proc, stdout.Name(), stderr.Name()) })
		logs = append(logs, func() { printLogs(t, stdout.Name(), stderr.Name()) })
		ctl, err := waitForTCP(ctx, "127.0.0.1", port, controlPortTimeout, proc)
		if err != nil {
			fail("mercury %s control port: %v", name, err)
		}
		t.Cleanup(func() { ctl.Close() })
		data, err := net.Dial("tcp", fmt.Sprintf("127.0.0.1:%d", port+1))
		if err != nil {
			fail("mercury %s data port: %v", name, err)
		}
		t.Cleanup(func() { data.Close() })
		return station{ctl, data, bufio.NewReadWriter(bufio.NewReader(ctl), bufio.NewWriter(ctl))}
	}
	go pacedBridge(ctx, aTX, bRX, func() bool { return true })
	go pacedBridge(ctx, bTX, aRX, func() bool { return true })
	a := start("A", aRX, aTX)
	b := start("B", bRX, bTX)

	say := func(s station, line string) {
		if _, err := s.rw.WriteString(line + "\r"); err != nil {
			t.Fatal(err)
		}
		if err := s.rw.Flush(); err != nil {
			t.Fatal(err)
		}
	}
	lines := func(s station) <-chan string {
		_ = s.ctl.SetDeadline(time.Time{})
		c := make(chan string, 1024)
		go func() {
			defer close(c)
			for {
				l, err := s.rw.ReadString('\r')
				if err != nil {
					return
				}
				c <- strings.TrimSuffix(l, "\r")
			}
		}()
		return c
	}
	fromA, fromB := lines(a), lines(b)
	next := func(name string, c <-chan string, timeout <-chan time.Time) string {
		t.Helper()
		select {
		case l, ok := <-c:
			if !ok {
				fail("%s's control port closed", name)
			}
			return l
		case <-timeout:
			fail("%s: timed out", name)
		}
		return ""
	}
	wait := func(name string, c <-chan string, prefix string, d time.Duration) {
		t.Helper()
		timeout := time.After(d)
		for !strings.HasPrefix(next(name, c, timeout), prefix) {
		}
	}
	say(a, "MYCALL TESTA")
	wait("A", fromA, "REGISTERED", 5*time.Second)
	say(b, "MYCALL TESTB")
	wait("B", fromB, "REGISTERED", 5*time.Second)
	say(b, "LISTEN ON")
	say(a, "CONNECT TESTA TESTB")
	wait("A", fromA, "CONNECTED", 60*time.Second)
	payload := make([]byte, 4000) // random: zeros compress to one frame, all delivered
	rand.New(rand.NewSource(834)).Read(payload)
	if _, err := a.data.Write(payload); err != nil {
		t.Fatalf("write: %v", err)
	}
	wait("A", fromA, "BUFFER 4000", 5*time.Second)
	wait("B", fromB, "CONNECTED", 30*time.Second)
	time.Sleep(6 * time.Second)
	say(b, "DISCONNECT")

	last := "BUFFER 4000"
	timeout := time.After(60 * time.Second)
	for {
		l := next("A", fromA, timeout)
		if strings.HasPrefix(l, "BUFFER") {
			last = l
		}
		if last == "BUFFER 0" {
			fail("A was told BUFFER 0 before DISCONNECTED, with its bytes unacknowledged")
		}
		if l == "DISCONNECTED" {
			break
		}
	}
	// ...and the queue is empty for the next session.
	wait("A", fromA, "BUFFER 0", 5*time.Second)
}

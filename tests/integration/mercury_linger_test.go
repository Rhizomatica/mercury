package integration

import (
	"bufio"
	"context"
	"fmt"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync/atomic"
	"syscall"
	"testing"
	"time"
)

// A callee whose DISCONNECT its caller never heard lingers: it keeps the
// session's seed and answers the caller's polls with the DISCONNECT again,
// in their response slots (arq_fsm.c, ARQ_TD_LINGER), holding a scanning
// host on the channel meanwhile (arq.c, linger_hold).  On air (K7EK,
// 2026-11-27 02:44:57Z) BPQ32 hopped 2.5 s after the ABORTed session ended,
// and KG9NI, which had missed the DISCONNECT, polled for 4 minutes.
//
// A calls B and they connect.  Then B's audio stops reaching A, and B's host
// ABORTs: B's one DISCONNECT goes nowhere.  Once it is off the air B is
// heard again, and A, polling on, must be told the session is over long
// before its own 240 s watchdog would -- with B's host held throughout, its
// ABORT hold carried into the linger's, no CANCELPENDING in between.
func TestLingerTellsACallerThatMissedOurDisconnect(t *testing.T) {
	repoRoot := mustRepoRoot(t)
	bin := locateOrBuildMercury(t, repoRoot)

	dir := t.TempDir()
	aRX := filepath.Join(dir, "a_rx.s32le.fifo")
	aTX := filepath.Join(dir, "a_tx.s32le.fifo")
	bRX := filepath.Join(dir, "b_rx.s32le.fifo")
	bTX := filepath.Join(dir, "b_tx.s32le.fifo")
	for _, p := range []string{aRX, aTX, bRX, bTX} {
		if err := syscall.Mkfifo(p, 0600); err != nil {
			t.Fatalf("mkfifo %s: %v", p, err)
		}
	}

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Minute)
	defer cancel()

	start := func(name, rx, tx string, port int) (*exec.Cmd, *processWait, *os.File, *os.File) {
		stdout, stderr := tempLogFilesNamed(t, name)
		cmd := exec.CommandContext(ctx, bin, "-x", "fifo", "-i", rx, "-o", tx,
			"-p", fmt.Sprint(port), "-b", fmt.Sprint(port+100), "-m", "1",
			"-C", filepath.Join(t.TempDir(), "missing-mercury.ini"))
		cmd.Dir = repoRoot
		cmd.Stdout = stdout
		cmd.Stderr = stderr
		if err := startChild(cmd); err != nil {
			t.Fatalf("start mercury %s: %v", name, err)
		}
		return cmd, waitForProcess(cmd), stdout, stderr
	}
	aPort, bPort := freePortPair(t), freePortPair(t)
	cmdA, procA, outA, errA := start("A", aRX, aTX, aPort)
	defer func() { _ = stopProcess(t, cmdA, procA, outA.Name(), errA.Name()) }()
	cmdB, procB, outB, errB := start("B", bRX, bTX, bPort)
	defer func() { _ = stopProcess(t, cmdB, procB, outB.Name(), errB.Name()) }()
	logs := func() {
		printLogs(t, outA.Name(), errA.Name())
		printLogs(t, outB.Name(), errB.Name())
	}

	var bMuted atomic.Bool
	var bAudio atomic.Int64 // when B was last on the air (unix ms)
	go pacedBridge(ctx, aTX, bRX, func() bool { return true })
	go keyedBridge(ctx, bTX, aRX, func() bool { return !bMuted.Load() },
		func() { bAudio.Store(time.Now().UnixMilli()) })

	connA, err := waitForTCP(ctx, "127.0.0.1", aPort, controlPortTimeout, procA)
	if err != nil {
		logs()
		t.Fatalf("mercury A control port: %v", err)
	}
	defer connA.Close()
	connB, err := waitForTCP(ctx, "127.0.0.1", bPort, controlPortTimeout, procB)
	if err != nil {
		logs()
		t.Fatalf("mercury B control port: %v", err)
	}
	defer connB.Close()
	rwA := bufio.NewReadWriter(bufio.NewReader(connA), bufio.NewWriter(connA))
	rwB := bufio.NewReadWriter(bufio.NewReader(connB), bufio.NewWriter(connB))
	setup := func(conn net.Conn, rw *bufio.ReadWriter, call string, cmds ...string) {
		for _, c := range append([]string{"MYCALL " + call}, cmds...) {
			if got := sendControlCommand(t, conn, rw, c); !strings.HasPrefix(got, "OK") {
				logs()
				t.Fatalf("%s %q: got %q", call, c, got)
			}
			if strings.HasPrefix(c, "MYCALL") {
				if line, err := rw.ReadString('\r'); err != nil || !strings.HasPrefix(line, "REGISTERED") {
					t.Fatalf("%s after MYCALL: %q, %v", call, line, err)
				}
			}
		}
	}
	setup(connA, rwA, "TESTA")
	setup(connB, rwB, "TESTB", "LISTEN ON")
	_ = connA.SetDeadline(time.Time{})
	_ = connB.SetDeadline(time.Time{})

	send := func(conn net.Conn, rw *bufio.ReadWriter, line string) {
		if err := conn.SetWriteDeadline(time.Now().Add(commandTimeout)); err != nil {
			t.Fatal(err)
		}
		if _, err := rw.WriteString(line + "\r"); err != nil {
			t.Fatal(err)
		}
		if err := rw.Flush(); err != nil {
			t.Fatal(err)
		}
	}
	// A's control lines: its DISCONNECTED is the outcome.
	aTold := make(chan time.Time, 4)
	go func() {
		for {
			line, err := rwA.ReadString('\r')
			if err != nil {
				return
			}
			if strings.TrimSuffix(line, "\r") == "DISCONNECTED" {
				aTold <- time.Now()
			}
		}
	}()
	send(connA, rwA, "CONNECT TESTA TESTB")

	// B's control lines, timestamped, read on.
	type bLine struct {
		at   time.Time
		line string
	}
	bLines := make(chan bLine, 64)
	go func() {
		for {
			line, err := rwB.ReadString('\r')
			if err != nil {
				return
			}
			bLines <- bLine{time.Now(), strings.TrimSuffix(line, "\r")}
		}
	}()
	begin := time.Now()
	var seen []string
	note := func(l bLine) { seen = append(seen, fmt.Sprintf("%5.1f %s", l.at.Sub(begin).Seconds(), l.line)) }
	connected := time.After(90 * time.Second)
	for waiting := true; waiting; {
		select {
		case l := <-bLines:
			note(l)
			waiting = !strings.HasPrefix(l.line, "CONNECTED")
		case <-connected:
			logs()
			t.Fatalf("not connected:\n%s", strings.Join(seen, "\n"))
		}
	}
	// Let the session settle on its first exchanges, then cut B off and ABORT.
	time.Sleep(8 * time.Second)
	bMuted.Store(true)
	send(connB, rwB, "ABORT")
	aborted := time.Now()

	// B's DISCONNECT keys and ends, unheard; then A hears B again.
	keyed := false
	for deadline := aborted.Add(60 * time.Second); !time.Now().After(deadline); {
		last := time.UnixMilli(bAudio.Load())
		if last.After(aborted) {
			keyed = true
		}
		if keyed && time.Since(last) > 1500*time.Millisecond {
			break
		}
		time.Sleep(100 * time.Millisecond)
	}
	if !keyed {
		logs()
		t.Fatalf("B never keyed its ABORT's DISCONNECT")
	}
	bMuted.Store(false)
	unmuted := time.Now()

	// A must be told by B's linger, not by its own watchdog (240 s of
	// silence; B was last heard before the ABORT).
	const within = 120 * time.Second
	var told time.Time
	var released time.Time
	for waiting := true; waiting; {
		select {
		case told = <-aTold:
			waiting = false
		case l := <-bLines:
			note(l)
			if l.line == "CANCELPENDING" && released.IsZero() {
				released = l.at
			}
		case <-time.After(time.Until(unmuted.Add(within))):
			logs()
			t.Fatalf("A not told within %v of hearing B again (the linger never answered its polls):\n%s",
				within, strings.Join(seen, "\n"))
		}
	}
	// B's host held from the ABORT until A was told: no CANCELPENDING
	// before (a little slack: B's linger ends on A's answer, which A's host
	// hears of as it goes off the air).
	for drain := time.After(5 * time.Second); ; {
		select {
		case l := <-bLines:
			note(l)
			if l.line == "CANCELPENDING" && released.IsZero() {
				released = l.at
			}
			continue
		case <-drain:
		}
		break
	}
	if !released.IsZero() && released.Before(told.Add(-3*time.Second)) {
		logs()
		t.Fatalf("B's host released %.1f s before A was told:\n%s",
			told.Sub(released).Seconds(), strings.Join(seen, "\n"))
	}
	t.Logf("A told %.1f s after hearing B again (%.1f s after the ABORT)",
		told.Sub(unmuted).Seconds(), told.Sub(aborted).Seconds())
}

// keyedBridge is pacedBridge, also saying when the sender is on the air
// (any sample not zero in a 100 ms chunk), muted or not.
func keyedBridge(ctx context.Context, txPath, rxPath string, open func() bool, onAir func()) {
	rxFD, err := waitForFIFOOpen(ctx, rxPath, syscall.O_WRONLY|syscall.O_NONBLOCK)
	if err != nil {
		return
	}
	_ = syscall.SetNonblock(rxFD, false)
	rxF := os.NewFile(uintptr(rxFD), rxPath)
	txFD, err := waitForFIFOOpen(ctx, txPath, syscall.O_RDONLY|syscall.O_NONBLOCK)
	if err != nil {
		rxF.Close()
		return
	}
	txF := os.NewFile(uintptr(txFD), txPath)
	go func() { <-ctx.Done(); txF.Close(); rxF.Close() }()

	const chunk = 3200 // 100 ms of s32le at 8 kHz
	var acc []byte
	buf := make([]byte, 8192)
	tick := time.NewTicker(100 * time.Millisecond)
	defer tick.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-tick.C:
		}
		for len(acc) < chunk*4 {
			n, err := syscall.Read(txFD, buf)
			if n <= 0 || err != nil {
				break
			}
			acc = append(acc, buf[:n]...)
		}
		out := make([]byte, chunk)
		n := len(acc) / 4 * 4
		if n > chunk {
			n = chunk
		}
		if n > 0 {
			for _, b := range acc[:n] {
				if b != 0 {
					onAir()
					break
				}
			}
			if open() {
				copy(out, acc[:n])
			}
			acc = acc[n:]
		}
		if _, err := rxF.Write(out); err != nil {
			return
		}
	}
}

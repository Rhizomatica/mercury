package integration

import (
	"bufio"
	"bytes"
	"context"
	"fmt"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

// Two stations on a clean link, A with aIni as its ini.  These tests are about
// what A keys and whether B hears it, not about a session.
type txPair struct {
	t              *testing.T
	ctx            context.Context
	portA, portB   int
	procA, procB   *processWait
	connA, connB   net.Conn    // the control ports
	linesA, linesB chan string // what they say
	said           []string    // both, as awaited: for a failure's report
	logA           func() string
	printBoth      func()
}

func startTxPair(ctx context.Context, t *testing.T, aIni string) *txPair {
	t.Helper()
	repoRoot := mustRepoRoot(t)
	bin := locateOrBuildMercury(t, repoRoot)
	dir := t.TempDir()
	fifo := func(name string) string {
		p := filepath.Join(dir, name+".s32le.fifo")
		if err := syscall.Mkfifo(p, 0600); err != nil {
			t.Fatalf("mkfifo %s: %v", p, err)
		}
		return p
	}
	aRX, aTX, bRX, bTX := fifo("a_rx"), fifo("a_tx"), fifo("b_rx"), fifo("b_tx")

	p := &txPair{t: t, ctx: ctx, portA: freePortPair(t), portB: freePortPair(t),
		linesA: make(chan string, 256), linesB: make(chan string, 256)}
	start := func(name, ini, rx, tx string, port int) (*processWait, string, string) {
		iniPath := filepath.Join(dir, name+".ini")
		if err := os.WriteFile(iniPath, []byte(ini), 0600); err != nil {
			t.Fatal(err)
		}
		stdout, stderr := tempLogFilesNamed(t, name)
		cmd := exec.CommandContext(ctx, bin, "-C", iniPath, "-x", "fifo", "-i", rx, "-o", tx,
			"-p", fmt.Sprint(port), "-b", fmt.Sprint(port+100), "-P", "none", "-m", "1", "-v")
		cmd.Dir = repoRoot
		cmd.Stdout, cmd.Stderr = stdout, stderr
		if err := startChild(cmd); err != nil {
			t.Fatalf("start mercury %s: %v", name, err)
		}
		proc := waitForProcess(cmd)
		t.Cleanup(func() { _ = stopProcess(t, cmd, proc, stdout.Name(), stderr.Name()) })
		return proc, stdout.Name(), stderr.Name()
	}
	var aOut, aErr, bOut, bErr string
	p.procA, aOut, aErr = start("A", aIni, aRX, aTX, p.portA)
	p.procB, bOut, bErr = start("B", "", bRX, bTX, p.portB)
	p.logA = func() string {
		o, _ := os.ReadFile(aOut)
		e, _ := os.ReadFile(aErr)
		return string(o) + string(e)
	}
	p.printBoth = func() {
		printLogs(t, aOut, aErr)
		printLogs(t, bOut, bErr)
	}
	go pacedBridge(ctx, aTX, bRX, func() bool { return true })
	go pacedBridge(ctx, bTX, aRX, func() bool { return true })

	host := func(port int, proc *processWait, lines chan<- string) net.Conn {
		conn := p.dial(port, proc)
		go func() {
			rd := bufio.NewReader(conn)
			for {
				l, err := rd.ReadString('\r')
				if err != nil {
					close(lines)
					return
				}
				lines <- strings.TrimSuffix(l, "\r")
			}
		}()
		return conn
	}
	p.connA = host(p.portA, p.procA, p.linesA)
	p.connB = host(p.portB, p.procB, p.linesB)
	p.send(p.connA, "MYCALL TESTA")
	p.send(p.connB, "MYCALL TESTB")
	p.await(p.linesA, "REGISTERED", 5*time.Second)
	p.await(p.linesB, "REGISTERED", 5*time.Second)
	// Past the TX worker's first wait: a frame queued inside it is another
	// bug, #918's, with a test of its own.
	time.Sleep(500 * time.Millisecond)
	return p
}

func (p *txPair) fail(format string, args ...any) {
	p.t.Helper()
	p.printBoth()
	p.t.Fatalf(format, args...)
}

func (p *txPair) dial(port int, proc *processWait) net.Conn {
	p.t.Helper()
	conn, err := waitForTCP(p.ctx, "127.0.0.1", port, controlPortTimeout, proc)
	if err != nil {
		p.fail("port %d: %v", port, err)
	}
	p.t.Cleanup(func() { conn.Close() })
	return conn
}

func (p *txPair) send(conn net.Conn, line string) {
	p.t.Helper()
	if _, err := conn.Write([]byte(line + "\r")); err != nil {
		p.fail("write %q: %v", line, err)
	}
}

// Waits for a line starting with prefix, and says how long it took.
func (p *txPair) await(lines <-chan string, prefix string, within time.Duration) time.Duration {
	p.t.Helper()
	begin := time.Now()
	deadline := time.After(within)
	for {
		select {
		case l, ok := <-lines:
			if !ok {
				p.fail("the control port closed before %q", prefix)
			}
			p.said = append(p.said, l)
			if strings.HasPrefix(l, prefix) {
				return time.Since(begin)
			}
		case <-deadline:
			p.fail("no %q within %v; heard: %q", prefix, within, p.said)
		}
	}
}

// A broadcast frame that a client queues while a CALL is on the air goes out
// after it, on the broadcast mode.  The TX worker took the frame's size before
// the CALL changed the mode, and keyed the frame right behind the CALL on the
// CALL's mode: 14 of its 126 bytes, and no receiver had it.
func TestMercuryBroadcastQueuedDuringACallKeepsItsMode(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Minute)
	defer cancel()
	p := startTxPair(ctx, t, "")
	bcastA := p.dial(p.portA+100, p.procA)
	heard := make(chan []byte, 16)
	go kissFrames(p.dial(p.portB+100, p.procB), heard)

	frame := make([]byte, 126) // DATAC3, -m 1
	for i := range frame {
		frame[i] = byte(i*31 + 7)
	}
	frame[0] = bcastDataHeader

	p.send(p.connA, "CONNECT TESTA TESTB")
	p.await(p.linesA, "PTT ON", 10*time.Second)
	if _, err := bcastA.Write(kissEncode(kissCmdModemFrame, frame)); err != nil {
		p.fail("write the broadcast frame: %v", err)
	}
	// The CALL is 3.7 s and the frame 3.8 s.
	deadline := time.After(25 * time.Second)
	for {
		select {
		case got, ok := <-heard:
			if !ok {
				p.fail("B's broadcast port closed")
			}
			if bytes.Equal(got, frame) {
				return
			}
		case <-deadline:
			p.fail("B never heard the broadcast frame queued during A's CALL")
		}
	}
}

// A station that transmits only MFSK sends its CQ and its station ID on MFSK,
// and its call follows the ID.  Both are 14-byte frames: queued so for MFSK's
// 98, the modem refused them and keyed them on DATAC16, which such a radio
// cannot send, and the CONNECT held for the ID waited 90 s for its end.
func TestMercuryMFSKOnlySendsItsCQAndStationIDOnMFSK(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Minute)
	defer cancel()
	p := startTxPair(ctx, t, "[arq]\nmfsk_tx_only = true\nstation_id = allow\n")
	p.send(p.connB, "CWID ON")   // to be told IDHEARD
	p.send(p.connB, "LISTEN ON") // only a listening station decodes the floor

	p.send(p.connA, "CQFRAME TESTA 2300")
	p.await(p.linesB, "CQFRAME TESTA 2300", 30*time.Second)
	p.await(p.linesA, "PTT OFF", 10*time.Second)

	p.send(p.connA, "CWID ON")
	p.send(p.connA, "CONNECT TESTA TESTB")
	// 5 s of quiet channel, then 13.5 s of ID.
	p.await(p.linesA, "IDSENT TESTA", 40*time.Second)
	p.await(p.linesB, "IDHEARD TESTA", 10*time.Second)
	p.await(p.linesA, "PTT ON", 10*time.Second) // the CALL

	// PTT ON is queued to the host before the corresponding log entry.
	// Wait for all three keyings, not just the first mode switch.
	deadline := time.Now().Add(2 * time.Second)
	for {
		n, err := mfskKeyings(p.logA())
		if err != nil {
			p.fail("%v", err)
		}
		if n == 3 {
			return
		}
		if n > 3 || time.Now().After(deadline) {
			p.fail("saw %d keyings in A's log, want CQ, station ID and CALL", n)
		}
		time.Sleep(20 * time.Millisecond)
	}
}

// The TX worker may briefly select its preferred DATAC16 mode before
// selecting the queued action's actual mode. Only the mode at PTT counts.
func mfskKeyings(log string) (int, error) {
	mode := "unknown"
	n := 0
	for _, line := range strings.Split(log, "\n") {
		if _, m, ok := strings.Cut(line, "[modem] Switched modem mode to "); ok {
			mode = m
		}
		if strings.Contains(line, "[radio] TX enabled (PTT ON)") {
			if !strings.HasPrefix(mode, "100 (MFSK),") {
				return n, fmt.Errorf("keying %d: want MFSK, got %s", n+1, mode)
			}
			n++
		}
	}
	return n, nil
}

func TestMFSKKeyingsUseTheModeAtPTT(t *testing.T) {
	const mfsk = "[modem] Switched modem mode to 100 (MFSK), payload=98\n"
	const other = "[modem] Switched modem mode to 23 (DATAC16), payload=14\n"
	const key = "[radio] TX enabled (PTT ON)\n"
	prefix := mfsk + key + key + other
	if n, err := mfskKeyings(prefix + mfsk + key); err != nil || n != 3 {
		t.Fatalf("transient mode: %d keyings, %v", n, err)
	}
	if n, err := mfskKeyings(prefix + key + mfsk); err == nil || n != 2 {
		t.Fatalf("keyed DATAC16: %d keyings, %v", n, err)
	}
	if _, err := mfskKeyings(key); err == nil {
		t.Fatal("accepted a keying with no known mode")
	}
}

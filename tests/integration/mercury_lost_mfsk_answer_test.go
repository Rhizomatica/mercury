package integration

import (
	"bufio"
	"bytes"
	"context"
	"encoding/binary"
	"fmt"
	"math"
	"math/rand"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"
)

// A session on the MFSK floor whose caller loses the callee's answers: the
// preamble arrives, the payload does not.  The caller must key again in its
// slot once the lost frame has ended, not a frame's length later: one steady
// sync, reported on every second pass of the RX loop, was read as a new
// preamble at each report, and each held the channel for a frame's airtime.  On
// air (KG9NI to K7EK, 2026-12-25 02:43Z) the caller keyed 13.7 s after a lost
// answer, its slot being 5.5 s.
//
// It runs in real time, some four minutes: set MERCURY_TEST_LOST_ANSWER=1.
// MERCURY_BIN runs another build, MERCURY_TEST_LOST_ANSWER_SNR sets the SNR in
// 3 kHz (dB, -8 by default).
func TestLostMFSKAnswerDoesNotHoldTheCaller(t *testing.T) {
	if os.Getenv("MERCURY_TEST_LOST_ANSWER") == "" {
		t.Skip("runs four minutes in real time: set MERCURY_TEST_LOST_ANSWER=1")
	}
	repoRoot := mustRepoRoot(t)
	bin := locateOrBuildMercury(t, repoRoot)
	snr := -8.0
	if v := os.Getenv("MERCURY_TEST_LOST_ANSWER_SNR"); v != "" {
		f, err := strconv.ParseFloat(v, 64)
		if err != nil {
			t.Fatalf("bad MERCURY_TEST_LOST_ANSWER_SNR %q: %v", v, err)
		}
		snr = f
	}

	dir := t.TempDir()
	aRX, aTX := filepath.Join(dir, "a_rx.fifo"), filepath.Join(dir, "a_tx.fifo")
	bRX, bTX := filepath.Join(dir, "b_rx.fifo"), filepath.Join(dir, "b_tx.fifo")
	for _, p := range []string{aRX, aTX, bRX, bTX} {
		if err := syscall.Mkfifo(p, 0600); err != nil {
			t.Fatalf("mkfifo %s: %v", p, err)
		}
	}
	ctx, cancel := context.WithTimeout(context.Background(), 8*time.Minute)
	defer cancel()
	start := func(name, rx, tx string, port int) (*exec.Cmd, *processWait, *os.File, *os.File) {
		stdout, stderr := tempLogFilesNamed(t, name)
		cmd := exec.CommandContext(ctx, bin, "-x", "fifo", "-i", rx, "-o", tx,
			"-p", fmt.Sprint(port), "-b", fmt.Sprint(port+100), "-m", "1", "-v",
			"-C", filepath.Join(t.TempDir(), "missing-mercury.ini"))
		cmd.Dir = repoRoot
		cmd.Stdout, cmd.Stderr = stdout, stderr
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
	fail := func(format string, args ...interface{}) {
		t.Helper()
		printLogs(t, outA.Name(), errA.Name())
		printLogs(t, outB.Name(), errB.Name())
		t.Fatalf(format, args...)
	}

	keyA, keyB := &keydowns{}, &keydowns{}
	go noisyBridge(ctx, aTX, bRX, snr, 1, keyA)
	go noisyBridge(ctx, bTX, aRX, snr, 2, keyB)

	dial := func(port int, p *processWait) net.Conn {
		c, err := waitForTCP(ctx, "127.0.0.1", port, controlPortTimeout, p)
		if err != nil {
			fail("port %d: %v", port, err)
		}
		return c
	}
	connA, connB := dial(aPort, procA), dial(bPort, procB)
	defer connA.Close()
	defer connB.Close()
	dataA, dataB := dial(aPort+1, procA), dial(bPort+1, procB)
	defer dataA.Close()
	defer dataB.Close()
	rwA := bufio.NewReadWriter(bufio.NewReader(connA), bufio.NewWriter(connA))
	rwB := bufio.NewReadWriter(bufio.NewReader(connB), bufio.NewWriter(connB))
	command := func(conn net.Conn, rw *bufio.ReadWriter, cmd string) {
		if _, err := conn.Write([]byte(cmd + "\r")); err != nil {
			fail("%q: %v", cmd, err)
		}
		_ = conn.SetReadDeadline(time.Now().Add(10 * time.Second))
		for { // what the station heard meanwhile (SN, BUSY) can come first
			l, err := rw.ReadString('\r')
			if err != nil || strings.HasPrefix(l, "WRONG") {
				fail("%q -> %q %v, want OK", cmd, l, err)
			}
			if strings.HasPrefix(strings.TrimSpace(l), "OK") {
				return
			}
		}
	}
	command(connA, rwA, "MYCALL TESTA")
	if l, err := rwA.ReadString('\r'); err != nil || !strings.HasPrefix(l, "REGISTERED") {
		fail("A after MYCALL: %q %v", l, err)
	}
	command(connB, rwB, "MYCALL TESTB")
	if l, err := rwB.ReadString('\r'); err != nil || !strings.HasPrefix(l, "REGISTERED") {
		fail("B after MYCALL: %q %v", l, err)
	}

	// B listens once A's fast CALLs are off the air, so the floor's connects.
	command(connA, rwA, "CONNECT TESTA TESTB")
	for t0 := time.Now(); keyA.ended() < 2; time.Sleep(100 * time.Millisecond) {
		if time.Since(t0) > 2*time.Minute {
			fail("A's second CALL never ended")
		}
	}
	command(connB, rwB, "LISTEN ON")
	for _, s := range []struct {
		name string
		conn net.Conn
		rw   *bufio.ReadWriter
	}{{"A", connA, rwA}, {"B", connB, rwB}} {
		_ = s.conn.SetReadDeadline(time.Now().Add(3 * time.Minute))
		for {
			l, err := s.rw.ReadString('\r')
			if err != nil {
				fail("%s: no CONNECTED: %v", s.name, err)
			}
			if strings.HasPrefix(strings.TrimSpace(l), "CONNECTED") {
				break
			}
		}
	}

	// From here on every long keydown of B's loses its middle, until four have.
	const lose = 4
	keyB.cutNext(lose)
	if _, err := dataA.Write(bytes.Repeat([]byte("LIST 1\r\n"), 40)); err != nil {
		fail("A write: %v", err)
	}
	for t0 := time.Now(); ; time.Sleep(200 * time.Millisecond) {
		cut := keyB.cuts()
		if len(cut) == lose && keyA.nextAfter(cut[lose-1].off) > 0 {
			break
		}
		if time.Since(t0) > 4*time.Minute {
			fail("%d of B's answers lost in 4 minutes, want %d", len(cut), lose)
		}
	}
	held := 0
	for i, k := range keyB.cuts() {
		wait := keyA.nextAfter(k.off)
		t.Logf("LOSTANSWER %d: %.1f s on the air, A keyed %.1f s after its end", i+1,
			k.off.Sub(k.on).Seconds(), wait.Seconds())
		if wait > 9*time.Second {
			held++
		}
	}
	for _, f := range []string{outA.Name(), errA.Name()} {
		b, _ := os.ReadFile(f)
		for _, l := range strings.Split(string(b), "\n") {
			if strings.Contains(l, "tx: held") {
				t.Logf("A: %s", l)
			}
		}
	}
	if held > 0 {
		t.Errorf("A held the channel past its slot after %d of %d lost answers", held, lose)
	}
}

type keydown struct {
	on, off time.Time
	cut     bool
}

// keydowns is what a bridge heard one station key.
type keydowns struct {
	mu   sync.Mutex
	list []keydown
	todo int // long keydowns still to lose their middle
}

func (k *keydowns) cutNext(n int) { k.mu.Lock(); k.todo = n; k.mu.Unlock() }

func (k *keydowns) ended() (n int) {
	k.mu.Lock()
	defer k.mu.Unlock()
	for _, d := range k.list {
		if !d.off.IsZero() {
			n++
		}
	}
	return n
}

func (k *keydowns) cuts() (out []keydown) {
	k.mu.Lock()
	defer k.mu.Unlock()
	for _, d := range k.list {
		if d.cut && !d.off.IsZero() {
			out = append(out, d)
		}
	}
	return out
}

// nextAfter is how long after t the next keydown began, 0 if none has.
func (k *keydowns) nextAfter(t time.Time) time.Duration {
	k.mu.Lock()
	defer k.mu.Unlock()
	for _, d := range k.list {
		if d.on.After(t) {
			return d.on.Sub(t)
		}
	}
	return 0
}

// heard takes 100 ms of a station's audio, keyed or not, and says whether to lose it.
func (k *keydowns) heard(keyed bool, now time.Time) bool {
	k.mu.Lock()
	defer k.mu.Unlock()
	n := len(k.list)
	open := n > 0 && k.list[n-1].off.IsZero()
	switch {
	case keyed && !open:
		k.list = append(k.list, keydown{on: now})
	case !keyed && open:
		k.list[n-1].off = now
	case keyed:
		d := &k.list[n-1]
		at := now.Sub(d.on)
		if !d.cut && k.todo > 0 && at >= 4*time.Second && at < 4500*time.Millisecond {
			d.cut = true
			k.todo--
		}
		return d.cut && at < 9*time.Second
	}
	return false
}

// noisyBridge is pacedBridge with white noise at snr dB (in 3 kHz) under the
// station's own level, and the cuts k asks for.
func noisyBridge(ctx context.Context, txPath, rxPath string, snr float64, seed int64, k *keydowns) {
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
	rng := rand.New(rand.NewSource(seed))
	var acc []byte
	buf := make([]byte, 8192)
	level, chunks := 0.0, 0.0 // the station's mean power, from its keydowns so far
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
		var x [chunk / 4]float64
		n := len(acc) / 4
		if n > len(x) {
			n = len(x)
		}
		p := 0.0
		for i := 0; i < n; i++ {
			x[i] = float64(int32(binary.LittleEndian.Uint32(acc[4*i:])))
			p += x[i] * x[i]
		}
		acc = acc[4*n:]
		if p > 0 && chunks < 20 {
			level = (level*chunks + p/float64(len(x))) / (chunks + 1)
			chunks++
		}
		lose := k.heard(p > 0, time.Now())
		// Signal and noise at a tenth of the level: the noise would clip.
		sigma := math.Sqrt(level * (4000.0 / 3000.0) * math.Pow(10, -snr/10))
		if chunks == 0 {
			sigma = 1e6
		}
		out := make([]byte, chunk)
		for i := range x {
			v := sigma * rng.NormFloat64()
			if !lose {
				v += x[i]
			}
			v = math.Max(-math.MaxInt32, math.Min(math.MaxInt32, v*0.1))
			binary.LittleEndian.PutUint32(out[4*i:], uint32(int32(v)))
		}
		if _, err := rxF.Write(out); err != nil {
			return
		}
	}
}

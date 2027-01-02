package integration

import (
	"bufio"
	"context"
	"encoding/binary"
	"fmt"
	"math"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"
)

// One Mercury on FIFO audio, with its control port and its TX audio: what a
// TUNE keys, and at what level, measured on the samples it plays.
type tuneRig struct {
	t     *testing.T
	ctx   context.Context
	conn  net.Conn
	lines chan string
	said  []string
	log   func() string
	mu    sync.Mutex
	peak  float64   // dBFS of the loudest sample in the last 100 ms read; -999 for silence
	heard time.Time // when samples last came out
}

func startTuneRig(ctx context.Context, t *testing.T) *tuneRig {
	t.Helper()
	repoRoot := mustRepoRoot(t)
	bin := locateOrBuildMercury(t, repoRoot)
	dir := t.TempDir()
	rx, tx := filepath.Join(dir, "rx.s32le.fifo"), filepath.Join(dir, "tx.s32le.fifo")
	for _, p := range []string{rx, tx} {
		if err := syscall.Mkfifo(p, 0600); err != nil {
			t.Fatalf("mkfifo %s: %v", p, err)
		}
	}
	ini := filepath.Join(dir, "mercury.ini")
	if err := os.WriteFile(ini, nil, 0600); err != nil {
		t.Fatal(err)
	}
	port := freePortPair(t)
	stdout, stderr := tempLogFilesNamed(t, "tune")
	cmd := exec.CommandContext(ctx, bin, "-C", ini, "-x", "fifo", "-i", rx, "-o", tx,
		"-p", fmt.Sprint(port), "-b", fmt.Sprint(port+100), "-m", "1", "-v")
	cmd.Dir = repoRoot
	cmd.Stdout, cmd.Stderr = stdout, stderr
	if err := startChild(cmd); err != nil {
		t.Fatalf("start mercury: %v", err)
	}
	proc := waitForProcess(cmd)
	t.Cleanup(func() { _ = stopProcess(t, cmd, proc, stdout.Name(), stderr.Name()) })

	r := &tuneRig{t: t, ctx: ctx, lines: make(chan string, 256), peak: -999}
	r.log = func() string {
		o, _ := os.ReadFile(stdout.Name())
		e, _ := os.ReadFile(stderr.Name())
		return string(o) + string(e)
	}
	go r.feedSilence(rx)
	go r.listen(tx)

	conn, err := waitForTCP(ctx, "127.0.0.1", port, controlPortTimeout, proc)
	if err != nil {
		r.fail("control port: %v", err)
	}
	t.Cleanup(func() { conn.Close() })
	r.conn = conn
	go func() {
		rd := bufio.NewReader(conn)
		for {
			l, err := rd.ReadString('\r')
			if err != nil {
				close(r.lines)
				return
			}
			r.lines <- strings.TrimSuffix(l, "\r")
		}
	}()
	r.send("MYCALL TESTA")
	r.await("REGISTERED", 5*time.Second)
	return r
}

// Mercury's RX: silence, in real time.
func (r *tuneRig) feedSilence(path string) {
	fd, err := waitForFIFOOpen(r.ctx, path, syscall.O_WRONLY|syscall.O_NONBLOCK)
	if err != nil {
		return
	}
	_ = syscall.SetNonblock(fd, false)
	f := os.NewFile(uintptr(fd), path)
	go func() { <-r.ctx.Done(); f.Close() }()
	zero := make([]byte, 3200) // 100 ms of s32le at 8 kHz
	tick := time.NewTicker(100 * time.Millisecond)
	defer tick.Stop()
	for {
		select {
		case <-r.ctx.Done():
			return
		case <-tick.C:
		}
		if _, err := f.Write(zero); err != nil {
			return
		}
	}
}

// Mercury's TX, read in real time like a sound card (the FIFO backend writes
// as fast as it is read), 100 ms at a time; the pipe is made small so a level
// change shows up within a few hundred ms.
func (r *tuneRig) listen(path string) {
	fd, err := waitForFIFOOpen(r.ctx, path, syscall.O_RDONLY|syscall.O_NONBLOCK)
	if err != nil {
		return
	}
	const fSetPipeSz = 1031 // F_SETPIPE_SZ
	_, _, _ = syscall.Syscall(syscall.SYS_FCNTL, uintptr(fd), fSetPipeSz, 4096)
	go func() { <-r.ctx.Done(); syscall.Close(fd) }()
	buf := make([]byte, 3200)
	tick := time.NewTicker(100 * time.Millisecond)
	defer tick.Stop()
	for {
		select {
		case <-r.ctx.Done():
			return
		case <-tick.C:
		}
		n, _ := syscall.Read(fd, buf)
		n -= n % 4
		peak := -999.0
		for i := 0; i+4 <= n; i += 4 {
			v := math.Abs(float64(int32(binary.LittleEndian.Uint32(buf[i:]))))
			if v > 0 {
				if d := 20 * math.Log10(v/2147483648.0); d > peak {
					peak = d
				}
			}
		}
		r.mu.Lock()
		r.peak = peak
		if n > 0 {
			r.heard = time.Now()
		}
		r.mu.Unlock()
	}
}

func (r *tuneRig) fail(format string, args ...any) {
	r.t.Helper()
	r.t.Logf("control port said: %q", r.said)
	r.t.Logf("mercury log:\n%s", r.log())
	r.t.Fatalf(format, args...)
}

func (r *tuneRig) send(line string) {
	r.t.Helper()
	if _, err := r.conn.Write([]byte(line + "\r")); err != nil {
		r.fail("write %q: %v", line, err)
	}
}

// The next line starting with prefix; fails on a line starting with any of stop.
func (r *tuneRig) await(prefix string, within time.Duration, stop ...string) {
	r.t.Helper()
	deadline := time.After(within)
	for {
		select {
		case l, ok := <-r.lines:
			if !ok {
				r.fail("the control port closed before %q", prefix)
			}
			r.said = append(r.said, l)
			if strings.HasPrefix(l, prefix) {
				return
			}
			for _, s := range stop {
				if strings.HasPrefix(l, s) {
					r.fail("%q before %q", l, prefix)
				}
			}
		case <-deadline:
			r.fail("no %q within %v", prefix, within)
		}
	}
}

// TUNE <dbfs>, answered OK.
func (r *tuneRig) tune(dbfs float64) {
	r.t.Helper()
	r.send(fmt.Sprintf("TUNE %g", dbfs))
	r.await("OK", 5*time.Second, "WRONG")
}

// Waits until the tone on the TX audio is at dbfs (within 0.5 dB).
func (r *tuneRig) toneAt(dbfs float64, within time.Duration) {
	r.t.Helper()
	end := time.Now().Add(within)
	var last float64
	for time.Now().Before(end) {
		r.mu.Lock()
		last = r.peak
		r.mu.Unlock()
		if math.Abs(last-dbfs) < 0.5 {
			return
		}
		time.Sleep(50 * time.Millisecond)
	}
	r.fail("tone not at %.1f dBFS within %v: last 100 ms peaked at %.1f dBFS", dbfs, within, last)
}

// Re-issuing TUNE while the tone is on changes its level, without unkeying.
// (It used to be refused: the tone's own PTT looked like a burst in flight.)
func TestTuneReissuedRetunesTheLevel(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()
	r := startTuneRig(ctx, t)

	r.tune(-20)
	r.await("PTT ON", 5*time.Second)
	r.toneAt(-20, 5*time.Second)

	r.tune(-10) // answered OK, no PTT OFF in between
	r.toneAt(-10, 5*time.Second)
	if strings.Contains(strings.Join(r.said, "\n"), "PTT OFF") {
		r.fail("unkeyed while retuning")
	}
	if !strings.Contains(r.log(), "tuning carrier level set to -10.0 dBFS") {
		r.fail("no log of the new level")
	}

	r.send("TUNE OFF")
	r.await("OK", 5*time.Second)
	r.await("PTT OFF", 5*time.Second)
}

// After the 60 s safety limit ends a tone, a TUNE keys a new one.  Before, the
// stale tone thread made it a "retune": OK and a level logged, nothing on the
// air until a TUNE OFF.
func TestTuneAfterTheSafetyLimitKeysAgain(t *testing.T) {
	if testing.Short() {
		t.Skip("waits out the 60 s safety limit")
	}
	ctx, cancel := context.WithTimeout(context.Background(), 150*time.Second)
	defer cancel()
	r := startTuneRig(ctx, t)

	r.tune(-20)
	r.await("PTT ON", 5*time.Second)
	r.toneAt(-20, 5*time.Second)
	r.await("PTT OFF", 70*time.Second) // the safety limit, with no TUNE OFF
	if !strings.Contains(r.log(), "safety limit reached") {
		r.fail("unkeyed, but not by the safety limit")
	}

	r.tune(-10)
	r.await("PTT ON", 5*time.Second)
	r.toneAt(-10, 5*time.Second)

	r.send("TUNE OFF")
	r.await("OK", 5*time.Second)
	r.await("PTT OFF", 5*time.Second)
}

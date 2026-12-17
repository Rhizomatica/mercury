package integration

import (
	"bufio"
	"context"
	"errors"
	"fmt"
	"io"
	"math/rand"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"
)

var (
	portAllocMu sync.Mutex
	usedPorts   = make(map[int]struct{})
)

const (
	controlPortTimeout = 6 * time.Second
	commandTimeout     = 2 * time.Second
	// Mercury's shutdown is deliberately ordered (the main loop polls the
	// shutdown flag at 500 ms, then joins the audio threads and frees the
	// persistent FreeDV mode pool).  A plain build exits well under a second,
	// but sanitizer-instrumented builds (the ASan/TSan CI jobs) stretch that
	// same sequence past 3 s.  stopProcess waits event-driven on process
	// exit, so a generous budget costs nothing when shutdown is fast.
	processStopTimeout = 15 * time.Second
)

func TestMercurySingleProcessNullControl(t *testing.T) {
	runSingleProcessControlTest(t, []string{"-x", "null"}, "null")
}

func TestMercurySingleProcessFIFOControl(t *testing.T) {
	if runtime.GOOS == "windows" {
		t.Skip("FIFO control test requires POSIX FIFOs")
	}
	rxPath, txPath, cleanup := createFIFOAudioPaths(t)
	defer cleanup()
	runSingleProcessControlTest(t, []string{"-x", "fifo", "-i", rxPath, "-o", txPath}, "fifo")
}

func runSingleProcessControlTest(t *testing.T, audioArgs []string, backendName string) {
	t.Helper()
	repoRoot := mustRepoRoot(t)
	bin := locateOrBuildMercury(t, repoRoot)

	basePort := freePortPair(t)
	broadcastPort := freePort(t)
	for broadcastPort == basePort || broadcastPort == basePort+1 {
		broadcastPort = freePort(t)
	}

	stdout, stderr := tempLogFiles(t)
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	args := append([]string{}, audioArgs...)
	args = append(args,
		"-p", fmt.Sprint(basePort),
		"-b", fmt.Sprint(broadcastPort),
		"-m", "1",
		"-C", filepath.Join(t.TempDir(), "missing-mercury.ini"),
	)
	cmd := exec.CommandContext(ctx, bin, args...)
	cmd.Dir = repoRoot
	cmd.Stdout = stdout
	cmd.Stderr = stderr

	if err := startChild(cmd); err != nil {
		t.Fatalf("start mercury -x %s: %v", backendName, err)
	}
	proc := waitForProcess(cmd)
	defer func() {
		if err := stopProcess(t, cmd, proc, stdout.Name(), stderr.Name()); err != nil && !t.Failed() {
			t.Log(err)
		}
	}()

	conn, err := waitForTCP(ctx, "127.0.0.1", basePort, controlPortTimeout, proc)
	if err != nil {
		printLogs(t, stdout.Name(), stderr.Name())
		t.Fatalf("Mercury -x %s did not open TCP control port: %v", backendName, err)
	}
	defer conn.Close()

	rw := bufio.NewReadWriter(bufio.NewReader(conn), bufio.NewWriter(conn))
	for _, tc := range []struct {
		command    string
		want       string
		drainAfter string // if non-empty, read one more CR-terminated line and check prefix
	}{
		{command: "MYCALL TESTA", want: "OK", drainAfter: "REGISTERED TESTA"},
		{command: "LISTEN ON", want: "OK"},
		{command: "BUFFER", want: "BUFFER"},
	} {
		got := sendControlCommand(t, conn, rw, tc.command)
		if !strings.HasPrefix(got, tc.want) {
			printLogs(t, stdout.Name(), stderr.Name())
			t.Fatalf("%q response = %q, want prefix %q", tc.command, got, tc.want)
		}
		if tc.drainAfter != "" {
			if err := conn.SetDeadline(time.Now().Add(commandTimeout)); err != nil {
				t.Fatal(err)
			}
			line, err := rw.ReadString('\r')
			if err != nil {
				printLogs(t, stdout.Name(), stderr.Name())
				t.Fatalf("drain after %q: %v", tc.command, err)
			}
			line = strings.TrimSuffix(line, "\r")
			if !strings.HasPrefix(line, tc.drainAfter) {
				printLogs(t, stdout.Name(), stderr.Name())
				t.Fatalf("unsolicited after %q: got %q, want prefix %q", tc.command, line, tc.drainAfter)
			}
		}
	}

	select {
	case <-proc.done:
		printLogs(t, stdout.Name(), stderr.Name())
		t.Fatalf("mercury exited during control test: %v", proc.err)
	default:
	}

	if err := stopProcess(t, cmd, proc, stdout.Name(), stderr.Name()); err != nil {
		t.Fatal(err)
	}
}

func createFIFOAudioPaths(t *testing.T) (rxPath, txPath string, cleanup func()) {
	t.Helper()
	dir := t.TempDir()
	rxPath = filepath.Join(dir, "rx.s32le.fifo")
	txPath = filepath.Join(dir, "tx.s32le.fifo")
	for _, path := range []string{rxPath, txPath} {
		if err := syscall.Mkfifo(path, 0600); err != nil {
			t.Fatalf("mkfifo %s: %v", path, err)
		}
	}

	var keepers []*os.File
	for _, path := range []string{rxPath, txPath} {
		fd, err := syscall.Open(path, syscall.O_RDWR|syscall.O_NONBLOCK, 0600)
		if err != nil {
			for _, f := range keepers {
				_ = f.Close()
			}
			t.Fatalf("open FIFO keeper %s: %v", path, err)
		}
		keepers = append(keepers, os.NewFile(uintptr(fd), path))
	}

	return rxPath, txPath, func() {
		for _, f := range keepers {
			_ = f.Close()
		}
	}
}

type processWait struct {
	done chan struct{}
	err  error
}

func waitForProcess(cmd *exec.Cmd) *processWait {
	pw := &processWait{done: make(chan struct{})}
	go func() {
		pw.err = cmd.Wait()
		close(pw.done)
	}()
	return pw
}

func mustRepoRoot(t *testing.T) string {
	t.Helper()
	wd, err := os.Getwd()
	if err != nil {
		t.Fatal(err)
	}
	root, err := filepath.Abs(filepath.Join(wd, "..", ".."))
	if err != nil {
		t.Fatal(err)
	}
	return root
}

func locateOrBuildMercury(t *testing.T, repoRoot string) string {
	t.Helper()
	if env := os.Getenv("MERCURY_BIN"); env != "" {
		if executableExists(env) {
			return env
		}
		t.Fatalf("MERCURY_BIN is set but not executable: %s", env)
	}

	name := "mercury"
	if runtime.GOOS == "windows" {
		name = "mercury.exe"
	}
	candidate := filepath.Join(repoRoot, name)
	if executableExists(candidate) {
		return candidate
	}

	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Minute)
	defer cancel()
	if _, err := exec.LookPath("make"); err != nil {
		t.Skipf("root Mercury binary not found at %s and make is not available to build it; set MERCURY_BIN or install make", candidate)
	}
	build := exec.CommandContext(ctx, "make", "-C", repoRoot)
	out, err := build.CombinedOutput()
	if err != nil {
		t.Fatalf("locate/build %s failed: %v\n%s", candidate, err, string(out))
	}
	if !executableExists(candidate) {
		t.Fatalf("build completed but binary was not found: %s", candidate)
	}
	return candidate
}

func executableExists(path string) bool {
	info, err := os.Stat(path)
	return err == nil && !info.IsDir()
}

func tempLogFiles(t *testing.T) (*os.File, *os.File) {
	t.Helper()
	dir := t.TempDir()
	stdout, err := os.Create(filepath.Join(dir, "mercury.stdout.log"))
	if err != nil {
		t.Fatal(err)
	}
	stderr, err := os.Create(filepath.Join(dir, "mercury.stderr.log"))
	if err != nil {
		_ = stdout.Close()
		t.Fatal(err)
	}
	t.Cleanup(func() {
		_ = stdout.Close()
		_ = stderr.Close()
	})
	return stdout, stderr
}

// The ports the harness hands to Mercury come from below the kernel's ephemeral
// range.  A port is checked free, released, and only then bound by the Mercury
// process, and an outgoing connection takes its source port from the ephemeral
// range in that gap: the harness's own dial loops (waitForTCP retries a
// connection to the other station while it starts) do, and so do the stations'.
// A port in use as a connection's source port cannot be bound by a server, with
// SO_REUSEADDR or without, so Mercury exited with "bind ... Address already in
// use" (the random-seed integration job on #803: station B's control port, 0.03 s
// after it started).  Ports outside the ephemeral range cannot be taken that way.
const (
	harnessPortLow  = 20000 // the lowest port the harness hands out
	harnessPortSpan = 101   // base+1 and base+100 follow a base
	ephemeralFile   = "/proc/sys/net/ipv4/ip_local_port_range"
)

// ephemeralPortRange is the kernel's range for an outgoing connection's source
// port: the system's where it says (Linux), else Linux's default.
func ephemeralPortRange() (lo, hi int) {
	lo, hi = 32768, 60999
	if b, err := os.ReadFile(ephemeralFile); err == nil {
		var l, h int
		if n, _ := fmt.Sscanf(strings.TrimSpace(string(b)), "%d %d", &l, &h); n == 2 && l > 0 && h >= l {
			lo, hi = l, h
		}
	}
	return lo, hi
}

// harnessPortWindow is the range bases are drawn from: below the ephemeral
// range, with room for base+100 under it; ok is false when that leaves too
// little (the caller then falls back to the kernel's pick).
func harnessPortWindow() (lo, hi int, ok bool) {
	ephLo, _ := ephemeralPortRange()
	lo, hi = harnessPortLow, ephLo-1-harnessPortSpan
	return lo, hi, hi-lo >= 1000
}

var portRand = rand.New(rand.NewSource(time.Now().UnixNano() ^ int64(os.Getpid())<<20))

// windowPorts returns a base below the ephemeral range, none of whose ports
// (base, and base+extra for each of extras) is in use or already handed out; it
// reports false when the window is not available or no base fits.  The caller
// holds portAllocMu.
func windowPorts(extras ...int) (int, bool) {
	lo, hi, ok := harnessPortWindow()
	if !ok {
		return 0, false
	}
	span := hi - lo + 1
	start := portRand.Intn(span)
	for i := 0; i < span; i++ {
		base := lo + (start+i)%span
		ports := append([]int{base}, func() []int {
			o := make([]int, len(extras))
			for k, e := range extras {
				o[k] = base + e
			}
			return o
		}()...)
		taken := false
		for _, p := range ports {
			if _, used := usedPorts[p]; used {
				taken = true
				break
			}
		}
		if taken {
			continue
		}
		// Free on every address Mercury binds (it listens on 0.0.0.0).
		var lns []net.Listener
		free := true
		for _, p := range ports {
			ln, err := net.Listen("tcp4", fmt.Sprintf("0.0.0.0:%d", p))
			if err != nil {
				free = false
				break
			}
			lns = append(lns, ln)
		}
		for _, ln := range lns {
			_ = ln.Close()
		}
		if !free {
			continue
		}
		for _, p := range ports {
			usedPorts[p] = struct{}{}
		}
		return base, true
	}
	return 0, false
}

func freePort(t *testing.T) int {
	t.Helper()
	portAllocMu.Lock()
	defer portAllocMu.Unlock()

	if port, ok := windowPorts(); ok {
		return port
	}
	for i := 0; i < 50; i++ {
		ln, err := net.Listen("tcp", "127.0.0.1:0")
		if err != nil {
			t.Fatal(err)
		}
		port := ln.Addr().(*net.TCPAddr).Port
		_ = ln.Close()
		if _, used := usedPorts[port]; used {
			continue
		}
		usedPorts[port] = struct{}{}
		return port
	}
	t.Fatal("could not allocate a unique TCP port")
	return 0
}

func freePortPair(t *testing.T) int {
	t.Helper()
	portAllocMu.Lock()
	defer portAllocMu.Unlock()

	if base, ok := windowPorts(1, 100); ok {
		return base
	}
	for i := 0; i < 50; i++ {
		baseLn, err := net.Listen("tcp", "127.0.0.1:0")
		if err != nil {
			t.Fatal(err)
		}
		base := baseLn.Addr().(*net.TCPAddr).Port
		if base > 65435 {
			_ = baseLn.Close()
			continue
		}

		ports := []int{base, base + 1, base + 100}
		alreadyUsed := false
		for _, port := range ports {
			if _, used := usedPorts[port]; used {
				alreadyUsed = true
				break
			}
		}
		if alreadyUsed {
			_ = baseLn.Close()
			continue
		}

		dataLn, dataErr := net.Listen("tcp", fmt.Sprintf("127.0.0.1:%d", base+1))
		bcastLn, bcastErr := net.Listen("tcp", fmt.Sprintf("127.0.0.1:%d", base+100))
		_ = baseLn.Close()
		if dataErr != nil || bcastErr != nil {
			if dataLn != nil {
				_ = dataLn.Close()
			}
			if bcastLn != nil {
				_ = bcastLn.Close()
			}
			continue
		}
		_ = dataLn.Close()
		_ = bcastLn.Close()
		for _, port := range ports {
			usedPorts[port] = struct{}{}
		}
		return base
	}
	t.Fatal("could not allocate Mercury control/data/broadcast ports")
	return 0
}

func waitForTCP(ctx context.Context, host string, port int, timeout time.Duration, proc *processWait) (net.Conn, error) {
	deadline := time.Now().Add(timeout)
	addr := fmt.Sprintf("%s:%d", host, port)
	var lastErr error
	for time.Now().Before(deadline) {
		select {
		case <-ctx.Done():
			return nil, ctx.Err()
		case <-proc.done:
			err := proc.err
			if err == nil {
				err = errors.New("process exited")
			}
			return nil, err
		default:
		}

		conn, err := net.DialTimeout("tcp", addr, 200*time.Millisecond)
		if err == nil {
			return conn, nil
		}
		lastErr = err
		time.Sleep(100 * time.Millisecond)
	}
	return nil, fmt.Errorf("timed out waiting for %s: %w", addr, lastErr)
}

func sendControlCommand(t *testing.T, conn net.Conn, rw *bufio.ReadWriter, command string) string {
	t.Helper()
	if err := conn.SetDeadline(time.Now().Add(commandTimeout)); err != nil {
		t.Fatal(err)
	}
	if _, err := rw.WriteString(command + "\r"); err != nil {
		t.Fatalf("write %q: %v", command, err)
	}
	if err := rw.Flush(); err != nil {
		t.Fatalf("flush %q: %v", command, err)
	}
	// VARA's station status follows REGISTERED unasked (ENCRYPTION READY or
	// DISABLED), as VARA sends it; a host reads past it, and so do these tests.
	for {
		line, err := rw.ReadString('\r')
		if err != nil {
			t.Fatalf("read response for %q: %v", command, err)
		}
		line = strings.TrimSuffix(line, "\r")
		if line == "ENCRYPTION READY" || line == "ENCRYPTION DISABLED" {
			continue
		}
		// ...REGISTERED, which also comes unasked as a client reconnects with
		// the callsign already set...
		if strings.HasPrefix(line, "REGISTERED ") && !strings.HasPrefix(command, "MYCALL") {
			continue
		}
		// ...and the periodic BUFFER report, which may come at any moment.
		if strings.HasPrefix(line, "BUFFER ") && !strings.HasPrefix(command, "BUFFER") {
			continue
		}
		return line
	}
}

func stopProcess(t *testing.T, cmd *exec.Cmd, proc *processWait, stdoutPath, stderrPath string) error {
	t.Helper()
	if cmd.Process == nil {
		return nil
	}

	select {
	case <-proc.done:
		return nil
	default:
	}

	if runtime.GOOS != "windows" {
		_ = cmd.Process.Signal(os.Interrupt)
	} else {
		_ = cmd.Process.Kill()
	}

	select {
	case <-proc.done:
		// A clean exit still carries the shutdown-time diagnostics (the
		// answerer never disconnects, so that is the only place its trace
		// is printed); surface them when the test has already failed.
		if t.Failed() {
			printLogs(t, stdoutPath, stderrPath)
		}
		return nil
	case <-time.After(processStopTimeout):
		_ = cmd.Process.Kill()
		select {
		case <-proc.done:
		case <-time.After(time.Second):
		}
		printLogs(t, stdoutPath, stderrPath)
		return fmt.Errorf("mercury did not stop within %s; killed process", processStopTimeout)
	}
}

func printLogs(t *testing.T, stdoutPath, stderrPath string) {
	t.Helper()
	for _, path := range []string{stdoutPath, stderrPath} {
		f, err := os.Open(path)
		if err != nil {
			t.Logf("%s: %v", path, err)
			continue
		}
		data, _ := io.ReadAll(f)
		_ = f.Close()
		t.Logf("===== %s =====\n%s", filepath.Base(path), string(data))
	}
}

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
// UDP ports (freeUDPPort, the diversity input) come from the same window: a UDP
// socket bound to port 0 takes one from the ephemeral range as well.
const (
	harnessPortLow  = 20000 // the lowest port the harness hands out
	harnessPortSpan = 100   // a pair's broadcast port is base+100
	harnessPortMin  = 1000  // the narrowest window worth drawing from
	ephemeralFile   = "/proc/sys/net/ipv4/ip_local_port_range"
)

// ephemeralPortRange is the kernel's range for an outgoing connection's source
// port: the system's where it says (Linux), else Linux's default.  macOS and the
// BSDs start theirs higher (49152), so the default errs on the safe side there.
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

// harnessPortWindow is the range every handed-out port lies in: below the
// ephemeral range.  ok is false when that leaves too little room for a pair's
// base and its base+100 (the caller then falls back to the kernel's pick).
func harnessPortWindow() (lo, hi int, ok bool) {
	ephLo, _ := ephemeralPortRange()
	lo, hi = harnessPortLow, ephLo-1
	return lo, hi, hi-harnessPortSpan-lo >= harnessPortMin
}

var portRand = rand.New(rand.NewSource(time.Now().UnixNano() ^ int64(os.Getpid())<<20))

// hasIPv6 says whether this host can listen on IPv6 at all; where it cannot, a
// port is checked on IPv4 only.
var (
	ipv6Once sync.Once
	ipv6OK   bool
)

func hasIPv6() bool {
	ipv6Once.Do(func() {
		if ln, err := net.Listen("tcp6", "[::1]:0"); err == nil {
			_ = ln.Close()
			ipv6OK = true
		}
	})
	return ipv6OK
}

// portFree says whether port p is free for proto ("tcp" or "udp") on every
// address something might bind it on: 0.0.0.0, which is what Mercury binds,
// and [::] where the host has IPv6, so a port held by an IPv6-only listener (a
// rigctld, say) is not handed out either.  Go sets IPV6_V6ONLY on a "tcp6" or
// "udp6" socket, so the two checks do not collide with each other.
func portFree(proto string, p int) bool {
	nets := []string{proto + "4"}
	if hasIPv6() {
		nets = append(nets, proto+"6")
	}
	var closers []io.Closer
	defer func() {
		for _, c := range closers {
			_ = c.Close()
		}
	}()
	for _, n := range nets {
		host := "0.0.0.0"
		if strings.HasSuffix(n, "6") {
			host = "::"
		}
		addr := net.JoinHostPort(host, fmt.Sprint(p))
		var c io.Closer
		var err error
		if proto == "udp" {
			c, err = net.ListenPacket(n, addr)
		} else {
			c, err = net.Listen(n, addr)
		}
		if err != nil {
			return false
		}
		closers = append(closers, c)
	}
	return true
}

// Ports are also claimed across processes: two `go test` runs on one machine
// (two worktrees, say) each keep their own usedPorts and could hand out the same
// port.  A claim is a write lock on byte p of one lock file per user, held until
// the process exits, when the kernel drops it: nothing is left behind to clean
// up.  fcntl locks belong to the process, so a second claim from this process
// succeeds; usedPorts keeps those apart.
var (
	portLockOnce sync.Once
	portLock     *os.File // never closed: closing any descriptor of it drops every claim
)

func portLockFile() *os.File {
	portLockOnce.Do(func() {
		path := filepath.Join(os.TempDir(), fmt.Sprintf("mercury-harness-ports-%d.lock", os.Getuid()))
		// On failure nil: no coordination across processes, every claim holds.
		portLock, _ = os.OpenFile(path, os.O_CREATE|os.O_RDWR, 0600)
	})
	return portLock
}

// claimPort takes port p for this process, or reports false when another
// process holds it.
func claimPort(p int) bool {
	f := portLockFile()
	if f == nil {
		return true
	}
	lk := syscall.Flock_t{Type: syscall.F_WRLCK, Whence: io.SeekStart, Start: int64(p), Len: 1}
	err := syscall.FcntlFlock(f.Fd(), syscall.F_SETLK, &lk)
	if err == nil {
		return true
	}
	// Held by another process; any other failure means locks do not work
	// here, and the claim holds without them.
	return !errors.Is(err, syscall.EAGAIN) && !errors.Is(err, syscall.EACCES)
}

// windowPorts returns a base below the ephemeral range such that none of its
// ports (base, and base+extra for each of extras) is in use for proto, handed
// out already, or claimed by another process; it reports false when the window
// is not available or no base fits.  The caller holds portAllocMu.
func windowPorts(proto string, extras ...int) (int, bool) {
	lo, hi, ok := harnessPortWindow()
	if !ok {
		return 0, false
	}
	top := hi
	for _, e := range extras {
		if hi-e < top {
			top = hi - e
		}
	}
	span := top - lo + 1
	start := portRand.Intn(span)
next:
	for i := 0; i < span; i++ {
		base := lo + (start+i)%span
		ports := []int{base}
		for _, e := range extras {
			ports = append(ports, base+e)
		}
		for _, p := range ports {
			if _, used := usedPorts[p]; used {
				continue next
			}
		}
		for _, p := range ports {
			if !portFree(proto, p) {
				continue next
			}
		}
		// Claimed last: a claim is not given back, so only ports that will
		// be handed out are claimed.  One that another process holds after
		// its siblings were claimed leaves those claimed and unused, which
		// costs nothing but a few ports of the window.
		for _, p := range ports {
			if !claimPort(p) {
				continue next
			}
		}
		for _, p := range ports {
			usedPorts[p] = struct{}{}
		}
		return base, true
	}
	return 0, false
}

// The fallback is the race the window exists to avoid, so a run that takes it
// says so, once.
var portFallbackOnce sync.Once

func logPortFallback(t *testing.T) {
	t.Helper()
	portFallbackOnce.Do(func() {
		lo, hi := ephemeralPortRange()
		t.Logf("harness ports: no free room below the ephemeral range %d-%d, so ports "+
			"come from the kernel's pick, which an outgoing connection can take "+
			"before Mercury binds it", lo, hi)
	})
}

func freePort(t *testing.T) int {
	t.Helper()
	portAllocMu.Lock()
	defer portAllocMu.Unlock()

	if port, ok := windowPorts("tcp"); ok {
		return port
	}
	logPortFallback(t)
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

// freeUDPPort finds a UDP port nobody holds right now.
func freeUDPPort(t *testing.T) int {
	t.Helper()
	portAllocMu.Lock()
	defer portAllocMu.Unlock()

	if port, ok := windowPorts("udp"); ok {
		return port
	}
	logPortFallback(t)
	for i := 0; i < 50; i++ {
		c, err := net.ListenPacket("udp", "127.0.0.1:0")
		if err != nil {
			t.Fatalf("udp port: %v", err)
		}
		port := c.LocalAddr().(*net.UDPAddr).Port
		_ = c.Close()
		if _, used := usedPorts[port]; used {
			continue
		}
		usedPorts[port] = struct{}{}
		return port
	}
	t.Fatal("could not allocate a unique UDP port")
	return 0
}

func freePortPair(t *testing.T) int {
	t.Helper()
	portAllocMu.Lock()
	defer portAllocMu.Unlock()

	if base, ok := windowPorts("tcp", 1, harnessPortSpan); ok {
		return base
	}
	logPortFallback(t)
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
		// ...and the SNR reports (SN) of frames it hears, a CALL included,
		// listening or not, but not the answer to an SN command...
		if strings.HasPrefix(line, "SN ") && command != "SN" {
			continue
		}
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

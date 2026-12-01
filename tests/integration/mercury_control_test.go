package integration

import (
	"bufio"
	"context"
	"errors"
	"fmt"
	"io"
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

func freePort(t *testing.T) int {
	t.Helper()
	portAllocMu.Lock()
	defer portAllocMu.Unlock()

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

//go:build !windows

package integration

import (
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

// A host that starts Mercury and sends CONNECT as soon as the port opens: the
// first CALL of an MFSK-only station goes out on MFSK.  The TX thread still
// held a "not ready" from before the ARQ came up, did not switch mode, and
// sent the 98-byte CALL as seven raw DATAC16 frames: the call connected some
// 80 s late, on the 500 Hz MFSK.  A race (8 starts in 10 here), so four starts.
func TestMercuryCallRightAfterStartupKeepsItsMode(t *testing.T) {
	repoRoot := mustRepoRoot(t)
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Minute)
	defer cancel()
	bin := locateOrBuildMercury(t, repoRoot)

	for i := 0; i < 4; i++ {
		callRightAfterStartup(ctx, t, bin, repoRoot)
	}
}

func callRightAfterStartup(ctx context.Context, t *testing.T, bin, repoRoot string) {
	t.Helper()
	dir := t.TempDir()
	rx, tx := filepath.Join(dir, "rx.fifo"), filepath.Join(dir, "tx.fifo")
	for _, p := range []string{rx, tx} {
		if err := syscall.Mkfifo(p, 0600); err != nil {
			t.Fatalf("mkfifo %s: %v", p, err)
		}
		// Both ends open here, so Mercury never blocks opening its own.
		f, err := os.OpenFile(p, os.O_RDWR, 0)
		if err != nil {
			t.Fatalf("open %s: %v", p, err)
		}
		defer f.Close()
	}
	ini := filepath.Join(dir, "mercury.ini")
	if err := os.WriteFile(ini, []byte("[arq]\nmfsk_tx_only = true\n"), 0600); err != nil {
		t.Fatal(err)
	}

	port := freePortPair(t)
	stdout, stderr := tempLogFilesNamed(t, "startup")
	cmd := exec.CommandContext(ctx, bin, "-C", ini, "-x", "fifo", "-i", rx, "-o", tx,
		"-p", fmt.Sprint(port), "-b", fmt.Sprint(port+100), "-v")
	cmd.Dir = repoRoot
	cmd.Stdout, cmd.Stderr = stdout, stderr
	if err := startChild(cmd); err != nil {
		t.Fatalf("start mercury: %v", err)
	}
	proc := waitForProcess(cmd)
	defer func() { _ = stopProcess(t, cmd, proc, stdout.Name(), stderr.Name()) }()

	// Not waitForTCP: its pause between tries can outlast the window.
	var conn net.Conn
	for deadline := time.Now().Add(controlPortTimeout); ; time.Sleep(time.Millisecond) {
		var err error
		if conn, err = net.Dial("tcp", fmt.Sprintf("127.0.0.1:%d", port)); err == nil {
			break
		}
		if time.Now().After(deadline) {
			printLogs(t, stdout.Name(), stderr.Name())
			t.Fatalf("control port: %v", err)
		}
	}
	defer conn.Close()
	if _, err := conn.Write([]byte("MYCALL TESTA\rCONNECT TESTA TESTB\r")); err != nil {
		t.Fatal(err)
	}

	for deadline := time.Now().Add(15 * time.Second); time.Now().Before(deadline); time.Sleep(50 * time.Millisecond) {
		out, _ := os.ReadFile(stdout.Name())
		errOut, _ := os.ReadFile(stderr.Name())
		log := string(out) + string(errOut)
		_, call, calling := strings.Cut(log, "-> CALLING")
		before, _, keyed := strings.Cut(call, "PTT ON")
		if !calling || !keyed {
			continue
		}
		if !strings.Contains(before, "Switched modem mode to 100 (MFSK)") {
			printLogs(t, stdout.Name(), stderr.Name())
			t.Fatal("the first CALL was not keyed on MFSK")
		}
		return
	}
	printLogs(t, stdout.Name(), stderr.Name())
	t.Fatal("no CALL keyed within 15 s of CONNECT")
}

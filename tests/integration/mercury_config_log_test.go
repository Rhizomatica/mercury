package integration

import (
	"context"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"
)

// The daemon logs what its configuration file actually set, one line a
// key, at startup: a tester's log answers "why is it on 2300" or "did my
// [arq] key take" without the station.  This runs one with an ini that
// sets three live keys, one of them replaced by -p, and one key this
// version no longer reads, and reads them back from the file log (-L).
func TestMercuryConfigLogSettings(t *testing.T) {
	repoRoot := mustRepoRoot(t)
	bin := locateOrBuildMercury(t, repoRoot)

	basePort := freePortPair(t)
	broadcastPort := freePort(t)
	for broadcastPort == basePort || broadcastPort == basePort+1 {
		broadcastPort = freePort(t)
	}

	dir := t.TempDir()
	ini := filepath.Join(dir, "mercury.ini")
	iniBody := "[main]\ncallsign = TESTCFG\nlog_utc = true\narq_tcp_base_port = 2300\n" +
		"[arq]\nkeepalive_interval_s = 30\n" + // removed: ignored, and named so
		"[audio]\nrx_early_stp = true\n" // a typo: unknown, and named so, not left looking live
	if err := os.WriteFile(ini, []byte(iniBody), 0o644); err != nil {
		t.Fatalf("write ini: %v", err)
	}
	logPath := filepath.Join(dir, "mercury.log")

	stdout, stderr := tempLogFiles(t)
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	cmd := exec.CommandContext(ctx, bin,
		"-x", "null",
		"-p", strconv.Itoa(basePort), "-b", strconv.Itoa(broadcastPort),
		"-m", "1",
		"-C", ini,
		"-L", logPath,
	)
	cmd.Dir = repoRoot
	cmd.Stdout = stdout
	cmd.Stderr = stderr
	if err := cmd.Start(); err != nil {
		t.Fatalf("start mercury: %v", err)
	}
	proc := waitForProcess(cmd)

	// The dump is written while the engine starts, well before the control
	// port opens; poll the file for the summary line, then assert the rest.
	want := []string{
		"main:callsign = TESTCFG",
		"main:log_utc = true",
		// The file says 2300; -p is what the daemon listens on, and says so.
		"main:arq_tcp_base_port = 2300 (overridden: " + strconv.Itoa(basePort) + ")",
		"arq:keepalive_interval_s = 30 (removed: ignored)",
		"audio:rx_early_stp = true (unknown: not read)",
		// -b and -x set keys the file does not write: named all the same.
		"main:broadcast_tcp_port = " + strconv.Itoa(broadcastPort) +
			" (not in the file: set at startup, else 8100)",
		"main:sound_system = null (not in the file: set at startup, else auto)",
		"3 settings, 3 not at default, 1 unknown key not read, 2 set at startup",
	}
	deadline := time.Now().Add(30 * time.Second)
	var body string
poll:
	for time.Now().Before(deadline) {
		if b, err := os.ReadFile(logPath); err == nil {
			body = string(b)
			if strings.Contains(body, "3 settings") {
				break poll
			}
		}
		select {
		case <-time.After(200 * time.Millisecond):
		case <-ctx.Done():
			break poll
		}
	}
	cancel()
	<-proc.done
	if !strings.Contains(body, "3 settings") {
		printLogs(t, stdout.Name(), stderr.Name())
		t.Fatalf("config dump never appeared in %s (ini %s)", logPath, ini)
	}
	for _, w := range want {
		if !strings.Contains(body, w) {
			t.Errorf("log missing %q; log:\n%s", w, body)
		}
	}
}

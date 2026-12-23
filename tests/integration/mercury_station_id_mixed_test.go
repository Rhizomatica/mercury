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
	"syscall"
	"testing"
	"time"
)

// A station with the ID on meets one from before it (#754, the plan's
// "Mixed versions"): a new caller and an old callee, then the reverse.
// The session must connect, carry data and end as before.  The new station
// sends its IDs; the old one never heard of the frame and must not care.
//
// It needs a build from before the ID, given as MERCURY_OLD_BIN, and skips
// otherwise:
//
//	git worktree add /tmp/old v1.9.28 && make -C /tmp/old
//	MERCURY_OLD_BIN=/tmp/old/mercury go test -run TestStationIdWithAnOldPeer -v
func TestStationIdWithAnOldPeer(t *testing.T) {
	oldBin := os.Getenv("MERCURY_OLD_BIN")
	if oldBin == "" {
		t.Skip("set MERCURY_OLD_BIN to a Mercury build from before the station ID")
	}
	if !executableExists(oldBin) {
		t.Fatalf("MERCURY_OLD_BIN is not executable: %s", oldBin)
	}
	repoRoot := mustRepoRoot(t)
	newBin := locateOrBuildMercury(t, repoRoot)

	t.Run("new calls old", func(t *testing.T) { stationIdMixed(t, repoRoot, newBin, oldBin, true) })
	t.Run("old calls new", func(t *testing.T) { stationIdMixed(t, repoRoot, oldBin, newBin, false) })
}

// stationIdMixed runs A (binA, the caller) against B (binB).  newIsA says
// which of the two has the ID; that one sends CWID ON.
func stationIdMixed(t *testing.T, repoRoot, binA, binB string, newIsA bool) {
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
	ctx, cancel := context.WithTimeout(context.Background(), 6*time.Minute)
	defer cancel()

	start := func(name, bin, rx, tx string, port int) (*exec.Cmd, *processWait, *os.File, *os.File) {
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
	cmdA, procA, outA, errA := start("A", binA, aRX, aTX, aPort)
	defer func() { _ = stopProcess(t, cmdA, procA, outA.Name(), errA.Name()) }()
	cmdB, procB, outB, errB := start("B", binB, bRX, bTX, bPort)
	defer func() { _ = stopProcess(t, cmdB, procB, outB.Name(), errB.Name()) }()
	logs := func() {
		printLogs(t, outA.Name(), errA.Name())
		printLogs(t, outB.Name(), errB.Name())
	}

	go pacedBridge(ctx, aTX, bRX, func() bool { return true })
	go pacedBridge(ctx, bTX, aRX, func() bool { return true })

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
	// The old one answers CWID ON with OK too, and does nothing with it.
	setup(connA, rwA, "TESTA", "CWID ON")
	setup(connB, rwB, "TESTB", "CWID ON", "LISTEN ON")
	_ = connA.SetDeadline(time.Time{})
	_ = connB.SetDeadline(time.Time{})
	newWho, newCall := "B", "TESTB"
	if newIsA {
		newWho, newCall = "A", "TESTA"
	}

	dataA, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", aPort+1), 5*time.Second)
	if err != nil {
		logs()
		t.Fatalf("A data port: %v", err)
	}
	defer dataA.Close()
	dataB, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", bPort+1), 5*time.Second)
	if err != nil {
		logs()
		t.Fatalf("B data port: %v", err)
	}
	defer dataB.Close()

	type line struct {
		at   time.Time
		who  string
		text string
	}
	lines := make(chan line, 256)
	read := func(who string, rw *bufio.ReadWriter) {
		for {
			l, err := rw.ReadString('\r')
			if err != nil {
				return
			}
			lines <- line{time.Now(), who, strings.TrimSuffix(l, "\r")}
		}
	}
	go read("A", rwA)
	go read("B", rwB)

	begin := time.Now()
	var seen []line
	show := func() string {
		var b strings.Builder
		for _, l := range seen {
			fmt.Fprintf(&b, "%6.1f %s %s\n", l.at.Sub(begin).Seconds(), l.who, l.text)
		}
		return b.String()
	}
	await := func(who, prefix string, within time.Duration) line {
		deadline := time.After(within)
		for {
			select {
			case l := <-lines:
				seen = append(seen, l)
				if l.who == who && strings.HasPrefix(l.text, prefix) {
					return l
				}
			case <-deadline:
				logs()
				t.Fatalf("%s never said %q within %v:\n%s", who, prefix, within, show())
			}
		}
	}
	has := func(who, prefix string, from int) bool {
		for _, l := range seen[from:] {
			if l.who == who && strings.HasPrefix(l.text, prefix) {
				return true
			}
		}
		return false
	}
	send := func(conn net.Conn, rw *bufio.ReadWriter, l string) {
		_ = conn.SetWriteDeadline(time.Now().Add(commandTimeout))
		if _, err := rw.WriteString(l + "\r"); err != nil {
			t.Fatal(err)
		}
		if err := rw.Flush(); err != nil {
			t.Fatal(err)
		}
	}

	// --- The call ---
	send(connA, rwA, "CONNECT TESTA TESTB")
	await("A", "CONNECTED", 120*time.Second)
	await("B", "CONNECTED", 30*time.Second)
	if newIsA && !has("A", "IDSENT TESTA", 0) {
		logs()
		t.Fatalf("the new caller connected without its ID first:\n%s", show())
	}

	// --- Data both ways ---
	msgA := []byte("from the caller: " + strings.Repeat("a", 47))
	msgB := []byte("from the callee: " + strings.Repeat("b", 47))
	if _, err := dataA.Write(msgA); err != nil {
		t.Fatal(err)
	}
	if got := readExactly(t, dataB, len(msgA), 2*time.Minute); string(got) != string(msgA) {
		logs()
		t.Fatalf("A to B: got %q", got)
	}
	if _, err := dataB.Write(msgB); err != nil {
		t.Fatal(err)
	}
	if got := readExactly(t, dataA, len(msgB), 2*time.Minute); string(got) != string(msgB) {
		logs()
		t.Fatalf("B to A: got %q", got)
	}

	// --- The end ---
	hangup := time.Now()
	send(connA, rwA, "DISCONNECT")
	discA := await("A", "DISCONNECTED", 120*time.Second)
	discB := await("B", "DISCONNECTED", 120*time.Second)
	sent := await(newWho, "IDSENT "+newCall, 90*time.Second)
	disc := discB
	if newIsA {
		disc = discA
	}
	// IDSENT comes when the ID has gone out: 3.7 s on the air after it keys.
	t.Logf("%s's ID out %.1f s after the hang-up, %.1f s after its DISCONNECTED",
		newWho, sent.at.Sub(hangup).Seconds(), sent.at.Sub(disc.at).Seconds())

	// Both still answer: the old one took the ID frames in its stride.
	time.Sleep(2 * time.Second)
	for _, p := range []struct {
		who  string
		conn net.Conn
		rw   *bufio.ReadWriter
	}{{"A", connA, rwA}, {"B", connB, rwB}} {
		send(p.conn, p.rw, "BUFFER")
		await(p.who, "BUFFER", 10*time.Second)
	}
	// The old one sends no ID and hears none it can name.  Checked after both
	// BUFFER replies, so a late line from it is read first (Rafael, #814).
	oldWho := "A"
	if newIsA {
		oldWho = "B"
	}
	for _, l := range seen {
		if l.who == oldWho && (strings.HasPrefix(l.text, "IDSENT") || strings.HasPrefix(l.text, "IDHEARD")) {
			logs()
			t.Fatalf("the old station said %q:\n%s", l.text, show())
		}
	}
	t.Logf("\n%s", show())
}

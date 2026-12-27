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

// The station ID (#754, datalink_arq/STATION-ID-PLAN.md, step 2): with CWID
// ON under the default [arq] station_id = allow, a station sends its ID alone
// and only with no session: before a call of its own (the CONNECT held until
// it is out) and once a session has ended.  A calls B, then hangs up:
//
//   - A's ID goes before its CALL: A's host hears IDSENT TESTA before
//     CONNECTED, and B hears it (IDHEARD TESTA) before it connects.
//   - After the session each sends one ID, A's first (5 s after its ARQ has
//     finished) and B's after it (8 s): A hears TESTB's and B hears TESTA's.
//   - B, the callee, holds its host (PENDING) from the session's end until
//     its ID is out (CANCELPENDING after IDSENT).
//   - A bare CWID says whether the ID is on.
//
// Then A calls again and, connected, hangs up and redials at once: its
// CONNECT is held through the teardown, its host told no DISCONNECTED for
// the old session, and one ID goes between the two calls.
func TestStationIdBeforeTheCallAndAfterTheSession(t *testing.T) {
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

	// Before CWID ON, a bare CWID says the ID is off (allow: the host decides).
	if got := sendControlCommand(t, connA, rwA, "CWID"); got != "CWID OFF" {
		logs()
		t.Fatalf("bare CWID before CWID ON: got %q, want CWID OFF", got)
	}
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
	setup(connA, rwA, "TESTA", "CWID ON")
	setup(connB, rwB, "TESTB", "CWID ON", "LISTEN ON")
	if got := sendControlCommand(t, connA, rwA, "CWID"); got != "CWID ON" {
		logs()
		t.Fatalf("bare CWID after CWID ON: got %q, want CWID ON", got)
	}
	_ = connA.SetDeadline(time.Time{})
	_ = connB.SetDeadline(time.Time{})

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
	send := func(conn net.Conn, rw *bufio.ReadWriter, l string) {
		if err := conn.SetWriteDeadline(time.Now().Add(commandTimeout)); err != nil {
			t.Fatal(err)
		}
		if _, err := rw.WriteString(l + "\r"); err != nil {
			t.Fatal(err)
		}
		if err := rw.Flush(); err != nil {
			t.Fatal(err)
		}
	}

	begin := time.Now()
	var seen []line
	show := func() string {
		var b strings.Builder
		for _, l := range seen {
			fmt.Fprintf(&b, "%6.1f %s %s\n", l.at.Sub(begin).Seconds(), l.who, l.text)
		}
		return b.String()
	}
	// Waits for who's line starting with prefix; the lines before it are kept.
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
	index := func(who, prefix string) int {
		for i, l := range seen {
			if l.who == who && strings.HasPrefix(l.text, prefix) {
				return i
			}
		}
		return -1
	}

	// --- Before the call ---
	send(connA, rwA, "CONNECT TESTA TESTB")
	await("A", "CONNECTED", 120*time.Second)
	if i := index("A", "IDSENT TESTA"); i < 0 {
		logs()
		t.Fatalf("A connected without IDSENT TESTA first:\n%s", show())
	}
	// B's first PENDING may be its arrival hold, which A's ID itself starts
	// (arq.c, arrival_hold): the call's is what comes after the ID.
	b := await("B", "CONNECTED", 30*time.Second)
	if i := index("B", "IDHEARD TESTA"); i < 0 || !seen[i].at.Before(b.at) {
		logs()
		t.Fatalf("B did not hear A's ID before the call:\n%s", show())
	}

	// --- After the session ---
	time.Sleep(3 * time.Second)
	mark := len(seen)
	send(connA, rwA, "DISCONNECT")
	await("A", "DISCONNECTED", 120*time.Second)
	await("B", "DISCONNECTED", 120*time.Second)
	aSent := await("A", "IDSENT TESTA", 90*time.Second)
	bSent := await("B", "IDSENT TESTB", 90*time.Second)
	// (A's IDSENT is awaited first: it comes first, or the order is wrong.)
	if !bSent.at.After(aSent.at) {
		logs()
		t.Fatalf("the callee's ID went before the caller's:\n%s", show())
	}
	// Each hears the other's; a line may have come before the one awaited.
	// B's before the call does not count: only past the mark.
	heard := func(who, prefix string) {
		for _, l := range seen[mark:] {
			if l.who == who && strings.HasPrefix(l.text, prefix) {
				return
			}
		}
		await(who, prefix, 30*time.Second)
	}
	heard("A", "IDHEARD TESTB")
	heard("B", "IDHEARD TESTA")
	// B's host held from its DISCONNECTED until its ID was out.
	bDisc, bPending, bCancel := -1, -1, -1
	for i, l := range seen[mark:] {
		switch {
		case l.who == "B" && l.text == "DISCONNECTED" && bDisc < 0:
			bDisc = i
		case l.who == "B" && l.text == "PENDING" && bDisc >= 0 && bPending < 0:
			bPending = i
		case l.who == "B" && l.text == "CANCELPENDING" && bPending >= 0 && bCancel < 0:
			bCancel = i
		}
	}
	bSentAt := -1
	for i, l := range seen[mark:] {
		if l.who == "B" && strings.HasPrefix(l.text, "IDSENT") {
			bSentAt = i
		}
	}
	if bPending < 0 || (bCancel >= 0 && bCancel < bSentAt) {
		logs()
		t.Fatalf("B's host was not held until its ID was out (PENDING %d, IDSENT %d, CANCELPENDING %d):\n%s",
			bPending, bSentAt, bCancel, show())
	}
	t.Logf("A's ID %.1f s and B's %.1f s after the hang-up",
		aSent.at.Sub(seen[mark].at).Seconds(), bSent.at.Sub(seen[mark].at).Seconds())

	// --- A redial during the teardown (Rafael, #791) ---
	// The quiet channel lets A's next ID go at once; then the session, and
	// A hangs up and calls again at once.  The CONNECT is held while the
	// teardown runs to its end: A's host hears no DISCONNECTED for the old
	// session, one ID that ends it and starts the new call, then CONNECTED.
	time.Sleep(2 * time.Second)
	send(connA, rwA, "CONNECT TESTA TESTB")
	await("A", "CONNECTED", 120*time.Second)
	await("B", "CONNECTED", 30*time.Second)
	time.Sleep(3 * time.Second)
	redial := len(seen)
	send(connA, rwA, "DISCONNECT")
	time.Sleep(200 * time.Millisecond)
	send(connA, rwA, "CONNECT TESTA TESTB")
	await("A", "CONNECTED", 180*time.Second)
	ids := 0
	for _, l := range seen[redial:] {
		if l.who != "A" {
			continue
		}
		if l.text == "DISCONNECTED" {
			logs()
			t.Fatalf("A's host was told DISCONNECTED for the session its redial ended:\n%s", show())
		}
		if strings.HasPrefix(l.text, "IDSENT") {
			ids++
		}
	}
	if ids != 1 {
		logs()
		t.Fatalf("A sent %d IDs between its redial and CONNECTED, want 1:\n%s", ids, show())
	}
	t.Logf("redial: CONNECTED %.1f s after the DISCONNECT:\n%s",
		seen[len(seen)-1].at.Sub(seen[redial].at).Seconds(), show())
}

// CWID ON is the control client's that sent it (#754 review).  A client that
// leaves takes it with it: the next client gets CWID OFF until it asks, so
// its CONNECT is not held for an ID and it hears no IDSENT or IDHEARD it
// never asked for.  CWID ON as a new client's first line holds.  And
// [arq] station_id = always_on is the station's, not a client's: every
// client gets the ID with it.
func TestStationIdCwidIsTheClients(t *testing.T) {
	repoRoot := mustRepoRoot(t)
	bin := locateOrBuildMercury(t, repoRoot)

	run := func(t *testing.T, ini string, steps func(client func() (net.Conn, *bufio.ReadWriter), leave func(net.Conn), fail func(string, ...any))) {
		basePort := freePortPair(t)
		broadcastPort := freePort(t)
		for broadcastPort == basePort || broadcastPort == basePort+1 {
			broadcastPort = freePort(t)
		}
		iniPath := filepath.Join(t.TempDir(), "mercury.ini")
		if ini != "" {
			if err := os.WriteFile(iniPath, []byte(ini), 0600); err != nil {
				t.Fatal(err)
			}
		}
		stdout, stderr := tempLogFiles(t)
		ctx, cancel := context.WithCancel(context.Background())
		defer cancel()
		cmd := exec.CommandContext(ctx, bin, "-x", "null",
			"-p", fmt.Sprint(basePort), "-b", fmt.Sprint(broadcastPort), "-C", iniPath)
		cmd.Dir = repoRoot
		cmd.Stdout = stdout
		cmd.Stderr = stderr
		if err := startChild(cmd); err != nil {
			t.Fatalf("start mercury: %v", err)
		}
		proc := waitForProcess(cmd)
		defer func() {
			if err := stopProcess(t, cmd, proc, stdout.Name(), stderr.Name()); err != nil && !t.Failed() {
				t.Log(err)
			}
		}()
		fail := func(format string, args ...any) {
			t.Helper()
			printLogs(t, stdout.Name(), stderr.Name())
			t.Fatalf(format, args...)
		}
		first := true
		client := func() (net.Conn, *bufio.ReadWriter) {
			if first {
				first = false
				c, err := waitForTCP(ctx, "127.0.0.1", basePort, controlPortTimeout, proc)
				if err != nil {
					fail("control port: %v", err)
				}
				return c, bufio.NewReadWriter(bufio.NewReader(c), bufio.NewWriter(c))
			}
			for end := time.Now().Add(10 * time.Second); time.Now().Before(end); time.Sleep(100 * time.Millisecond) {
				if c, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", basePort), time.Second); err == nil {
					return c, bufio.NewReadWriter(bufio.NewReader(c), bufio.NewWriter(c))
				}
			}
			fail("control port again")
			return nil, nil
		}
		// Mercury takes one host at a time: wait until it has seen this one go,
		// or the next is refused as a second host.
		leave := func(c net.Conn) {
			gone := func() int {
				return strings.Count(readLog(t, stdout.Name(), stderr.Name()), "Control client disconnected")
			}
			before := gone()
			c.Close()
			for end := time.Now().Add(10 * time.Second); gone() <= before; time.Sleep(100 * time.Millisecond) {
				if time.Now().After(end) {
					fail("Mercury never saw its control client leave")
				}
			}
		}
		steps(client, leave, fail)
	}
	expect := func(fail func(string, ...any), conn net.Conn, rw *bufio.ReadWriter, cmd, want string) {
		if got := sendControlCommand(t, conn, rw, cmd); got != want {
			fail("%q: got %q, want %q", cmd, got, want)
		}
	}

	t.Run("allow", func(t *testing.T) {
		run(t, "", func(client func() (net.Conn, *bufio.ReadWriter), leave func(net.Conn), fail func(string, ...any)) {
			// Client A opts in and leaves.
			a, rwA := client()
			expect(fail, a, rwA, "MYCALL TESTA", "OK")
			if line, err := rwA.ReadString('\r'); err != nil || !strings.HasPrefix(line, "REGISTERED") {
				fail("after MYCALL: %q, %v", line, err)
			}
			expect(fail, a, rwA, "CWID ON", "OK")
			expect(fail, a, rwA, "CWID", "CWID ON")
			leave(a)

			// Client B never asked: the ID is off for it.
			b, rwB := client()
			expect(fail, b, rwB, "CWID", "CWID OFF")
			leave(b)

			// Client C's first line is CWID ON: it holds.
			c, rwC := client()
			defer c.Close()
			expect(fail, c, rwC, "CWID ON", "OK")
			expect(fail, c, rwC, "CWID", "CWID ON")
		})
	})

	t.Run("always_on", func(t *testing.T) {
		run(t, "[arq]\nstation_id = always_on\n", func(client func() (net.Conn, *bufio.ReadWriter), leave func(net.Conn), fail func(string, ...any)) {
			a, rwA := client()
			expect(fail, a, rwA, "MYCALL TESTA", "OK")
			if line, err := rwA.ReadString('\r'); err != nil || !strings.HasPrefix(line, "REGISTERED") {
				fail("after MYCALL: %q, %v", line, err)
			}
			expect(fail, a, rwA, "CWID", "CWID ON")
			expect(fail, a, rwA, "CWID OFF", "OK")
			expect(fail, a, rwA, "CWID", "CWID ON")
			leave(a)
			b, rwB := client()
			defer b.Close()
			expect(fail, b, rwB, "CWID", "CWID ON")
		})
	})
}

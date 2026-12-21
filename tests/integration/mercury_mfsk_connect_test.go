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
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"
)

// TestMercuryMFSKConnectLogon is a bench, run with MERCURY_MFSK_CONNECT_BENCH=1:
// a BBS logon over a session that connected on the MFSK floor, the case of
// #742.  On air the callee is a scanning gateway that misses the caller's fast
// DATAC16 CALLs and answers its MFSK one; here B stays LISTEN OFF until A's
// second CALL is off the air, then listens, so the CALL it answers is the
// floor's.  B then sends a 321 B banner, A an 8 B line (the logon), B 600 B,
// A 3 B.
//
// Run it on a fading channel to see what a direct probe off the floor costs
// where the reading is good and no OFDM frame decodes (a Doppler spread),
// against mercuryv2's build (MERCURY_BIN):
//
//	MERCURY_MFSK_CONNECT_BENCH=1 MERCURY_CH_ENGINE=watterson \
//	MERCURY_CH_FADING=ccir-flutter MERCURY_CH_NO=-24.82 MERCURY_TEST_SEED=1 \
//	go test -run TestMercuryMFSKConnectLogon -v
//
// It logs one MFSKBENCH line: the connect's mode and the time to CONNECTED,
// to the logon line at B, and to the end of the exchange.
func TestMercuryMFSKConnectLogon(t *testing.T) {
	if os.Getenv("MERCURY_MFSK_CONNECT_BENCH") == "" {
		t.Skip("a bench: set MERCURY_MFSK_CONNECT_BENCH=1")
	}
	repoRoot := mustRepoRoot(t)
	bin := locateOrBuildMercury(t, repoRoot)

	params := channelParamsFor(t)
	var chBin string
	var err error
	if os.Getenv("MERCURY_CH_ENGINE") == "watterson" {
		params.Engine = "watterson"
		chBin, err = buildWatterson(repoRoot)
	} else {
		chBin, err = buildCh(repoRoot)
	}
	if err != nil {
		t.Skipf("channel simulator unavailable: %v", err)
	}
	if v := os.Getenv("MERCURY_CH_NO"); v != "" {
		no, perr := strconv.ParseFloat(v, 64)
		if perr != nil {
			t.Fatalf("bad MERCURY_CH_NO %q: %v", v, perr)
		}
		params.No_dBHz = no
	}
	if v := os.Getenv("MERCURY_CH_FADING"); v != "" {
		params.Fading = v
	}
	requireChFading(t, repoRoot, params)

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
	aPort := freePortPair(t)
	bPort := freePortPair(t)

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	startInstance := func(name, rxPath, txPath string, port, bcastPort int) (*exec.Cmd, *processWait, *os.File, *os.File) {
		stdout, stderr := tempLogFilesNamed(t, name)
		cmd := exec.CommandContext(ctx, bin,
			"-x", "fifo", "-i", rxPath, "-o", txPath,
			"-p", fmt.Sprint(port), "-b", fmt.Sprint(bcastPort),
			"-m", "1", "-v",
			"-C", filepath.Join(t.TempDir(), "missing-mercury.ini"),
		)
		cmd.Dir = repoRoot
		cmd.Stdout = stdout
		cmd.Stderr = stderr
		if err := startChild(cmd); err != nil {
			t.Fatalf("start mercury %s: %v", name, err)
		}
		return cmd, waitForProcess(cmd), stdout, stderr
	}
	cmdA, procA, outA, errA := startInstance("A", aRX, aTX, aPort, aPort+100)
	defer func() { _ = stopProcess(t, cmdA, procA, outA.Name(), errA.Name()) }()
	cmdB, procB, outB, errB := startInstance("B", bRX, bTX, bPort, bPort+100)
	defer func() { _ = stopProcess(t, cmdB, procB, outB.Name(), errB.Name()) }()

	bridge := startChannelBridge(ctx, chBin, aTX, bRX, bTX, aRX, params)
	defer bridge.Close()

	failWithLogs := func(format string, args ...interface{}) {
		printLogs(t, outA.Name(), errA.Name())
		printLogs(t, outB.Name(), errB.Name())
		t.Fatalf(format, args...)
	}
	// count of a line in a station's logs (stdout and stderr)
	count := func(out, errf *os.File, what string) int {
		n := 0
		for _, f := range []string{out.Name(), errf.Name()} {
			b, _ := os.ReadFile(f)
			n += bytes.Count(b, []byte(what))
		}
		return n
	}
	grepLine := func(out, errf *os.File, what string) string {
		for _, f := range []string{out.Name(), errf.Name()} {
			b, _ := os.ReadFile(f)
			for _, l := range strings.Split(string(b), "\n") {
				if strings.Contains(l, what) {
					return l
				}
			}
		}
		return ""
	}

	connA, err := waitForTCP(ctx, "127.0.0.1", aPort, controlPortTimeout, procA)
	if err != nil {
		failWithLogs("mercury A control port: %v", err)
	}
	defer connA.Close()
	connB, err := waitForTCP(ctx, "127.0.0.1", bPort, controlPortTimeout, procB)
	if err != nil {
		failWithLogs("mercury B control port: %v", err)
	}
	defer connB.Close()
	rwA := bufio.NewReadWriter(bufio.NewReader(connA), bufio.NewWriter(connA))
	rwB := bufio.NewReadWriter(bufio.NewReader(connB), bufio.NewWriter(connB))
	for _, c := range []struct {
		conn       net.Conn
		rw         *bufio.ReadWriter
		cmd, drain string
	}{
		{connA, rwA, "MYCALL TESTA", "REGISTERED TESTA"},
		{connB, rwB, "MYCALL TESTB", "REGISTERED TESTB"},
	} {
		if got := sendControlCommand(t, c.conn, c.rw, c.cmd); !strings.HasPrefix(got, "OK") {
			failWithLogs("%q -> %q, want OK", c.cmd, got)
		}
		line, err := c.rw.ReadString('\r')
		if err != nil || !strings.HasPrefix(strings.TrimSpace(line), c.drain) {
			failWithLogs("after %q: %q %v, want %q", c.cmd, line, err, c.drain)
		}
	}
	dataA, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", aPort+1), 5*time.Second)
	if err != nil {
		failWithLogs("mercury A data port: %v", err)
	}
	defer dataA.Close()
	dataB, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", bPort+1), 5*time.Second)
	if err != nil {
		failWithLogs("mercury B data port: %v", err)
	}
	defer dataB.Close()

	start := time.Now()
	if got := sendControlCommand(t, connA, rwA, "CONNECT TESTA TESTB"); !strings.HasPrefix(got, "OK") {
		failWithLogs("CONNECT -> %q, want OK", got)
	}
	// B is a scanner away: it listens once A's second CALL (the last fast
	// one, on the control mode) is off the air.
	const ptOff = "TX disabled (PTT OFF)"
	for count(outA, errA, ptOff) < 2 {
		if time.Since(start) > 2*time.Minute {
			failWithLogs("A's second CALL never ended")
		}
		time.Sleep(100 * time.Millisecond)
	}
	if got := sendControlCommand(t, connB, rwB, "LISTEN ON"); !strings.HasPrefix(got, "OK") {
		failWithLogs("LISTEN ON -> %q, want OK", got)
	}

	waitConnected := func(name string, conn net.Conn, rw *bufio.ReadWriter) {
		_ = conn.SetReadDeadline(time.Now().Add(4 * time.Minute))
		for {
			line, err := rw.ReadString('\r')
			if err != nil {
				failWithLogs("%s: no CONNECTED: %v", name, err)
			}
			line = strings.TrimSpace(line)
			if strings.HasPrefix(line, "CONNECTED") {
				break
			}
			if strings.HasPrefix(line, "DISCONNECTED") {
				failWithLogs("%s: DISCONNECTED before CONNECTED", name)
			}
		}
		_ = conn.SetReadDeadline(time.Time{})
	}
	waitConnected("A", connA, rwA)
	waitConnected("B", connB, rwB)
	tConn := time.Since(start)
	mode := grepLine(outA, errA, "connect mode=")   // the caller logs it (arq_timing)
	if i := strings.Index(mode, "connect mode="); i >= 0 {
		mode = strings.TrimSpace(mode[i+len("connect mode="):])
	}
	if !strings.HasPrefix(mode, "MFSK") {
		failWithLogs("the connect was on %q, not the MFSK floor", mode)
	}

	recvN := func(name string, conn net.Conn, want []byte, within time.Duration) {
		got := make([]byte, 0, len(want))
		buf := make([]byte, 4096)
		deadline := time.Now().Add(within)
		for len(got) < len(want) && time.Now().Before(deadline) {
			_ = conn.SetReadDeadline(time.Now().Add(5 * time.Second))
			n, err := conn.Read(buf)
			got = append(got, buf[:n]...)
			if err != nil {
				if ne, ok := err.(net.Error); ok && ne.Timeout() {
					continue
				}
				break
			}
		}
		if !bytes.Equal(got, want) {
			failWithLogs("%s: %d/%d bytes after %s (%s since CONNECT)", name, len(got), len(want), within,
				time.Since(start).Round(time.Second))
		}
	}
	send := func(name string, conn net.Conn, p []byte) {
		if _, err := conn.Write(p); err != nil {
			failWithLogs("%s write: %v", name, err)
		}
	}
	banner := bytes.Repeat([]byte("[BBS-BANNER-0123456789ABCDEF]\r"), 11)[:321]
	line := []byte("LIST 1\r\n")
	reply := bytes.Repeat([]byte("MSG-LINE-0123456789-ABCDEFGHIJKLMNOP\r\n"), 16)[:600]
	bye := []byte("B\r\n")

	send("B", dataB, banner)
	recvN("A<-banner", dataA, banner, 8*time.Minute)
	send("A", dataA, line)
	recvN("B<-line", dataB, line, 8*time.Minute)
	tLogon := time.Since(start)
	send("B", dataB, reply)
	recvN("A<-reply", dataA, reply, 8*time.Minute)
	send("A", dataA, bye)
	recvN("B<-bye", dataB, bye, 8*time.Minute)
	tDone := time.Since(start)

	t.Logf("MFSKBENCH fading=%s no=%.2f seed=%d mode=%s connected=%.1fs logon=%.1fs done=%.1fs bin=%s",
		params.Fading, params.No_dBHz, params.Seed, mode, tConn.Seconds(), tLogon.Seconds(), tDone.Seconds(), bin)
}

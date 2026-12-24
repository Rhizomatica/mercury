package integration

import (
	"bufio"
	"context"
	"crypto/ecdh"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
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

// Encrypted ARQ sessions end to end: two real Mercury processes, bridged
// through the ch channel simulator, each with its own station key and the
// other's public key -- exactly the layout the HERMES installer writes
// (/etc/mercury/station.key, /etc/mercury/peers/<CALLSIGN>.pub).
//
// The unit tests pin the handshake and the record layer in isolation.  These
// prove the parts only a live link exercises: the negotiation bit riding the
// real CALL/ACCEPT frames, the handshake riding the first ARQ data frames,
// CONNECTED held back until the handshake completes, records surviving ARQ's
// framing, and required mode refusing a peer that will not encrypt.

type cryptoStation struct {
	call string
	priv []byte
	pub  []byte
	dir  string
}

func newCryptoStation(t *testing.T, call string) *cryptoStation {
	t.Helper()
	k, err := ecdh.X25519().GenerateKey(rand.Reader)
	if err != nil {
		t.Fatalf("X25519 key: %v", err)
	}
	dir := t.TempDir()
	if err := os.MkdirAll(filepath.Join(dir, "peers"), 0700); err != nil {
		t.Fatal(err)
	}
	s := &cryptoStation{call: call, priv: k.Bytes(), pub: k.PublicKey().Bytes(), dir: dir}
	if err := os.WriteFile(filepath.Join(dir, "station.key"), s.priv, 0600); err != nil {
		t.Fatal(err)
	}
	return s
}

// trust installs peer's public key where this station looks it up.
func (s *cryptoStation) trust(t *testing.T, peer *cryptoStation) {
	t.Helper()
	p := filepath.Join(s.dir, "peers", peer.call+".pub")
	if err := os.WriteFile(p, peer.pub, 0644); err != nil {
		t.Fatal(err)
	}
}

// plainIni writes an empty config: the station runs with nothing
// crypto-shaped in it, on any build.
func (s *cryptoStation) plainIni(t *testing.T) string {
	t.Helper()
	p := filepath.Join(s.dir, "mercury.ini")
	if err := os.WriteFile(p, nil, 0600); err != nil {
		t.Fatal(err)
	}
	return p
}

// ini writes a config with the given [crypto] mode and returns its path.
func (s *cryptoStation) ini(t *testing.T, mode string) string {
	t.Helper()
	p := filepath.Join(s.dir, "mercury.ini")
	body := fmt.Sprintf("[crypto]\nmode = %s\nkey_file = %s\npeers_dir = %s\n",
		mode, filepath.Join(s.dir, "station.key"), filepath.Join(s.dir, "peers"))
	if err := os.WriteFile(p, []byte(body), 0600); err != nil {
		t.Fatal(err)
	}
	return p
}

// fingerprint is what Mercury logs for the peer: the first 8 bytes of SHA-256
// of the public key, in hex.  (VARA's ENCRYPTED LINK line has no room for it.)
func fingerprint(pub []byte) string {
	h := sha256.Sum256(pub)
	return hex.EncodeToString(h[:8])
}

type cryptoLink struct {
	t            *testing.T
	connA, connB net.Conn
	rwA, rwB     *bufio.ReadWriter
	dataA, dataB net.Conn
	portA, portB int
	logsA, logsB []string // stdout and stderr of each mercury
	failWithLogs func(format string, args ...interface{})
	cleanup      []func()
}

func (l *cryptoLink) close() {
	for i := len(l.cleanup) - 1; i >= 0; i-- {
		l.cleanup[i]()
	}
}

// startCryptoLink starts A and B with the given configs, registers TESTA and
// TESTB, puts B in LISTEN and opens both data ports.
func startCryptoLink(t *testing.T, iniA, iniB string) *cryptoLink {
	repoRoot := mustRepoRoot(t)
	bin := locateOrBuildMercury(t, repoRoot)
	chBin, err := buildCh(repoRoot)
	if err != nil {
		t.Skipf("channel simulator unavailable: %v", err)
	}

	l := &cryptoLink{t: t}
	dir := t.TempDir()
	aRX := filepath.Join(dir, "a_rx.fifo")
	aTX := filepath.Join(dir, "a_tx.fifo")
	bRX := filepath.Join(dir, "b_rx.fifo")
	bTX := filepath.Join(dir, "b_tx.fifo")
	for _, p := range []string{aRX, aTX, bRX, bTX} {
		if err := syscall.Mkfifo(p, 0600); err != nil {
			t.Fatalf("mkfifo %s: %v", p, err)
		}
	}
	aPort, bPort := freePortPair(t), freePortPair(t)
	l.portA, l.portB = aPort, bPort

	ctx, cancel := context.WithCancel(context.Background())
	l.cleanup = append(l.cleanup, cancel)

	// MERCURY_CH_NO: the channel's noise density, as in the transfer test
	// (SNR3k = -No - 14.82), to run the handshake on a lower rung.
	params := DefaultChannelParams()
	if v := os.Getenv("MERCURY_CH_NO"); v != "" {
		no, err := strconv.ParseFloat(v, 64)
		if err != nil {
			t.Fatalf("bad MERCURY_CH_NO %q: %v", v, err)
		}
		params.No_dBHz = no
	}
	bridge := startChannelBridge(ctx, chBin, aTX, bRX, bTX, aRX, params)
	l.cleanup = append(l.cleanup, func() { bridge.Close() })

	type inst struct {
		cmd      *exec.Cmd
		proc     *processWait
		out, err *os.File
	}
	start := func(name, rx, tx, ini string, port int) inst {
		stdout, stderr := tempLogFilesNamed(t, name)
		// MERCURY_TEST_BIN_A / _B: run that station on another build (a
		// release without encryption), as in the transfer test.
		stationBin := bin
		if v := os.Getenv("MERCURY_TEST_BIN_" + name); v != "" {
			stationBin = v
		}
		cmd := exec.CommandContext(ctx, stationBin,
			"-x", "fifo", "-i", rx, "-o", tx,
			"-p", fmt.Sprint(port), "-b", fmt.Sprint(port+100),
			"-m", "1", "-C", ini)
		cmd.Dir = repoRoot
		cmd.Stdout, cmd.Stderr = stdout, stderr
		if err := startChild(cmd); err != nil {
			t.Fatalf("start mercury %s: %v", name, err)
		}
		return inst{cmd, waitForProcess(cmd), stdout, stderr}
	}
	a := start("A", aRX, aTX, iniA, aPort)
	l.cleanup = append(l.cleanup, func() { _ = stopProcess(t, a.cmd, a.proc, a.out.Name(), a.err.Name()) })
	b := start("B", bRX, bTX, iniB, bPort)
	l.cleanup = append(l.cleanup, func() { _ = stopProcess(t, b.cmd, b.proc, b.out.Name(), b.err.Name()) })

	l.logsA = []string{a.out.Name(), a.err.Name()}
	l.logsB = []string{b.out.Name(), b.err.Name()}
	l.failWithLogs = func(format string, args ...interface{}) {
		printLogs(t, a.out.Name(), a.err.Name())
		printLogs(t, b.out.Name(), b.err.Name())
		l.close()
		t.Fatalf(format, args...)
	}

	if l.connA, err = waitForTCP(ctx, "127.0.0.1", aPort, controlPortTimeout, a.proc); err != nil {
		// A build without libsodium refuses a [crypto] mode other than off.
		for _, f := range []string{a.err.Name(), b.err.Name()} {
			if log, _ := os.ReadFile(f); strings.Contains(string(log), "no crypto backend") {
				l.close()
				t.Skip("this build has no crypto backend (libsodium)")
			}
		}
		l.failWithLogs("A control port: %v", err)
	}
	if l.connB, err = waitForTCP(ctx, "127.0.0.1", bPort, controlPortTimeout, b.proc); err != nil {
		l.failWithLogs("B control port: %v", err)
	}
	l.rwA = bufio.NewReadWriter(bufio.NewReader(l.connA), bufio.NewWriter(l.connA))
	l.rwB = bufio.NewReadWriter(bufio.NewReader(l.connB), bufio.NewWriter(l.connB))

	type setupCmd struct {
		conn  net.Conn
		rw    *bufio.ReadWriter
		cmd   string
		drain string
	}
	setup := []setupCmd{
		{l.connA, l.rwA, "MYCALL TESTA", "REGISTERED TESTA"},
		{l.connB, l.rwB, "MYCALL TESTB", "REGISTERED TESTB"},
	}
	// MERCURY_TEST_NO_MYCALL_B=1: B listens with no callsign of its own, as a
	// station does between a restart and its host's MYCALL.
	if os.Getenv("MERCURY_TEST_NO_MYCALL_B") == "1" {
		setup = setup[:1]
	}
	// MERCURY_TEST_BW=500|2300: the session bandwidth, which the handshake
	// binds both ends to (its prologue).
	if bw := os.Getenv("MERCURY_TEST_BW"); bw != "" {
		setup = append(setup, setupCmd{l.connA, l.rwA, "BW" + bw, ""}, setupCmd{l.connB, l.rwB, "BW" + bw, ""})
	}
	setup = append(setup, setupCmd{l.connB, l.rwB, "LISTEN ON", ""})
	for _, c := range setup {
		if got := sendControlCommand(t, c.conn, c.rw, c.cmd); !strings.HasPrefix(got, "OK") {
			l.failWithLogs("%q -> %q, want OK", c.cmd, got)
		}
		if c.drain != "" {
			line, err := c.rw.ReadString('\r')
			if err != nil || !strings.HasPrefix(strings.TrimSpace(line), c.drain) {
				l.failWithLogs("after %q: got %q (%v)", c.cmd, line, err)
			}
		}
	}

	if l.dataA, err = net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", aPort+1), 5*time.Second); err != nil {
		l.failWithLogs("A data port: %v", err)
	}
	if l.dataB, err = net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", bPort+1), 5*time.Second); err != nil {
		l.failWithLogs("B data port: %v", err)
	}
	return l
}

// awaitLines reads control lines until one matching each wanted prefix has
// appeared, in order, or until a line in `stop` appears.  Returns every line
// seen, so a caller can assert on order as well as presence.
func awaitLines(t *testing.T, conn net.Conn, rw *bufio.ReadWriter, want []string,
	stop []string, deadline time.Duration) ([]string, bool) {
	var seen []string
	next := 0
	_ = conn.SetReadDeadline(time.Now().Add(deadline))
	defer conn.SetReadDeadline(time.Time{})
	for next < len(want) {
		line, err := rw.ReadString('\r')
		if err != nil {
			return seen, false
		}
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "BUFFER") || strings.HasPrefix(line, "PTT") ||
			strings.HasPrefix(line, "SN ") || strings.HasPrefix(line, "IAMALIVE") ||
			strings.HasPrefix(line, "BUSY") {
			continue
		}
		seen = append(seen, line)
		t.Logf("control: %s", line)
		if strings.HasPrefix(line, want[next]) {
			next++
			continue
		}
		for _, s := range stop {
			if strings.HasPrefix(line, s) {
				return seen, false
			}
		}
	}
	return seen, true
}

// logContains polls a station's logs for want: the logger is asynchronous,
// so a line can land a moment after the event it records.
func logContains(paths []string, want string, within time.Duration) bool {
	deadline := time.Now().Add(within)
	for {
		for _, p := range paths {
			if data, err := os.ReadFile(p); err == nil && strings.Contains(string(data), want) {
				return true
			}
		}
		if time.Now().After(deadline) {
			return false
		}
		time.Sleep(200 * time.Millisecond)
	}
}

// encryptCommand sends ENCRYPT ON|OFF and returns the reply and, after OK,
// the station-status line that follows it.
func encryptCommand(t *testing.T, conn net.Conn, rw *bufio.ReadWriter, arg string) (string, string) {
	got := sendControlCommand(t, conn, rw, "ENCRYPT "+arg)
	if !strings.HasPrefix(got, "OK") {
		return got, ""
	}
	// The status after OK, the last of them: a REGISTERED's own status may
	// still be queued ahead of it (both go through the TNC's line queue, in
	// order), so read until the line has been quiet a moment.
	defer conn.SetReadDeadline(time.Time{})
	status := ""
	for end := time.Now().Add(5 * time.Second); time.Now().Before(end); {
		wait := 1500 * time.Millisecond
		if status == "" {
			wait = time.Until(end)
		}
		_ = conn.SetReadDeadline(time.Now().Add(wait))
		line, err := rw.ReadString('\r')
		if err != nil {
			break
		}
		if l := strings.TrimSpace(line); strings.HasPrefix(l, "ENCRYPTION ") {
			status = l
		}
	}
	return got, status
}

// clampToDeadline keeps a wait inside go test's own timer: past it the test
// panics with no station logs and no failWithLogs, so a wait that would
// outrun it fails here with the logs instead.  -timeout 0 (no deadline)
// leaves the wait alone.  The 90 s margin is the teardown and the log dump.
func (l *cryptoLink) clampToDeadline(t *testing.T, want time.Duration) time.Duration {
	dl, ok := t.Deadline()
	if !ok {
		return want
	}
	left := time.Until(dl) - 90*time.Second
	if left >= want {
		return want
	}
	if left < 30*time.Second {
		l.failWithLogs("only %s left before go test's own deadline; raise -timeout",
			time.Until(dl).Round(time.Second))
	}
	return left
}

func readExactly(t *testing.T, conn net.Conn, n int, within time.Duration) []byte {
	got := make([]byte, 0, n)
	buf := make([]byte, 4096)
	deadline := time.Now().Add(within)
	for len(got) < n && time.Now().Before(deadline) {
		_ = conn.SetReadDeadline(time.Now().Add(10 * time.Second))
		k, err := conn.Read(buf)
		got = append(got, buf[:k]...)
		if err != nil {
			if ne, ok := err.(net.Error); ok && ne.Timeout() {
				continue
			}
			break
		}
	}
	return got
}

// Both stations require encryption and hold each other's key: the session
// must come up encrypted, report the right peer on each side, and carry data
// intact in both directions.
func TestMercuryARQEncrypted(t *testing.T) {
	// MERCURY_TEST_CRYPTO: off runs the same link unencrypted, so the
	// encrypted connect and transfer can be paired against it (the #410
	// cost measurement).  MERCURY_TEST_CRYPTO_PAYLOAD_B: A->B payload
	// bytes (default: the 1 KiB probe below).  Its own name, not the
	// transfer test's MERCURY_TEST_PAYLOAD_B: that one drives
	// TestMercuryARQTransfer, and one knob silently driving both suites
	// surprises a `go test ./...` run (the #717 review).
	mode := os.Getenv("MERCURY_TEST_CRYPTO")
	if mode == "" {
		mode = "required"
	}
	switch mode {
	case "off", "optional", "required":
	default:
		t.Fatalf("bad MERCURY_TEST_CRYPTO %q: off, optional or required", mode)
	}
	payloadN := 0
	if v := os.Getenv("MERCURY_TEST_CRYPTO_PAYLOAD_B"); v != "" {
		n, err := strconv.Atoi(v)
		if err != nil || n < 1 {
			t.Fatalf("bad MERCURY_TEST_CRYPTO_PAYLOAD_B %q", v)
		}
		payloadN = n
	}
	a := newCryptoStation(t, "TESTA")
	b := newCryptoStation(t, "TESTB")
	if mode != "off" {
		a.trust(t, b)
		b.trust(t, a)
	}

	// Off runs plain: no [crypto] section at all, so the baseline arm runs
	// on any build -- a no-sodium build refuses the section's modes but
	// starts without one, and skipping the baseline would leave the pairing
	// one-armed.
	var iniA, iniB string
	if mode == "off" {
		iniA, iniB = a.plainIni(t), b.plainIni(t)
	} else {
		iniA, iniB = a.ini(t, mode), b.ini(t, mode)
	}
	l := startCryptoLink(t, iniA, iniB)
	defer l.close()

	// Required mode refuses to be turned off, and says encryption is ready.
	if mode == "required" {
		if got, _ := encryptCommand(t, l.connA, l.rwA, "OFF"); !strings.HasPrefix(got, "WRONG") {
			l.failWithLogs("ENCRYPT OFF in required mode -> %q, want WRONG", got)
		}
		if got, status := encryptCommand(t, l.connA, l.rwA, "ON"); !strings.HasPrefix(got, "OK") ||
			status != "ENCRYPTION READY" {
			l.failWithLogs("ENCRYPT ON -> %q then %q, want OK then ENCRYPTION READY", got, status)
		}
	}

	// MERCURY_TEST_HOST_CMD_A: one more line from the caller's host.
	hostCmd := os.Getenv("MERCURY_TEST_HOST_CMD_A")
	if hostCmd != "" {
		if got := sendControlCommand(t, l.connA, l.rwA, hostCmd); !strings.HasPrefix(got, "OK") {
			l.failWithLogs("%s -> %q", hostCmd, got)
		}
	}

	t0 := time.Now()
	if got := sendControlCommand(t, l.connA, l.rwA, "CONNECT TESTA TESTB"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("CONNECT -> %q", got)
	}

	// CONNECTED must be followed by VARA's ENCRYPTED LINK -- and no CONNECTED
	// may appear before the handshake has finished.  Off mode: plain
	// CONNECTED, no ENCRYPTED LINK ever.
	wants := []string{"CONNECTED"}
	fails := []string{"DISCONNECTED", "UNENCRYPTED LINK"}
	if mode != "off" {
		wants = append(wants, "ENCRYPTED LINK")
	}
	// MERCURY_TEST_BW=500 is the floor regime that asked for the longer
	// connect wait; everywhere else keeps the suite's 4 minutes.
	connTO := 4 * time.Minute
	if os.Getenv("MERCURY_TEST_BW") == "500" {
		connTO = 6 * time.Minute
	}
	// A bare "no CONNECTED" reads like a connect failure; with crypto on
	// the likely cause is the handshake's encryption not completing (the
	// link came up UNENCRYPTED, or the lines never came), so the failure
	// names what was awaited and the mode (the #717 review).
	link := "plain CONNECTED"
	if mode != "off" {
		link = fmt.Sprintf("CONNECTED + ENCRYPTED LINK (mode %s)", mode)
	}
	seen, ok := awaitLines(t, l.connA, l.rwA,
		wants, fails, connTO)
	if !ok {
		l.failWithLogs("A: no %s; saw %q", link, seen)
	}
	seen, ok = awaitLines(t, l.connB, l.rwB,
		wants, fails, 2*time.Minute)
	if !ok {
		l.failWithLogs("B: no %s; saw %q", link, seen)
	}
	// connect= spans more than the handshake: it starts at the CONNECT
	// command and ends after B's lines land, so the CONNECT round trip and
	// the wait for B behind A are both in it.  Fine for the delta between
	// crypto arms -- the overhead is the same on both sides -- but do not
	// read it as handshake time on its own (the #717 review).
	connectS := time.Since(t0).Seconds()
	if mode == "off" {
		// The claim, made a check: after a plain CONNECTED neither link
		// line follows.  A short bounded read on each end -- nothing is
		// expected.  Both, not A alone: B prints the same lines (the #717
		// review).
		for _, end := range []struct {
			name string
			conn net.Conn
			rw   *bufio.ReadWriter
		}{{"A", l.connA, l.rwA}, {"B", l.connB, l.rwB}} {
			_ = end.conn.SetReadDeadline(time.Now().Add(2 * time.Second))
			for {
				// Mercury ends a control line with \r alone (CONNECTED,
				// ENCRYPTED LINK and UNENCRYPTED LINK alike), so split on \r;
				// and look at the line before the error, because at the
				// deadline ReadString returns what it read with the timeout.
				line, err := end.rw.Reader.ReadString('\r')
				if strings.Contains(line, "ENCRYPTED") {
					l.failWithLogs("mode=off: %s saw %q after CONNECTED", end.name, strings.TrimSpace(line))
				}
				if err != nil {
					break
				}
			}
			_ = end.conn.SetReadDeadline(time.Time{})
		}
	}
	// Each side authenticated the other's key.  Off mode: no handshake, no
	// fingerprint lines.
	if mode != "off" {
		if !logContains(l.logsA, "peer key fingerprint "+fingerprint(b.pub), 10*time.Second) {
			l.failWithLogs("A did not log B's fingerprint %s", fingerprint(b.pub))
		}
		if !logContains(l.logsB, "peer key fingerprint "+fingerprint(a.pub), 10*time.Second) {
			l.failWithLogs("B did not log A's fingerprint %s", fingerprint(a.pub))
		}
	}

	// Compressed before it is encrypted, unless the caller's host said OFF.
	// A build from before compression (MERCURY_TEST_BIN_A / _B) does neither.
	if mode != "off" && os.Getenv("MERCURY_TEST_BIN_A")+os.Getenv("MERCURY_TEST_BIN_B") == "" {
		want := hostCmd != "COMPRESSION OFF"
		for name, logs := range map[string][]string{"A": l.logsA, "B": l.logsB} {
			if got := logContains(logs, "Session encrypted, its payload compressed", time.Second); got != want {
				l.failWithLogs("%s: compressed %v, want %v", name, got, want)
			}
		}
	}

	// Several records' worth in each direction, so records span frames.
	var ab []byte
	if payloadN > 0 {
		ab = make([]byte, payloadN)
		for i := range ab {
			ab[i] = byte('0' + (i/64)%10)
		}
	} else {
		ab = []byte(strings.Repeat("A->B encrypted payload 0123456789. ", 30))
	}
	ba := []byte(strings.Repeat("B->A reply, also encrypted. ", 20))
	t1 := time.Now()
	// The read timeout is capped: go test's own timer (40 m in the Makefile)
	// panics past it -- no station logs, no failWithLogs -- so the cap keeps
	// connect + transfer inside it, and clampToDeadline keeps it inside
	// whatever -timeout this run was given.  The write gets the same budget:
	// a station that stops reading its data socket must fail the test, not
	// block it.
	to := 6 * time.Minute
	if payloadN > 1024 {
		to = time.Duration(payloadN)*8*time.Second/40 + to
	}
	if to > 20*time.Minute {
		to = 20 * time.Minute
	}
	to = l.clampToDeadline(t, to)
	_ = l.dataA.SetWriteDeadline(time.Now().Add(to))
	if _, err := l.dataA.Write(ab); err != nil {
		l.failWithLogs("write A: %v", err)
	}
	if got := readExactly(t, l.dataB, len(ab), to); string(got) != string(ab) {
		l.failWithLogs("A->B: got %d bytes, want %d", len(got), len(ab))
	}
	_ = l.dataA.SetWriteDeadline(time.Time{})
	transferS := time.Since(t1).Seconds()
	bps := float64(len(ab)) * 8 / transferS
	t.Logf("CRYPTO-TIMING: mode=%s payload=%d connect=%.1fs transfer=%.1fs bps=%.0f",
		mode, len(ab), connectS, transferS, bps)
	if _, err := l.dataB.Write(ba); err != nil {
		l.failWithLogs("write B: %v", err)
	}
	if got := readExactly(t, l.dataA, len(ba), l.clampToDeadline(t, 6*time.Minute)); string(got) != string(ba) {
		l.failWithLogs("B->A: got %d bytes, want %d", len(got), len(ba))
	}
}

// The caller's host says COMPRESSION OFF: encrypted, and not compressed.
func TestMercuryARQEncryptedCompressionOff(t *testing.T) {
	t.Setenv("MERCURY_TEST_CRYPTO", "required")
	t.Setenv("MERCURY_TEST_HOST_CMD_A", "COMPRESSION OFF")
	TestMercuryARQEncrypted(t)
}

// A requires encryption; B has it off.  B answers in the clear, so A must
// hang up before ever telling its client CONNECTED: required mode never lets
// a session go clear, whichever side refuses.
func TestMercuryARQRequiredRefusesAClearPeer(t *testing.T) {
	a := newCryptoStation(t, "TESTA")
	b := newCryptoStation(t, "TESTB")
	a.trust(t, b)

	l := startCryptoLink(t, a.ini(t, "required"), b.ini(t, "off"))
	defer l.close()

	if got := sendControlCommand(t, l.connA, l.rwA, "CONNECT TESTA TESTB"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("CONNECT -> %q", got)
	}
	start := time.Now()
	seen, ok := awaitLines(t, l.connA, l.rwA, []string{"DISCONNECTED"},
		[]string{"CONNECTED"}, 4*time.Minute)
	if !ok {
		l.failWithLogs("A should disconnect without CONNECTED; saw %q", seen)
	}
	// B, with encryption off, is told why A hung up: its host can turn
	// encryption on and call back.
	if !logContains(l.logsB, "TESTA's CALL offers encryption; answering in the clear", 10*time.Second) {
		l.failWithLogs("B did not say the CALL offered encryption")
	}
	// The refusal ends as an ABORT does, not after draining the carousel.
	if !logContains(l.logsA, "ABORT: dropping what the carousel has not delivered", 10*time.Second) {
		l.failWithLogs("A drained the carousel before hanging up (%s)", time.Since(start))
	}
}

// With encryption optional on both sides but B holding no key for A, the
// session must come up in the clear -- and say so -- rather than fail.
func TestMercuryARQOptionalFallsBackToClear(t *testing.T) {
	a := newCryptoStation(t, "TESTA")
	b := newCryptoStation(t, "TESTB")
	a.trust(t, b) // A offers; B has no key for A, so B answers clear

	l := startCryptoLink(t, a.ini(t, "optional"), b.ini(t, "optional"))
	defer l.close()

	// Optional mode lets a client turn it off and on; each reply is followed
	// by the station status now in effect.
	for _, c := range []struct{ arg, status string }{
		{"OFF", "ENCRYPTION DISABLED"}, {"ON", "ENCRYPTION READY"},
	} {
		if got, status := encryptCommand(t, l.connB, l.rwB, c.arg); !strings.HasPrefix(got, "OK") ||
			status != c.status {
			l.failWithLogs("ENCRYPT %s -> %q then %q, want OK then %s", c.arg, got, status, c.status)
		}
	}

	if got := sendControlCommand(t, l.connA, l.rwA, "CONNECT TESTA TESTB"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("CONNECT -> %q", got)
	}
	seen, ok := awaitLines(t, l.connA, l.rwA, []string{"CONNECTED", "UNENCRYPTED LINK"},
		[]string{"DISCONNECTED", "ENCRYPTED LINK"}, 4*time.Minute)
	if !ok {
		l.failWithLogs("A: expected a clear session; saw %q", seen)
	}
	msg := []byte("clear but working")
	if _, err := l.dataA.Write(msg); err != nil {
		l.failWithLogs("write: %v", err)
	}
	if got := readExactly(t, l.dataB, len(msg), 4*time.Minute); string(got) != string(msg) {
		l.failWithLogs("clear transfer: got %q", got)
	}
}

// A station with encryption optional meets one that has none ([crypto] off:
// it sends the offer and answer bits 0 and ignores them).  The session comes
// ENCRYPT OFF is the client's that sent it (#410 review).  It must not
// outlive that client: the next client at B gets the station's [crypto]
// again, so the next session is encrypted.  And it must take effect when it
// is a new client's very first line, which a reset queued to the command
// thread could have undone after the OK.
func TestMercuryARQEncryptOffIsTheClients(t *testing.T) {
	a := newCryptoStation(t, "TESTA")
	b := newCryptoStation(t, "TESTB")
	a.trust(t, b)
	b.trust(t, a)

	l := startCryptoLink(t, a.ini(t, "optional"), b.ini(t, "optional"))
	defer l.close()

	reconnectB := func(firstLine string) {
		// Mercury takes one host at a time: wait until it has seen this one go,
		// or the new connection is refused as a second host.
		gone := func() int {
			n := 0
			for _, p := range l.logsB {
				data, _ := os.ReadFile(p)
				n += strings.Count(string(data), "Control client disconnected")
			}
			return n
		}
		before := gone()
		l.dataB.Close()
		l.connB.Close()
		for end := time.Now().Add(10 * time.Second); gone() <= before; time.Sleep(200 * time.Millisecond) {
			if time.Now().After(end) {
				l.failWithLogs("B never saw its control client leave")
			}
		}
		time.Sleep(300 * time.Millisecond)
		var err error
		ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
		defer cancel()
		for end := time.Now().Add(15 * time.Second); time.Now().Before(end); time.Sleep(200 * time.Millisecond) {
			if l.connB, err = net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", l.portB), 2*time.Second); err == nil {
				break
			}
		}
		if err != nil || ctx.Err() != nil {
			l.failWithLogs("B control port again: %v", err)
		}
		l.rwB = bufio.NewReadWriter(bufio.NewReader(l.connB), bufio.NewWriter(l.connB))
		if firstLine != "" {
			if got, status := encryptCommand(t, l.connB, l.rwB, firstLine); !strings.HasPrefix(got, "OK") ||
				status != "ENCRYPTION DISABLED" {
				l.failWithLogs("first line ENCRYPT %s -> %q then %q", firstLine, got, status)
			}
		}
		// The reconnect's own REGISTERED and status come unasked: let them pass
		// first, so MYCALL's OK is the next line.
		for {
			_ = l.connB.SetReadDeadline(time.Now().Add(1500 * time.Millisecond))
			if _, err := l.rwB.ReadString('\r'); err != nil {
				break
			}
		}
		_ = l.connB.SetReadDeadline(time.Time{})
		for _, c := range []string{"MYCALL TESTB", "LISTEN ON"} {
			if got := sendControlCommand(t, l.connB, l.rwB, c); !strings.HasPrefix(got, "OK") {
				l.failWithLogs("%q -> %q, want OK", c, got)
			}
			if strings.HasPrefix(c, "MYCALL") {
				if line, err := l.rwB.ReadString('\r'); err != nil || !strings.HasPrefix(line, "REGISTERED") {
					l.failWithLogs("after MYCALL: %q (%v)", line, err)
				}
			}
		}
		if l.dataB, err = net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", l.portB+1), 5*time.Second); err != nil {
			l.failWithLogs("B data port again: %v", err)
		}
	}
	session := func(want, not string) {
		if got := sendControlCommand(t, l.connA, l.rwA, "CONNECT TESTA TESTB"); !strings.HasPrefix(got, "OK") {
			l.failWithLogs("CONNECT -> %q", got)
		}
		if seen, ok := awaitLines(t, l.connA, l.rwA, []string{"CONNECTED", want},
			[]string{"DISCONNECTED", not}, 4*time.Minute); !ok {
			l.failWithLogs("A: expected %s; saw %q", want, seen)
		}
		_ = sendControlCommand(t, l.connA, l.rwA, "DISCONNECT")
		if seen, ok := awaitLines(t, l.connA, l.rwA, []string{"DISCONNECTED"}, nil, 3*time.Minute); !ok {
			l.failWithLogs("A: no DISCONNECTED; saw %q", seen)
		}
	}

	// 1. B's client turns it off and leaves; the next client never asked.
	if got, status := encryptCommand(t, l.connB, l.rwB, "OFF"); !strings.HasPrefix(got, "OK") ||
		status != "ENCRYPTION DISABLED" {
		l.failWithLogs("ENCRYPT OFF -> %q then %q", got, status)
	}
	reconnectB("")
	session("ENCRYPTED LINK", "UNENCRYPTED LINK")

	// 2. A new client's first line is ENCRYPT OFF: it holds.
	reconnectB("OFF")
	session("UNENCRYPTED LINK", "ENCRYPTED LINK")
}

// up in the clear in both directions, A calling and A called.
func TestMercuryARQOptionalMeetsAStationWithoutEncryption(t *testing.T) {
	a := newCryptoStation(t, "TESTA")
	b := newCryptoStation(t, "TESTB")
	a.trust(t, b) // A holds B's key, so its CALL offers

	l := startCryptoLink(t, a.ini(t, "optional"), b.ini(t, "off"))
	defer l.close()

	if got := sendControlCommand(t, l.connA, l.rwA, "CONNECT TESTA TESTB"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("CONNECT -> %q", got)
	}
	seen, ok := awaitLines(t, l.connA, l.rwA, []string{"CONNECTED", "UNENCRYPTED LINK"},
		[]string{"DISCONNECTED", "ENCRYPTED LINK"}, 4*time.Minute)
	if !ok {
		l.failWithLogs("A calling: expected a clear session; saw %q", seen)
	}
	msg := []byte("offered, answered in the clear")
	if _, err := l.dataA.Write(msg); err != nil {
		l.failWithLogs("write: %v", err)
	}
	if got := readExactly(t, l.dataB, len(msg), 4*time.Minute); string(got) != string(msg) {
		l.failWithLogs("A -> B: got %q", got)
	}

	// In a session the reply comes among BUFFER and BITRATE lines.
	command := func(conn net.Conn, rw *bufio.ReadWriter, cmd string, want ...string) {
		_ = conn.SetWriteDeadline(time.Time{}) // sendControlCommand left one set
		if _, err := rw.WriteString(cmd + "\r"); err != nil || rw.Flush() != nil {
			l.failWithLogs("%s: write failed", cmd)
		}
		if seen, ok := awaitLines(t, conn, rw, append([]string{"OK"}, want...), []string{"WRONG"}, 4*time.Minute); !ok {
			l.failWithLogs("%s: saw %q", cmd, seen)
		}
	}
	command(l.connA, l.rwA, "DISCONNECT", "DISCONNECTED")
	if seen, ok := awaitLines(t, l.connB, l.rwB, []string{"DISCONNECTED"}, nil, 4*time.Minute); !ok {
		l.failWithLogs("B: no DISCONNECTED; saw %q", seen)
	}

	// The other way: B's CALL offers nothing, and A answers it in the clear.
	command(l.connA, l.rwA, "LISTEN ON")
	command(l.connB, l.rwB, "CONNECT TESTB TESTA")
	seen, ok = awaitLines(t, l.connA, l.rwA, []string{"CONNECTED", "UNENCRYPTED LINK"},
		[]string{"DISCONNECTED", "ENCRYPTED LINK"}, 4*time.Minute)
	if !ok {
		l.failWithLogs("A called: expected a clear session; saw %q", seen)
	}
	msg = []byte("called, answered in the clear")
	if _, err := l.dataB.Write(msg); err != nil {
		l.failWithLogs("write: %v", err)
	}
	if got := readExactly(t, l.dataA, len(msg), 4*time.Minute); string(got) != string(msg) {
		l.failWithLogs("B -> A: got %q", got)
	}
}

// B holds a key for TESTA that is not A's: both agree to encrypt, and the
// handshake fails authentication on B.  Neither host is ever told CONNECTED;
// B's, told PENDING, hears CANCELPENDING before DISCONNECTED.
func TestMercuryARQWrongKeyEndsTheSession(t *testing.T) {
	a := newCryptoStation(t, "TESTA")
	b := newCryptoStation(t, "TESTB")
	impostor := newCryptoStation(t, "TESTA")
	a.trust(t, b)
	b.trust(t, impostor)

	l := startCryptoLink(t, a.ini(t, "optional"), b.ini(t, "optional"))
	defer l.close()

	if got := sendControlCommand(t, l.connA, l.rwA, "CONNECT TESTA TESTB"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("CONNECT -> %q", got)
	}
	seen, ok := awaitLines(t, l.connB, l.rwB, []string{"PENDING", "CANCELPENDING", "DISCONNECTED"},
		[]string{"CONNECTED", "ENCRYPTED LINK", "UNENCRYPTED LINK"}, 4*time.Minute)
	if !ok {
		l.failWithLogs("B: want PENDING, CANCELPENDING, DISCONNECTED and no CONNECTED; saw %q", seen)
	}
	seen, ok = awaitLines(t, l.connA, l.rwA, []string{"DISCONNECTED"},
		[]string{"CONNECTED", "ENCRYPTED LINK", "UNENCRYPTED LINK"}, 4*time.Minute)
	if !ok {
		l.failWithLogs("A: want DISCONNECTED and no CONNECTED; saw %q", seen)
	}
	if !logContains(l.logsB, "authentication failed", 10*time.Second) {
		l.failWithLogs("B did not log the failed authentication")
	}
	if logContains(l.logsB, "DISCONNECT deferred until", 2*time.Second) {
		l.failWithLogs("B drained before hanging up on the wrong key")
	}
}

// utils/mercury_keygen makes the files [crypto] reads: station.key is an
// X25519 private key, <CALLSIGN>.pub its public key under the name Mercury
// looks up, and the fingerprint it prints is the one Mercury logs.
func TestKeygenMakesAStationKey(t *testing.T) {
	tool := filepath.Join(mustRepoRoot(t), "utils", "mercury_keygen")
	if _, err := os.Stat(tool); err != nil {
		t.Skip("utils/mercury_keygen is not built (a build without libsodium)")
	}
	dir := t.TempDir()
	out, err := exec.Command(tool, "new", "testa-7", dir).CombinedOutput()
	if err != nil {
		t.Fatalf("mercury_keygen new: %v\n%s", err, out)
	}
	priv, err := os.ReadFile(filepath.Join(dir, "station.key"))
	if err != nil {
		t.Fatal(err)
	}
	pub, err := os.ReadFile(filepath.Join(dir, "TESTA-7.pub"))
	if err != nil {
		t.Fatal(err)
	}
	k, err := ecdh.X25519().NewPrivateKey(priv)
	if err != nil {
		t.Fatalf("station.key: %v", err)
	}
	if string(k.PublicKey().Bytes()) != string(pub) {
		t.Fatalf("TESTA-7.pub is not station.key's public key")
	}
	if st, _ := os.Stat(filepath.Join(dir, "station.key")); st.Mode().Perm() != 0600 {
		t.Fatalf("station.key mode %o, want 0600", st.Mode().Perm())
	}
	if !strings.Contains(string(out), "fingerprint: "+fingerprint(pub)) {
		t.Fatalf("fingerprint %s not in:\n%s", fingerprint(pub), out)
	}
	fp, err := exec.Command(tool, "fp", filepath.Join(dir, "TESTA-7.pub")).Output()
	if err != nil || strings.TrimSpace(string(fp)) != fingerprint(pub) {
		t.Fatalf("mercury_keygen fp: %q (%v), want %s", fp, err, fingerprint(pub))
	}
	// A second run never replaces a key.
	if err := exec.Command(tool, "new", "TESTA-7", dir).Run(); err == nil {
		t.Fatal("mercury_keygen overwrote an existing key")
	}
}

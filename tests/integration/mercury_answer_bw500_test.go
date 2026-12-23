package integration

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// arq:answer_bw500 = false, end to end: two real Mercury processes over the
// channel simulator (the crypto tests' two-station harness, encryption off).
// B is a wide station in the US ACDS segments (K7EK's request): it does not
// answer a CALL that advertises 500 Hz, and answers wider ones as before.
// The unit tests (test_arq_fsm.c, test_answer_bw500_*) pin the FSM's side.

// writeIni writes body as a mercury.ini in a fresh directory.
func writeIni(t *testing.T, body string) string {
	t.Helper()
	p := filepath.Join(t.TempDir(), "mercury.ini")
	if err := os.WriteFile(p, []byte(body), 0600); err != nil {
		t.Fatal(err)
	}
	return p
}

// A short call for the caller: the refusal is silence, so the caller gives up
// only when its call ends.
const answerBw500CallerIni = "[arq]\ncall_max_s = 90\n"
const answerBw500OffIni = "[arq]\nanswer_bw500 = false\n"

// controlLinesWithin collects the control lines a station sends in d.
func controlLinesWithin(l *cryptoLink, b bool, d time.Duration) []string {
	conn, rw := l.connA, l.rwA
	if b {
		conn, rw = l.connB, l.rwB
	}
	var lines []string
	_ = conn.SetReadDeadline(time.Now().Add(d))
	for {
		line, err := rw.ReadString('\r')
		if s := strings.TrimSpace(line); s != "" {
			lines = append(lines, s)
		}
		if err != nil {
			break
		}
	}
	_ = conn.SetReadDeadline(time.Time{})
	return lines
}

// A BW500 caller gets no answer: B logs why, never tells its host PENDING or
// CONNECTED, and A's call ends unconnected.
func TestMercuryARQAnswerBw500OffIgnoresANarrowCaller(t *testing.T) {
	l := startCryptoLink(t, writeIni(t, answerBw500CallerIni), writeIni(t, answerBw500OffIni))
	defer l.close()

	if got := sendControlCommand(t, l.connA, l.rwA, "BW500"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("BW500 -> %q", got)
	}
	if got := sendControlCommand(t, l.connA, l.rwA, "CONNECT TESTA TESTB"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("CONNECT -> %q", got)
	}
	seen, ok := awaitLines(t, l.connA, l.rwA, []string{"DISCONNECTED"},
		[]string{"CONNECTED"}, 4*time.Minute)
	if !ok {
		l.failWithLogs("A should give up without CONNECTED; saw %q", seen)
	}
	if !logContains(l.logsB, "at 500 Hz: not answered (arq:answer_bw500 is off)", 5*time.Second) {
		l.failWithLogs("B never logged the refusal: it did not decode A's CALLs, or answered them")
	}
	// B's host is never told CONNECTED, and is left free to scan: a CALL's
	// arrival holds a scanning host with PENDING before anyone knows whom the
	// CALL is for (arq.c, arrival_hold), and a CALL not answered releases it
	// with CANCELPENDING, as one for another station does.
	lines := controlLinesWithin(l, true, 5*time.Second)
	held := false
	for _, line := range lines {
		switch {
		case strings.HasPrefix(line, "CONNECTED"):
			l.failWithLogs("B told its host %q for a CALL it does not answer (all: %q)", line, lines)
		case strings.HasPrefix(line, "CANCELPENDING"):
			held = false
		case strings.HasPrefix(line, "PENDING"):
			held = true
		}
	}
	if held {
		l.failWithLogs("B left its host held (PENDING with no CANCELPENDING): %q", lines)
	}
}

// The same B answers a wide caller: the setting refuses 500 Hz only.
func TestMercuryARQAnswerBw500OffAnswersAWideCaller(t *testing.T) {
	l := startCryptoLink(t, writeIni(t, answerBw500CallerIni), writeIni(t, answerBw500OffIni))
	defer l.close()

	if got := sendControlCommand(t, l.connA, l.rwA, "BW2300"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("BW2300 -> %q", got)
	}
	if got := sendControlCommand(t, l.connA, l.rwA, "CONNECT TESTA TESTB"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("CONNECT -> %q", got)
	}
	seen, ok := awaitLines(t, l.connA, l.rwA, []string{"CONNECTED"},
		[]string{"DISCONNECTED"}, 3*time.Minute)
	if !ok {
		l.failWithLogs("A should connect to B; saw %q", seen)
	}
	if logContains(l.logsB, "not answered (arq:answer_bw500 is off)", time.Second) {
		l.failWithLogs("B refused a 2300 Hz caller")
	}
}

// A's own wide call to a BW500 station: B answers at 500 Hz, and A ends the
// call without a session (K7EK -> KG9NI, 2026-12-19 16:35Z: five 27 s MFSK500
// polls from a station with the setting off).
func TestMercuryARQAnswerBw500OffEndsAWideCallAnsweredNarrow(t *testing.T) {
	l := startCryptoLink(t, writeIni(t, answerBw500OffIni), writeIni(t, "[arq]\n"))
	defer l.close()

	if got := sendControlCommand(t, l.connB, l.rwB, "BW500"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("B BW500 -> %q", got)
	}
	if got := sendControlCommand(t, l.connA, l.rwA, "BW2300"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("A BW2300 -> %q", got)
	}
	// As BPQ32 calls: the scanner stopped first.
	if got := sendControlCommand(t, l.connA, l.rwA, "LISTEN OFF"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("A LISTEN OFF -> %q", got)
	}
	if got := sendControlCommand(t, l.connA, l.rwA, "CONNECT TESTA TESTB"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("CONNECT -> %q", got)
	}
	seen, ok := awaitLines(t, l.connA, l.rwA, []string{"DISCONNECTED"},
		[]string{"CONNECTED"}, 2*time.Minute)
	if !ok {
		l.failWithLogs("A should end the call without CONNECTED; saw %q", seen)
	}
	if !logContains(l.logsA, "answered at 500 Hz -- giving up", 5*time.Second) {
		l.failWithLogs("A's call ended, but not on B's 500 Hz ACCEPT")
	}
	// A's one DISCONNECT frees B's scanner: without it, 90 s more (#843 review).
	if seen, ok := awaitLines(t, l.connB, l.rwB, []string{"CANCELPENDING"},
		[]string{"CONNECTED"}, 20*time.Second); !ok {
		l.failWithLogs("B was not freed by A's DISCONNECT; saw %q", seen)
	}
}

// ...and one the host makes at BW500 connects.
func TestMercuryARQAnswerBw500OffConnectsItsOwnNarrowCall(t *testing.T) {
	l := startCryptoLink(t, writeIni(t, answerBw500OffIni), writeIni(t, "[arq]\n"))
	defer l.close()

	if got := sendControlCommand(t, l.connA, l.rwA, "BW500"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("BW500 -> %q", got)
	}
	if got := sendControlCommand(t, l.connA, l.rwA, "CONNECT TESTA TESTB"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("CONNECT -> %q", got)
	}
	seen, ok := awaitLines(t, l.connA, l.rwA, []string{"CONNECTED"},
		[]string{"DISCONNECTED"}, 3*time.Minute)
	if !ok {
		l.failWithLogs("A should connect at BW500; saw %q", seen)
	}
}

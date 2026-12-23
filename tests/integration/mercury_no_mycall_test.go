package integration

import (
	"strings"
	"testing"
	"time"
)

// A station listening with no callsign of its own (after a restart, before its
// host's MYCALL: LISTEN ON does not wait for it) answers no CALL.  Without a
// callsign arq.c skipped the check that a CALL is for us, so a CALL for any
// station went on as ours: PENDING to the host and ACCEPTs on the air over the
// real callee's.  B decides on the first CALL it decodes, so the test ends
// there instead of waiting out A's call.
func TestMercuryARQNoCallsignAnswersNoCall(t *testing.T) {
	t.Setenv("MERCURY_TEST_NO_MYCALL_B", "1")
	l := startCryptoLink(t, writeIni(t, answerBw500CallerIni), writeIni(t, ""))
	defer l.close()

	if got := sendControlCommand(t, l.connA, l.rwA, "CONNECT TESTA TESTB"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("CONNECT -> %q", got)
	}
	if !logContains(l.logsB, "not answered: no callsign of ours yet (MYCALL)", 60*time.Second) {
		l.failWithLogs("B never logged why: it did not decode A's CALLs, or answered them")
	}
	// B's host is never told CONNECTED and is left free to scan (a CALL's
	// arrival holds it with PENDING before anyone knows whom it is for, and
	// one not answered releases it 3 s later).  A's next CALL may be arriving
	// by the end of the wait, so a hold open then says nothing.
	lines := controlLinesWithin(l, true, 6*time.Second)
	for _, sign := range []string{"Incoming connection from", "PTT ON"} {
		if logContains(l.logsB, sign, 0) {
			l.failWithLogs("B logged %q: it answered a CALL with no callsign of its own", sign)
		}
	}
	released := false
	for _, line := range lines {
		if strings.HasPrefix(line, "CONNECTED") {
			l.failWithLogs("B told its host %q with no callsign of its own (all: %q)", line, lines)
		}
		released = released || strings.HasPrefix(line, "CANCELPENDING")
	}
	if !released {
		l.failWithLogs("B left its host held (no CANCELPENDING): %q", lines)
	}
}

package integration

import (
	"io"
	"testing"
	"time"
)

// arq:short_connect, end to end: two real Mercury processes over the channel
// simulator (the crypto tests' two-station harness, encryption off).  A sends
// only MFSK, so its first CALL is already the 1 kHz short frame; with DATAC16
// allowed a clean channel would connect on that.  B answers on the short
// frame, tells its host CONNECTED as the ACCEPT ends, and the session then
// carries data and ends as any other.  The unit tests (test_arq_fsm.c,
// test_short_*) pin the FSM's side.
func TestMercuryARQShortConnect(t *testing.T) {
	l := startCryptoLink(t, writeIni(t, "[arq]\nshort_connect = true\nmfsk_tx_only = true\n"),
		writeIni(t, "[arq]\nshort_connect = true\n"))
	defer l.close()

	// The transmitter goes by a frame's own mode only once it has seen the ARQ
	// up, which it checks every 100 ms or so: a CALL in the first moments
	// after the start goes out on the control mode.
	time.Sleep(time.Second)
	if got := sendControlCommand(t, l.connA, l.rwA, "CONNECT TESTA TESTB"); got != "OK" {
		l.failWithLogs("CONNECT -> %q", got)
	}
	if seen, ok := awaitLines(t, l.connB, l.rwB, []string{"PENDING", "CONNECTED"},
		[]string{"DISCONNECTED", "CANCELPENDING"}, 90*time.Second); !ok {
		l.failWithLogs("B should hear PENDING, then CONNECTED; saw %q", seen)
	}
	if seen, ok := awaitLines(t, l.connA, l.rwA, []string{"CONNECTED"},
		[]string{"DISCONNECTED"}, 60*time.Second); !ok {
		l.failWithLogs("A should connect; saw %q", seen)
	}
	if !logContains(l.logsB, "ACCEPT sent on a short connect frame", 5*time.Second) {
		l.failWithLogs("B did not answer on a short connect frame")
	}

	const msg = "short connect"
	if _, err := l.dataA.Write([]byte(msg)); err != nil {
		l.failWithLogs("write: %v", err)
	}
	got := make([]byte, len(msg))
	_ = l.dataB.SetReadDeadline(time.Now().Add(2 * time.Minute))
	if n, err := io.ReadFull(l.dataB, got); err != nil || string(got) != msg {
		l.failWithLogs("B read %q (%d bytes, %v), want %q", got[:n], n, err, msg)
	}

	// Not sendControlCommand: BITRATE and PTT lines are queued ahead of the OK.
	_ = l.connA.SetWriteDeadline(time.Now().Add(5 * time.Second))
	if _, err := l.connA.Write([]byte("DISCONNECT\r")); err != nil {
		l.failWithLogs("DISCONNECT: %v", err)
	}
	// One CONNECTED only: a second would stop the wait for DISCONNECTED.
	if seen, ok := awaitLines(t, l.connB, l.rwB, []string{"DISCONNECTED"},
		[]string{"CONNECTED", "PENDING", "CANCELPENDING"}, 2*time.Minute); !ok {
		l.failWithLogs("B should hear one DISCONNECTED; saw %q", seen)
	}
}

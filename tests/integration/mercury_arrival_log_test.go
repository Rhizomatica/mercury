package integration

import (
	"strings"
	"testing"
	"time"
)

// A CALL for another station holds B's scanning host while it arrives, and
// the log line that ends the hold names who sent it (arq.c, arrival_hold).
func TestArrivalHoldLogNamesACallerOfAnotherStation(t *testing.T) {
	l := startCryptoLink(t, writeIni(t, answerBw500CallerIni), writeIni(t, "[arq]\n"))
	defer l.close()

	if got := sendControlCommand(t, l.connA, l.rwA, "CONNECT TESTA OTHER"); !strings.HasPrefix(got, "OK") {
		l.failWithLogs("CONNECT -> %q", got)
	}
	if !logContains(l.logsB, "The CALL was from TESTA to another station: the scanner released", time.Minute) {
		l.failWithLogs("B never named the caller of the CALL that held its host")
	}
}

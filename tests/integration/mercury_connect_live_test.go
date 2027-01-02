package integration

import (
	"bytes"
	"context"
	"io"
	"strings"
	"testing"
	"time"
)

// CONNECT on a live link fails before it can select the next write.
// Read each payload on B before trying another command: otherwise a
// second CONNECT could hide a refusal that left the TX path blocked.
func TestConnectOnLiveCallKeepsSendingToTheCurrentPeer(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Minute)
	defer cancel()
	p := startTxPair(ctx, t, "")
	a := p.dial(p.portA+1, p.procA)
	b := p.dial(p.portB+1, p.procB)
	p.send(p.connB, "LISTEN ON")
	p.await(p.linesB, "OK", commandTimeout)
	p.send(p.connA, "CONNECT TESTA TESTB")
	p.await(p.linesA, "CONNECTED TESTA TESTB ", 45*time.Second)
	p.await(p.linesB, "CONNECTED TESTA TESTB ", 45*time.Second)

	for _, peer := range []string{"TESTC", "TESTB"} {
		p.send(p.connA, "CONNECT TESTA "+peer)
		deadline := time.After(commandTimeout)
	reply:
		for {
			select {
			case line, ok := <-p.linesA:
				if !ok || line == "OK" || strings.HasPrefix(line, "DISCONNECTED") {
					p.fail("second CONNECT to %s: got %q, want WRONG", peer, line)
				}
				if line == "WRONG" {
					break reply
				}
			case <-deadline:
				p.fail("no WRONG for second CONNECT to %s", peer)
			}
		}

		want := []byte("still on TESTB after " + peer)
		if err := a.SetWriteDeadline(time.Now().Add(commandTimeout)); err != nil {
			t.Fatal(err)
		}
		if _, err := a.Write(want); err != nil {
			p.fail("write after WRONG: %v", err)
		}
		if err := b.SetReadDeadline(time.Now().Add(30 * time.Second)); err != nil {
			t.Fatal(err)
		}
		got := make([]byte, len(want))
		if _, err := io.ReadFull(b, got); err != nil || !bytes.Equal(got, want) {
			p.fail("TESTB after CONNECT to %s: got %q, want %q (%v)", peer, got, want, err)
		}
	}
	p.send(p.connA, "DISCONNECT")
	p.await(p.linesA, "DISCONNECTED", 30*time.Second)
	p.await(p.linesB, "DISCONNECTED", 30*time.Second)
}

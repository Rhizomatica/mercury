package integration

import (
	"bytes"
	"encoding/binary"
	"io"
	"net"
	"syscall"
	"testing"
)

type exitConn struct {
	net.Conn
	r       *bytes.Reader
	written int
}

func (c *exitConn) Read(p []byte) (int, error) { return c.r.Read(p) }
func (c *exitConn) Write([]byte) (int, error)  { return c.written, syscall.EPIPE }

func TestSockStationExit(t *testing.T) {
	header := make([]byte, 4)
	binary.LittleEndian.PutUint32(header, sockHdrSta)
	for _, tc := range []struct {
		name      string
		expect    bool
		frame     []byte
		write     bool
		written   int
		wantError bool
	}{
		{"exit between blocks", true, nil, false, 0, false},
		{"unexpected EOF", false, nil, false, 0, true},
		{"short header", true, header[:2], false, 0, true},
		{"missing body", true, header, false, 0, true},
		{"broken pipe", true, nil, true, 0, false},
		{"unexpected broken pipe", false, nil, true, 0, true},
		{"partial write", true, nil, true, 2, true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			st := sockStation{name: "A", conn: &exitConn{r: bytes.NewReader(tc.frame), written: tc.written}}
			st.expectExit.Store(tc.expect)
			var err error
			if tc.write {
				err = st.sendSim(1, 0, make([]int16, sockBlockSamples))
			} else {
				_, _, err = st.recvStation()
			}
			if (err != nil) != tc.wantError || st.exited == tc.wantError {
				t.Fatalf("exited=%v, err=%v", st.exited, err)
			}
			if tc.wantError {
				return
			}
			st.conn = nil // neither direction should touch the departed socket
			if err := st.sendSim(2, sockBlockMs, make([]int16, sockBlockSamples)); err != nil {
				t.Fatal(err)
			}
			ptt, block, err := st.recvStation()
			if err != nil || ptt != 0 || len(block) != sockBlockSamples || blockPower(block) != 0 {
				t.Fatalf("want an unkeyed silent block, got PTT=%d n=%d err=%v", ptt, len(block), err)
			}
		})
	}
}

func TestSockStationExitErrors(t *testing.T) {
	st := sockStation{name: "A"}
	st.expectExit.Store(true)
	if st.left(io.ErrUnexpectedEOF) || st.left(syscall.ETIMEDOUT) || !st.left(&net.OpError{Err: syscall.ECONNRESET}) {
		t.Fatal("only the expected connection close should retire this station")
	}
}

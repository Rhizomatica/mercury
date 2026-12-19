package integration

import (
	"os"
	"testing"
)

// The compression negotiation end to end (#506): two real stations over the
// channel simulator.  As in VARA the caller's host decides, for both
// directions (COMPRESSION, on until it says OFF), unless either station's ini
// says off; and a transfer is intact whichever way it went.
const compressionOff = "[compression]\nmode = off\n"
const compressedLog = "payload compression on"

// compressionTransfer runs the ARQ transfer with a payload that compresses,
// and checks in both stations' logs whether the session did.
func compressionTransfer(t *testing.T, compressed bool) {
	t.Helper()
	t.Setenv("MERCURY_TEST_PAYLOAD_KB", "4")
	env := "MERCURY_TEST_NOT_LOG"
	if compressed {
		env = "MERCURY_TEST_HAS_LOG"
	}
	t.Setenv(env, compressedLog)
	t.Setenv(env+"_B", compressedLog)
	TestMercuryARQTransfer(t)
}

// Hosts that never send COMPRESSION, stations with no [compression]: on.
func TestMercuryARQCompressionByDefault(t *testing.T) {
	compressionTransfer(t, true)
}

// The caller's host sends COMPRESSION OFF, as Pat does: not compressed.
func TestMercuryARQCompressionCallerHostOff(t *testing.T) {
	t.Setenv("MERCURY_TEST_HOST_CMD_A", "COMPRESSION OFF")
	compressionTransfer(t, false)
}

// The callee's host sends it: its caller decides, so the session compresses.
func TestMercuryARQCompressionCalleeHostOff(t *testing.T) {
	t.Setenv("MERCURY_TEST_HOST_CMD_B", "COMPRESSION OFF")
	compressionTransfer(t, true)
}

// [compression] mode = off at either end: not compressed, whatever the hosts
// and the other station say.
func TestMercuryARQCompressionCallerIniOff(t *testing.T) {
	t.Setenv("MERCURY_TEST_INI_BODY_A", compressionOff)
	t.Setenv("MERCURY_TEST_HOST_CMD_A", "COMPRESSION TEXT")
	compressionTransfer(t, false)
}

func TestMercuryARQCompressionCalleeIniOff(t *testing.T) {
	t.Setenv("MERCURY_TEST_INI_BODY_B", compressionOff)
	compressionTransfer(t, false)
}

// Over noise that makes the fast rungs fall back: the models stay in step
// through lost blocks and repair, and the payload is intact.
func TestMercuryARQCompressionThroughLoss(t *testing.T) {
	t.Setenv("MERCURY_CH_NO", "-24")
	compressionTransfer(t, true)
}

// With a station from before compression, either end calling: they connect,
// neither compresses, and the payload is intact.  It needs such a build, and
// skips otherwise:
//
//	git worktree add ../old v1.9.28 && make -C ../old
//	MERCURY_OLD_BIN=$PWD/../old/mercury go test -run TestMercuryARQCompressionWithAnOldPeer -v
func TestMercuryARQCompressionWithAnOldPeer(t *testing.T) {
	old := os.Getenv("MERCURY_OLD_BIN")
	if old == "" {
		t.Skip("set MERCURY_OLD_BIN to a Mercury build from before compression")
	}
	for name, env := range map[string]string{"old calls new": "MERCURY_TEST_BIN_A", "new calls old": "MERCURY_TEST_BIN_B"} {
		t.Run(name, func(t *testing.T) {
			t.Setenv(env, old)
			compressionTransfer(t, false)
		})
	}
}

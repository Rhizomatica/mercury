package integration

import "testing"

// The compression negotiation end to end (#506): two real stations over the
// channel simulator, [compression] set per station through the harness's ini
// body.  The offer is the CALL id's random part being zero and the answer the
// ACCEPT's byte 8 bit 5; the session compresses only when both ends said yes, and a transfer
// is intact whichever way it went.
const compressionOn = "[compression]\nmode = optional\n"
const compressedLog = "payload compression on"

// text is what the harness sends: a payload that compresses.  The harness
// default (a pattern) does too, but this is the kind a mailbox holds.
func compressionText(t *testing.T) {
	t.Helper()
	t.Setenv("MERCURY_TEST_PAYLOAD_KB", "4")
}

func TestMercuryARQCompressionBothEnds(t *testing.T) {
	compressionText(t)
	t.Setenv("MERCURY_TEST_INI_BODY", compressionOn)
	t.Setenv("MERCURY_TEST_HAS_LOG", compressedLog)
	t.Setenv("MERCURY_TEST_HAS_LOG_B", compressedLog)
	TestMercuryARQTransfer(t)
}

// One end off: the offer or the answer is missing, so nothing compresses and
// the transfer is the one without compression.
func TestMercuryARQCompressionCallerOnly(t *testing.T) {
	compressionText(t)
	t.Setenv("MERCURY_TEST_INI_BODY_A", compressionOn)
	t.Setenv("MERCURY_TEST_NOT_LOG", compressedLog)
	t.Setenv("MERCURY_TEST_NOT_LOG_B", compressedLog)
	TestMercuryARQTransfer(t)
}

func TestMercuryARQCompressionCalleeOnly(t *testing.T) {
	compressionText(t)
	t.Setenv("MERCURY_TEST_INI_BODY_B", compressionOn)
	t.Setenv("MERCURY_TEST_NOT_LOG", compressedLog)
	t.Setenv("MERCURY_TEST_NOT_LOG_B", compressedLog)
	TestMercuryARQTransfer(t)
}

// Off at both ends, the default: the session is as it always was.
func TestMercuryARQCompressionOffByDefault(t *testing.T) {
	compressionText(t)
	t.Setenv("MERCURY_TEST_NOT_LOG", compressedLog)
	t.Setenv("MERCURY_TEST_NOT_LOG_B", compressedLog)
	TestMercuryARQTransfer(t)
}

// Both ends on, over noise that makes the fast rungs fall back: the models
// stay in step through lost blocks and repair, and the payload is intact.
func TestMercuryARQCompressionThroughLoss(t *testing.T) {
	compressionText(t)
	t.Setenv("MERCURY_TEST_INI_BODY", compressionOn)
	t.Setenv("MERCURY_CH_NO", "-24")
	t.Setenv("MERCURY_TEST_HAS_LOG", compressedLog)
	t.Setenv("MERCURY_TEST_HAS_LOG_B", compressedLog)
	TestMercuryARQTransfer(t)
}

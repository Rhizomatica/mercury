package main

import (
	"strings"
	"testing"
)

func TestParseTCPPortsAccepts(t *testing.T) {
	cases := []struct {
		arq, bcast         string
		wantARQ, wantBcast int
	}{
		{"8300", "8100", 8300, 8100}, // the defaults
		{"8400", "8200", 8400, 8200}, // a second program beside the defaults
		{" 8400 ", "\t8200\n", 8400, 8200},
		{"1", "3", 1, 3},         // lowest
		{"65534", "1", 65534, 1}, // highest base: data on 65535
		{"8300", "65535", 8300, 65535},
		{"8300", "8302", 8300, 8302}, // right after the data port
		{"8300", "8299", 8300, 8299}, // right before the control port
	}
	for _, c := range cases {
		arq, bcast, err := parseTCPPorts(c.arq, c.bcast)
		if err != nil {
			t.Errorf("parseTCPPorts(%q, %q): unexpected error %v", c.arq, c.bcast, err)
			continue
		}
		if arq != c.wantARQ || bcast != c.wantBcast {
			t.Errorf("parseTCPPorts(%q, %q) = %d, %d; want %d, %d",
				c.arq, c.bcast, arq, bcast, c.wantARQ, c.wantBcast)
		}
	}
}

func TestParseTCPPortsRefuses(t *testing.T) {
	cases := []struct{ arq, bcast, why string }{
		{"", "8100", "empty ARQ"},
		{"8300", "", "empty broadcast"},
		{"abc", "8100", "not a number"},
		{"8300x", "8100", "trailing junk"},
		{"83.5", "8100", "not an integer"},
		{"0", "8100", "ARQ zero"},
		{"-8300", "8100", "ARQ negative"},
		{"65535", "8100", "no room for the data port"},
		{"99999999999999999999", "8100", "overflow"},
		{"8300", "0", "broadcast zero"},
		{"8300", "65536", "broadcast too high"},
		{"8300", "8300", "broadcast on the control port"},
		{"8300", "8301", "broadcast on the data port"},
	}
	for _, c := range cases {
		if _, _, err := parseTCPPorts(c.arq, c.bcast); err == nil {
			t.Errorf("parseTCPPorts(%q, %q) accepted (%s)", c.arq, c.bcast, c.why)
		}
	}
}

func TestDecodeCommandReply(t *testing.T) {
	cases := []struct {
		payload string
		want    CommandReplyEvent
	}{
		{`{"status":"ok","command":"set_tcp_ports"}`, CommandReplyEvent{Command: "set_tcp_ports", OK: true}},
		{`{"status":"error","code":-1,"command":"set_tcp_ports"}`, CommandReplyEvent{Command: "set_tcp_ports", Code: -1}},
		// An engine older than the named reply.
		{`{"status":"ok"}`, CommandReplyEvent{OK: true}},
		{`{"status":"error","code":-1}`, CommandReplyEvent{Code: -1}},
	}
	for _, c := range cases {
		events := decodeWSMessage(1, []byte(c.payload))
		if len(events) != 1 {
			t.Fatalf("%s: %d events, want 1", c.payload, len(events))
		}
		got, ok := events[0].(CommandReplyEvent)
		if !ok {
			t.Fatalf("%s: event %T, want CommandReplyEvent", c.payload, events[0])
		}
		if got != c.want {
			t.Errorf("%s: got %+v, want %+v", c.payload, got, c.want)
		}
	}
}

// A status *message* (it has a type) is still the telemetry, not a reply.
func TestDecodeStatusMessageIsNotAReply(t *testing.T) {
	events := decodeWSMessage(1, []byte(`{"type":"status","status":"ok"}`))
	if len(events) == 1 {
		if _, isReply := events[0].(CommandReplyEvent); isReply {
			t.Fatal("a typed status message was decoded as a command reply")
		}
	}
}

// The transport-level errors have no "status": they stay raw log lines.
func TestDecodeTransportErrorStaysALogLine(t *testing.T) {
	events := decodeWSMessage(1, []byte(`{"error":"malformed command JSON"}`))
	if len(events) != 1 {
		t.Fatalf("%d events, want 1", len(events))
	}
	if _, ok := events[0].(LogEvent); !ok {
		t.Fatalf("event %T, want LogEvent", events[0])
	}
}

func TestCommandReplyMessage(t *testing.T) {
	// set_tcp_ports: always told, both ways, since its dialog said only "sent".
	if text, popup := commandReplyMessage(CommandReplyEvent{Command: "set_tcp_ports", OK: true}); text == "" || !popup {
		t.Errorf("accepted set_tcp_ports: text %q popup %v, want both", text, popup)
	}
	text, popup := commandReplyMessage(CommandReplyEvent{Command: "set_tcp_ports", Code: -1})
	if text == "" || !popup {
		t.Errorf("refused set_tcp_ports: text %q popup %v, want both", text, popup)
	}
	if strings.Contains(strings.ToLower(text), "saved the") {
		t.Errorf("refused set_tcp_ports reads as saved: %q", text)
	}

	// Other commands: quiet when accepted, logged (not popped up) when refused.
	if text, _ := commandReplyMessage(CommandReplyEvent{Command: "set_tx_gain", OK: true}); text != "" {
		t.Errorf("accepted set_tx_gain logged %q, want nothing", text)
	}
	if text, _ := commandReplyMessage(CommandReplyEvent{OK: true}); text != "" {
		t.Errorf("old engine's ok logged %q, want nothing", text)
	}
	text, popup = commandReplyMessage(CommandReplyEvent{Command: "set_ptt_config", Code: -1})
	if !strings.Contains(text, "set_ptt_config") || popup {
		t.Errorf("refused set_ptt_config: text %q popup %v", text, popup)
	}
	if text, _ := commandReplyMessage(CommandReplyEvent{Code: -1}); text == "" {
		t.Error("old engine's refusal was not logged")
	}
}

func TestTCPPortsDialogMode(t *testing.T) {
	cases := []struct {
		connected, remote, isEngine bool
		want                        tcpPortsMode
	}{
		{true, false, true, tcpPortsLocal},
		{true, true, false, tcpPortsRemote},
		// The local engine still starting or failed: not "remote".
		{false, false, true, tcpPortsDisconnected},
		{false, false, false, tcpPortsDisconnected},
		{false, true, false, tcpPortsDisconnected},
		// Local selected but the link is not the engine: nothing sensible to say.
		{true, false, false, tcpPortsDisconnected},
	}
	for _, c := range cases {
		if got := tcpPortsDialogMode(c.connected, c.remote, c.isEngine); got != c.want {
			t.Errorf("tcpPortsDialogMode(connected=%v, remote=%v, engine=%v) = %v, want %v",
				c.connected, c.remote, c.isEngine, got, c.want)
		}
	}
}

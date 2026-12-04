package main

import (
	"context"
	"fmt"
)

// A Link is where the UI gets engine state and where it sends commands. It
// exists so the rest of the UI never knows, or cares, whether Mercury is
// running inside this process or on a Pi at the far end of the shack.
//
// Two implementations:
//
//	engineLink — the engine linked into this binary, read through CGo. No
//	             socket, no serialization; the default for the desktop app.
//	wsLink     — a Mercury elsewhere, over the websocket the web UI uses.
//
// Both deliver the same events, so the UI code below is written once. Adding a
// third transport means implementing this interface, nothing else.
type Link interface {
	// Name is shown in the status line, e.g. "embedded engine" or
	// "ws://192.168.1.50:10000".
	Name() string

	// Start begins producing events and returns the channel they arrive on.
	// The channel is closed when the link goes down or ctx is cancelled.
	// Events must be consumed promptly; a Link may drop stale telemetry
	// rather than block the engine.
	Start(ctx context.Context) (<-chan Event, error)

	// Send delivers a command to the engine. Safe for concurrent use.
	Send(cmd Command) error

	// AudioSubsystems reports the engine's current audio subsystem name
	// ("alsa", "pulse", ...) and the list of names it can switch to at
	// runtime. A list with fewer than two entries means the subsystem is
	// fixed, and the UI hides its subsystem selector.
	AudioSubsystems() (current string, options []string)

	// Close releases the transport. Idempotent.
	Close()
}

// Command is a UI action on its way to the engine — the same fields the
// websocket protocol carries, so neither transport has to translate.
type Command struct {
	Name   string
	Value  string
	Value2 string
	Value3 string
	Value4 string
	Value5 string
	Value6 string
	Value7 string
}

// DeviceKind identifies which selector a device list belongs to.
type DeviceKind int

const (
	DeviceCapture DeviceKind = iota
	DevicePlayback
	DeviceInputChannel
)

// Event is anything a Link can report. The set is closed: a type switch in the
// UI handles every case, so a new event type will not be silently ignored.
type Event interface{ isLinkEvent() }

// StatusEvent carries a full telemetry snapshot (bitrate, SNR, callsigns,
// byte counters, PTT direction). Sent about twice a second.
type StatusEvent struct{ Status telemetryState }

// SpectrumEvent carries one FFT frame for the waterfall, about 20 times a
// second. Bins are dB magnitudes; the UI owns the slice once delivered.
type SpectrumEvent struct {
	Bins       []float32
	SampleRate int
}

// DeviceListEvent repopulates one of the audio selectors.
type DeviceListEvent struct {
	Kind     DeviceKind
	Items    []optionItem
	Selected string
}

// RadioListEvent repopulates the radio selector and its companion fields.
type RadioListEvent struct {
	Items       []optionItem
	Selected    string
	DevicePath  string
	SerialSpeed string
	PTTMethod   string
	PTTLine     string
	PTTInvert   string
	CM108GPIO   string
	GPIOChip    string // gpio: chip path, BCM line, "true" when active-low
	GPIOLine    string
	GPIOInvert  string
}

// AudioSystemEvent reports the engine's current audio subsystem and the
// subsystems it can switch to at runtime (see Link.AudioSubsystems).
type AudioSystemEvent struct {
	Current string
	Options []string
}

// LinkStateEvent reports the transport coming up or going down, with a
// human-readable detail for the log pane.
type LinkStateEvent struct {
	Up     bool
	Detail string
}

// LogEvent is a line for the UI log pane — anything the transport wants to
// say that is not state.
type LogEvent struct{ Text string }

// CommandReplyEvent is a remote engine's answer to a command this UI sent:
// {"status":"ok"|"error","code":N,"command":"..."}.  Command is empty from
// an engine older than the reply naming it.  The in-process engine needs
// none: its Send returns the error itself.
type CommandReplyEvent struct {
	Command string
	OK      bool
	Code    int
}

// HistoryMessage is one persisted chat message as reported by the engine.
type HistoryMessage struct {
	Plane string `json:"plane"` // "arq" or "bcast"
	Dir   string `json:"dir"`   // "rx" or "tx"
	Peer  string `json:"peer"`  // remote callsign ("" when unknown)
	Text  string `json:"text"`
	Ts    int64  `json:"ts"` // unix seconds
	Ms    int    `json:"ms"` // milliseconds within the second
}

// HistoryEvent carries the persisted ARQ/broadcast chat history, pushed once
// when a UI connects.
type HistoryEvent struct {
	Messages []HistoryMessage
}

func (StatusEvent) isLinkEvent()       {}
func (CommandReplyEvent) isLinkEvent() {}
func (SpectrumEvent) isLinkEvent()     {}
func (DeviceListEvent) isLinkEvent()   {}
func (RadioListEvent) isLinkEvent()    {}
func (AudioSystemEvent) isLinkEvent()  {}
func (LinkStateEvent) isLinkEvent()    {}
func (LogEvent) isLinkEvent()          {}
func (HistoryEvent) isLinkEvent()      {}

// emit posts an event unless the consumer is gone or lagging. Telemetry is
// disposable — a dropped spectrum frame costs one waterfall row, whereas
// blocking here would stall the poller (embedded) or the socket reader
// (remote) behind a busy UI thread.
func emit(ctx context.Context, ch chan<- Event, ev Event) bool {
	select {
	case ch <- ev:
		return true
	case <-ctx.Done():
		return false
	default:
		return true // consumer lagging; drop this one rather than block
	}
}

// openLink builds the transport for a session. The choice is the operator's,
// made in the UI, not inferred from a hostname: "127.0.0.1" is a perfectly
// reasonable thing to type when you really do want to reach a separate Mercury
// process on this machine over the network.
//
// Local means the engine linked into this binary, driven through CGo with no
// socket involved. Remote means the websocket, which is how one desktop UI
// drives a Mercury on a Pi at the antenna.
func openLink(remote bool, host, port, scheme string) (Link, error) {
	if !remote {
		l := newEngineLink()
		if _, err := l.probe(); err != nil {
			return nil, fmt.Errorf("no engine in this build: %w", err)
		}
		return l, nil
	}
	return newWSLink(scheme, host, port), nil
}

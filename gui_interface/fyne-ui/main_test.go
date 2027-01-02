package main

import (
	"encoding/binary"
	"errors"
	"image"
	"image/color"
	"math"
	"reflect"
	"strings"
	"testing"
	"time"

	"fyne.io/fyne/v2"
	"fyne.io/fyne/v2/canvas"
	"fyne.io/fyne/v2/test"
	"fyne.io/fyne/v2/theme"
)

// TestHalfWidthColumnMinSizeReservesTwiceWidestChild pins the layout's MinSize
// to twice its widest child: Layout hands each child half the container width,
// so a smaller MinSize would resize the cards below their own minimum.
// The column asks for the widest child only, so it fits a phone in
// portrait; it gives each child half a wide window, and on a narrow one as
// much as the child needs, up to the full width.
func TestHalfWidthColumnFitsNarrowWindows(t *testing.T) {
	test.NewTempApp(t)

	wide := canvas.NewRectangle(color.Transparent)
	wide.SetMinSize(fyne.NewSize(200, 20))
	narrow := canvas.NewRectangle(color.Transparent)
	narrow.SetMinSize(fyne.NewSize(60, 40))
	objs := []fyne.CanvasObject{wide, narrow}

	var col halfWidthColumn
	min := col.MinSize(objs)
	if got, want := min.Width, float32(200); got != want {
		t.Fatalf("MinSize width = %v, want %v", got, want)
	}
	if got, want := min.Height, float32(20+40+theme.Padding()); got != want {
		t.Fatalf("MinSize height = %v, want %v", got, want)
	}

	col.Layout(objs, fyne.NewSize(800, 100)) // desktop: half each
	if wide.Size().Width != 400 || narrow.Size().Width != 400 {
		t.Fatalf("at 800 wide: %v and %v, want 400 each", wide.Size().Width, narrow.Size().Width)
	}
	col.Layout(objs, fyne.NewSize(300, 100)) // phone: the wide one needs more than half
	if wide.Size().Width != 200 || narrow.Size().Width != 150 {
		t.Fatalf("at 300 wide: %v and %v, want 200 and 150", wide.Size().Width, narrow.Size().Width)
	}
}

func TestPTTMethodOptions(t *testing.T) {
	want := []string{"None", "Hamlib", "Serial (RTS/DTR)", "CM108 GPIO", "HERMES SHM", "GPIO (Raspberry Pi)"}
	if got := pttMethodOptions(); !reflect.DeepEqual(got, want) {
		t.Fatalf("pttMethodOptions() = %v, want %v", got, want)
	}

	for _, method := range pttMethodOrder {
		if got := pttMethodID(pttMethodLabel(method)); got != method {
			t.Errorf("PTT method %q round-tripped to %q", method, got)
		}
	}
}

func TestRadioListAdvancedPTTSettings(t *testing.T) {
	payload := []byte(`{"type":"radio_list","selected":"1","device_path":"COM4","serial_speed":9600,"ptt_method":"serial","ptt_line":"both","ptt_invert":"rts","cm108_gpio":4,"list":[]}`)
	events := decodeWSMessage(1, payload)
	if len(events) != 1 {
		t.Fatalf("decodeWSMessage returned %d events, want 1", len(events))
	}
	event, ok := events[0].(RadioListEvent)
	if !ok {
		t.Fatalf("event has type %T, want RadioListEvent", events[0])
	}
	if event.PTTLine != "both" || event.PTTInvert != "rts" || event.CM108GPIO != "4" {
		t.Fatalf("advanced PTT settings = line %q, invert %q, gpio %q",
			event.PTTLine, event.PTTInvert, event.CM108GPIO)
	}
}

func TestRadioListAdvancedPTTSettingsDefaultForOlderServer(t *testing.T) {
	payload := []byte(`{"type":"radio_list","ptt_method":"serial","list":[]}`)
	events := decodeWSMessage(1, payload)
	event := events[0].(RadioListEvent)
	if event.PTTLine != "rts" || event.PTTInvert != "none" || event.CM108GPIO != "3" {
		t.Fatalf("legacy defaults = line %q, invert %q, gpio %q",
			event.PTTLine, event.PTTInvert, event.CM108GPIO)
	}
}

// TestConcurrentSpectrumAccessNoRace exercises the appState sharing between the
// WebSocket reader goroutine (writer of spectrumValues/waterfallRows) and the
// Fyne render goroutines (drawSpectrumImage/drawWaterfallImage). Run with -race:
// without the appState mutex this reports a data race on the shared slices.
func TestConcurrentSpectrumAccessNoRace(t *testing.T) {
	state := &appState{}
	img := image.NewNRGBA(image.Rect(0, 0, 64, 32))
	done := make(chan struct{})

	// Writer: mimic the reader goroutine publishing spectrum/waterfall frames.
	go func() {
		defer close(done)
		for i := 0; i < 3000; i++ {
			spectrum := make([]float32, 128)
			for j := range spectrum {
				spectrum[j] = float32(-100 + (i+j)%40)
			}
			row := make([]float32, len(spectrum))
			copy(row, spectrum)
			const maxWaterfallRows = 800
			state.mu.Lock()
			state.spectrumValues = spectrum
			state.spectrumRate = 8000
			state.waterfallRows = append(state.waterfallRows, row)
			if len(state.waterfallRows) > maxWaterfallRows {
				state.waterfallRows = state.waterfallRows[len(state.waterfallRows)-maxWaterfallRows:]
			}
			state.mu.Unlock()
		}
	}()

	// Reader: mimic the canvas.Raster render callbacks running concurrently.
	for {
		select {
		case <-done:
			return
		default:
			drawSpectrumImage(img, 64, 32, state)
			drawWaterfallImage(img, 64, 32, state)
		}
	}
}

func TestParseStatusMessage(t *testing.T) {
	payload := []byte(`{"type":"status","bitrate":1200,"snr":6.5,"sync":true,"direction":"tx","client_tcp_connected":true,"bytes_transmitted":34,"bytes_received":900,"tx_gain_db":3.5,"tx_peak_dbfs":-2.1,"waterfall":true,"audio_ok":true,"audio_error":""}`)

	status, err := parseStatusMessage(payload)
	if err != nil {
		t.Fatalf("parseStatusMessage returned error: %v", err)
	}
	if status.Bitrate != 1200 {
		t.Fatalf("expected bitrate 1200, got %d", status.Bitrate)
	}
	if math.Abs(status.SNR-6.5) > 0.001 {
		t.Fatalf("expected snr 6.5, got %v", status.SNR)
	}
	if !status.Sync {
		t.Fatal("expected sync to be true")
	}
	if status.Direction != "tx" {
		t.Fatalf("expected direction tx, got %q", status.Direction)
	}
	if status.Waterfall != true {
		t.Fatal("expected waterfall to be true")
	}
	if !status.AudioOk {
		t.Fatal("expected audio_ok to be true")
	}
}

// -x hl2 publishes the radio's settings; any other audio system sends null.
func TestParseStatusMessageHL2Settings(t *testing.T) {
	status, err := parseStatusMessage([]byte(`{"type":"status","hl2":{"frequency_hz":7074000,"rx_gain_db":-4,"tx_drive":200,"pa":true}}`))
	if err != nil {
		t.Fatalf("parseStatusMessage returned error: %v", err)
	}
	if !status.HL2Valid || status.HL2FreqHz != 7074000 || status.HL2RxGainDB != -4 ||
		status.HL2TxDrive != 200 || !status.HL2PA {
		t.Fatalf("hl2 settings parsed as %+v", status)
	}
	status, err = parseStatusMessage([]byte(`{"type":"status","hl2":null}`))
	if err != nil || status.HL2Valid {
		t.Fatalf("hl2 null: valid=%v err=%v", status.HL2Valid, err)
	}
}

// Settings > Connections reads arq:answer_bw500 from the status; an engine
// that does not send it leaves the box disabled.
func TestParseStatusMessageAnswerBW500(t *testing.T) {
	status, err := parseStatusMessage([]byte(`{"type":"status","answer_bw500":false}`))
	if err != nil || status.AnswerBW500 || !status.AnswerBW500Known {
		t.Fatalf("answer_bw500 false: got %+v, %v", status, err)
	}
	status, err = parseStatusMessage([]byte(`{"type":"status","answer_bw500":true}`))
	if err != nil || !status.AnswerBW500 || !status.AnswerBW500Known {
		t.Fatalf("answer_bw500 true: got %+v, %v", status, err)
	}
	status, err = parseStatusMessage([]byte(`{"type":"status"}`))
	if err != nil || status.AnswerBW500Known {
		t.Fatalf("older engine: got %+v, %v", status, err)
	}
}

// A setting the engine could not save is in use all the same; one that never
// reached it is not, and the box goes back.
func TestAnswerBW500FailureSaysWhetherItIsInUse(t *testing.T) {
	if msg, inUse := answerBW500Failure(true, errors.New("rc=-1")); !inUse || msg != answerBW500Unsaved {
		t.Fatalf("local engine, not saved: got %q, %v", msg, inUse)
	}
	if _, inUse := answerBW500Failure(true, errNotConnected); inUse {
		t.Fatal("local engine, gone: the setting reported in use")
	}
	if msg, inUse := answerBW500Failure(false, errors.New("not connected")); inUse || !strings.Contains(msg, "not changed") {
		t.Fatalf("remote engine, not sent: got %q, %v", msg, inUse)
	}
	if text, popup := commandReplyMessage(CommandReplyEvent{Command: "set_answer_bw500", Code: -1}); !popup || text != answerBW500Unsaved {
		t.Fatalf("remote engine, not saved: got %q, %v", text, popup)
	}
}

// Right after connecting, before the first status, the box waits: the
// engine is not called old for having said nothing yet.
func TestAnswerBW500DialogWaitsForTheFirstStatus(t *testing.T) {
	cases := []struct {
		connected, fresh, known bool
		usable                  bool
		says                    string
	}{
		{false, false, false, false, "Not connected"},
		{true, false, false, false, "Waiting for the engine"},
		{true, false, true, false, "Waiting for the engine"},
		{true, true, false, false, "older than this window"},
		{true, true, true, true, "Unchecked, CALLs from 500 Hz stations"},
	}
	for _, c := range cases {
		note, usable := answerBW500DialogState(c.connected, c.fresh, c.known)
		if usable != c.usable || !strings.Contains(note, c.says) {
			t.Errorf("connected=%v fresh=%v known=%v: got %q, %v", c.connected, c.fresh, c.known, note, usable)
		}
	}
}

func TestParseStatusMessageReportsAudioFailure(t *testing.T) {
	payload := []byte(`{"type":"status","audio_ok":false,"audio_error":"capture: device negotiated 44100 Hz, not a multiple of 8000 Hz"}`)

	status, err := parseStatusMessage(payload)
	if err != nil {
		t.Fatalf("parseStatusMessage returned error: %v", err)
	}
	if status.AudioOk {
		t.Fatal("expected audio_ok to be false")
	}
	if !strings.Contains(status.AudioError, "44100 Hz") {
		t.Fatalf("expected audio_error to mention the rate, got %q", status.AudioError)
	}
}

// A status from an older engine without the audio fields must not be treated
// as an audio failure (which would pop a spurious error dialog).
func TestParseStatusMessageMissingAudioDefaultsHealthy(t *testing.T) {
	payload := []byte(`{"type":"status","bitrate":1200}`)

	status, err := parseStatusMessage(payload)
	if err != nil {
		t.Fatalf("parseStatusMessage returned error: %v", err)
	}
	if !status.AudioOk {
		t.Fatal("expected missing audio_ok to default to healthy")
	}
}

// A carousel session reports the rung the peer hears us on instead of a dB
// value; an older server sends no such field and it stays empty.
func TestParseStatusMessagePeerHearsMode(t *testing.T) {
	status, err := parseStatusMessage([]byte(`{"type":"status","peer_snr":-99.9,"peer_snr_valid":false,"peer_hears_mode":"DATAC3"}`))
	if err != nil {
		t.Fatalf("parseStatusMessage returned error: %v", err)
	}
	if status.PeerSNRValid || status.PeerHearsMode != "DATAC3" {
		t.Fatalf("got valid=%v hears=%q, want false and DATAC3", status.PeerSNRValid, status.PeerHearsMode)
	}
	status, err = parseStatusMessage([]byte(`{"type":"status","bitrate":1200}`))
	if err != nil {
		t.Fatalf("parseStatusMessage returned error: %v", err)
	}
	if status.PeerHearsMode != "" {
		t.Fatalf("older server: got hears=%q, want empty", status.PeerHearsMode)
	}
}

// The last frame's carrier offset; null before any frame, absent from an
// older server -- neither may read as "exactly on frequency".
func TestParseStatusMessageFreqOffset(t *testing.T) {
	status, err := parseStatusMessage([]byte(`{"type":"status","freq_offset_hz":-23.4,"freq_offset_age_ms":1500}`))
	if err != nil {
		t.Fatalf("parseStatusMessage returned error: %v", err)
	}
	if !status.FreqOffsetValid || status.FreqOffsetHz != -23.4 || status.FreqOffsetAgeMs != 1500 {
		t.Fatalf("got valid=%v hz=%v age=%v, want true -23.4 1500",
			status.FreqOffsetValid, status.FreqOffsetHz, status.FreqOffsetAgeMs)
	}
	for _, msg := range []string{`{"type":"status","freq_offset_hz":null,"freq_offset_age_ms":null}`, `{"type":"status"}`} {
		status, err = parseStatusMessage([]byte(msg))
		if err != nil {
			t.Fatalf("parseStatusMessage returned error: %v", err)
		}
		if status.FreqOffsetValid {
			t.Fatalf("%s: got a valid offset, want none", msg)
		}
	}
}

// audio_ok:false with no audio_error must parse to an empty string, so the
// dialog's fallback message fires instead of showing the literal "<nil>".
func TestParseStatusMessageAudioFailureWithoutErrorDefaultsEmpty(t *testing.T) {
	payload := []byte(`{"type":"status","audio_ok":false}`)

	status, err := parseStatusMessage(payload)
	if err != nil {
		t.Fatalf("parseStatusMessage returned error: %v", err)
	}
	if status.AudioOk {
		t.Fatal("expected audio_ok to be false")
	}
	if status.AudioError != "" {
		t.Fatalf("expected missing audio_error to parse as empty, got %q", status.AudioError)
	}
}

func TestBuildWebSocketURLUsesWebsocketPath(t *testing.T) {
	got := buildWebSocketURL("ws", "127.0.0.1", "10000")
	want := "ws://127.0.0.1:10000/websocket"
	if got != want {
		t.Fatalf("expected %q, got %q", want, got)
	}
}

func TestParseSpectrumFrame(t *testing.T) {
	frame := make([]byte, 8+4*4)
	frame[0] = 0x59
	frame[1] = 0x52
	frame[2] = 0x43
	frame[3] = 0x4D
	binary.LittleEndian.PutUint16(frame[4:], 4)
	binary.LittleEndian.PutUint16(frame[6:], 8000)
	binary.LittleEndian.PutUint32(frame[8:], 0x3F800000)
	binary.LittleEndian.PutUint32(frame[12:], 0x40000000)
	binary.LittleEndian.PutUint32(frame[16:], 0x40400000)
	binary.LittleEndian.PutUint32(frame[20:], 0x40800000)

	spectrum, sampleRate, err := parseSpectrumFrame(frame)
	if err != nil {
		t.Fatalf("parseSpectrumFrame returned error: %v", err)
	}
	if sampleRate != 8000 {
		t.Fatalf("expected sample rate 8000, got %d", sampleRate)
	}
	if len(spectrum) != 4 {
		t.Fatalf("expected 4 spectrum bins, got %d", len(spectrum))
	}
	if math.Abs(float64(spectrum[0])-1.0) > 0.001 {
		t.Fatalf("expected first bin 1.0, got %v", spectrum[0])
	}
}

// The embedded client shares the TNC ports with every other client, and the TNC
// evicts the incumbent on a new accept -- tearing down any live ARQ session.
// These pin the rule that stops a click from killing someone's transfer.
func TestEmbeddedClientMayConnect(t *testing.T) {
	cases := []struct {
		name        string
		alreadyOurs bool
		tel         telemetryState
		wantOK      bool
	}{
		{"free ports", false, telemetryState{}, true},
		{"another client attached", false,
			telemetryState{ClientTCPConnected: true}, false},
		{"another client mid-session", false,
			telemetryState{ClientTCPConnected: true, Sync: true}, false},
		// Reconnecting our own client must stay possible: the attached client
		// is us, so there is nobody else to evict.
		{"the attached client is us", true,
			telemetryState{ClientTCPConnected: true}, true},
		{"the attached client is us, mid-session", true,
			telemetryState{ClientTCPConnected: true, Sync: true}, true},
		// A session cannot be live with nothing attached, but if the engine
		// ever reports it, an empty port is still free to take.
		{"session flag without a client", false,
			telemetryState{Sync: true}, true},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			ok, why := embeddedClientMayConnect(tc.alreadyOurs, tc.tel)
			if ok != tc.wantOK {
				t.Fatalf("got ok=%v, want %v (reason %q)", ok, tc.wantOK, why)
			}
			if !ok && why == "" {
				t.Fatal("refused without telling the operator why")
			}
			if ok && why != "" {
				t.Fatalf("allowed but gave a reason %q", why)
			}
		})
	}
}

func TestFormatChatTimestamp(t *testing.T) {
	cases := []struct {
		name string
		got  string
		want string
	}{
		{"zero time", formatChatTimestamp(time.Time{}), ""},
		{"iso 8601", formatChatTimestamp(time.Date(2026, 10, 7, 15, 4, 5, 0, time.UTC)),
			"2026-10-07 15:04:05"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if tc.got != tc.want {
				t.Fatalf("got %q, want %q", tc.got, tc.want)
			}
		})
	}
}

func TestHistoryTimestamp(t *testing.T) {
	// A history line without a ts field parses to Ts == 0 and must render as
	// no timestamp, not the epoch.
	if got := historyTimestamp(HistoryMessage{}); got != "" {
		t.Fatalf("zero ts: got %q, want %q", got, "")
	}
	// A real (unix seconds) value must render, matching what
	// formatChatTimestamp does for the same instant.
	sec := int64(1760000645)
	ms := 123
	got := historyTimestamp(HistoryMessage{Ts: sec, Ms: ms})
	want := formatChatTimestamp(time.Unix(sec, int64(ms)*int64(time.Millisecond)))
	if got != want {
		t.Fatalf("got %q, want %q", got, want)
	}
}

// The gpio method's chip, BCM line and polarity come through radio_list.
func TestRadioListGPIOPTTSettings(t *testing.T) {
	payload := []byte(`{"type":"radio_list","selected":"","device_path":"/dev/ttyUSB0","serial_speed":0,"ptt_method":"gpio","ptt_line":"rts","ptt_invert":"none","cm108_gpio":3,"gpio_chip":"/dev/gpiochip4","gpio_line":27,"gpio_invert":true,"list":[]}`)
	events := decodeWSMessage(1, payload)
	if len(events) != 1 {
		t.Fatalf("decodeWSMessage returned %d events, want 1", len(events))
	}
	event, ok := events[0].(RadioListEvent)
	if !ok {
		t.Fatalf("event has type %T, want RadioListEvent", events[0])
	}
	if event.PTTMethod != "gpio" || event.GPIOChip != "/dev/gpiochip4" ||
		event.GPIOLine != "27" || event.GPIOInvert != "true" || event.DevicePath != "/dev/ttyUSB0" {
		t.Fatalf("gpio PTT settings = %+v", event)
	}
}

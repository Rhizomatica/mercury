package main

import (
	"context"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"image"
	"image/color"
	"math"
	"net"
	"net/url"
	"os"
	"os/signal"
	"path/filepath"
	"reflect"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"fyne.io/fyne/v2"
	"fyne.io/fyne/v2/app"
	"fyne.io/fyne/v2/canvas"
	"fyne.io/fyne/v2/container"
	"fyne.io/fyne/v2/dialog"
	"fyne.io/fyne/v2/driver/desktop"
	"fyne.io/fyne/v2/layout"
	"fyne.io/fyne/v2/theme"
	"fyne.io/fyne/v2/widget"
)

type appState struct {
	// mu guards the fields shared between the WebSocket reader goroutine
	// (writer) and the Fyne render/UI goroutines (readers): the connection
	// state and the spectrum/waterfall buffers drawn by the canvas rasters.
	mu               sync.RWMutex
	link             Link
	wsContext        context.Context
	wsCancel         context.CancelFunc
	wsConnected      bool
	wsScheme         string
	useRemote        bool
	wsHost           string
	wsPort           string
	captureItems     []optionItem
	playbackItems    []optionItem
	radioItems       []optionItem
	captureSelected  string
	playbackSelected string
	radioSelected    string
	radioDevicePath  string
	radioSerialSpeed string
	pttMethod        string
	pttLine          string
	pttInvert        string
	cm108GPIO        string
	telemetry        telemetryState
	// telemetryFresh: a status came from the engine now linked; until
	// then telemetry is the previous link's, or empty.
	telemetryFresh   bool
	history          []HistoryMessage
	spectrumValues   []float32
	spectrumRate     int
	spectrumHistory  []float32
	waterfallRows    [][]float32
	waterfallPalette string
}

type optionItem struct {
	ID   string
	Name string
}

var pttMethodLabels = map[string]string{
	"none":       "None",
	"hamlib":     "Hamlib",
	"serial":     "Serial (RTS/DTR)",
	"cm108":      "CM108 GPIO",
	"hermes_shm": "HERMES SHM",
	"gpio":       "GPIO (Raspberry Pi)",
}

var pttMethodOrder = []string{"none", "hamlib", "serial", "cm108", "hermes_shm", "gpio"}

func pttMethodOptions() []string {
	options := make([]string, 0, len(pttMethodOrder))
	for _, method := range pttMethodOrder {
		options = append(options, pttMethodLabel(method))
	}
	return options
}

func pttMethodLabel(method string) string {
	if label, ok := pttMethodLabels[method]; ok {
		return label
	}
	return pttMethodLabels["none"]
}

func pttMethodID(label string) string {
	for method, candidate := range pttMethodLabels {
		if candidate == label {
			return method
		}
	}
	return "none"
}

var audioSubsystemLabels = map[string]string{
	"alsa":      "ALSA",
	"pulse":     "PulseAudio",
	"wasapi":    "WASAPI",
	"dsound":    "DirectSound",
	"coreaudio": "CoreAudio",
	"oss":       "OSS",
	"aaudio":    "AAudio",
	"hl2":       "Hermes-Lite 2 (network)",
}

func audioSubsystemLabel(id string) string {
	if label, ok := audioSubsystemLabels[id]; ok {
		return label
	}
	return id
}

func audioSubsystemID(label string) string {
	for id, candidate := range audioSubsystemLabels {
		if candidate == label {
			return id
		}
	}
	return label
}

// Mirrors UI_SNR_UNKNOWN_DB in gui_interface/ui_status.h.
const snrUnknownDB = -99.9

type telemetryState struct {
	Bitrate int
	SNR     float64
	// SNR the far side reports for OUR signal.  PeerSNRValid is false until
	// a reading has actually arrived (issue #230).
	PeerSNR      float64
	PeerSNRValid bool
	// A carousel session reports no dB value: the rung the peer last said it
	// hears us on ("DATAC3"), shown while PeerSNRValid is false.
	PeerHearsMode      string
	Sync               bool
	Direction          string
	UserCallsign       string
	DestCallsign       string
	ClientTCPConnected bool
	BytesTransmitted   int64
	BytesReceived      int64
	TXGainDB           float64
	TXPeakDBFS         float64
	Waterfall          bool
	AudioOk            bool
	AudioError         string
	// The carrier offset the last frame decoded arrived at, and how long
	// ago; FreqOffsetValid is false until one has been measured.
	FreqOffsetValid bool
	FreqOffsetHz    float64
	FreqOffsetAgeMs int64
	// A Hermes-Lite 2's settings (-x hl2); HL2Valid is false on any other
	// audio system.
	HL2Valid    bool
	HL2FreqHz   int64
	HL2RxGainDB int
	HL2TxDrive  int
	HL2PA       bool
	// arq:answer_bw500, Settings > Connections; AnswerBW500Known is false
	// for an engine too old to report it.
	AnswerBW500      bool
	AnswerBW500Known bool
}

type uiBindings struct {
	statusLabel      *widget.Label
	wsStatusLabel    *widget.Label
	logBox           *widget.Entry
	captureSelect    *widget.Select
	playbackSelect   *widget.Select
	channelSelect    *widget.Select
	pttMethodSelect  *widget.Select
	radioSelect      *widget.Select
	devicePathEntry  *widget.Entry
	serialSpeedEntry *widget.Select
	pttLineSelect    *widget.Select
	pttInvertSelect  *widget.Select
	cm108GPIOSelect  *widget.Select
	gpioChipEntry    *widget.Entry
	gpioLineEntry    *widget.Entry
	gpioInvertCheck  *widget.Check
	txGainLabel      *widget.Label
	txGainSlider     *widget.Slider
	txPeakLabel      *widget.Label
	bitrateLabel     *widget.Label
	snrLabel         *widget.Label
	directionLabel   *widget.Label
	callsLabel       *widget.Label
	tcpLabel         *widget.Label
	bytesLabel       *widget.Label
	// canvas texts for compact telemetry display
	bitrateText       *canvas.Text
	snrText           *canvas.Text
	peerSnrText       *canvas.Text
	snrRowLabel       *canvas.Text
	peerSnrRowLabel   *canvas.Text
	directionText     *canvas.Text
	directionDot      *canvas.Circle
	userCallsText     *canvas.Text
	destCallsText     *canvas.Text
	waterfallSNRText  *canvas.Text
	waterfallSyncText *canvas.Text
	tcpText           *canvas.Text
	txBytesText       *canvas.Text
	rxBytesText       *canvas.Text
	freqOffsetText    *canvas.Text
	spectrumCanvas    *canvas.Raster
	waterfallCanvas   *canvas.Raster
	waterfallCard     *widget.Card
}

func parseStatusMessage(payload []byte) (telemetryState, error) {
	var raw map[string]any
	if err := json.Unmarshal(payload, &raw); err != nil {
		return telemetryState{}, err
	}
	if raw["type"] != "status" {
		return telemetryState{}, fmt.Errorf("unexpected message type %v", raw["type"])
	}

	status := telemetryState{}
	status.Bitrate = int(toFloat64(raw["bitrate"]))
	status.SNR = toFloat64(raw["snr"])
	// Default to the sentinel, not 0.0: a server that predates issue #230 sends
	// neither field, and 0.0 would render as a real "they hear us at 0 dB".
	status.PeerSNR = snrUnknownDB
	status.PeerSNRValid = false
	if v, ok := raw["peer_snr_valid"].(bool); ok && v {
		status.PeerSNRValid = true
		status.PeerSNR = toFloat64(raw["peer_snr"])
	}
	if v, ok := raw["peer_hears_mode"].(string); ok {
		status.PeerHearsMode = v
	}
	status.Sync = toBool(raw["sync"])
	status.Direction = strings.ToLower(fmt.Sprint(raw["direction"]))
	status.UserCallsign = fmt.Sprint(raw["user_callsign"])
	status.DestCallsign = fmt.Sprint(raw["dest_callsign"])
	status.ClientTCPConnected = toBool(raw["client_tcp_connected"])
	status.BytesTransmitted = int64(toFloat64(raw["bytes_transmitted"]))
	status.BytesReceived = int64(toFloat64(raw["bytes_received"]))
	status.TXGainDB = toFloat64(raw["tx_gain_db"])
	status.TXPeakDBFS = toFloat64(raw["tx_peak_dbfs"])
	status.Waterfall = toBool(raw["waterfall"])
	if v, present := raw["audio_ok"]; present {
		status.AudioOk = toBool(v)
	} else {
		// An older engine does not send the field; treat it as healthy rather
		// than nagging with a spurious "device error" popup.
		status.AudioOk = true
	}
	status.AudioError = toString(raw["audio_error"])
	// null until a frame has been decoded, absent from an older server.
	if v, ok := raw["freq_offset_hz"].(float64); ok {
		status.FreqOffsetValid = true
		status.FreqOffsetHz = v
		status.FreqOffsetAgeMs = int64(toFloat64(raw["freq_offset_age_ms"]))
	}
	if hl2, ok := raw["hl2"].(map[string]interface{}); ok {
		status.HL2Valid = true
		status.HL2FreqHz = int64(toFloat64(hl2["frequency_hz"]))
		status.HL2RxGainDB = int(toFloat64(hl2["rx_gain_db"]))
		status.HL2TxDrive = int(toFloat64(hl2["tx_drive"]))
		status.HL2PA = toBool(hl2["pa"])
	}
	if v, ok := raw["answer_bw500"]; ok {
		status.AnswerBW500 = toBool(v)
		status.AnswerBW500Known = true
	}
	return status, nil
}

// answerBW500Note explains Settings > Connections' box.
const answerBW500Note = "Unchecked, CALLs from 500 Hz stations are not answered, and a call of yours " +
	"at 2300 or 2750 Hz that is answered at 500 Hz ends. 2300 and 2750 Hz connections work as before. " +
	"A connection your host makes at BW500 still connects at 500 Hz. " +
	"Takes effect at once, and is saved in mercury.ini ([arq] answer_bw500)."

// answerBW500DialogState says whether Settings > Connections' box can be
// used, and if not, the note to show in place of answerBW500Note.  fresh: a
// status came from the engine now linked.  Until one has, an engine too old
// to report the setting cannot be told from one that has not reported yet.
func answerBW500DialogState(connected, fresh, known bool) (note string, usable bool) {
	switch {
	case !connected:
		return "Not connected to an engine. Connect first, or wait for the local engine to start.", false
	case !fresh:
		return "Waiting for the engine to report its settings. Close this and open it again in a moment.", false
	case !known:
		return "This engine does not report the setting: it is older than this window. " +
			"Set answer_bw500 in the [arq] section of its mercury.ini.", false
	}
	return answerBW500Note, true
}

// errNotConnected: a command had no engine to go to.
var errNotConnected = errors.New("not connected")

// answerBW500Unsaved: the engine takes "on" and "off" at once, so it refuses
// one only when it cannot write its mercury.ini.
const answerBW500Unsaved = "The 500 Hz setting is in use now, but could not be saved in mercury.ini: " +
	"it will be lost when Mercury restarts."

// answerBW500Failure is what to say when set_answer_bw500 fails, and whether
// the new setting is in use all the same.  local: the engine is in this
// process and answers at once; to a remote one, only the sending can fail
// here (its answer: commandReplyMessage).
func answerBW500Failure(local bool, err error) (msg string, inUse bool) {
	if local && !errors.Is(err, errNotConnected) {
		return answerBW500Unsaved, true
	}
	return fmt.Sprintf("The 500 Hz setting was not changed: %v", err), false
}

// freqOffsetStaleMs is how old an offset may be before it is shown dimmed: by
// then the far station may have retuned, or be another station.
const freqOffsetStaleMs = 120000

// freqOffsetDisplay renders the last frame's carrier offset, signed, dimmed
// once stale and "--" before any frame.
func freqOffsetDisplay(t telemetryState) (string, color.Color) {
	if !t.FreqOffsetValid {
		return "-- Hz", themeDim()
	}
	text := fmt.Sprintf("%+.1f Hz", t.FreqOffsetHz)
	if t.FreqOffsetAgeMs > freqOffsetStaleMs {
		return text, themeDim()
	}
	return text, themeForeground()
}

func parseSpectrumFrame(frame []byte) ([]float32, int, error) {
	const spectrumMagic = uint32(0x4D435259)
	if len(frame) < 8 {
		return nil, 0, fmt.Errorf("spectrum frame too short")
	}
	if binary.LittleEndian.Uint32(frame[0:4]) != spectrumMagic {
		return nil, 0, fmt.Errorf("invalid spectrum magic")
	}
	fftSize := int(binary.LittleEndian.Uint16(frame[4:6]))
	sampleRate := int(binary.LittleEndian.Uint16(frame[6:8]))
	if fftSize <= 0 || len(frame) < 8+fftSize*4 {
		return nil, 0, fmt.Errorf("spectrum frame payload too short")
	}
	values := make([]float32, fftSize)
	for i := 0; i < fftSize; i++ {
		bits := binary.LittleEndian.Uint32(frame[8+i*4:])
		values[i] = math.Float32frombits(bits)
	}
	return values, sampleRate, nil
}

func toFloat64(v any) float64 {
	switch value := v.(type) {
	case nil:
		return 0
	case float64:
		return value
	case float32:
		return float64(value)
	case json.Number:
		f, _ := value.Float64()
		return f
	case string:
		f, _ := strconv.ParseFloat(value, 64)
		return f
	default:
		return 0
	}
}

func toBool(v any) bool {
	switch value := v.(type) {
	case bool:
		return value
	case string:
		return strings.EqualFold(value, "true") || value == "1"
	case float64:
		return value != 0
	case int:
		return value != 0
	default:
		return false
	}
}

// toString renders a JSON value as a string, but unlike fmt.Sprint it maps a
// missing field (nil) to "" rather than "<nil>" — the caller wants an empty
// string when the field is absent, not a literal "<nil>" to show the operator.
func toString(v any) string {
	if v == nil {
		return ""
	}
	return fmt.Sprint(v)
}

// runOnUI runs fn on Fyne's main goroutine. Fyne v2.6+ requires all widget
// updates to happen there; fyne.Do queues fn when the event loop is running
// and runs it inline during setup/shutdown, so it is safe from any goroutine.
func runOnUI(fn func()) {
	fyne.Do(fn)
}

const (
	// Minimum heights for the two plots. Kept low deliberately: they are floors
	// that must fit an 800x480 panel, not the size the plots are drawn at --
	// the split below stretches them to fill a desktop window.
	spectrumMinHeight  = 60
	waterfallMinHeight = 90
	// Share of the window given to the controls above the plots. Roughly
	// matches the previous desktop proportions.
	waterfallSplitOffset = 0.60
)

const (
	windowWidthKey  = "window.width"
	windowHeightKey = "window.height"
	windowXKey      = "window.x"
	windowYKey      = "window.y"
	windowPosSetKey = "window.positionSaved"

	// Broadcast file receiving.  Persisted because a station that exists to
	// collect bulletins is configured once and then left alone: it must come
	// back up receiving into the same folder after a restart, with nobody
	// present to tick a box.
	broadcastRxDirPrefKey = "broadcastFile.rxDir"
	broadcastRxOnPrefKey  = "broadcastFile.receive"
	// macOS: the security-scoped bookmark of that folder, base64 (picker_macos.go)
	broadcastRxBookmarkPrefKey = "broadcastFile.rxDirBookmark"

	// defaultWindowWidth/Height match the previous hard-coded launch size and
	// are used until the operator has resized the window once.
	defaultWindowWidth  = 1280
	defaultWindowHeight = 780
)

// saveWindowGeometry records the current window size and position in the app
// preferences so the next launch can restore them.
func saveWindowGeometry(win fyne.Window, prefs fyne.Preferences) {
	if prefs == nil {
		return
	}
	size := win.Canvas().Size()
	if size.Width > 0 && size.Height > 0 {
		prefs.SetFloat(windowWidthKey, float64(size.Width))
		prefs.SetFloat(windowHeightKey, float64(size.Height))
	}
	if x, y, ok := windowPosition(win); ok {
		prefs.SetInt(windowXKey, x)
		prefs.SetInt(windowYKey, y)
		prefs.SetBool(windowPosSetKey, true)
	}
}

// restoreWindowGeometry applies a previously saved window size and position.
func restoreWindowGeometry(win fyne.Window, prefs fyne.Preferences) {
	if prefs == nil {
		return
	}
	width := prefs.FloatWithFallback(windowWidthKey, defaultWindowWidth)
	height := prefs.FloatWithFallback(windowHeightKey, defaultWindowHeight)
	if width <= 0 {
		width = defaultWindowWidth
	}
	if height <= 0 {
		height = defaultWindowHeight
	}
	win.Resize(fyne.NewSize(float32(width), float32(height)))

	if prefs.BoolWithFallback(windowPosSetKey, false) {
		if dw, ok := win.(desktop.Window); ok {
			dw.RequestPosition(prefs.Int(windowXKey), prefs.Int(windowYKey))
		}
	}
}

// windowPosition reads the native window position from the desktop driver's
// concrete window. Fyne's public Window interface exposes no position getter,
// so this reaches into the (pinned) driver struct via reflection.
func windowPosition(win fyne.Window) (int, int, bool) {
	v := reflect.ValueOf(win)
	if v.Kind() != reflect.Ptr {
		return 0, 0, false
	}
	v = v.Elem()
	if v.Kind() != reflect.Struct {
		return 0, 0, false
	}
	xField := v.FieldByName("xpos")
	yField := v.FieldByName("ypos")
	if !xField.IsValid() || !yField.IsValid() ||
		xField.Kind() != reflect.Int || yField.Kind() != reflect.Int {
		return 0, 0, false
	}
	return int(xField.Int()), int(yField.Int()), true
}

func main() {
	// Handle informational CLI actions (-h/-l/-z/-K/-Q/-V) before touching the
	// GUI, so `mercury-ui -h` prints to the terminal and exits like the daemon.
	if mercuryInfoCheck(os.Args, infoConfigPath()) {
		return
	}

	// Announce the version on the terminal, just like the standalone daemon.
	mercuryPrintVersion()

	// Use a stable application ID (matches the .desktop / Mercury.app appID) so
	// Fyne's preferences/storage have a unique identity instead of warning.
	myApp := app.NewWithID("org.rhizomatica.mercury")
	// On iOS and Android the working directory is read-only ("/" on a
	// device), and the engine keeps mercury.ini and its log there: work in
	// the app's own storage instead.
	if runtime.GOOS == "ios" || runtime.GOOS == "android" {
		if err := os.Chdir(myApp.Storage().RootURI().Path()); err != nil {
			fmt.Fprintf(os.Stderr, "cannot use the app's storage directory: %v\n", err)
		}
	}
	myWindow := myApp.NewWindow("Mercury Modem")
	restoreWindowGeometry(myWindow, myApp.Preferences())

	state := &appState{wsScheme: "ws", wsHost: "127.0.0.1", wsPort: "10000",
		waterfallPalette: myApp.Preferences().StringWithFallback("waterfallPalette", "blackblue")}
	bindings := &uiBindings{}

	statusLabel := widget.NewLabel("")
	bindings.statusLabel = statusLabel
	wsStatusLabel := widget.NewLabel("")
	bindings.wsStatusLabel = wsStatusLabel

	hostEntry := widget.NewEntry()
	hostEntry.SetText(state.wsHost)
	hostEntryBackground := canvas.NewRectangle(color.Transparent)
	hostEntryBackground.SetMinSize(fyne.NewSize(260, 34))
	hostEntryBox := container.NewMax(hostEntryBackground, hostEntry)

	portEntry := widget.NewEntry()
	portEntry.SetText(state.wsPort)
	portEntryBackground := canvas.NewRectangle(color.Transparent)
	portEntryBackground.SetMinSize(fyne.NewSize(110, 34))
	portEntryBox := container.NewMax(portEntryBackground, portEntry)

	schemeSelect := widget.NewSelect([]string{"ws", "wss"}, func(selected string) {
		state.wsScheme = selected
	})
	schemeSelect.SetSelected(state.wsScheme)
	schemeSelect.Resize(fyne.NewSize(90, 34))

	// Set once mercuryStart() has returned. Until then the embedded engine's
	// getters have no context to read (g_ui_ctx is still NULL), so a link
	// opened before that point comes up with empty device and radio lists and
	// never retries -- the pickers stay stuck on "(Select one)".
	var engineReady atomic.Bool

	// Declared here because the Engine selector below drives them, while they
	// are built further down with the rest of the UI.
	var (
		connectionButtonState  = "connect"
		connectButton          *widget.Button
		updateConnectionButton func()
		connectLink            func()
		disconnectLink         func(reason string)
	)

	// Where the engine runs. "Local" drives the engine inside this binary
	// through CGo and opens no socket at all; "Remote" reaches a Mercury on
	// another machine over the websocket, using the fields beside it. The
	// fields stay visible either way so it is obvious what Remote would use,
	// but they are only editable when they apply.
	setRemoteFieldsEnabled := func(enabled bool) {
		if enabled {
			hostEntry.Enable()
			portEntry.Enable()
			schemeSelect.Enable()
			return
		}
		hostEntry.Disable()
		portEntry.Disable()
		schemeSelect.Disable()
	}

	engineSelect := widget.NewSelect([]string{"Local", "Remote"}, func(selected string) {
		wasRemote := state.useRemote
		state.useRemote = selected == "Remote"
		setRemoteFieldsEnabled(state.useRemote)

		// SetSelected() fires this during construction, before the link
		// helpers further down exist — hence the nil checks.
		if state.useRemote {
			// Leaving Local: drop the in-process link, then wait for the
			// operator to dial the remote one.
			if !wasRemote && disconnectLink != nil {
				disconnectLink("Switched to a remote engine.")
			}
			connectionButtonState = "connect"
			if updateConnectionButton != nil {
				updateConnectionButton()
			}
			return
		}

		// Entering Local: the engine is right here, so attach to it rather
		// than making the operator press a button to reach their own modem.
		if wasRemote && disconnectLink != nil {
			disconnectLink("Switched to the local engine.")
		}
		if updateConnectionButton != nil {
			updateConnectionButton()
		}
		// At startup this fires before the engine has been started; the
		// goroutine that starts it connects afterwards. Connecting here too
		// would win the race and pin empty pickers for the whole session.
		if connectLink != nil && engineReady.Load() {
			connectLink()
		}
	})
	engineSelect.Resize(fyne.NewSize(110, 34))

	logBox := widget.NewMultiLineEntry()
	logBox.SetMinRowsVisible(8)
	logBox.SetText("--- Application Logs ---\n")
	bindings.logBox = logBox

	captureSelect := widget.NewSelect([]string{}, func(string) {})
	bindings.captureSelect = captureSelect
	playbackSelect := widget.NewSelect([]string{}, func(string) {})
	bindings.playbackSelect = playbackSelect
	channelSelect := widget.NewSelect([]string{"left", "right", "stereo"}, func(string) {})
	channelSelect.SetSelected("left")
	bindings.channelSelect = channelSelect
	pttMethodSelect := widget.NewSelect(pttMethodOptions(), func(string) {})
	pttMethodSelect.SetSelected(pttMethodLabel("none"))
	bindings.pttMethodSelect = pttMethodSelect
	radioSelect := widget.NewSelect([]string{}, func(string) {})
	bindings.radioSelect = radioSelect
	devicePathEntry := widget.NewEntry()
	devicePathEntry.SetPlaceHolder("/dev/ttyUSB0 or 127.0.0.1:4532")
	bindings.devicePathEntry = devicePathEntry
	serialSpeedEntry := widget.NewSelect([]string{"Auto", "4800", "9600", "19200", "38400", "115200"}, func(string) {})
	serialSpeedEntry.SetSelected("Auto")
	bindings.serialSpeedEntry = serialSpeedEntry
	pttLineSelect := widget.NewSelect([]string{"rts", "dtr", "both"}, func(string) {})
	pttLineSelect.SetSelected("rts")
	bindings.pttLineSelect = pttLineSelect
	pttInvertSelect := widget.NewSelect([]string{"none", "rts", "dtr", "both"}, func(string) {})
	pttInvertSelect.SetSelected("none")
	bindings.pttInvertSelect = pttInvertSelect
	cm108GPIOSelect := widget.NewSelect([]string{"1", "2", "3", "4"}, func(string) {})
	cm108GPIOSelect.SetSelected("3")
	bindings.cm108GPIOSelect = cm108GPIOSelect
	gpioChipEntry := widget.NewEntry()
	gpioChipEntry.SetText("/dev/gpiochip0")
	bindings.gpioChipEntry = gpioChipEntry
	gpioLineEntry := widget.NewEntry()
	gpioLineEntry.SetText("17")
	bindings.gpioLineEntry = gpioLineEntry
	bindings.gpioInvertCheck = widget.NewCheck("Active low", nil)

	txGainSlider := widget.NewSlider(-20.0, 20.0)
	txGainSlider.Step = 0.5
	txGainSlider.SetValue(0)
	// Until the engine has said what gain it runs at (txGainControl), a move
	// would send a value measured from 0 dB, not from the engine's.
	txGainSlider.Disable()
	bindings.txGainSlider = txGainSlider
	txGain := newTxGainControl()
	txGainLabel := widget.NewLabel("TX gain: --")
	bindings.txGainLabel = txGainLabel
	txPeakLabel := widget.NewLabel("TX peak: --")
	bindings.txPeakLabel = txPeakLabel

	bitrateLabel := widget.NewLabel("Bitrate: --")
	bindings.bitrateLabel = bitrateLabel
	snrLabel := widget.NewLabel("SNR: --")
	bindings.snrLabel = snrLabel
	directionLabel := widget.NewLabel("Direction: --")
	bindings.directionLabel = directionLabel
	callsLabel := widget.NewLabel("Calls: --")
	bindings.callsLabel = callsLabel
	tcpLabel := widget.NewLabel("TCP: --")
	bindings.tcpLabel = tcpLabel
	bytesLabel := widget.NewLabel("Bytes: --")
	bindings.bytesLabel = bytesLabel

	// create compact telemetry canvas texts (smaller font sizes)
	bitrateText := canvas.NewText("0", themeForeground())
	bitrateText.TextSize = 14
	bitrateText.TextStyle = fyne.TextStyle{Bold: true}
	bindings.bitrateText = bitrateText

	snrText := canvas.NewText("-- dB", themeForeground())
	snrText.TextSize = 14
	bindings.snrText = snrText

	// What the far side reports hearing from us.  This is the number that
	// tells an operator whether their TX audio level is right: lower the
	// drive and watch it go UP if the rig was over-driven (issue #230).
	peerSnrText := canvas.NewText("-- dB", themeDim())
	peerSnrText.TextSize = 14
	bindings.peerSnrText = peerSnrText

	// SNR row in the Telemetry card, shown only when the waterfall (which
	// carries its own SNR overlay) is disabled.
	snrRowLabel := canvas.NewText("SNR", themeDim())
	bindings.snrRowLabel = snrRowLabel

	peerSnrRowLabel := canvas.NewText("SNR (them)", themeDim())
	bindings.peerSnrRowLabel = peerSnrRowLabel

	directionText := canvas.NewText("--", themeForeground())
	directionText.TextSize = 20
	bindings.directionText = directionText

	directionDot := canvas.NewCircle(themeForeground())
	bindings.directionDot = directionDot

	userCallsText := canvas.NewText("", themeForeground())
	userCallsText.TextSize = 13
	bindings.userCallsText = userCallsText

	destCallsText := canvas.NewText("", themeForeground())
	destCallsText.TextSize = 13
	bindings.destCallsText = destCallsText

	waterfallSNRText := canvas.NewText("SNR: -- dB", color.NRGBA{R: 0xEE, G: 0xEE, B: 0xEE, A: 0xFF})
	waterfallSNRText.TextSize = 14
	waterfallSNRText.TextStyle = fyne.TextStyle{Bold: true}
	bindings.waterfallSNRText = waterfallSNRText

	waterfallSyncText := canvas.NewText("", color.NRGBA{R: 0x66, G: 0xFF, B: 0x66, A: 0xFF})
	waterfallSyncText.TextSize = 14
	waterfallSyncText.TextStyle = fyne.TextStyle{Bold: true}
	bindings.waterfallSyncText = waterfallSyncText

	tcpText := canvas.NewText("--", theme.Color(theme.ColorNameError))
	tcpText.TextSize = 13
	bindings.tcpText = tcpText

	txBytesText := canvas.NewText("0", themeForeground())
	txBytesText.TextSize = 13
	bindings.txBytesText = txBytesText

	rxBytesText := canvas.NewText("0", themeForeground())
	rxBytesText.TextSize = 13
	bindings.rxBytesText = rxBytesText

	// How far off frequency the far station arrives -- its dial, or a sound
	// card clock that is off, which no other display shows.
	freqOffsetText := canvas.NewText("-- Hz", themeDim())
	freqOffsetText.TextSize = 13
	bindings.freqOffsetText = freqOffsetText

	spectrumCanvas := canvas.NewRaster(func(w, h int) image.Image {
		img := image.NewNRGBA(image.Rect(0, 0, w, h))
		drawSpectrumImage(img, w, h, state)
		return img
	})
	bindings.spectrumCanvas = spectrumCanvas
	waterfallCanvas := canvas.NewRaster(func(w, h int) image.Image {
		img := image.NewNRGBA(image.Rect(0, 0, w, h))
		drawWaterfallImage(img, w, h, state)
		return img
	})
	bindings.waterfallCanvas = waterfallCanvas

	// Floor, not the display size: the split below hands the waterfall a share
	// of whatever the window has, so it is large on a desktop without this
	// number claiming space. It has to stay small enough that a 800x480 panel
	// (a Pi with the official display) still has room for the controls --
	// at 180 the spectrum card's minimum alone swallowed the whole window and
	// the pickers, radio fields and telemetry vanished entirely.
	waterfallHeight := waterfallMinHeight
	waterfallBackground := canvas.NewRectangle(color.Transparent)
	waterfallBackground.SetMinSize(fyne.NewSize(0, float32(waterfallHeight)))
	waterfallCanvasBox := container.NewMax(waterfallBackground, waterfallCanvas)

	spectrumBackground := canvas.NewRectangle(color.Transparent)
	spectrumBackground.SetMinSize(fyne.NewSize(0, spectrumMinHeight))
	spectrumCanvasBox := container.NewMax(spectrumBackground, spectrumCanvas)

	// Minimums only; the split decides how much each actually gets.
	spectrumCanvas.SetMinSize(fyne.NewSize(0, spectrumMinHeight))
	waterfallCanvas.SetMinSize(fyne.NewSize(0, float32(waterfallHeight)))

	// open UI log file for appending; if it fails, uiLog will be nil and logs go only to the UI
	var uiLog *os.File

	appendLog := func(msg string) {
		// write only to file by default; UI log widget removed from layout
		if bindings.logBox != nil {
			runOnUI(func() {
				bindings.logBox.SetText(bindings.logBox.Text + msg)
			})
		}
		if uiLog != nil {
			ts := time.Now().Format("2006-01-02 15:04:05.000 ")
			_, _ = uiLog.WriteString(formatTimestampedLog(ts, msg))
		}
	}

	// A remote engine's answer to a command (CommandReplyEvent).  A refusal is
	// logged; for set_tcp_ports, whose dialog cannot wait for it, the answer
	// is also shown.
	handleCommandReply := func(e CommandReplyEvent) {
		text, popup := commandReplyMessage(e)
		if text == "" {
			return
		}
		appendLog(text + "\n")
		if !popup {
			return
		}
		runOnUI(func() {
			if e.OK {
				dialog.ShowInformation("TCP Ports", text, myWindow)
			} else {
				dialog.ShowError(errors.New(text), myWindow)
			}
		})
	}

	logDir := getLogDir()
	if err := os.MkdirAll(logDir, 0755); err != nil {
		appendLog(fmt.Sprintf("Failed to create logs directory %s: %v\n", logDir, err))
	}
	uiLogPath := filepath.Join(logDir, "ui.log")
	if f, err := os.OpenFile(uiLogPath, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0644); err != nil {
		appendLog(fmt.Sprintf("Failed to open log file %s: %v\n", uiLogPath, err))
	} else {
		uiLog = f
	}

	setWSStatus := func(text string) {}

	refreshSelect := func(selectWidget *widget.Select, items []optionItem, selectedID string, prependDefault bool) {
		runOnUI(func() {
			labels := make([]string, 0, len(items)+1)
			if prependDefault {
				labels = append(labels, "default")
			}
			for _, item := range items {
				labels = append(labels, item.Name)
			}
			selectWidget.Options = labels
			selectWidget.Refresh()
			if selectedID != "" {
				for _, item := range items {
					if item.ID == selectedID {
						selectWidget.SetSelected(item.Name)
						return
					}
				}
				if prependDefault && selectedID == "default" {
					selectWidget.SetSelected("default")
					return
				}
			}
			if len(labels) > 0 {
				selectWidget.SetSelected(labels[0])
			}
		})
	}

	selectedID := func(selectWidget *widget.Select, items []optionItem) string {
		if selectWidget.Selected == "" {
			return ""
		}
		for _, item := range items {
			if item.Name == selectWidget.Selected {
				return item.ID
			}
		}
		return selectWidget.Selected
	}

	refreshTelemetry := func() {
		runOnUI(func() {
			// Snapshot once, under the lock, then render from the copy: this
			// closure runs on the GL thread while the link goroutine is still
			// publishing new status.
			state.mu.Lock()
			telemetry := state.telemetry
			state.mu.Unlock()

			// update compact telemetry texts
			if bindings.bitrateText != nil {
				bindings.bitrateText.Text = fmt.Sprintf("%d", telemetry.Bitrate)
				bindings.bitrateText.Color = themeForeground()
				bindings.bitrateText.Refresh()
			}
			if bindings.snrText != nil {
				bindings.snrText.Text = fmt.Sprintf("%.1f dB", telemetry.SNR)
				// "--" until they have reported: a literal 0.0 would read as
				// "they hear us at zero", which is the opposite of the truth.
				if telemetry.PeerSNRValid {
					bindings.peerSnrText.Text = fmt.Sprintf("%.1f dB", telemetry.PeerSNR)
					bindings.peerSnrText.Color = themeForeground()
				} else if telemetry.PeerHearsMode != "" {
					bindings.peerSnrText.Text = "hears " + telemetry.PeerHearsMode
					bindings.peerSnrText.Color = themeForeground()
				} else {
					bindings.peerSnrText.Text = "-- dB"
					bindings.peerSnrText.Color = themeDim()
				}
				bindings.peerSnrText.Refresh()
				bindings.snrText.Color = themeForeground()
				bindings.snrText.Refresh()
			}
			if bindings.directionText != nil {
				bindings.directionText.Text = strings.ToUpper(telemetry.Direction)
				txRed := theme.Color(theme.ColorNameError)
				rxGreen := theme.Color(theme.ColorNameSuccess)
				switch strings.ToUpper(telemetry.Direction) {
				case "TX":
					bindings.directionText.Color = txRed
					if bindings.directionDot != nil {
						bindings.directionDot.FillColor = txRed
						bindings.directionDot.Show()
					}
				case "RX":
					bindings.directionText.Color = rxGreen
					if bindings.directionDot != nil {
						bindings.directionDot.FillColor = rxGreen
						bindings.directionDot.Show()
					}
				default:
					bindings.directionText.Color = themeForeground()
					if bindings.directionDot != nil {
						bindings.directionDot.Hide()
					}
				}
				bindings.directionText.Refresh()
			}
			if bindings.userCallsText != nil {
				bindings.userCallsText.Text = telemetry.UserCallsign
				bindings.userCallsText.Color = themeForeground()
				bindings.userCallsText.Refresh()
			}
			if bindings.destCallsText != nil {
				bindings.destCallsText.Text = telemetry.DestCallsign
				bindings.destCallsText.Color = themeForeground()
				bindings.destCallsText.Refresh()
			}
			if bindings.waterfallSNRText != nil {
				peer := "--"
				if telemetry.PeerSNRValid {
					peer = fmt.Sprintf("%.1f dB", telemetry.PeerSNR)
				}
				bindings.waterfallSNRText.Text = fmt.Sprintf("SNR: %.1f dB  them: %s", telemetry.SNR, peer)
				bindings.waterfallSNRText.Color = waterfallSNRColor(telemetry.SNR)
				bindings.waterfallSNRText.Refresh()
			}
			if bindings.waterfallSyncText != nil {
				if telemetry.Sync {
					bindings.waterfallSyncText.Text = "SYNC"
					bindings.waterfallSyncText.Color = color.NRGBA{R: 0x66, G: 0xFF, B: 0x66, A: 0xFF}
				} else {
					bindings.waterfallSyncText.Text = ""
				}
				bindings.waterfallSyncText.Refresh()
			}
			if bindings.tcpText != nil {
				if telemetry.ClientTCPConnected {
					bindings.tcpText.Text = "On"
					bindings.tcpText.Color = theme.Color(theme.ColorNameSuccess)
				} else if engineTNCHeld() {
					// The chat window holds the TNC in-process, not over TCP.
					bindings.tcpText.Text = "In app"
					bindings.tcpText.Color = theme.Color(theme.ColorNameSuccess)
				} else {
					bindings.tcpText.Text = "Off"
					bindings.tcpText.Color = theme.Color(theme.ColorNameError)
				}
				bindings.tcpText.Refresh()
			}
			if bindings.txBytesText != nil {
				bindings.txBytesText.Text = fmt.Sprintf("%d", telemetry.BytesTransmitted)
				bindings.txBytesText.Color = themeForeground()
				bindings.txBytesText.Refresh()
			}
			if bindings.rxBytesText != nil {
				bindings.rxBytesText.Text = fmt.Sprintf("%d", telemetry.BytesReceived)
				bindings.rxBytesText.Color = themeForeground()
				bindings.rxBytesText.Refresh()
			}
			if bindings.freqOffsetText != nil {
				bindings.freqOffsetText.Text, bindings.freqOffsetText.Color = freqOffsetDisplay(telemetry)
				bindings.freqOffsetText.Refresh()
			}
			// The slider and its label follow the engine's gain, except
			// while the user is moving the slider (txGainControl).
			if txGain.engineGain(bindings.txGainSlider.Value, telemetry.TXGainDB) {
				txGain.setSlider(bindings.txGainSlider.SetValue, telemetry.TXGainDB)
				bindings.txGainSlider.Enable()
			}
			if !txGain.userActive() {
				bindings.txGainLabel.SetText(fmt.Sprintf("TX gain: %.1f dB", telemetry.TXGainDB))
			}
			bindings.txPeakLabel.SetText(fmt.Sprintf("TX peak: %.1f dBFS", telemetry.TXPeakDBFS))
			if bindings.waterfallCard != nil {
				if telemetry.Waterfall {
					bindings.waterfallCard.Show()
				} else {
					bindings.waterfallCard.Hide()
				}
			}
			// The waterfall carries its own SNR overlay, so the Telemetry SNR row
			// is only shown when the waterfall is disabled (and thus hidden).
			if bindings.snrRowLabel != nil && bindings.snrText != nil {
				if telemetry.Waterfall {
					bindings.snrRowLabel.Hide()
					bindings.snrText.Hide()
					bindings.peerSnrRowLabel.Hide()
					bindings.peerSnrText.Hide()
				} else {
					bindings.snrRowLabel.Show()
					bindings.snrText.Show()
					bindings.peerSnrRowLabel.Show()
					bindings.peerSnrText.Show()
				}
			}
		})
	}

	refreshSpectrum := func() {
		runOnUI(func() {
			bindings.spectrumCanvas.Refresh()
			bindings.waterfallCanvas.Refresh()
		})
	}

	// Audio health popup state. applyStatus runs on the single link goroutine,
	// so plain captured booleans are safe here; they track the previous status
	// so the dialog fires once per failure, not on every 500 ms poll.
	var prevAudioOk bool
	var seenStatus bool

	applyStatus := func(status telemetryState) {
		// Under the lock: the link goroutine writes this while the GL thread
		// reads it in refreshTelemetry(). telemetryState holds strings, so an
		// unsynchronised write can hand the reader a torn string header and
		// segfault the app -- the race detector flags every field of it.
		state.mu.Lock()
		state.telemetry = status
		state.telemetryFresh = true
		haveSpectrum := len(state.spectrumValues) > 0
		state.mu.Unlock()
		refreshTelemetry()
		if haveSpectrum {
			refreshSpectrum()
		}

		// A device that fails to open, or negotiates a rate the modem cannot
		// use, otherwise leaves the UI showing a healthy station that hears
		// nothing -- so surface it as a dialog on the transition to failure.
		if !status.AudioOk && (!seenStatus || prevAudioOk) {
			msg := formatAudioError(status.AudioError)
			runOnUI(func() {
				dialog.ShowInformation("Audio Device Error", msg, myWindow)
			})
		}
		prevAudioOk = status.AudioOk
		seenStatus = true
	}

	updateConnectionButton = func() {
		if connectButton == nil {
			return
		}
		// In Local mode there is nothing to dial: the engine is already
		// running inside this process, started before the window opened, and
		// "Disconnect" would only blind the UI while the modem carried on
		// transmitting. The button belongs to the remote session.
		if !state.useRemote {
			connectButton.Hide()
			return
		}
		connectButton.Show()
		switch connectionButtonState {
		case "connecting":
			connectButton.SetText("Connecting")
		case "disconnect":
			connectButton.SetText("Disconnect")
		default:
			connectButton.SetText("Connect")
		}
	}

	disconnectLink = func(reason string) {
		// Grab the connection handles under the lock, clear the shared state,
		// then Close()/cancel() outside the lock (no network calls held).
		state.mu.Lock()
		link := state.link
		cancel := state.wsCancel
		state.link = nil
		state.wsCancel = nil
		state.wsConnected = false
		state.telemetryFresh = false
		state.mu.Unlock()
		if link != nil {
			link.Close()
		}
		if cancel != nil {
			cancel()
		}
		runOnUI(func() {
			connectionButtonState = "connect"
			updateConnectionButton()
		})
		setWSStatus("Engine: disconnected")
		if reason != "" {
			appendLog(reason + "\n")
		}
	}

	connectLink = func() {
		state.mu.Lock()
		if state.wsConnected && state.link != nil {
			state.mu.Unlock()
			appendLog("Engine already connected.\n")
			return
		}
		oldCancel := state.wsCancel
		oldLink := state.link
		state.link = nil
		state.wsContext, state.wsCancel = context.WithCancel(context.Background())
		state.mu.Unlock()
		if oldCancel != nil {
			oldCancel()
		}
		if oldLink != nil {
			oldLink.Close()
		}
		state.wsHost = hostEntry.Text
		state.wsPort = portEntry.Text
		runOnUI(func() {
			hostEntry.SetText(state.wsHost)
			portEntry.SetText(state.wsPort)
		})
		setWSStatus("Engine: connecting")
		appendLog(fmt.Sprintf("Connecting to WebSocket at %s://%s:%s/websocket...\n", state.wsScheme, state.wsHost, state.wsPort))

		go func() {
			// Pick the transport: the engine linked into this binary when we
			// have one and no remote host was given, otherwise the websocket.
			// Everything below this point is transport-agnostic — see link.go.
			link, err := openLink(state.useRemote, state.wsHost, state.wsPort, state.wsScheme)
			if err != nil {
				runOnUI(func() {
					connectionButtonState = "connect"
					updateConnectionButton()
				})
				setWSStatus("Engine: disconnected")
				appendLog(fmt.Sprintf("Link failed: %v\n", err))
				return
			}

			state.mu.Lock()
			state.link = link
			state.wsConnected = true
			state.telemetryFresh = false
			ctx := state.wsContext
			state.mu.Unlock()

			events, err := link.Start(ctx)
			if err != nil {
				link.Close()
				state.mu.Lock()
				state.link = nil
				state.wsConnected = false
				state.telemetryFresh = false
				state.mu.Unlock()
				runOnUI(func() {
					connectionButtonState = "connect"
					updateConnectionButton()
				})
				setWSStatus("Engine: disconnected")
				appendLog(fmt.Sprintf("Link failed: %v\n", err))
				return
			}

			runOnUI(func() {
				connectionButtonState = "disconnect"
				updateConnectionButton()
			})
			setWSStatus("Engine: " + link.Name())
			appendLog("Connected to " + link.Name() + "\n")

			for ev := range events {
				switch e := ev.(type) {
				case StatusEvent:
					applyStatus(e.Status)

				case SpectrumEvent:
					// Keep a copy: the waterfall holds rows well past this frame.
					row := make([]float32, len(e.Bins))
					copy(row, e.Bins)
					const maxWaterfallRows = 800
					state.mu.Lock()
					state.spectrumValues = e.Bins
					state.spectrumRate = e.SampleRate
					state.waterfallRows = append(state.waterfallRows, row)
					if len(state.waterfallRows) > maxWaterfallRows {
						state.waterfallRows = state.waterfallRows[len(state.waterfallRows)-maxWaterfallRows:]
					}
					state.mu.Unlock()
					refreshSpectrum()

				case DeviceListEvent:
					switch e.Kind {
					case DeviceCapture:
						e.Items = withMissingSelected(e.Items, e.Selected)
						state.captureItems = e.Items
						state.captureSelected = e.Selected
						refreshSelect(bindings.captureSelect, e.Items, e.Selected, true)
					case DevicePlayback:
						e.Items = withMissingSelected(e.Items, e.Selected)
						state.playbackItems = e.Items
						state.playbackSelected = e.Selected
						refreshSelect(bindings.playbackSelect, e.Items, e.Selected, true)
					case DeviceInputChannel:
						refreshSelect(bindings.channelSelect, e.Items, e.Selected, false)
					}

				case RadioListEvent:
					state.radioItems = e.Items
					state.radioSelected = e.Selected
					state.radioDevicePath = e.DevicePath
					state.radioSerialSpeed = e.SerialSpeed
					state.pttMethod = e.PTTMethod
					state.pttLine = e.PTTLine
					state.pttInvert = e.PTTInvert
					state.cm108GPIO = e.CM108GPIO
					runOnUI(func() {
						bindings.pttMethodSelect.SetSelected(pttMethodLabel(e.PTTMethod))
						if e.DevicePath != "" {
							bindings.devicePathEntry.SetText(e.DevicePath)
						}
						if e.SerialSpeed != "" {
							bindings.serialSpeedEntry.SetSelected(e.SerialSpeed)
						}
						bindings.pttLineSelect.SetSelected(e.PTTLine)
						bindings.pttInvertSelect.SetSelected(e.PTTInvert)
						bindings.cm108GPIOSelect.SetSelected(e.CM108GPIO)
						if e.GPIOChip != "" {
							bindings.gpioChipEntry.SetText(e.GPIOChip)
						}
						if e.GPIOLine != "" {
							bindings.gpioLineEntry.SetText(e.GPIOLine)
						}
						bindings.gpioInvertCheck.SetChecked(e.GPIOInvert == "true")
					})
					refreshSelect(bindings.radioSelect, e.Items, e.Selected, false)

				case LinkStateEvent:
					if !e.Up {
						disconnectLink(e.Detail)
						return
					}
					appendLog(e.Detail + "\n")

				case LogEvent:
					appendLog(e.Text)

				case CommandReplyEvent:
					handleCommandReply(e)

				case HistoryEvent:
					state.mu.Lock()
					state.history = e.Messages
					state.mu.Unlock()
				}
			}

			disconnectLink("Link closed.")
		}()
	}

	// One command path for both transports: in-process call or websocket
	// frame, decided by whichever Link is open.
	sendWSCommand := func(command string, value string, value2 string, value3 string, value4 string,
		value5 string, value6 string, value7 string) error {
		state.mu.RLock()
		link := state.link
		connected := state.wsConnected
		state.mu.RUnlock()
		if link == nil || !connected {
			return errNotConnected
		}
		return link.Send(Command{Name: command, Value: value, Value2: value2, Value3: value3,
			Value4: value4, Value5: value5, Value6: value6, Value7: value7})
	}

	connectButton = widget.NewButton("Connect", func() {
		switch connectionButtonState {
		case "connecting":
			return
		case "disconnect":
			disconnectLink("Disconnect requested by user.")
			connectionButtonState = "connect"
			updateConnectionButton()
		default:
			state.mu.RLock()
			alreadyConnected := state.wsConnected && state.link != nil
			state.mu.RUnlock()
			if alreadyConnected {
				connectionButtonState = "disconnect"
				updateConnectionButton()
				return
			}
			connectionButtonState = "connecting"
			updateConnectionButton()
			connectLink()
		}
	})

	// While the user drags, the label follows their finger.  The value goes
	// to the engine once, when they let go: OnChanged fires on every 0.5 dB
	// step, and the engine rewrites mercury.ini on each set_tx_gain.
	txGainSlider.OnChanged = func(value float64) {
		if !txGain.userGesture() {
			return // the engine's own value, set by refreshTelemetry
		}
		bindings.txGainLabel.SetText(fmt.Sprintf("TX gain: %.1f dB", value))
	}
	txGainSlider.OnChangeEnded = func(value float64) {
		if !txGain.userGesture() {
			return // SetValue from refreshTelemetry fires OnChangeEnded too
		}
		if err := sendWSCommand("set_tx_gain", fmt.Sprintf("%.2f", value), "", "", "", "", "", ""); err != nil {
			appendLog(fmt.Sprintf("Failed to send TX gain: %v\n", err))
		}
	}

	// Give the embedded client a live view of the engine, so its interlock can
	// see whether some other client already holds the TNC ports.
	currentTelemetry = func() telemetryState {
		state.mu.RLock()
		defer state.mu.RUnlock()
		return state.telemetry
	}

	mercuryClientButton := widget.NewButton("Launch Mercury Client", func() {
		state.mu.RLock()
		tel := state.telemetry
		history := state.history
		link := state.link
		useRemote := state.useRemote
		wsHost := state.wsHost
		state.mu.RUnlock()
		arqPort, broadcastPort := 8300, 8100
		if engLink, ok := link.(*engineLink); ok {
			arqPort, broadcastPort = engLink.TCPPorts()
		}
		// The TNC ports live where the engine lives: on this machine in
		// Local mode, but on the remote host in Remote mode.  Default the
		// client to that host so the operator does not retype the IP every
		// time they switch to a remote engine.
		tcpHost := "127.0.0.1"
		if useRemote {
			tcpHost = wsHost
		}
		// The chat window's "My callsign" is saved back to the engine config
		// so it is remembered on the next start (issue #381).  It goes through
		// the same command path as every other setting, so it reaches whichever
		// engine this UI is attached to (local or remote).
		persistCallsign := func(callsign string) {
			if err := sendWSCommand("set_callsign", callsign, "", "", "", "", "", ""); err != nil {
				appendLog(fmt.Sprintf("Failed to persist callsign: %v\n", err))
			}
		}
		localEngine := func() (bool, int, int) {
			state.mu.RLock()
			link, remote := state.link, state.useRemote
			state.mu.RUnlock()
			if eng, ok := link.(*engineLink); ok && !remote {
				a, b := eng.TCPPorts()
				return true, a, b
			}
			return false, 0, 0
		}
		openMercuryClientWindow(myApp, tel, arqPort, broadcastPort, history, tcpHost, localEngine, persistCallsign)
	})

	topBar := container.NewHBox(
		layout.NewSpacer(),
		mercuryClientButton,
	)

	txCard := widget.NewCard("", "", container.NewVBox(
		container.NewHBox(
			bindings.txGainLabel,
			layout.NewSpacer(),
			bindings.txPeakLabel,
		),
		txGainSlider,
	))

	// compact telemetry layout matching screenshot: left labels small, right values small-bold
	txrxLabel := canvas.NewText("TX/RX", themeDim())
	txrxLabel.TextSize = directionText.TextSize
	telemetryGrid := container.NewVBox(
		compactTelemetryRow(txrxLabel, container.NewHBox(
			container.NewVBox(layout.NewSpacer(), container.NewGridWrap(fyne.NewSize(directionText.TextSize, directionText.TextSize), bindings.directionDot), layout.NewSpacer()),
			bindings.directionText,
		)),
		compactTelemetryRow(canvas.NewText("Bitrate", themeDim()), bindings.bitrateText),
		compactTelemetryRow(bindings.snrRowLabel, bindings.snrText),
		compactTelemetryRow(bindings.peerSnrRowLabel, bindings.peerSnrText),
		compactTelemetryRow(canvas.NewText("My callsign", themeDim()), bindings.userCallsText),
		compactTelemetryRow(canvas.NewText("Target callsign", themeDim()), bindings.destCallsText),
		compactTelemetryRow(canvas.NewText("Client connected", themeDim()), bindings.tcpText),
		compactTelemetryRow(canvas.NewText("Bytes transmitted", themeDim()), bindings.txBytesText),
		compactTelemetryRow(canvas.NewText("Bytes received", themeDim()), bindings.rxBytesText),
		compactTelemetryRow(canvas.NewText("Freq offset", themeDim()), bindings.freqOffsetText),
	)
	telemetryCard := widget.NewCard("Telemetry", "", telemetryGrid)

	waterfallTop := container.NewMax(
		canvas.NewRectangle(color.NRGBA{R: 0x00, G: 0x00, B: 0x00, A: 0xA0}),
		container.NewHBox(
			bindings.waterfallSNRText,
			layout.NewSpacer(),
			bindings.waterfallSyncText,
		),
	)
	waterfallBottom := container.NewGridWithColumns(7,
		func() fyne.CanvasObject {
			t := canvas.NewText("0", themeDim())
			t.TextSize = 8
			return t
		}(),
		func() fyne.CanvasObject {
			t := canvas.NewText("500", themeDim())
			t.TextSize = 8
			return t
		}(),
		func() fyne.CanvasObject {
			t := canvas.NewText("1000", themeDim())
			t.TextSize = 8
			return t
		}(),
		func() fyne.CanvasObject {
			t := canvas.NewText("1500", themeDim())
			t.TextSize = 8
			return t
		}(),
		func() fyne.CanvasObject {
			t := canvas.NewText("2000", themeDim())
			t.TextSize = 8
			return t
		}(),
		func() fyne.CanvasObject {
			t := canvas.NewText("2500", themeDim())
			t.TextSize = 8
			return t
		}(),
		func() fyne.CanvasObject {
			t := canvas.NewText("3000", themeDim())
			t.TextSize = 8
			return t
		}(),
	)
	waterfallContent := container.NewBorder(
		waterfallTop,
		waterfallBottom,
		nil,
		nil,
		waterfallCanvasBox,
	)
	spectrumCard := widget.NewCard("", "", container.NewBorder(
		spectrumCanvasBox,
		nil,
		nil,
		nil,
		waterfallContent,
	))
	bindings.waterfallCard = spectrumCard

	topPanel := container.New(halfWidthColumn{}, txCard, telemetryCard)
	// A split, not a border: with the spectrum as a border's bottom edge it was
	// handed its full minimum height before anything else, so on a short screen
	// it took the lot and the controls above it collapsed to a sliver. A split
	// gives each side a proportion of the window and lets the operator drag the
	// divider, which is the only way a 480px-tall panel can show both.
	content := container.NewVSplit(container.NewVScroll(topPanel), spectrumCard)
	content.SetOffset(waterfallSplitOffset)

	mainLayout := container.NewBorder(topBar, nil, nil, nil, content)
	myWindow.SetContent(mainLayout)

	showSoundcardDialog := func() {
		// Re-read the device lists: they are otherwise read only at connect
		// and after Apply, so a sound card plugged in after start (issue
		// #556) was missing until a restart.  An older remote engine does
		// not know the command; the dialog still opens with what it has.
		_ = sendWSCommand("refresh_devices", "", "", "", "", "", "", "")

		currentSubsystem, subsystemOptions := func() (string, []string) {
			state.mu.RLock()
			link := state.link
			state.mu.RUnlock()
			if link != nil {
				return link.AudioSubsystems()
			}
			return "", nil
		}()

		var subsystemSelect *widget.Select
		if len(subsystemOptions) > 1 {
			labels := make([]string, 0, len(subsystemOptions))
			for _, opt := range subsystemOptions {
				labels = append(labels, audioSubsystemLabel(opt))
			}
			subsystemSelect = widget.NewSelect(labels, nil)
			subsystemSelect.SetSelected(audioSubsystemLabel(currentSubsystem))
		}

		applyBtn := widget.NewButton("Apply", func() {
			captureID := selectedID(bindings.captureSelect, state.captureItems)
			playbackID := selectedID(bindings.playbackSelect, state.playbackItems)
			channel := bindings.channelSelect.Selected
			subsystemID := ""
			if subsystemSelect != nil && subsystemSelect.Selected != "" {
				subsystemID = audioSubsystemID(subsystemSelect.Selected)
			}
			// Device ids are subsystem-specific, so a subsystem switch drops
			// the old selection and lets the new subsystem pick its default.
			subsystemChanged := subsystemID != "" && subsystemID != currentSubsystem
			if subsystemChanged {
				captureID = ""
				playbackID = ""
			}
			if captureID == "" && !subsystemChanged {
				captureID = "default"
			}
			if playbackID == "" && !subsystemChanged {
				playbackID = "default"
			}
			if channel == "" {
				channel = "left"
			}
			if err := sendWSCommand("set_audio_config", captureID, playbackID, channel, subsystemID, "", "", ""); err != nil {
				appendLog(fmt.Sprintf("Failed to send audio config: %v\n", err))
			} else {
				appendLog(fmt.Sprintf("Sent audio config: subsystem=%s capture=%s playback=%s channel=%s\n",
					subsystemID, captureID, playbackID, channel))
			}
		})

		rows := container.NewGridWithColumns(2,
			widget.NewLabel("Capture Device"), bindings.captureSelect,
			widget.NewLabel("Playback Device"), bindings.playbackSelect,
			widget.NewLabel("Capture Input Channel"), bindings.channelSelect,
		)
		if subsystemSelect != nil {
			rows = container.NewGridWithColumns(2,
				widget.NewLabel("Audio Subsystem"), subsystemSelect,
				widget.NewLabel("Capture Device"), bindings.captureSelect,
				widget.NewLabel("Playback Device"), bindings.playbackSelect,
				widget.NewLabel("Capture Input Channel"), bindings.channelSelect,
			)
		}

		// A Hermes-Lite 2 is the radio as well as the sound card: Mercury tunes
		// it and keys it itself, so its settings live here.
		state.mu.RLock()
		tel := state.telemetry
		state.mu.RUnlock()
		hl2Freq := widget.NewEntry()
		hl2Freq.SetPlaceHolder("7074.000")
		if tel.HL2FreqHz > 0 {
			hl2Freq.SetText(strconv.FormatFloat(float64(tel.HL2FreqHz)/1000, 'f', 3, 64))
		}
		hl2Gain := widget.NewEntry()
		hl2Gain.SetText("20")
		hl2Drive := widget.NewSlider(0, 255)
		hl2Drive.Step = 1
		hl2Drive.SetValue(128)
		hl2PA := widget.NewCheck("PA on (5 W output)", nil)
		hl2PA.SetChecked(true)
		if tel.HL2Valid {
			hl2Gain.SetText(strconv.Itoa(tel.HL2RxGainDB))
			hl2Drive.SetValue(float64(tel.HL2TxDrive))
			hl2PA.SetChecked(tel.HL2PA)
		}
		hl2DriveLabel := widget.NewLabel(fmt.Sprintf("%.0f", hl2Drive.Value))
		hl2Drive.OnChanged = func(v float64) { hl2DriveLabel.SetText(fmt.Sprintf("%.0f", v)) }
		hl2Apply := widget.NewButton("Apply radio settings", func() {
			khz, err := strconv.ParseFloat(strings.TrimSpace(hl2Freq.Text), 64)
			if err != nil || khz < 10 || khz > 38400 {
				appendLog("Hermes-Lite 2: enter the dial frequency in kHz, 10 to 38400.\n")
				return
			}
			gain, err := strconv.Atoi(strings.TrimSpace(hl2Gain.Text))
			if err != nil || gain < -12 || gain > 48 {
				appendLog("Hermes-Lite 2: RX gain is -12 to 48 dB.\n")
				return
			}
			pa := "0"
			if hl2PA.Checked {
				pa = "1"
			}
			hz := strconv.FormatInt(int64(math.Round(khz*1000)), 10)
			drive := fmt.Sprintf("%.0f", hl2Drive.Value)
			if err := sendWSCommand("set_hl2_config", hz, strconv.Itoa(gain), drive, pa, "", "", ""); err != nil {
				appendLog(fmt.Sprintf("Failed to send Hermes-Lite 2 settings: %v\n", err))
			} else {
				appendLog(fmt.Sprintf("Hermes-Lite 2: %s kHz USB, RX gain %d dB, drive %s, PA %s\n",
					strconv.FormatFloat(khz, 'f', 3, 64), gain, drive, map[string]string{"1": "on", "0": "off"}[pa]))
			}
		})
		hl2Box := widget.NewCard("Hermes-Lite 2", "Mercury tunes the radio (upper sideband) and keys it in the stream: no CAT or PTT to set up.",
			container.NewVBox(
				container.NewGridWithColumns(2,
					widget.NewLabel("Frequency (kHz)"), hl2Freq,
					widget.NewLabel("RX gain (dB, -12..48)"), hl2Gain,
					widget.NewLabel("TX drive (0..255)"), container.NewBorder(nil, nil, nil, hl2DriveLabel, hl2Drive),
					layout.NewSpacer(), hl2PA,
				),
				container.NewHBox(layout.NewSpacer(), hl2Apply, layout.NewSpacer()),
			))
		if currentSubsystem != "hl2" {
			hl2Box.Hide()
		}
		if subsystemSelect != nil {
			subsystemSelect.OnChanged = func(label string) {
				if audioSubsystemID(label) == "hl2" {
					hl2Box.Show()
				} else {
					hl2Box.Hide()
				}
			}
		}

		content := container.NewVBox(
			rows,
			container.NewHBox(layout.NewSpacer(), applyBtn, layout.NewSpacer()),
			hl2Box,
		)

		dialog.ShowCustom("Soundcards", "Close", content, myWindow)
	}

	showRadioDialog := func() {
		applyBtn := widget.NewButton("Apply", func() {
			method := pttMethodID(bindings.pttMethodSelect.Selected)
			modelID := selectedID(bindings.radioSelect, state.radioItems)
			if method == "hamlib" && (modelID == "" || modelID == "-1") {
				appendLog("Select a Hamlib radio model before applying.\n")
				return
			}
			devPath := bindings.devicePathEntry.Text
			if method == "serial" && devPath == "" {
				appendLog("Enter the serial device used for RTS PTT.\n")
				return
			}
			serialSpeed := bindings.serialSpeedEntry.Selected
			if serialSpeed == "" || serialSpeed == "Auto" {
				serialSpeed = "0"
			}
			pttLine := bindings.pttLineSelect.Selected
			pttInvert := bindings.pttInvertSelect.Selected
			cm108GPIO := bindings.cm108GPIOSelect.Selected
			if method == "gpio" {
				// The chip rides in value2, active-low in value6, the BCM
				// line in value7; the serial/Hamlib device stays as saved.
				chip := strings.TrimSpace(bindings.gpioChipEntry.Text)
				line := strings.TrimSpace(bindings.gpioLineEntry.Text)
				if n, err := strconv.Atoi(line); chip == "" || err != nil || n < 0 {
					appendLog("Enter the GPIO chip and its BCM line number (17 is header pin 11).\n")
					return
				}
				devPath, pttLine, cm108GPIO = chip, "", line
				pttInvert = fmt.Sprintf("%t", bindings.gpioInvertCheck.Checked)
			}
			if err := sendWSCommand("set_ptt_config", method, devPath, modelID, serialSpeed,
				pttLine, pttInvert, cm108GPIO); err != nil {
				appendLog(fmt.Sprintf("Failed to send PTT config: %v\n", err))
			} else {
				appendLog(fmt.Sprintf("Sent PTT config: method=%s model=%s path=%s baud=%s line=%s invert=%s gpio=%s\n",
					method, modelID, devPath, serialSpeed, pttLine, pttInvert, cm108GPIO))
				if method == "hamlib" {
					modelName := bindings.radioSelect.Selected
					for _, it := range state.radioItems {
						if it.ID == modelID {
							modelName = it.Name
							break
						}
					}
					newCap, newPlay, capName, playName, changed := autoSelectAudioForRadio(
						modelName, state.captureSelected, state.playbackSelected,
						state.captureItems, state.playbackItems)
					if changed {
						if newCap == "" {
							newCap = "default"
						}
						if newPlay == "" {
							newPlay = "default"
						}
						ch := bindings.channelSelect.Selected
						if ch == "" {
							ch = "left"
						}
						if err := sendWSCommand("set_audio_config", newCap, newPlay, ch, "", "", "", ""); err != nil {
							appendLog(fmt.Sprintf("Failed to auto-select sound card for %s: %v\n", modelName, err))
						} else {
							appendLog(fmt.Sprintf("Auto-selected sound card for %s (capture=%s playback=%s)\n",
								modelName, newCap, newPlay))
							label := capName
							if label == "" {
								label = playName
							}
							if label == "" {
								label = newCap
							}
							dialog.ShowInformation("Sound Card Auto-Selected",
								fmt.Sprintf("Automatically selected \"%s\" for %s.\nYou can change this anytime in Settings -> Soundcards.",
									label, modelName),
								myWindow)
						}
					}
				}
			}
		})

		deviceRow := container.NewGridWithColumns(2,
			widget.NewLabel("Device Path"), bindings.devicePathEntry)
		modelRow := container.NewGridWithColumns(2,
			widget.NewLabel("Hamlib Model"), bindings.radioSelect)
		baudRow := container.NewGridWithColumns(2,
			widget.NewLabel("Hamlib Baud Rate"), bindings.serialSpeedEntry)
		lineRow := container.NewGridWithColumns(2,
			widget.NewLabel("PTT Line"), bindings.pttLineSelect)
		invertRow := container.NewGridWithColumns(2,
			widget.NewLabel("Invert Line"), bindings.pttInvertSelect)
		gpioRow := container.NewGridWithColumns(2,
			widget.NewLabel("CM108 GPIO"), bindings.cm108GPIOSelect)
		piGPIORow := container.NewGridWithColumns(2,
			widget.NewLabel("GPIO Chip"), bindings.gpioChipEntry,
			widget.NewLabel("GPIO Line (BCM)"), bindings.gpioLineEntry,
			layout.NewSpacer(), bindings.gpioInvertCheck)
		previousMethod := pttMethodID(bindings.pttMethodSelect.Selected)
		// Android: open the radio's USB chip for Hamlib (usb_android.go)
		usbBox := container.NewVBox()
		if row := directUSBRow(myWindow, bindings.devicePathEntry, appendLog); row != nil {
			usbBox.Add(row)
		}
		updateMethodFields := func(label string) {
			method := pttMethodID(label)
			if method == "cm108" && (previousMethod == "serial" || previousMethod == "hamlib") {
				bindings.devicePathEntry.SetText("")
			}
			previousMethod = method
			lineRow.Hide()
			invertRow.Hide()
			gpioRow.Hide()
			piGPIORow.Hide()
			usbBox.Hide()
			switch method {
			case "hamlib":
				usbBox.Show()
				deviceRow.Show()
				modelRow.Show()
				baudRow.Show()
			case "serial":
				deviceRow.Show()
				modelRow.Hide()
				baudRow.Hide()
				lineRow.Show()
				invertRow.Show()
			case "cm108":
				// Device is auto-detected; an explicit /dev/hidrawN is the
				// override, so the field stays available but is not required.
				deviceRow.Show()
				modelRow.Hide()
				baudRow.Hide()
				gpioRow.Show()
			case "gpio":
				deviceRow.Hide()
				modelRow.Hide()
				baudRow.Hide()
				piGPIORow.Show()
			default:
				deviceRow.Hide()
				modelRow.Hide()
				baudRow.Hide()
			}
		}
		bindings.pttMethodSelect.OnChanged = updateMethodFields

		content := container.NewVBox(
			container.NewGridWithColumns(2,
				widget.NewLabel("PTT Method"), bindings.pttMethodSelect),
			deviceRow,
			usbBox,
			modelRow,
			baudRow,
			lineRow,
			invertRow,
			gpioRow,
			piGPIORow,
			container.NewHBox(layout.NewSpacer(), applyBtn, layout.NewSpacer()),
		)
		updateMethodFields(bindings.pttMethodSelect.Selected)

		bg := canvas.NewRectangle(color.Transparent)
		bg.SetMinSize(fyne.NewSize(500, 0))
		padded := container.NewStack(bg, container.NewPadded(content))

		dialog.ShowCustom("PTT Configuration", "Close", padded, myWindow)
	}

	showWaterfallDialog := func() {
		paletteOpts := []string{"Turbo", "Hot", "Grayscale", "Blackblue"}
		paletteSelect := widget.NewSelect(paletteOpts, nil)
		upperToLower := map[string]string{
			"Turbo": "turbo", "Hot": "hot", "Grayscale": "grayscale", "Blackblue": "blackblue",
		}
		lowerToUpper := map[string]string{
			"turbo": "Turbo", "hot": "Hot", "grayscale": "Grayscale", "blackblue": "Blackblue",
		}
		paletteSelect.SetSelected(lowerToUpper[state.waterfallPalette])

		enabledCheck := widget.NewCheck("Waterfall enabled", nil)
		state.mu.RLock()
		enabledCheck.Checked = state.telemetry.Waterfall
		state.mu.RUnlock()
		enabledCheck.OnChanged = func(on bool) {
			val := "on"
			if !on {
				val = "off"
			}
			state.mu.RLock()
			engLink, isEngine := state.link.(*engineLink)
			state.mu.RUnlock()
			if isEngine {
				engLink.SetWaterfall(on)
				appendLog(fmt.Sprintf("Waterfall turned %s.\n", val))
				return
			}
			if err := sendWSCommand("set_waterfall", val, "", "", "", "", "", ""); err != nil {
				appendLog(fmt.Sprintf("Failed to toggle waterfall: %v\n", err))
			}
		}

		applyBtn := widget.NewButton("Apply", func() {
			sel := paletteSelect.Selected
			if sel == "" {
				return
			}
			internal := upperToLower[sel]
			state.mu.Lock()
			state.waterfallPalette = internal
			state.mu.Unlock()
			myApp.Preferences().SetString("waterfallPalette", internal)
			appendLog(fmt.Sprintf("Waterfall palette: %s\n", sel))
		})

		content := container.NewVBox(
			enabledCheck,
			widget.NewSeparator(),
			container.NewGridWithColumns(2,
				widget.NewLabel("Color Palette"), paletteSelect,
			),
			container.NewHBox(layout.NewSpacer(), applyBtn, layout.NewSpacer()),
		)

		bg := canvas.NewRectangle(color.Transparent)
		bg.SetMinSize(fyne.NewSize(400, 0))
		padded := container.NewStack(bg, container.NewPadded(content))
		dialog.ShowCustom("Waterfall", "Close", padded, myWindow)
	}

	// Settings > Connections: whether 500 Hz sessions are answered
	// (arq:answer_bw500), one box as in VARA HF's setup.  Live from the next
	// CALL, and saved to mercury.ini by the engine.
	showConnectionsDialog := func() {
		state.mu.RLock()
		tel := state.telemetry
		connected := state.link != nil && state.wsConnected
		fresh := state.telemetryFresh
		_, local := state.link.(*engineLink)
		state.mu.RUnlock()

		accept := widget.NewCheck("Accept 500 Hz connections", nil)
		accept.Checked = tel.AnswerBW500 || !tel.AnswerBW500Known
		note := widget.NewLabel(answerBW500Note)
		note.Wrapping = fyne.TextWrapWord
		if text, ok := answerBW500DialogState(connected, fresh, tel.AnswerBW500Known); !ok {
			accept.Disable()
			note.SetText(text)
		}
		accept.OnChanged = func(on bool) {
			val := "on"
			if !on {
				val = "off"
			}
			if err := sendWSCommand("set_answer_bw500", val, "", "", "", "", "", ""); err != nil {
				msg, inUse := answerBW500Failure(local, err)
				appendLog(msg + "\n")
				dialog.ShowError(errors.New(msg), myWindow)
				if !inUse {
					// Back to what the engine still does; not SetChecked,
					// which would send it.
					accept.Checked = !on
					accept.Refresh()
				}
				return
			}
			if on {
				appendLog("500 Hz connections accepted.\n")
			} else {
				appendLog("500 Hz connections refused.\n")
			}
		}

		content := container.NewVBox(accept, widget.NewSeparator(), note)
		bg := canvas.NewRectangle(color.Transparent)
		bg.SetMinSize(fyne.NewSize(440, 0))
		padded := container.NewStack(bg, container.NewPadded(content))
		dialog.ShowCustom("Connections", "Close", padded, myWindow)
	}

	// The TNC ports (issue #722): the host-protocol TCP ports that clients
	// (Pat, BPQ32, ...) reach the modem on.  Saved to mercury.ini and used
	// from the next start, so two modems on one PC can each have their own.
	showTCPPortsDialog := func() {
		state.mu.RLock()
		link, remote, connected := state.link, state.useRemote, state.wsConnected
		state.mu.RUnlock()

		arqEntry := widget.NewEntry()
		bcastEntry := widget.NewEntry()
		note := widget.NewLabel("")
		note.Wrapping = fyne.TextWrapWord
		saveBtn := widget.NewButton("Save", nil)

		eng, isEngine := link.(*engineLink)
		mode := tcpPortsDialogMode(link != nil && connected, remote, isEngine)
		switch mode {
		case tcpPortsLocal:
			liveARQ, liveBcast := eng.TCPPorts()
			savedARQ, savedBcast := eng.SavedTCPPorts()
			arqEntry.SetText(strconv.Itoa(savedARQ))
			bcastEntry.SetText(strconv.Itoa(savedBcast))
			msg := fmt.Sprintf("Listening now on ARQ %d (data %d), broadcast %d.",
				liveARQ, liveARQ+1, liveBcast)
			if savedARQ != liveARQ || savedBcast != liveBcast {
				msg += " The saved ports take effect when Mercury restarts."
			}
			note.SetText(msg + "\nSaved in " + defaultConfigPath())
		case tcpPortsRemote:
			// A remote engine does not report its ports.  Prefilled values
			// would be saved by a Save pressed only to look, and could move
			// an engine off the ports its clients use: leave them empty.
			arqEntry.SetPlaceHolder("e.g. 8300")
			bcastEntry.SetPlaceHolder("e.g. 8100")
			note.SetText("The remote engine does not report its ports. Enter both to change them: " +
				"they are saved in its mercury.ini and used when it restarts.")
		default:
			arqEntry.Disable()
			bcastEntry.Disable()
			saveBtn.Disable()
			note.SetText("Not connected to an engine. Connect first, or wait for the local engine to start.")
		}

		saveBtn.OnTapped = func() {
			arq, bcast, err := parseTCPPorts(arqEntry.Text, bcastEntry.Text)
			if err != nil {
				dialog.ShowError(err, myWindow)
				return
			}
			if err := sendWSCommand("set_tcp_ports", strconv.Itoa(arq), strconv.Itoa(bcast),
				"", "", "", "", ""); err != nil {
				appendLog(fmt.Sprintf("Failed to save TCP ports: %v\n", err))
				if mode == tcpPortsLocal {
					// The engine refuses a port that is its UI port, and a
					// mercury.ini it cannot write.
					dialog.ShowError(fmt.Errorf("the ports were not saved: one of them is the UI port, "+
						"or mercury.ini cannot be written (%s)", defaultConfigPath()), myWindow)
				} else {
					dialog.ShowError(fmt.Errorf("the ports were not sent: %v", err), myWindow)
				}
				return
			}
			if mode == tcpPortsRemote {
				// The answer comes back as a CommandReplyEvent
				// (handleCommandReply), which says whether it was saved.
				appendLog(fmt.Sprintf("TCP ports sent to the remote engine: ARQ %d (data %d), broadcast %d.\n",
					arq, arq+1, bcast))
				return
			}
			appendLog(fmt.Sprintf("TCP ports saved: ARQ %d (data %d), broadcast %d. Restart Mercury to use them.\n",
				arq, arq+1, bcast))
			dialog.ShowInformation("TCP Ports",
				fmt.Sprintf("Saved: ARQ %d (data %d), broadcast %d.\nRestart Mercury to use them.", arq, arq+1, bcast),
				myWindow)
		}

		content := container.NewVBox(
			container.NewGridWithColumns(2,
				widget.NewLabel("ARQ base port (data = base + 1)"), arqEntry,
				widget.NewLabel("Broadcast port"), bcastEntry,
			),
			note,
			container.NewHBox(layout.NewSpacer(), saveBtn, layout.NewSpacer()),
		)

		bg := canvas.NewRectangle(color.Transparent)
		bg.SetMinSize(fyne.NewSize(460, 0))
		padded := container.NewStack(bg, container.NewPadded(content))
		dialog.ShowCustom("TCP Ports", "Close", padded, myWindow)
	}

	showRemoteControlDialog := func() {
		content := container.NewVBox(
			engineSelect,
			container.NewGridWithColumns(2,
				widget.NewLabel("IP/Host"), hostEntryBox,
				widget.NewLabel("UI Port"), portEntryBox,
				widget.NewLabel("Scheme"), schemeSelect,
			),
			container.NewPadded(connectButton),
		)

		dialog.ShowCustom("Remote Control", "Close", content, myWindow)
	}

	remoteItem := fyne.NewMenuItem("Connect to remote host", showRemoteControlDialog)
	remoteMenu := fyne.NewMenu("Remote Control", remoteItem)
	soundcardsItem := fyne.NewMenuItem("Soundcards", showSoundcardDialog)
	radioConfigItem := fyne.NewMenuItem("Radio Config", showRadioDialog)
	waterfallItem := fyne.NewMenuItem("Waterfall", showWaterfallDialog)
	tcpPortsItem := fyne.NewMenuItem("TCP Ports", showTCPPortsDialog)
	connectionsItem := fyne.NewMenuItem("Connections", showConnectionsDialog)
	configMenu := fyne.NewMenu("Settings", soundcardsItem, radioConfigItem, waterfallItem, tcpPortsItem, connectionsItem)

	openExternalURL := func(raw string) {
		u, err := url.Parse(raw)
		if err != nil {
			appendLog(fmt.Sprintf("Invalid URL: %v\n", err))
			return
		}
		if err := myApp.OpenURL(u); err != nil {
			appendLog(fmt.Sprintf("Failed to open %s: %v\n", raw, err))
		}
	}

	openLogsDir := func() {
		dir := getLogDir()
		p := filepath.ToSlash(dir)
		if runtime.GOOS == "windows" && !strings.HasPrefix(p, "/") {
			p = "/" + p
		}
		if err := myApp.OpenURL(&url.URL{Scheme: "file", Path: p}); err != nil {
			appendLog(fmt.Sprintf("Failed to open logs directory %s: %v\n", dir, err))
		}
	}

	showVersionDialog := func() {
		version, gitHash := "unknown", "unknown000"
		state.mu.RLock()
		engLink, isEngine := state.link.(*engineLink)
		state.mu.RUnlock()
		if isEngine {
			version, gitHash = engLink.Version()
		}
		text := fmt.Sprintf("Mercury Version: %s\nGit Commit: %s", version, gitHash)
		if path, loaded := mercuryConfigStatus(); isEngine && path != "" {
			text += "\n\n" + configStatusText(path, loaded)
		}
		dialog.ShowInformation("Version", text, myWindow)
	}

	versionItem := fyne.NewMenuItem("Version", showVersionDialog)
	supportItem := fyne.NewMenuItem("Support Us (PayPal)", func() {
		openExternalURL("https://www.paypal.com/donate/?hosted_button_id=EKY4LRAH64Z9S")
	})
	sponsorItem := fyne.NewMenuItem("Support Us (GitHub Sponsors)", func() {
		openExternalURL("https://github.com/sponsors/Rhizomatica")
	})
	mailingItem := fyne.NewMenuItem("Join our mailing list", func() {
		openExternalURL("https://lists.riseup.net/www/info/hermes-general")
	})
	submitIssueItem := fyne.NewMenuItem("Submit issue", func() {
		openExternalURL("https://github.com/Rhizomatica/mercury/issues")
	})
	helpMenu := fyne.NewMenu("Help", versionItem, supportItem, sponsorItem, mailingItem, submitIssueItem)

	logsItem := fyne.NewMenuItem("Open logs directory", openLogsDir)
	logsMenu := fyne.NewMenu("Logs", logsItem)

	myWindow.SetMainMenu(fyne.NewMainMenu(remoteMenu, configMenu, logsMenu, helpMenu))

	// Single idempotent teardown, used by both the window-close handler and the
	// signal handler.  It runs entirely OFF the GL/main thread: SetOnClosed is
	// invoked on the main thread, and mercury_engine_shutdown() joins the engine
	// threads (audio/modem) which takes a moment — doing that inline would block
	// the GL loop and leave the window half-closed, which some window managers
	// dislike.  Instead shutdown() returns immediately (just kicks a goroutine)
	// so the window closes at once, and teardown finishes in the background,
	// then os.Exit.  A watchdog force-exits if a join ever wedges (the UI's
	// equivalent of the daemon's alarm(10)).  mercuryStop() still runs first so
	// the engine unkeys the radio and flushes on the way out.
	var shutdownOnce sync.Once
	shutdown := func() {
		// Remember where and how large the window is so the next launch opens
		// in the same place. Read before teardown: the window is still alive
		// when SetOnClosed runs.
		saveWindowGeometry(myWindow, myApp.Preferences())
		shutdownOnce.Do(func() {
			go func() {
				stopModemService()
				// Outer watchdog: mercuryGoodbye() is bounded at 40 s and the
				// inner teardown watchdog below gives 5 s for unkeying/joins.
				// 50 s leaves full margin for normal teardown while ensuring
				// a wedged goodbye never strands the background process.
				go func() {
					time.Sleep(50 * time.Second)
					os.Exit(0)
				}()
				// A session up is ended on the air first (up to 40 s, the
				// window already closed); the 5 s watchdog below is for the
				// teardown's joins and must not count it.
				mercuryGoodbye()
				go func() {
					time.Sleep(5 * time.Second)
					os.Exit(0)
				}()
				state.mu.Lock()
				link := state.link
				cancel := state.wsCancel
				state.link = nil
				state.wsCancel = nil
				state.wsConnected = false
				state.telemetryFresh = false
				state.mu.Unlock()
				if link != nil {
					link.Close()
				}
				if cancel != nil {
					cancel()
				}
				// The chat window's in-process TNC reads the engine's ring,
				// which mercuryStop frees.
				engineTNCShutdown()
				mercuryStop()
				if uiLog != nil {
					_ = uiLog.Close()
				}
				os.Exit(0)
			}()
		})
	}

	myWindow.SetOnClosed(shutdown)

	sigCh := make(chan os.Signal, 1)
	signal.Notify(sigCh, syscall.SIGINT, syscall.SIGTERM)
	go func() {
		<-sigCh
		// Call the teardown directly rather than routing through the GL event
		// loop, so Ctrl+C works even if the window/GL is wedged.
		shutdown()
	}()

	// Pick the starting mode now that the link helpers exist. Local when this
	// build carries an engine; otherwise the network is the only way to reach
	// one, so Remote is the honest default and its fields stay usable.
	if _, err := newEngineLink().probe(); err == nil {
		engineSelect.SetSelected("Local")
	} else {
		engineSelect.SetSelected("Remote")
	}

	go func() {
		time.Sleep(200 * time.Millisecond)

		defaultConfig := defaultConfigPath()

		logPath := filepath.Join(getLogDir(), "mercury_engine.log")
		micGranted := ensureMicPermission(appendLog)
		ensureUSBRadio(defaultConfig, appendLog)
		refreshAndroidAudioDevices()
		appendLog("Starting Mercury engine...\n")
		// Forward the process args so the engine's own CLI parser applies them.
		if err := mercuryStart(defaultConfig, logPath, os.Args); err != nil {
			appendLog(fmt.Sprintf("Failed to start Mercury engine: %v\n", err))
			return
		}
		appendLog("Mercury engine started — connecting...\n")
		// Android: keep it running while another app is on screen.
		if micGranted {
			startModemService(appendLog)
		}
		// Where the engine log went, or why it could not be opened. stderr is
		// invisible in the windowsgui build, so ui.log carries it instead.
		if status := mercuryLogStatus(); status != "" {
			appendLog(status + "\n")
		}
		// Which mercury.ini the engine read. Launched from a desktop menu the
		// working directory is the home folder, so a file kept elsewhere is
		// silently not read: say so on screen, not only on stdout.
		//
		// With no file anywhere, the engine creates one (mercury_bridge.c,
		// config_template_create): every setting commented out at its
		// default, so a fresh install has a file to find and edit.  The
		// dialog is left for when that file could not be written (a
		// read-only folder): once per save path, not at every start; the
		// log and Help -> Version keep saying it.  Not on the phones, which keep their own file.
		// macOS has a writable file now (defaultConfigPath: Application
		// Support, or a shared ~/.config/mercury/mercury.ini), so it gets
		// the notice like Linux and Windows.
		if path, loaded := mercuryConfigStatus(); path != "" {
			appendLog(configStatusText(path, loaded) + "\n")
			if mercuryConfigCreated() {
				appendLog("It was created now, with every setting commented out at its\n" +
					"built-in default: edit it, or change settings here.\n")
			}
			prefs := myApp.Preferences()
			if !loaded && prefs.String(configNoticePref) != path &&
				runtime.GOOS != "android" && runtime.GOOS != "ios" {
				prefs.SetString(configNoticePref, path)
				runOnUI(func() {
					dialog.ShowInformation("No configuration file",
						configStatusText(path, loaded)+"\n\n"+configSearchHint(),
						myWindow)
				})
			}
		}
		engineReady.Store(true)
		connectLink()
		if !mercuryRadioOK() {
			appendLog("Configured radio/PTT could not be opened at startup — check Settings -> Radio Config.\n")
			runOnUI(func() {
				dialog.ShowInformation("Radio Connection",
					"Could not connect to the configured radio.\nCheck that your radio is powered on and connected via USB, then open Settings -> Radio Config and press Apply to reconnect.",
					myWindow)
			})
		}
		if !micGranted {
			whenMicGranted(func() {
				// Empty devices keep the engine's; the channel is the one shown.
				channel := "left"
				fyne.DoAndWait(func() {
					if c := bindings.channelSelect.Selected; c != "" {
						channel = c
					}
				})
				appendLog("Microphone permission granted: restarting audio\n")
				startModemService(appendLog)
				if err := sendWSCommand("set_audio_config", "", "", channel, "", "", "", ""); err != nil {
					appendLog(fmt.Sprintf("Failed to restart audio: %v\n", err))
				}
			})
		}
	}()

	// Sailfish OS's keyboard for text fields (osk_hybris.go; a no-op elsewhere).
	startOnScreenKeyboard(myApp, appendLog)

	myWindow.ShowAndRun()

	// ShowAndRun returns once the window has closed. Teardown now runs off the
	// main thread, so make sure it has been kicked off (idempotent — SetOnClosed
	// normally does) and then block: the teardown goroutine calls os.Exit when
	// done (or the watchdog does), so main() must not return here and terminate
	// the process before the engine has unkeyed the radio and stopped cleanly.
	shutdown()
	select {}
}

func parseMenuItems(payload []byte) []optionItem {
	var raw map[string]any
	if err := json.Unmarshal(payload, &raw); err != nil {
		return nil
	}
	list, ok := raw["list"].([]any)
	if !ok {
		return nil
	}
	items := make([]optionItem, 0, len(list))
	for _, item := range list {
		entry, ok := item.(map[string]any)
		if !ok {
			continue
		}
		name := fmt.Sprint(entry["name"])
		id := fmt.Sprint(entry["id"])
		items = append(items, optionItem{ID: id, Name: name})
	}
	return items
}

func parseChannelItems(payload []byte) []optionItem {
	var raw map[string]any
	if err := json.Unmarshal(payload, &raw); err != nil {
		return nil
	}
	list, ok := raw["list"].([]any)
	if !ok {
		return nil
	}
	items := make([]optionItem, 0, len(list))
	for _, item := range list {
		items = append(items, optionItem{ID: fmt.Sprint(item), Name: fmt.Sprint(item)})
	}
	return items
}

func selectedValue(raw map[string]any, key string) string {
	if raw[key] == nil {
		return ""
	}
	return fmt.Sprint(raw[key])
}

func drawSpectrumImage(img *image.NRGBA, w, h int, state *appState) {
	// background
	bg := color.NRGBA{R: 0x06, G: 0x06, B: 0x10, A: 0xFF}
	for x := 0; x < w; x++ {
		for y := 0; y < h; y++ {
			img.SetNRGBA(x, y, bg)
		}
	}
	// Snapshot the shared slice header under the lock; spectrumValues is
	// replaced wholesale by the reader goroutine (never mutated in place),
	// so the snapshot is safe to iterate after unlocking.
	state.mu.RLock()
	vals := state.spectrumValues
	sr := state.spectrumRate
	state.mu.RUnlock()
	if len(vals) == 0 {
		return
	}
	// Limit the drawn bins so the spectrum lines up with the waterfall's
	// 0..3000 Hz display. If the sample-rate's Nyquist exceeds 3 kHz,
	// scale the number of bins used accordingly.
	binsToUse := len(vals)
	if sr > 0 {
		nyq := float64(sr) / 2.0
		const maxDisplayHz = 3000.0
		if nyq > maxDisplayHz {
			scaled := int(float64(len(vals)) * (maxDisplayHz / nyq))
			if scaled >= 1 {
				binsToUse = scaled
			} else {
				binsToUse = 1
			}
		}
	}
	valsToDraw := vals[:binsToUse]

	ctx := &spectrumContext{img: img, w: w, h: h}
	ctx.drawGrid()
	// draw the spectrum line with a bold cyan color
	ctx.drawLine(valsToDraw)
	// draw a faint filled area under the line
	ctx.fillUnderLine(valsToDraw)
}

func drawWaterfallImage(img *image.NRGBA, w, h int, state *appState) {
	// clear background
	bg := color.NRGBA{R: 0x00, G: 0x00, B: 0x08, A: 0xFF}
	for x := 0; x < w; x++ {
		for y := 0; y < h; y++ {
			img.SetNRGBA(x, y, bg)
		}
	}
	// Snapshot the outer slice header under the lock.  The reader goroutine
	// appends/reslices waterfallRows, but each row is created once and never
	// mutated, so iterating the snapshot after unlocking is safe.
	state.mu.RLock()
	rows := state.waterfallRows
	palette := state.waterfallPalette
	sr := state.spectrumRate
	state.mu.RUnlock()
	if len(rows) == 0 {
		return
	}
	// determine how many rows to draw (newest at top)
	rowsToDraw := h
	if len(rows) < rowsToDraw {
		rowsToDraw = len(rows)
	}
	// draw newest row at the top (rowIdx 0 -> newest)
	for rowIdx := 0; rowIdx < rowsToDraw; rowIdx++ {
		row := rows[len(rows)-1-rowIdx]
		destY := rowIdx
		if len(row) == 0 {
			continue
		}
		// Determine how many bins to use so the waterfall shows 0..3000 Hz
		binsToUse := len(row)
		if sr > 0 {
			nyq := float64(sr) / 2.0
			const maxDisplayHz = 3000.0
			if nyq > maxDisplayHz {
				// scale down the number of bins to cover only up to maxDisplayHz
				scaled := int(float64(len(row)) * (maxDisplayHz / nyq))
				if scaled >= 1 {
					binsToUse = scaled
				} else {
					binsToUse = 1
				}
			}
		}
		for x := 0; x < w; x++ {
			srcIdx := (x * binsToUse) / w
			if srcIdx >= len(row) {
				srcIdx = len(row) - 1
			}
			v := float64(row[srcIdx])
			if math.IsNaN(v) {
				continue
			}
			c := waterfallColorForDB(v, palette)
			img.SetNRGBA(x, destY, c)
		}
	}
}

func waterfallColorForDB(v float64, palette string) color.NRGBA {
	t := (v + 70.0) / 70.0
	if t < 0 {
		t = 0
	}
	if t > 1 {
		t = 1
	}
	switch palette {
	case "turbo":
		return turboColor(t)
	case "hot":
		return hotColor(t)
	case "grayscale":
		return grayscaleColor(t)
	default:
		return blackblueColor(t)
	}
}

func turboColor(t float64) color.NRGBA {
	r := clamp(34.61+t*(1172.33+t*(-10793.56+t*(33300.12+t*(-38394.49+t*14825.05)))), 0, 255)
	g := clamp(23.31+t*(557.33+t*(1225.33+t*(-5765.73+t*(8240.07+t*(-3832.07))))), 0, 255)
	b := clamp(27.2+t*(3211.1+t*(-15327.97+t*(27814.0+t*(-22569.18+t*6838.66)))), 0, 255)
	return color.NRGBA{R: uint8(r), G: uint8(g), B: uint8(b), A: 0xFF}
}

func hotColor(t float64) color.NRGBA {
	r := clamp(t*3*255, 0, 255)
	g := clamp((t-0.33)*3*255, 0, 255)
	b := clamp((t-0.67)*3*255, 0, 255)
	return color.NRGBA{R: uint8(r), G: uint8(g), B: uint8(b), A: 0xFF}
}

func grayscaleColor(t float64) color.NRGBA {
	v := uint8(t * 255)
	return color.NRGBA{R: v, G: v, B: v, A: 0xFF}
}

func blackblueColor(t float64) color.NRGBA {
	switch {
	case t < 0.25:
		f := t / 0.25
		return color.NRGBA{R: 0x00, G: 0x00, B: uint8(0x20 + int(200*f)), A: 0xFF}
	case t < 0.5:
		f := (t - 0.25) / 0.25
		return color.NRGBA{R: 0x00, G: uint8(0x20 * f), B: 0xFF, A: 0xFF}
	case t < 0.75:
		f := (t - 0.5) / 0.25
		return color.NRGBA{R: 0x00, G: uint8(0x80 * f), B: uint8(0xFF - int(0x80*f)), A: 0xFF}
	default:
		f := (t - 0.75) / 0.25
		return color.NRGBA{R: uint8(0x00 + int(0xFF*f)), G: uint8(0xCC), B: 0x00, A: 0xFF}
	}
}

type spectrumContext struct {
	img *image.NRGBA
	w   int
	h   int
}

func (c *spectrumContext) drawGrid() {
	for y := 0; y < c.h; y += 20 {
		for x := 0; x < c.w; x++ {
			c.img.SetNRGBA(x, y, color.NRGBA{R: 0x20, G: 0x20, B: 0x30, A: 0x80})
		}
	}
}

func (c *spectrumContext) drawLine(values []float32) {
	if len(values) == 0 {
		return
	}
	for x := 0; x < c.w; x++ {
		idx := int(float64(x) / float64(c.w) * float64(len(values)-1))
		value := values[idx]
		normalized := clamp((float64(value)+50.0)/80.0, 0.0, 1.0)
		scaled := int((1.0 - normalized) * float64(c.h-1))
		scaled = int(clamp(float64(scaled), 0.0, float64(c.h-1)))
		// draw primary pixel
		c.img.SetNRGBA(x, scaled, color.NRGBA{R: 0x00, G: 0xCC, B: 0xFF, A: 0xFF})
		// draw glow above
		if scaled > 0 {
			c.img.SetNRGBA(x, scaled-1, color.NRGBA{R: 0x00, G: 0x88, B: 0xCC, A: 0xC0})
		}
		if scaled > 1 {
			c.img.SetNRGBA(x, scaled-2, color.NRGBA{R: 0x00, G: 0x44, B: 0x88, A: 0x80})
		}
	}
}

func (c *spectrumContext) fillUnderLine(values []float32) {
	if len(values) == 0 {
		return
	}
	for x := 0; x < c.w; x++ {
		idx := int(float64(x) / float64(c.w) * float64(len(values)-1))
		value := values[idx]
		normalized := clamp((float64(value)+50.0)/80.0, 0.0, 1.0)
		scaled := int((1.0 - normalized) * float64(c.h-1))
		scaled = int(clamp(float64(scaled), 0.0, float64(c.h-1)))
		// fill a faint gradient below the line
		for y := scaled; y < c.h; y++ {
			alpha := uint8(10 + int(40*(float64(y-scaled)/float64(c.h))))
			existing := c.img.NRGBAAt(x, y)
			// blend toward black-green tint
			newC := color.NRGBA{R: uint8((int(existing.R)*(255-int(alpha)) + 0*int(alpha)) / 255), G: uint8((int(existing.G)*(255-int(alpha)) + 20*int(alpha)) / 255), B: uint8((int(existing.B)*(255-int(alpha)) + 40*int(alpha)) / 255), A: 0xFF}
			c.img.SetNRGBA(x, y, newC)
		}
	}
}

func colorForDB(v float64) color.NRGBA {
	c := clamp((v+50)/80.0, 0, 1)
	if c < 0.2 {
		return color.NRGBA{R: 0x00, G: 0x00, B: 0x20, A: 0xFF}
	}
	if c < 0.6 {
		return color.NRGBA{R: 0x00, G: 0x20, B: 0x40, A: 0xFF}
	}
	return color.NRGBA{R: 0x00, G: 0xCC, B: 0xFF, A: 0xFF}
}

func waterfallSNRColor(v float64) color.NRGBA {
	if v >= 10 {
		return color.NRGBA{R: 0x66, G: 0xFF, B: 0x66, A: 0xFF}
	}
	if v >= 0 {
		return color.NRGBA{R: 0xCC, G: 0xFF, B: 0x66, A: 0xFF}
	}
	if v >= -10 {
		return color.NRGBA{R: 0xFF, G: 0xDD, B: 0x66, A: 0xFF}
	}
	if v >= -20 {
		return color.NRGBA{R: 0xFF, G: 0x88, B: 0x66, A: 0xFF}
	}
	return color.NRGBA{R: 0xFF, G: 0x66, B: 0x66, A: 0xFF}
}

func clamp(value, min, max float64) float64 {
	if value < min {
		return min
	}
	if value > max {
		return max
	}
	return value
}

func buildWebSocketURL(scheme, host, port string) string {
	u := url.URL{Scheme: scheme, Host: netJoinHostPort(host, port), Path: "/websocket"}
	return u.String()
}

func netJoinHostPort(host, port string) string {
	if host == "" {
		host = "127.0.0.1"
	}
	if port == "" {
		port = "10000"
	}
	return net.JoinHostPort(host, port)
}

func getExeDir() string {
	if exePath, err := os.Executable(); err == nil {
		return filepath.Dir(exePath)
	}
	return "."
}

func getBaseDir() string {
	if runtime.GOOS == "windows" {
		return getExeDir()
	}
	if runtime.GOOS == "darwin" {
		// "." was the working directory, which in a running Mercury.app is
		// Contents/Resources (GLFW changes to it at start): the sandboxed App
		// Store build cannot write there, so the sound card, radio and
		// callsign were lost at every restart.  The message history already
		// lives here (common/message_store.c).  In the sandbox the home
		// directory is the app's container.
		if home, err := os.UserHomeDir(); err == nil {
			return filepath.Join(home, "Library", "Application Support", "mercury")
		}
	}
	return "."
}

// configStatusText says which configuration file the engine runs on.
// configNoticePref holds the save path the "No configuration file" dialog was
// last shown for.
const configNoticePref = "configNoticeShownFor"

func configStatusText(path string, loaded bool) string {
	if loaded {
		return "Configuration file: " + path + "\n" +
			"Settings you change are saved to this file."
	}
	return "No configuration file found: running on built-in defaults.\n" +
		"Settings you change are saved to: " + path
}

// configSearchHint tells the user how to point the engine at an existing
// mercury.ini (common/mercury_cli.c: the working directory, then
// cli_find_config; on Windows the UI passes the file next to the .exe; on
// macOS, configPathLookup).
// flatpakInfoPath is a variable so tests can point the Flatpak check
// at a temporary file instead of the host's /.
var flatpakInfoPath = "/.flatpak-info"

func configSearchHint() string {
	if _, err := os.Stat(flatpakInfoPath); err == nil {
		// Flatpak: ~/.config/mercury/ here is the sandbox home
		// (~/.var/app/org.rhizomatica.mercury/ on the host), not the
		// user's own folder, so only the displayed path is advice
		// that holds.
		return "To use an existing file, copy it to the path above\n" +
			"and start Mercury again."
	}
	if runtime.GOOS == "windows" {
		return "To use an existing file, put it next to mercury-ui.exe,\n" +
			"or start Mercury with:  mercury-ui.exe -C C:\\path\\to\\mercury.ini"
	}
	if runtime.GOOS == "darwin" {
		// The path above is the one the app reads; in the App Store build
		// ~ is the app's container, so ~/.config/mercury/ is not the
		// user's own and only that path is advice that holds for both.
		return "To use an existing file, copy it to the path above\n" +
			"and start Mercury again."
	}
	// ~/.config/mercury/ first: a menu launch starts in the home folder,
	// so "the folder you start it from" rarely helps there.
	return "To use an existing file, put it in ~/.config/mercury/\n" +
		"(or /etc/mercury/), start Mercury with:\n" +
		"  mercury-ui -C /path/to/mercury.ini\n" +
		"or start mercury-ui from a terminal in the file's folder."
}

// configPathLookup returns the mercury.ini the UI uses when no -C is given,
// without creating or copying anything.  On macOS: the one in Application
// Support; else the ~/.config/mercury/mercury.ini that the command-line
// mercury also reads, so the two keep sharing it; else the Application
// Support path.  legacy is a mercury.ini an earlier version left in the
// bundle's Resources, when the result is a file that does not exist yet.
func configPathLookup() (path, legacy string) {
	path = filepath.Join(getBaseDir(), "mercury.ini")
	if runtime.GOOS != "darwin" {
		return path, ""
	}
	if _, err := os.Stat(path); err == nil {
		return path, ""
	}
	if home, err := os.UserHomeDir(); err == nil {
		shared := filepath.Join(home, ".config", "mercury", "mercury.ini")
		if _, err := os.Stat(shared); err == nil {
			return shared, ""
		}
	}
	old := filepath.Join(getExeDir(), "..", "Resources", "mercury.ini")
	if _, err := os.Stat(old); err == nil {
		return path, old
	}
	return path, ""
}

// infoConfigPath is the config the informational flags (-h, -V, ...) read.
// It only looks: an info flag must not create folders or copy files.  An old
// Resources mercury.ini is read where it is, which shows the same settings
// the GUI would copy from it.
func infoConfigPath() string {
	path, legacy := configPathLookup()
	if legacy != "" {
		return legacy
	}
	return path
}

// defaultConfigPath is the mercury.ini the UI hands the engine.  On macOS it
// also creates the Application Support folder and, the first time, seeds
// the file from an old Resources mercury.ini.
var defaultConfigPath = sync.OnceValue(func() string {
	path, legacy := configPathLookup()
	if runtime.GOOS != "darwin" {
		return path
	}
	if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
		return path
	}
	if legacy != "" {
		if data, err := os.ReadFile(legacy); err == nil {
			_ = os.WriteFile(path, data, 0644)
		}
	}
	return path
})

func getLogDir() string {
	if runtime.GOOS == "linux" {
		if dir := os.Getenv("XDG_STATE_HOME"); dir != "" {
			return filepath.Join(dir, "mercury", "logs")
		}
		if home, err := os.UserHomeDir(); err == nil {
			return filepath.Join(home, ".local", "state", "mercury", "logs")
		}
		return "."
	}
	if runtime.GOOS == "windows" {
		return filepath.Join(getExeDir(), "logs")
	}
	if runtime.GOOS == "darwin" {
		// "." was the working directory, which for an app opened from the
		// Finder is "/": nothing could be written there and "Open logs
		// directory" opened nothing (issue #556).  ~/Library/Logs is where
		// macOS keeps app logs; in the App Store build's sandbox the home
		// directory is the app's container, which is writable.
		if home, err := os.UserHomeDir(); err == nil {
			return filepath.Join(home, "Library", "Logs", "Mercury")
		}
	}
	return "."
}

// themeForeground and themeDim are the text colours for everything drawn on a
// card's own background: the Telemetry card and the waterfall's frequency axis.
// They follow the active theme.  These used to be hard-coded pale greys made for
// a dark background, which were unreadable on the light theme -- grey on white
// (AA5RL, 1.9.14).  The waterfall's SNR and SYNC overlays keep their fixed
// colours: they sit on a dark strip of their own.
func themeForeground() color.Color { return theme.Color(theme.ColorNameForeground) }
func themeDim() color.Color        { return theme.Color(theme.ColorNamePlaceHolder) }

func compactTelemetryRow(label, value fyne.CanvasObject) fyne.CanvasObject {
	return container.NewHBox(label, layout.NewSpacer(), value)
}

// halfWidthColumn stacks its children vertically, each left-aligned and
// given half the available width where that is room enough for it, else
// as much as it needs up to the full width.  The top control panel uses it so
// the TX card and Telemetry card sit in a compact column on a desktop window
// instead of stretching across it, and still fit a phone in portrait (about
// 430 px wide: twice the widest card would not).
type halfWidthColumn struct{}

func (halfWidthColumn) Layout(objects []fyne.CanvasObject, size fyne.Size) {
	padding := theme.Padding()
	y := float32(0)
	for _, child := range objects {
		if !child.Visible() {
			continue
		}
		m := child.MinSize()
		width := size.Width / 2
		if width < m.Width {
			width = m.Width
		}
		if width > size.Width {
			width = size.Width
		}
		child.Move(fyne.NewPos(0, y))
		child.Resize(fyne.NewSize(width, m.Height))
		y += m.Height + padding
	}
}

func (halfWidthColumn) MinSize(objects []fyne.CanvasObject) fyne.Size {
	minSize := fyne.NewSize(0, 0)
	addPadding := false
	padding := theme.Padding()
	for _, child := range objects {
		if !child.Visible() {
			continue
		}
		m := child.MinSize()
		if m.Width > minSize.Width {
			minSize.Width = m.Width
		}
		minSize.Height += m.Height
		if addPadding {
			minSize.Height += padding
		}
		addPadding = true
	}
	// The widest child, not twice it: Layout widens a child past half the
	// width when the window is narrow.
	return minSize
}

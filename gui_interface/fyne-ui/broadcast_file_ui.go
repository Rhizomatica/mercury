//go:build mercury_embedded

// The "Broadcast file" panel: pick a file, choose how many times to send it,
// stop when you like.
//
// Broadcast has no return path, so there is no progress from the far side to
// report -- only what WE have sent. The honest thing to show is frames and
// cycles, not a percentage that would be a guess about someone else's decoder.
package main

import (
	"encoding/base64"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync"

	"fyne.io/fyne/v2"
	"fyne.io/fyne/v2/container"
	"fyne.io/fyne/v2/dialog"
	"fyne.io/fyne/v2/storage"
	"fyne.io/fyne/v2/widget"
)

// broadcastFilePanel is the UI half; broadcastFileTx (over TCP) or the
// engine's own carousel (engineBroadcastFile) is the sending half.
type broadcastFilePanel struct {
	mu   sync.Mutex
	stop func() // stops the transfer running; nil when none is

	path     string
	pathLbl  *widget.Label
	cycles   *widget.Select
	sendBtn  *widget.Button
	stopBtn  *widget.Button
	status   *widget.Label
	modeLbl  *widget.Label
	chooseBt *widget.Button

	// Receive half.  Frames arrive on the chat client's broadcast socket, so
	// the panel installs a filter there rather than opening a second
	// connection: Mercury's broadcast port accepts exactly one client.
	rx        *broadcastFileRx
	rxEnabled *widget.Check
	rxDir     string
	rxDirLbl  *widget.Label
	rxDirBt   *widget.Button
	rxStatus  *widget.Label
	rxList    *widget.Label

	prefs  fyne.Preferences
	win    fyne.Window
	sender func() broadcastSender // resolved at send time: the chat client
	// inEngine: the chat window is attached to this UI's own engine, which
	// then sends the file itself (broadcast_engine.go).
	inEngine func() bool
	// setFilter installs (or clears, with nil) the raw-frame filter on the
	// client.  Supplied by the chat window, which owns the connection.
	setFilter func(func([]byte) bool)
	logf      func(string, ...any)
}

// cycleChoices maps the visible label to a cycle count; 0 means until stopped.
var cycleChoices = []string{"Once", "5 times", "10 times", "50 times", "Until stopped"}

func cyclesFromChoice(s string) int {
	switch s {
	case "Once":
		return 1
	case "Until stopped":
		return 0
	default:
		n, _ := strconv.Atoi(s[:len(s)-len(" times")])
		return n
	}
}

func newBroadcastFilePanel(win fyne.Window, prefs fyne.Preferences,
	sender func() broadcastSender, inEngine func() bool, setFilter func(func([]byte) bool),
	logf func(string, ...any)) *broadcastFilePanel {

	p := &broadcastFilePanel{win: win, prefs: prefs, sender: sender, inEngine: inEngine,
		setFilter: setFilter, logf: logf}

	p.pathLbl = widget.NewLabel("(no file chosen)")
	p.pathLbl.Wrapping = fyne.TextTruncate
	p.status = widget.NewLabel("")

	// The mode is fixed at engine start by -m and cannot be changed at runtime,
	// so it is REPORTED, not offered. Both stations must be on the same one:
	// the broadcast plane has no negotiation.
	p.modeLbl = widget.NewLabel(broadcastModeDescription())

	p.cycles = widget.NewSelect(cycleChoices, nil)
	p.cycles.SetSelected("Until stopped")

	p.chooseBt = widget.NewButton("Choose file...", p.onChoose)
	p.sendBtn = widget.NewButton("Broadcast", p.onSend)
	p.stopBtn = widget.NewButton("Stop", p.onStop)
	p.sendBtn.Disable()
	p.stopBtn.Disable()

	// The folder the operator set last time, else Downloads, so the common case
	// needs no configuration and a configured station needs none ever again.
	p.rxDir = defaultBroadcastRxDir()
	if prefs != nil {
		p.rxDir = prefs.StringWithFallback(broadcastRxDirPrefKey, p.rxDir)
		// macOS, sandboxed: a folder chosen before is reached again only
		// through its bookmark (picker_macos.go).
		if bm, err := base64.StdEncoding.DecodeString(prefs.String(broadcastRxBookmarkPrefKey)); err == nil {
			if dir := nativeOpenBookmark(bm); dir != "" {
				p.rxDir = dir
			}
		}
	}
	p.rxDirLbl = widget.NewLabel(p.rxDir)
	p.rxDirLbl.Wrapping = fyne.TextTruncate
	p.rxDirBt = widget.NewButton("Folder...", p.onChooseRxDir)
	p.rxStatus = widget.NewLabel("")
	p.rxList = widget.NewLabel("")
	p.rxList.Wrapping = fyne.TextWrapWord
	p.rxEnabled = widget.NewCheck("Receive broadcast files", p.onToggleReceive)

	// Restore the operator's choice.  Set the widget without firing OnChanged:
	// receiving cannot start until there is a connection, so the panel arms
	// itself here and setConnected() starts it when the socket comes up.
	if prefs != nil && prefs.BoolWithFallback(broadcastRxOnPrefKey, false) {
		p.rxEnabled.Checked = true
	}

	return p
}

// defaultBroadcastRxDir picks a folder received files survive in: the
// desktop's download directory when there is one, else ~/Downloads, else the
// directory Flatpak granted for downloads, else a persistent per-app folder
// inside Flatpak, else a MercuryReceived folder in the home directory.  Never
// the home directory itself on a desktop: received names come off the air.
func defaultBroadcastRxDir() string {
	home, homeErr := os.UserHomeDir()
	if dir, ok := xdgDownloadDir(); ok {
		if homeErr != nil || filepath.Clean(dir) != filepath.Clean(home) {
			return dir
		}
	}
	if homeErr != nil {
		return "."
	}
	dl := filepath.Join(home, "Downloads")
	if isDir(dl) {
		// A sandboxed Mac app's home is its container, whose Downloads
		// is a link to the user's: show the folder the user knows.
		if real, err := filepath.EvalSymlinks(dl); err == nil {
			return real
		}
		return dl
	}
	if dir, ok := sandboxDownloadMount(home); ok {
		return dir
	}
	if dir, ok := sandboxPersistentRxDir(home); ok {
		return dir
	}
	if runtime.GOOS == "ios" || runtime.GOOS == "android" {
		return home
	}
	// If it cannot be made, receiving into it fails and says so.
	dir := filepath.Join(home, "MercuryReceived")
	_ = os.MkdirAll(dir, 0o755)
	return dir
}

func inFlatpak() bool {
	_, err := os.Stat(flatpakInfoPath)
	return err == nil
}

// sandboxDownloadMount finds the download directory Flatpak granted the app.
// Flatpak bind-mounts a granted directory at its own host path, and it exports
// neither XDG_DOWNLOAD_DIR nor the host's user-dirs.dirs, so the mount table is
// the only place a localised name ("Transferências") shows up.  Only a
// directory directly under the home directory counts: the app's own persistent
// directories are dot-directories there.  If more than one candidate exists
// (for example, an extra directory added with `flatpak override`), return none
// so received files are never routed to an unrelated folder.
func sandboxDownloadMount(home string) (string, bool) {
	if !inFlatpak() {
		return "", false
	}
	data, err := os.ReadFile(mountInfoPath)
	if err != nil {
		return "", false
	}
	home = filepath.Clean(home)
	seen := make(map[string]bool)
	var candidates []string
	for _, target := range mountTargets(string(data)) {
		target = filepath.Clean(target)
		if filepath.Dir(target) != home || strings.HasPrefix(filepath.Base(target), ".") || seen[target] {
			continue
		}
		if isDir(target) {
			seen[target] = true
			candidates = append(candidates, target)
		}
	}
	if len(candidates) != 1 {
		return "", false
	}
	return candidates[0], true
}

// sandboxPersistentRxDir returns a persistent per-app directory for received
// broadcast files inside Flatpak when no unambiguous host download directory
// is available (e.g. when the host's XDG download directory is $HOME itself,
// or multiple host directories are mounted directly under $HOME).
func sandboxPersistentRxDir(home string) (string, bool) {
	if !inFlatpak() {
		return "", false
	}
	var dir string
	if dataHome := os.Getenv("XDG_DATA_HOME"); dataHome != "" {
		dir = filepath.Join(dataHome, "downloads")
	} else {
		dir = filepath.Join(home, ".local", "state", "mercury", "downloads")
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return "", false
	}
	return dir, true
}

// mountInfoPath is the mount table sandboxDownloadMount reads; a variable so
// tests can point it at a fixture.
var mountInfoPath = "/proc/self/mountinfo"

// mountTargets returns the mount points of a mountinfo file, unescaped.
func mountTargets(data string) []string {
	var out []string
	for _, line := range strings.Split(data, "\n") {
		fields := strings.Fields(line)
		if len(fields) < 5 {
			continue
		}
		out = append(out, unescapeMountPoint(fields[4]))
	}
	return out
}

// unescapeMountPoint decodes the octal escapes mountinfo uses for spaces and
// other special characters.
func unescapeMountPoint(s string) string {
	if !strings.ContainsRune(s, '\\') {
		return s
	}
	var b strings.Builder
	for i := 0; i < len(s); i++ {
		if s[i] == '\\' && i+4 <= len(s) {
			if n, err := strconv.ParseUint(s[i+1:i+4], 8, 8); err == nil {
				b.WriteByte(byte(n))
				i += 3
				continue
			}
		}
		b.WriteByte(s[i])
	}
	return b.String()
}

// xdgDownloadDir reports the download directory the desktop configured.  Its
// name is localised ("~/Transferências", "~/Téléchargements"), so it cannot be
// guessed from the home directory, and inside a Flatpak sandbox the home
// directory is temporary: a received file written there is gone on exit.
// XDG_DOWNLOAD_DIR is rarely exported, so user-dirs.dirs is the real source.
func xdgDownloadDir() (string, bool) {
	if dir := os.Getenv("XDG_DOWNLOAD_DIR"); dir != "" && isDir(dir) {
		return dir, true
	}
	home, err := os.UserHomeDir()
	if err != nil {
		return "", false
	}
	conf := os.Getenv("XDG_CONFIG_HOME")
	if conf == "" {
		conf = filepath.Join(home, ".config")
	}
	data, err := os.ReadFile(filepath.Join(conf, "user-dirs.dirs"))
	if err != nil {
		return "", false
	}
	dir, ok := parseUserDirsDownload(string(data), home)
	if !ok || !isDir(dir) {
		return "", false
	}
	return dir, true
}

// parseUserDirsDownload reads XDG_DOWNLOAD_DIR out of user-dirs.dirs.  The
// values are double-quoted and spell the home directory as $HOME; a literal
// $ in a folder name is not unescaped, and such a folder falls back instead.
func parseUserDirsDownload(text, home string) (string, bool) {
	const key = "XDG_DOWNLOAD_DIR="
	for _, line := range strings.Split(text, "\n") {
		line = strings.TrimSpace(line)
		if !strings.HasPrefix(line, key) {
			continue
		}
		val := strings.Trim(strings.TrimSpace(strings.TrimPrefix(line, key)), `"`)
		val = strings.ReplaceAll(val, "${HOME}", home)
		val = strings.ReplaceAll(val, "$HOME", home)
		if val == "" {
			return "", false
		}
		if !filepath.IsAbs(val) {
			val = filepath.Join(home, val)
		}
		return filepath.Clean(val), true
	}
	return "", false
}

// isDir reports whether path exists and is a directory.
func isDir(path string) bool {
	st, err := os.Stat(path)
	return err == nil && st.IsDir()
}

// content builds the panel. Kept separate so the widgets exist before layout.
func (p *broadcastFilePanel) content() fyne.CanvasObject {
	return container.NewVBox(
		widget.NewLabel("Broadcast file"),
		p.modeLbl,
		container.NewBorder(nil, nil, p.chooseBt, nil, p.pathLbl),
		container.NewGridWithColumns(2, p.cycles, container.NewGridWithColumns(2, p.sendBtn, p.stopBtn)),
		p.status,
		widget.NewSeparator(),
		p.rxEnabled,
		container.NewBorder(nil, nil, p.rxDirBt, nil, p.rxDirLbl),
		p.rxStatus,
		p.rxList,
	)
}

// setConnected enables the panel only while the chat client is connected.
// A transfer still running when it disconnects is stopped.
func (p *broadcastFilePanel) setConnected(on bool) {
	if !on {
		p.stopSending()
	}
	fyne.Do(func() {
		p.mu.Lock()
		running := p.stop != nil
		p.mu.Unlock()
		if on && !running && p.path != "" {
			p.sendBtn.Enable()
		} else {
			p.sendBtn.Disable()
		}
		p.chooseBt.Enable()
		if !on {
			p.stopBtn.Disable()
		}
	})

	// Receiving needs the broadcast socket, which belongs to the connection.
	// A station left with the box ticked therefore resumes on its own.
	if on {
		if p.rxEnabled.Checked {
			p.startReceiving()
		}
	} else {
		p.stopReceiving()
	}
}

func (p *broadcastFilePanel) onChooseRxDir() {
	if nativePick(true, func(dir string, bookmark []byte) {
		if dir != "" {
			fyne.Do(func() { p.setRxDir(dir, bookmark) })
		}
	}) {
		return
	}
	dialog.ShowFolderOpen(func(u fyne.ListableURI, err error) {
		if err != nil || u == nil {
			return
		}
		dir := u.Path()
		if dir == "" {
			dialog.ShowError(fmt.Errorf("that folder is not on the local filesystem"), p.win)
			return
		}
		p.setRxDir(dir, nil)
	}, p.win)
}

// setRxDir takes the folder the operator chose for received files, with its
// bookmark where the system gave one (picker_macos.go).
func (p *broadcastFilePanel) setRxDir(dir string, bookmark []byte) {
	p.rxDir = dir
	p.rxDirLbl.SetText(dir)
	if p.prefs != nil {
		p.prefs.SetString(broadcastRxDirPrefKey, dir)
		p.prefs.SetString(broadcastRxBookmarkPrefKey, base64.StdEncoding.EncodeToString(bookmark))
	}
	// A running receiver holds the old directory; restart it on the new one.
	if p.rxEnabled.Checked {
		p.stopReceiving()
		p.startReceiving()
	}
}

func (p *broadcastFilePanel) onToggleReceive(on bool) {
	if p.prefs != nil {
		p.prefs.SetBool(broadcastRxOnPrefKey, on)
	}
	if on {
		p.startReceiving()
	} else {
		p.stopReceiving()
	}
}

// startReceiving opens a decoder and claims incoming file frames off the chat
// client's broadcast socket.
func (p *broadcastFilePanel) startReceiving() {
	mode := broadcastEngineMode()
	if mode < 0 {
		dialog.ShowError(fmt.Errorf(
			"the modem is running a mode that cannot carry broadcast; restart mercury with -m"), p.win)
		fyne.Do(func() { p.rxEnabled.SetChecked(false) })
		return
	}
	rx, err := newBroadcastFileRx(mode, p.rxDir)
	if err != nil {
		dialog.ShowError(err, p.win)
		fyne.Do(func() { p.rxEnabled.SetChecked(false) })
		return
	}

	p.mu.Lock()
	old := p.rx
	p.rx = rx
	p.mu.Unlock()
	if old != nil {
		old.Close()
	}

	p.rxStatus.SetText("listening for files...")
	p.logf("Receiving broadcast files into %s (mode %d)", p.rxDir, mode)
	p.installFilter()
}

func (p *broadcastFilePanel) stopReceiving() {
	p.mu.Lock()
	rx := p.rx
	p.rx = nil
	p.mu.Unlock()
	if rx != nil {
		rx.Close()
	}
	p.rxStatus.SetText("")
	p.installFilter()
}

// onBroadcastFrame is the filter the chat client calls for every raw frame.
// Runs on the client's reader goroutine, so UI work is marshalled.
func (p *broadcastFilePanel) onBroadcastFrame(frame []byte) bool {
	p.mu.Lock()
	rx := p.rx
	p.mu.Unlock()
	if rx == nil {
		return false
	}

	claimed, pr := rx.Frame(frame)
	if !claimed {
		return false // somebody else's traffic: let chat have it
	}

	switch {
	case pr.Err != nil:
		fyne.Do(func() { p.rxStatus.SetText("receive error: " + pr.Err.Error()) })
		p.logf("Broadcast receive error: %v", pr.Err)
	case pr.Name != "":
		fyne.Do(func() {
			p.rxStatus.SetText("received " + pr.Name)
			cur := p.rxList.Text
			if cur != "" {
				cur += "\n"
			}
			p.rxList.SetText(cur + "\u2713 " + pr.Name)
		})
		p.logf("Received broadcast file: %s -> %s", pr.Name, pr.Path)
	default:
		if pr.Symbols%5 == 0 {
			sym, want := pr.Symbols, pr.ExpectBytes
			fyne.Do(func() {
				p.rxStatus.SetText(fmt.Sprintf("receiving: %d frames of ~%d bytes", sym, want))
			})
		}
	}
	return true
}

func (p *broadcastFilePanel) onChoose() {
	if nativePick(false, func(path string, _ []byte) {
		if path != "" {
			fyne.Do(func() { p.setPath(path) })
		}
	}) {
		return
	}
	dialog.ShowFileOpen(func(rc fyne.URIReadCloser, err error) {
		if err != nil || rc == nil {
			return
		}
		defer rc.Close()
		path := rc.URI().Path()
		if path == "" {
			dialog.ShowError(fmt.Errorf("that file is not on the local filesystem"), p.win)
			return
		}
		p.setPath(path)
	}, p.win)
}

// setPath takes the file the operator chose to broadcast.
func (p *broadcastFilePanel) setPath(path string) {
	// Refuse an oversized file HERE rather than after the operator has
	// started a transmission: the cap is on the bundle, which is the file
	// plus its name, so check the way the encoder will.
	if st, serr := os.Stat(path); serr == nil {
		limit := broadcastFileMaxBytes()
		bundle := st.Size() + int64(len(filepath.Base(path))) + 5
		if bundle > limit {
			dialog.ShowError(fmt.Errorf(
				"%s is %d bytes; with its name that is %d, over the %d byte limit",
				filepath.Base(path), st.Size(), bundle, limit), p.win)
			return
		}
		if st.Size() == 0 {
			dialog.ShowError(fmt.Errorf("%s is empty", filepath.Base(path)), p.win)
			return
		}
	}
	p.path = path
	p.pathLbl.SetText(filepath.Base(path))
	p.sendBtn.Enable()
}

func (p *broadcastFilePanel) onSend() {
	if p.path == "" {
		return
	}
	inEngine := p.inEngine != nil && p.inEngine()
	s := p.sender()
	if s == nil && !inEngine {
		dialog.ShowError(fmt.Errorf("connect to the modem first"), p.win)
		return
	}
	mode := broadcastEngineMode()
	if mode < 0 {
		dialog.ShowError(fmt.Errorf(
			"the modem is running a mode that cannot carry broadcast; restart mercury with -m"), p.win)
		return
	}

	cycles := cyclesFromChoice(p.cycles.Selected)
	var tx *broadcastFileTx
	if !inEngine {
		var err error
		if tx, err = newBroadcastFileTx(p.path, mode, cycles); err != nil {
			dialog.ShowError(err, p.win)
			return
		}
	}

	progress := func(pr broadcastFileProgress) {
		if !pr.Done {
			// Only repaint every few frames: a fast mode can produce these
			// faster than the UI can usefully redraw.  The engine's carousel
			// is sampled twice a second already.
			if !inEngine && pr.FramesSent%5 != 0 {
				return
			}
			fyne.Do(func() {
				p.status.SetText(fmt.Sprintf("sent %d frames, cycle %s",
					pr.FramesSent, cycleText(pr)))
			})
			return
		}
		p.mu.Lock()
		p.stop = nil
		p.mu.Unlock()
		fyne.Do(func() {
			if pr.Err != nil {
				p.status.SetText("stopped: " + pr.Err.Error())
				p.logf("Broadcast failed: %v", pr.Err)
			} else {
				p.status.SetText(fmt.Sprintf("done: %d frames, %s",
					pr.FramesSent, cycleText(pr)))
				p.logf("Broadcast finished: %d frames", pr.FramesSent)
			}
			p.stopBtn.Disable()
			p.chooseBt.Enable()
			p.sendBtn.Enable()
		})
	}

	// Set before the transfer starts: its first report may come at once.
	p.mu.Lock()
	if inEngine {
		p.stop = engineStopBroadcastFile
	} else {
		p.stop = tx.Stop
	}
	p.mu.Unlock()
	if inEngine {
		if err := engineBroadcastFile(p.path, cycles, progress); err != nil {
			p.mu.Lock()
			p.stop = nil
			p.mu.Unlock()
			dialog.ShowError(err, p.win)
			return
		}
	} else {
		go tx.Run(s, progress)
	}

	p.sendBtn.Disable()
	p.chooseBt.Disable()
	p.stopBtn.Enable()
	p.logf("Broadcasting %s (mode %d, %s)", filepath.Base(p.path), mode, p.cycles.Selected)
}

func cycleText(pr broadcastFileProgress) string {
	if pr.CyclesTotal == 0 {
		return fmt.Sprintf("%d (until stopped)", pr.CycleNow)
	}
	return fmt.Sprintf("%d/%d", pr.CycleNow, pr.CyclesTotal)
}

func (p *broadcastFilePanel) onStop() {
	if p.stopSending() {
		p.status.SetText("stopping...")
	}
}

// stopSending stops the transfer running, at the next frame boundary, and
// says whether there was one.
func (p *broadcastFilePanel) stopSending() bool {
	p.mu.Lock()
	stop := p.stop
	p.mu.Unlock()
	if stop != nil {
		stop()
	}
	return stop != nil
}

// stopForShutdown ends any transfer when the window closes, so the goroutine
// does not go on writing to a socket the window is about to drop.
func (p *broadcastFilePanel) stopForShutdown() {
	p.stopSending()
	p.stopReceiving()
}

// installFilter wires onBroadcastFrame into the client while a receiver exists,
// and clears it otherwise so chat is not filtered for nothing.
func (p *broadcastFilePanel) installFilter() {
	if p.setFilter == nil {
		return
	}
	p.mu.Lock()
	active := p.rx != nil
	p.mu.Unlock()
	if active {
		p.setFilter(p.onBroadcastFrame)
	} else {
		p.setFilter(nil)
	}
}

// broadcastModeDescription tells the operator, in words they can act on, which
// mode the far station has to be set to.
//
// The index alone is meaningless to anyone who has not read the source, so lead
// with the name, then the speed/robustness trade, then the -m index they would
// actually type.  The mode cannot be changed from this window; it comes from -m
// or the MODE control-port command.
func broadcastModeDescription() string {
	m := broadcastEngineMode()
	if m < 0 {
		// Name it if we can.  "DATAC15 cannot carry broadcast" tells the
		// operator what to change; "this modem's mode" makes them go looking.
		if raw := broadcastEngineModeRaw(); raw >= 0 && !broadcastModeUsable(raw) {
			return fmt.Sprintf(
				"Mode: %s cannot carry broadcast - its frames are too small to\n"+
					"hold one RaptorQ symbol.  Restart mercury with -m 3 (DATAC4)\n"+
					"or faster (see 'mercury -l').", broadcastModeName(raw))
		}
		return "Mode: this modem's mode cannot carry broadcast.\n" +
			"Set a broadcast-capable mode with -m or the MODE command (see 'mercury -l')."
	}
	line := fmt.Sprintf("Mode: %s - %s", broadcastModeName(m), broadcastModeCharacter(m))

	// Bitrate and bandwidth come from the running modem, so they describe what
	// is actually being transmitted.  Both are what an operator checks against
	// their licence conditions and their filter setting.
	if br := broadcastEngineBitrate(); br > 0 {
		line += fmt.Sprintf("\n%d bit/s", br)
		if bw := broadcastEngineBandwidthHz(); bw > 0 {
			line += fmt.Sprintf(", %d Hz bandwidth", bw)
		}
		line += fmt.Sprintf(", %d bytes per frame", broadcastModeFrameSize(m))
	} else {
		line += fmt.Sprintf("\n%d bytes per frame", broadcastModeFrameSize(m))
	}
	line += fmt.Sprintf("\nThe receiving station must use the same mode (mercury -m %d).", m)
	return line
}

// broadcastModeCharacter describes the speed/robustness trade in plain words.
// Grouped by frame size, which is what actually drives it: a big frame carries
// more per transmission but needs a better signal to be decoded at all.
func broadcastModeCharacter(mode int) string {
	// Every frame spends 12 bytes on the header, OTI and tag, so a 14-byte mode
	// carries 2 bytes of payload -- 86% overhead, and over 500 frames for 1 kB.
	// Measured: DATAC13 did not finish a 60-byte file in 200 s on a clean
	// channel. Say so rather than let an operator discover it by waiting.
	if fs := broadcastModeFrameSize(mode); fs > 0 && fs-12 < 8 {
		return "NOT practical for files (only 2 bytes per frame after overhead)"
	}
	switch fs := broadcastModeFrameSize(mode); {
	case fs >= 1000:
		return "fastest, needs a strong signal"
	case fs >= 400:
		return "fast, needs a good signal"
	case fs >= 100:
		return "moderate speed and robustness"
	case fs >= 30:
		return "slow, tolerates a poor signal"
	default:
		return "slowest, for the weakest signals"
	}
}

var _ = storage.NewFileURI // keep the storage import if the dialog API changes

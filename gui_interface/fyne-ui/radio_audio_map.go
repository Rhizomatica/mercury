package main

import "strings"

// radioAudioHints returns case-insensitive substrings that identify the
// TI/Burr-Brown PCM290x ("USB Audio CODEC") sound card used by Hamlib radio
// models with built-in USB audio (and SignaLink-style PCM290x interfaces).
// Returns nil for radios without built-in USB audio (e.g. FT-891, KX3, G90)
// so nothing is guessed for arbitrary external interfaces.
func radioAudioHints(modelName string) []string {
	upper := strings.ToUpper(modelName)
	for _, model := range usbAudioCodecModels {
		if strings.Contains(upper, model) {
			return []string{"usb audio codec", "pcm2901", "burr-brown"}
		}
	}
	return nil
}

// Hamlib radio models with an embedded TI/Burr-Brown PCM2901 ("USB Audio CODEC").
var usbAudioCodecModels = []string{
	"IC-705",
	"IC-7100",
	"IC-7200",
	"IC-7300",
	"IC-7410",
	"IC-7600",
	"IC-7610",
	"IC-9700",
	"FT-710",
	"FT-991",
	"FTDX10",
	"FTDX-10",
	"FTDX101",
	"FTDX-101",
	"TS-590",
	"TS-890",
}

// matchUniqueAudioDevice returns the single item matching any hint (checked
// against both ID and Name) if and only if exactly one live enumerated device
// matches.  "(not connected)" placeholders (and PulseAudio ".monitor" loopback
// sources when isCapture is true) are ignored.
func matchUniqueAudioDevice(items []optionItem, hints []string, isCapture bool) (optionItem, bool) {
	if len(hints) == 0 {
		return optionItem{}, false
	}
	var matched optionItem
	hits := 0
	for _, it := range items {
		if strings.HasSuffix(it.Name, " (not connected)") || strings.HasPrefix(it.ID, "__unresolved__:") {
			continue
		}
		haystackName := strings.ToLower(it.Name)
		haystackID := strings.ToLower(it.ID)
		if isCapture && (strings.HasSuffix(haystackID, ".monitor") || strings.HasPrefix(haystackName, "monitor of ")) {
			continue
		}
		found := false
		for _, h := range hints {
			if strings.Contains(haystackName, h) || strings.Contains(haystackID, h) {
				found = true
				break
			}
		}
		if found {
			if hits == 0 {
				matched = it
			}
			hits++
		}
	}
	if hits != 1 {
		return optionItem{}, false
	}
	return matched, true
}

// autoSelectAudioForRadio returns suggested capture and playback device IDs
// (and friendly display names) when a built-in USB-audio radio is chosen and
// the current selection is still unset/default or an unresolved ALSA mismatch.
// Explicit valid user selections are never overridden.
func autoSelectAudioForRadio(modelName, curCapture, curPlayback string,
	captureItems, playbackItems []optionItem) (newCapture, newPlayback, capName, playName string, changed bool) {
	hints := radioAudioHints(modelName)
	if len(hints) == 0 {
		return curCapture, curPlayback, "", "", false
	}
	newCapture = curCapture
	newPlayback = curPlayback
	if curCapture == "" || curCapture == "default" || strings.HasPrefix(curCapture, "__unresolved__:") {
		if m, ok := matchUniqueAudioDevice(captureItems, hints, true); ok {
			newCapture = m.ID
			capName = m.Name
			changed = true
		}
	}
	if curPlayback == "" || curPlayback == "default" || strings.HasPrefix(curPlayback, "__unresolved__:") {
		if m, ok := matchUniqueAudioDevice(playbackItems, hints, false); ok {
			newPlayback = m.ID
			playName = m.Name
			changed = true
		}
	}
	return newCapture, newPlayback, capName, playName, changed
}

package main

import "strings"

// formatAudioError translates low-level driver errors (PulseAudio/ALSA/WASAPI)
// into an actionable English message for the operator while keeping the
// underlying driver detail available below.
func formatAudioError(raw string) string {
	raw = strings.TrimSpace(raw)
	if raw == "" {
		return "The audio device could not be started. Check that your radio is powered on and connected, or review Settings -> Soundcards."
	}
	lower := strings.ToLower(raw)

	switch {
	case strings.Contains(lower, "no such entity") ||
		strings.Contains(lower, "no such file or directory") ||
		strings.Contains(lower, "device not found") ||
		strings.Contains(lower, "element not found"):
		return "Could not find the configured radio/audio interface.\nCheck that your radio is powered on and connected via USB, or choose another device in Settings -> Soundcards.\n\nDetails: " + raw

	case strings.Contains(lower, "device or resource busy") ||
		strings.Contains(lower, "resource busy") ||
		strings.Contains(lower, "ebusy"):
		return "The audio device is currently in use by another program.\nClose other audio or digital-mode apps and try again.\n\nDetails: " + raw

	case strings.Contains(lower, "connection refused") ||
		strings.Contains(lower, "pa_context_connect") ||
		strings.Contains(lower, "pulseaudio"):
		return "Could not connect to the audio service (PulseAudio/PipeWire).\nCheck that your desktop audio service is running, or switch Audio Subsystem in Settings -> Soundcards.\n\nDetails: " + raw

	case strings.Contains(lower, "permission denied") ||
		strings.Contains(lower, "access denied"):
		return "Permission denied opening the audio device.\nCheck your audio permissions or choose another device in Settings -> Soundcards.\n\nDetails: " + raw

	default:
		return raw + "\n\nCheck that your radio/audio interface is powered on and connected, or review Settings -> Soundcards."
	}
}

// formatTimestampedLog prefixes every line of a (possibly multi-line) log
// message with ts so multi-line entries remain grep-friendly in ui.log.
func formatTimestampedLog(ts, msg string) string {
	if msg == "" {
		return ""
	}
	trailingNL := strings.HasSuffix(msg, "\n")
	trimmed := strings.TrimSuffix(msg, "\n")
	lines := strings.Split(trimmed, "\n")
	var b strings.Builder
	for i, line := range lines {
		b.WriteString(ts)
		b.WriteString(line)
		if i+1 < len(lines) || trailingNL {
			b.WriteByte('\n')
		}
	}
	return b.String()
}

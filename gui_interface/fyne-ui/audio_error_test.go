package main

import (
	"strings"
	"testing"
)

func TestFormatAudioError(t *testing.T) {
	cases := []struct {
		raw  string
		want string
	}{
		{"", "powered on and connected"},
		{"playback: pa_stream_connect_playback: (5) No such entity", "Could not find the configured radio/audio interface"},
		{"playback: snd_pcm_open: (-2) No such file or directory", "Could not find the configured radio/audio interface"},
		{"capture: Device or resource busy", "in use by another program"},
		{"playback: pa_context_connect: Connection refused", "audio service"},
		{"capture: Permission denied", "Permission denied"},
		{"Invalid argument", "Settings -> Soundcards"},
	}
	for _, tc := range cases {
		got := formatAudioError(tc.raw)
		if !strings.Contains(got, tc.want) {
			t.Fatalf("formatAudioError(%q) = %q, want substring %q", tc.raw, got, tc.want)
		}
		if tc.raw != "" && !strings.Contains(got, tc.raw) {
			t.Fatalf("formatAudioError(%q) dropped original detail: %q", tc.raw, got)
		}
	}
}

func TestFormatTimestampedLog(t *testing.T) {
	ts := "2026-12-15 12:00:00.000 "
	cases := []struct {
		msg  string
		want string
	}{
		{"", ""},
		{"single line\n", ts + "single line\n"},
		{"no newline", ts + "no newline"},
		{"line one\nline two\n", ts + "line one\n" + ts + "line two\n"},
		{"a\nb\nc", ts + "a\n" + ts + "b\n" + ts + "c"},
	}
	for _, tc := range cases {
		if got := formatTimestampedLog(ts, tc.msg); got != tc.want {
			t.Fatalf("formatTimestampedLog(%q) = %q, want %q", tc.msg, got, tc.want)
		}
	}
}

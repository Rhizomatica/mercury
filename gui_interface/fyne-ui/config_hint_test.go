package main

import (
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
)

func withFlatpakInfo(t *testing.T, present bool) {
	t.Helper()
	path := filepath.Join(t.TempDir(), ".flatpak-info")
	if present {
		if err := os.WriteFile(path, []byte(""), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	old := flatpakInfoPath
	flatpakInfoPath = path
	t.Cleanup(func() { flatpakInfoPath = old })
}

func TestConfigSearchHintInsideFlatpak(t *testing.T) {
	withFlatpakInfo(t, true)
	hint := configSearchHint()
	if !strings.Contains(hint, "copy it to the path above") {
		t.Fatalf("Flatpak hint should point at the displayed sandbox path, got %q", hint)
	}
	if strings.Contains(hint, "~/.config/mercury/") {
		t.Fatalf("Flatpak hint must not name the host config folder, got %q", hint)
	}
}

func TestConfigSearchHintOutsideFlatpak(t *testing.T) {
	withFlatpakInfo(t, false)
	hint := configSearchHint()
	switch runtime.GOOS {
	case "windows":
		if !strings.Contains(hint, "next to mercury-ui.exe") {
			t.Fatalf("Windows hint changed unexpectedly: %q", hint)
		}
	case "darwin":
		if !strings.Contains(hint, "copy it to the path above") {
			t.Fatalf("macOS hint changed unexpectedly: %q", hint)
		}
	default:
		if !strings.Contains(hint, "~/.config/mercury/") {
			t.Fatalf("Linux hint should name ~/.config/mercury/, got %q", hint)
		}
	}
}

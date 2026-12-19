//go:build mercury_embedded

package main

import (
	"os"
	"path/filepath"
	"testing"
)

func TestParseUserDirsDownload(t *testing.T) {
	cases := []struct {
		name string
		text string
		home string
		want string
		ok   bool
	}{
		{
			name: "localised name",
			text: "XDG_DESKTOP_DIR=\"$HOME/Desktop\"\nXDG_DOWNLOAD_DIR=\"$HOME/Transferências\"\n",
			home: "/home/ana",
			want: "/home/ana/Transferências",
			ok:   true,
		},
		{
			name: "braced home",
			text: "XDG_DOWNLOAD_DIR=\"${HOME}/Téléchargements\"\n",
			home: "/home/léo",
			want: "/home/léo/Téléchargements",
			ok:   true,
		},
		{
			name: "absolute",
			text: "XDG_DOWNLOAD_DIR=\"/srv/descarregados\"\n",
			home: "/home/ana",
			want: "/srv/descarregados",
			ok:   true,
		},
		{
			name: "home itself, trailing slash",
			text: "XDG_DOWNLOAD_DIR=\"$HOME/\"\n",
			home: "/home/ana",
			want: "/home/ana",
			ok:   true,
		},
		{
			name: "no download line",
			text: "XDG_DOCUMENTS_DIR=\"$HOME/Documents\"\n",
			home: "/home/ana",
			ok:   false,
		},
		{
			name: "empty value",
			text: "XDG_DOWNLOAD_DIR=\"\"\n",
			home: "/home/ana",
			ok:   false,
		},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			got, ok := parseUserDirsDownload(c.text, c.home)
			if ok != c.ok {
				t.Fatalf("ok = %v, want %v", ok, c.ok)
			}
			if got != c.want {
				t.Fatalf("dir = %q, want %q", got, c.want)
			}
		})
	}
}

// A desktop whose download folder is not called Downloads must still be found,
// because inside the sandbox the home directory is temporary.
func TestXDGDownloadDirFromUserDirs(t *testing.T) {
	home := t.TempDir()
	want := filepath.Join(home, "Transferências")
	if err := os.MkdirAll(want, 0o755); err != nil {
		t.Fatal(err)
	}
	conf := t.TempDir()
	body := "XDG_DOWNLOAD_DIR=\"$HOME/Transferências\"\n"
	if err := os.WriteFile(filepath.Join(conf, "user-dirs.dirs"), []byte(body), 0o644); err != nil {
		t.Fatal(err)
	}
	t.Setenv("HOME", home)
	t.Setenv("XDG_CONFIG_HOME", conf)
	t.Setenv("XDG_DOWNLOAD_DIR", "")

	got, ok := xdgDownloadDir()
	if !ok {
		t.Fatal("xdgDownloadDir found nothing")
	}
	if got != want {
		t.Fatalf("dir = %q, want %q", got, want)
	}
	if dir := defaultBroadcastRxDir(); dir != want {
		t.Fatalf("defaultBroadcastRxDir = %q, want %q", dir, want)
	}
}

func TestDefaultBroadcastRxDirPrefersEnv(t *testing.T) {
	want := t.TempDir()
	t.Setenv("XDG_DOWNLOAD_DIR", want)
	if got := defaultBroadcastRxDir(); got != want {
		t.Fatalf("defaultBroadcastRxDir = %q, want %q", got, want)
	}
}

// Without a configured download folder the old behaviour holds: ~/Downloads
// when it exists, else the home directory.
func TestDefaultBroadcastRxDirFallbacks(t *testing.T) {
	home := t.TempDir()
	t.Setenv("HOME", home)
	t.Setenv("XDG_CONFIG_HOME", t.TempDir())
	t.Setenv("XDG_DOWNLOAD_DIR", "")

	if got, want := defaultBroadcastRxDir(), home; got != want {
		t.Fatalf("with no Downloads: defaultBroadcastRxDir = %q, want %q", got, want)
	}

	dl := filepath.Join(home, "Downloads")
	if err := os.MkdirAll(dl, 0o755); err != nil {
		t.Fatal(err)
	}
	want := dl
	if real, err := filepath.EvalSymlinks(dl); err == nil {
		want = real
	}
	if got := defaultBroadcastRxDir(); got != want {
		t.Fatalf("with Downloads: defaultBroadcastRxDir = %q, want %q", got, want)
	}
}

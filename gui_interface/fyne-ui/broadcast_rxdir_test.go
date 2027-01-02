//go:build mercury_embedded

package main

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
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
// when it exists, else a dedicated folder, never the home directory itself.
func TestDefaultBroadcastRxDirFallbacks(t *testing.T) {
	withFlatpakInfo(t, false)
	home := t.TempDir()
	t.Setenv("HOME", home)
	t.Setenv("XDG_CONFIG_HOME", t.TempDir())
	t.Setenv("XDG_DOWNLOAD_DIR", "")

	dedicated := filepath.Join(home, "MercuryReceived")
	if got := defaultBroadcastRxDir(); got != dedicated {
		t.Fatalf("with no Downloads: defaultBroadcastRxDir = %q, want %q", got, dedicated)
	}
	if !isDir(dedicated) {
		t.Fatalf("expected %q to be created", dedicated)
	}
	// xdg-user-dirs points a disabled folder at $HOME: not a receive folder.
	t.Setenv("XDG_DOWNLOAD_DIR", home)
	if got := defaultBroadcastRxDir(); got != dedicated {
		t.Fatalf("with XDG_DOWNLOAD_DIR=$HOME: defaultBroadcastRxDir = %q, want %q", got, dedicated)
	}
	t.Setenv("XDG_DOWNLOAD_DIR", "")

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

func withMountInfo(t *testing.T, text string) {
	t.Helper()
	path := filepath.Join(t.TempDir(), "mountinfo")
	if err := os.WriteFile(path, []byte(text), 0o644); err != nil {
		t.Fatal(err)
	}
	old := mountInfoPath
	mountInfoPath = path
	t.Cleanup(func() { mountInfoPath = old })
}

func TestMountTargets(t *testing.T) {
	text := "1 2 3 4 /home/ana/My\\040Files rw - btrfs x rw\n" +
		"a line too short\n" +
		"2 3 4 5 /sys rw - sysfs y rw\n"
	want := []string{"/home/ana/My Files", "/sys"}
	got := mountTargets(text)
	if len(got) != len(want) {
		t.Fatalf("mountTargets = %q, want %q", got, want)
	}
	for i := range want {
		if got[i] != want[i] {
			t.Fatalf("mountTargets[%d] = %q, want %q", i, got[i], want[i])
		}
	}
}

// Inside the sandbox Flatpak exports no XDG_DOWNLOAD_DIR and hides the host's
// user-dirs.dirs, so the granted directory is recognised by its mount.
func TestSandboxDownloadMount(t *testing.T) {
	withFlatpakInfo(t, true)
	home := t.TempDir()
	granted := filepath.Join(home, "Transferências")
	if err := os.MkdirAll(granted, 0o755); err != nil {
		t.Fatal(err)
	}
	state := filepath.Join(home, ".var", "app", "org.rhizomatica.mercury")
	if err := os.MkdirAll(state, 0o755); err != nil {
		t.Fatal(err)
	}
	fixture := strings.Join([]string{
		fmt.Sprintf("2533 2302 0:41 /@home/ana/.var/app/org.rhizomatica.mercury %s rw,nosuid master:53 - btrfs /dev/sda1 rw", state),
		fmt.Sprintf("2534 2302 0:41 /@home/ana/.local/state %s rw,nosuid master:53 - btrfs /dev/sda1 rw", filepath.Join(home, ".local", "state")),
		fmt.Sprintf("2535 2302 0:27 /@home/ana/Transferências %s rw,nosuid master:1 - btrfs /dev/sdb2 rw", granted),
		"2536 2302 0:22 / /usr rw - overlay overlay rw",
	}, "\n")
	withMountInfo(t, fixture)

	got, ok := sandboxDownloadMount(home)
	if !ok || got != granted {
		t.Fatalf("sandboxDownloadMount = %q, %v, want %q, true", got, ok, granted)
	}

	t.Setenv("HOME", home)
	t.Setenv("XDG_CONFIG_HOME", t.TempDir())
	t.Setenv("XDG_DOWNLOAD_DIR", "")
	if dir := defaultBroadcastRxDir(); dir != granted {
		t.Fatalf("defaultBroadcastRxDir = %q, want %q", dir, granted)
	}
}

func TestSandboxDownloadMountOutsideFlatpak(t *testing.T) {
	withFlatpakInfo(t, false)
	home := t.TempDir()
	granted := filepath.Join(home, "Transferências")
	if err := os.MkdirAll(granted, 0o755); err != nil {
		t.Fatal(err)
	}
	withMountInfo(t, fmt.Sprintf("2535 2302 0:27 /@home/ana/Transferências %s rw - btrfs /dev/sdb2 rw", granted))
	if dir, ok := sandboxDownloadMount(home); ok {
		t.Fatalf("sandboxDownloadMount = %q outside Flatpak, want none", dir)
	}
}

func TestSandboxDownloadMountAmbiguousOverride(t *testing.T) {
	withFlatpakInfo(t, true)
	home := t.TempDir()
	dl := filepath.Join(home, "Transferências")
	docs := filepath.Join(home, "Documents")
	for _, d := range []string{dl, docs} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	fixture := strings.Join([]string{
		fmt.Sprintf("2535 2302 0:27 /@home/ana/Documents %s rw,nosuid - btrfs /dev/sdb2 rw", docs),
		fmt.Sprintf("2536 2302 0:27 /@home/ana/Transferências %s rw,nosuid - btrfs /dev/sdb2 rw", dl),
	}, "\n")
	withMountInfo(t, fixture)

	if dir, ok := sandboxDownloadMount(home); ok {
		t.Fatalf("sandboxDownloadMount = %q with multiple mounts, want none", dir)
	}

	dataHome := filepath.Join(t.TempDir(), "data")
	t.Setenv("HOME", home)
	t.Setenv("XDG_CONFIG_HOME", t.TempDir())
	t.Setenv("XDG_DOWNLOAD_DIR", "")
	t.Setenv("XDG_DATA_HOME", dataHome)

	want := filepath.Join(dataHome, "downloads")
	if got := defaultBroadcastRxDir(); got != want {
		t.Fatalf("defaultBroadcastRxDir = %q, want %q", got, want)
	}
	if !isDir(want) {
		t.Fatalf("expected persistent fallback dir %q to be created", want)
	}
}

func TestDefaultBroadcastRxDirFlatpakPersistentFallback(t *testing.T) {
	withFlatpakInfo(t, true)
	withMountInfo(t, "2536 2302 0:22 / /usr rw - overlay overlay rw\n")

	home := t.TempDir()
	dataHome := filepath.Join(t.TempDir(), "data")
	t.Setenv("HOME", home)
	t.Setenv("XDG_CONFIG_HOME", t.TempDir())
	t.Setenv("XDG_DOWNLOAD_DIR", "")
	t.Setenv("XDG_DATA_HOME", dataHome)

	wantData := filepath.Join(dataHome, "downloads")
	if got := defaultBroadcastRxDir(); got != wantData {
		t.Fatalf("with XDG_DATA_HOME: defaultBroadcastRxDir = %q, want %q", got, wantData)
	}
	if !isDir(wantData) {
		t.Fatalf("expected persistent fallback dir %q to be created", wantData)
	}

	t.Setenv("XDG_DATA_HOME", "")
	wantState := filepath.Join(home, ".local", "state", "mercury", "downloads")
	if got := defaultBroadcastRxDir(); got != wantState {
		t.Fatalf("without XDG_DATA_HOME: defaultBroadcastRxDir = %q, want %q", got, wantState)
	}
	if !isDir(wantState) {
		t.Fatalf("expected persistent fallback dir %q to be created", wantState)
	}
}

func TestDefaultBroadcastRxDirFlatpakSkipsHomeXDG(t *testing.T) {
	withFlatpakInfo(t, true)
	withMountInfo(t, "2536 2302 0:22 / /usr rw - overlay overlay rw\n")

	home := t.TempDir()
	dataHome := filepath.Join(t.TempDir(), "data")
	t.Setenv("HOME", home)
	t.Setenv("XDG_CONFIG_HOME", t.TempDir())
	t.Setenv("XDG_DOWNLOAD_DIR", home)
	t.Setenv("XDG_DATA_HOME", dataHome)

	want := filepath.Join(dataHome, "downloads")
	if got := defaultBroadcastRxDir(); got != want {
		t.Fatalf("with XDG_DOWNLOAD_DIR=$HOME: defaultBroadcastRxDir = %q, want %q", got, want)
	}
	if !isDir(want) {
		t.Fatalf("expected persistent fallback dir %q to be created", want)
	}
}

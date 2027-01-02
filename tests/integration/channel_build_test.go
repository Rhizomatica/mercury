package integration

import (
	"os"
	"path/filepath"
	"runtime"
	"testing"
	"time"
)

func TestBuildChPublishesOnlySuccessfulLinks(t *testing.T) {
	if runtime.GOOS == "windows" {
		t.Skip("uses a shell stand-in for gcc")
	}
	root := t.TempDir()
	dir := filepath.Join(root, "modem", "freedv")
	if err := os.MkdirAll(dir, 0755); err != nil {
		t.Fatal(err)
	}
	dst := filepath.Join(dir, "ch")
	write := func(name, contents string) {
		t.Helper()
		if err := os.WriteFile(name, []byte(contents), 0755); err != nil {
			t.Fatal(err)
		}
	}
	write(dst, "previous")
	past := time.Now().Add(-time.Hour)
	if err := os.Chtimes(dst, past, past); err != nil {
		t.Fatal(err)
	}
	write(filepath.Join(dir, "ch.c"), "replacement")
	// Simulate a linker that has written its output before it fails. No
	// concurrent processes or assumptions about linker timing are needed.
	write(filepath.Join(root, "gcc"), `#!/bin/sh
set -eu
while [ "$1" != -o ]; do shift; done
cp ch.c "$2"
chmod +x "$2"
test "$LINK_RESULT" = ok
`)
	t.Setenv("PATH", root+string(os.PathListSeparator)+os.Getenv("PATH"))
	check := func(want string) {
		t.Helper()
		data, err := os.ReadFile(dst)
		if err != nil || string(data) != want {
			t.Fatalf("published ch = %q, %v; want %q", data, err, want)
		}
	}
	t.Setenv("LINK_RESULT", "fail")
	if _, err := buildCh(root); err == nil {
		t.Fatal("broken build succeeded")
	}
	check("previous")
	t.Setenv("LINK_RESULT", "ok")
	if got, err := buildCh(root); err != nil || got != dst {
		t.Fatalf("buildCh = %q, %v; want %q", got, err, dst)
	}
	check("replacement")
	t.Setenv("LINK_RESULT", "fail")
	if _, err := buildCh(root); err != nil {
		t.Fatalf("current ch should be reused: %v", err)
	}
}

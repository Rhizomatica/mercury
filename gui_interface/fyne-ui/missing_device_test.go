package main

import "testing"

func TestWithMissingSelected(t *testing.T) {
	items := []optionItem{{ID: "a", Name: "A"}}
	if got := withMissingSelected(items, "a"); len(got) != 1 {
		t.Fatalf("present device must not be duplicated: %v", got)
	}
	for _, s := range []string{"", "default"} {
		if got := withMissingSelected(items, s); len(got) != 1 {
			t.Fatalf("%q must not add an entry: %v", s, got)
		}
	}
	got := withMissingSelected(items, "usb-codec")
	if len(got) != 2 || got[1].ID != "usb-codec" || got[1].Name != "usb-codec (not connected)" {
		t.Fatalf("missing device not kept: %v", got)
	}
	if len(items) != 1 {
		t.Fatal("input slice modified")
	}
	if got := withMissingSelected(nil, "x"); len(got) != 1 {
		t.Fatalf("empty list: %v", got)
	}
}

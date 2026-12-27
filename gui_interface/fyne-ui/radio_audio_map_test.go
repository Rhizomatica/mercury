package main

import "testing"

func TestRadioAudioHints(t *testing.T) {
	for _, name := range []string{
		"Icom IC-7300", "Icom IC-705", "Icom IC-9700",
		"Yaesu FT-991", "Yaesu FT-710", "Yaesu FTDX10", "Yaesu FTDX-10", "Yaesu FTDX101D",
		"Kenwood TS-590SG", "Kenwood TS-890S",
	} {
		if h := radioAudioHints(name); len(h) == 0 {
			t.Fatalf("expected USB audio hints for %q", name)
		}
	}
	for _, name := range []string{"Yaesu FT-891", "Elecraft KX3", "Xiegu G90", "Dummy"} {
		if h := radioAudioHints(name); len(h) != 0 {
			t.Fatalf("expected no built-in USB audio hints for %q, got %v", name, h)
		}
	}
}

func TestAutoSelectAudioForRadio(t *testing.T) {
	caps := []optionItem{
		{ID: "alsa_input.pci-0000_00_1f.3.analog-stereo", Name: "Built-in Audio Analog Stereo"},
		{ID: "alsa_input.usb-Burr-Brown_from_TI_USB_Audio_CODEC-00.analog-stereo", Name: "PCM2901 Audio Codec Analog Stereo"},
	}
	plays := []optionItem{
		{ID: "alsa_output.pci-0000_00_1f.3.analog-stereo", Name: "Built-in Audio Analog Stereo"},
		{ID: "alsa_output.usb-Burr-Brown_from_TI_USB_Audio_CODEC-00.analog-stereo", Name: "PCM2901 Audio Codec Analog Stereo"},
	}

	c, p, cn, pn, changed := autoSelectAudioForRadio("Icom IC-7300", "", "default", caps, plays)
	if !changed || c != caps[1].ID || p != plays[1].ID || cn != caps[1].Name || pn != plays[1].Name {
		t.Fatalf("expected IC-7300 auto-select, got c=%q p=%q cn=%q pn=%q changed=%v", c, p, cn, pn, changed)
	}

	// Never override an explicit user choice.
	c2, p2, _, _, changed2 := autoSelectAudioForRadio("Icom IC-7300", "custom-cap", "custom-play", caps, plays)
	if changed2 || c2 != "custom-cap" || p2 != "custom-play" {
		t.Fatalf("must not override explicit choice: c=%q p=%q changed=%v", c2, p2, changed2)
	}

	// Ambiguous (two USB Audio CODECs): do not guess.
	dupCaps := append(caps, optionItem{ID: "{0.0.1}.{2}", Name: "Microphone (2- USB Audio CODEC )"})
	c3, _, _, _, changed3 := autoSelectAudioForRadio("Icom IC-7300", "", "custom-play", dupCaps, plays)
	if changed3 || c3 != "" {
		t.Fatalf("must not guess when two codecs match: c=%q changed=%v", c3, changed3)
	}

	// Ignore "(not connected)" placeholders.
	withPlaceholder := append(caps, optionItem{ID: "old-usb-codec", Name: "PCM2901 Audio Codec (not connected)"})
	c4, _, _, _, changed4 := autoSelectAudioForRadio("Icom IC-7300", "", "custom-play", withPlaceholder, plays)
	if !changed4 || c4 != caps[1].ID {
		t.Fatalf("should ignore placeholder and pick live codec: c=%q changed=%v", c4, changed4)
	}

	// Ignore PulseAudio ".monitor" sink-loopback sources so a real single
	// radio codec (input + output.monitor) is uniquely matched for capture!
	pulseCapsWithMonitor := append(caps, optionItem{
		ID:   "alsa_output.usb-Burr-Brown_from_TI_USB_Audio_CODEC-00.analog-stereo.monitor",
		Name: "Monitor of PCM2901 Audio Codec Analog Stereo",
	})
	c5, p5, _, _, changed5 := autoSelectAudioForRadio("Icom IC-7300", "__unresolved__:plughw:2,0", "default", pulseCapsWithMonitor, plays)
	if !changed5 || c5 != caps[1].ID || p5 != plays[1].ID {
		t.Fatalf("should skip .monitor and replace __unresolved__: c=%q p=%q changed=%v", c5, p5, changed5)
	}
}

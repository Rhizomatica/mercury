package integration

import (
	"bytes"
	"context"
	"encoding/binary"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"testing"
	"time"
)

// ChannelParams describes one direction of the simulated channel.
//
// Fading names the multipath profile.  It is passed to the channel tool as
// --<Fading>, so it must be a name that tool accepts in full.  For ch it is
// "mpg", "mpp" or "mpd" (modem/freedv/ch.c).  For watterson it is any name
// from `utils/watterson_test --list-presets`, e.g. "ccir-poor" or "itur-mm"
// (standard: CCIR 520-2 / ITU-R F.1487 values, Gaussian Doppler spectrum), or
// the legacy "good", "moderate", "poor", "flutter", "mpg", "mpp", "mpd"
// (Butterworth taps; see docs/CHANNEL-MODEL.md).  The watterson
// "mpg"/"mpp"/"mpd" are that tool's own legacy channels, not ch's sample
// files: ch's MPP is 2 ms, watterson's is 1 ms.  requireChFading checks the
// name against the selected engine before the bench starts, and logs a
// warning when a watterson run uses one of the three legacy mp* names.
type ChannelParams struct {
	No_dBHz      float64
	FreqOffsetHz float64
	Gain         float64
	Fading       string // multipath profile name; see the type comment
	Engine       string // "" or "ch" = codec2 ch.c; "watterson" = utils/watterson_test

	// Distinguishes the two directions' fading realisations.
	//
	// Both directions spawn their own channel process, and both would inherit
	// the same MERCURY_WATTERSON_SEED -- so forward and reverse would fade in
	// LOCKSTEP: one deep fade blocking the CALL and the ACCEPT at the same
	// instant, and asymmetric-link effects invisible by construction.  Real
	// paths are correlated, not identical.  Salting the seed per direction
	// keeps a pinned run exactly reproducible while making the two paths
	// independent.
	SeedSalt uint32

	// SSBFiltOff runs the channel engine with --ssbfilt 0 (its passband is
	// a 2400 Hz LPF centred 1500, i.e. 300-2700 Hz on the audio axis).
	// Pairing: both channel tools add the noise BEFORE the filter and write
	// the real part, so with the filter off the real output carries the full
	// complex noise -- 3.01 dB more in-band noise at the same --No
	// (watterson_test's own help: its printed SNR3k "reads 3.01 dB high"
	// that way).  args() takes those 3.01 dB off the --No it passes, so a
	// filter-on and a filter-off arm at the same No_dBHz carry the same
	// in-band SNR and can be compared directly; --complexout would pair
	// them the other way.  No_dBHz is the in-band-equivalent No.
	//
	// ch and watterson_test take the flag; pathsim does not (it speaks
	// --snr), so args() only emits it for those.
	SSBFiltOff bool

	// The run's channel seed and how it was chosen (seed_test.go): fixed,
	// random or pinned.  "" for params not built by channelParamsFor.
	SeedMode string
	Seed     uint32
}

func DefaultChannelParams() ChannelParams {
	return ChannelParams{No_dBHz: -100, FreqOffsetHz: 0, Gain: 1.0}
}

// ssbfiltRealNoiseDB: with --ssbfilt 0 and real output, the in-band noise is
// this much higher at the same --No, because both channel tools add the noise
// before the filter.  args() takes it off the filter-off arm's --No so two
// arms at one No_dBHz pair in band.  See ChannelParams.SSBFiltOff.
const ssbfiltRealNoiseDB = 3.01

func (p ChannelParams) args() []string {
	if p.Engine == "pathsim" {
		// pathsim (AE4JY PathSim port) speaks --snr, not --No, and its SNR is
		// referenced to the MEASURED signal RMS (own convention, roughly 2-3 dB
		// harsher than SNR3k at matched numbers — do not mix scales).  For this
		// engine No_dBHz carries the pathsim-native SNR in dB directly.
		a := []string{"--snr", fmt.Sprintf("%.2f", p.No_dBHz)}
		if p.Fading != "" {
			a = append(a, "--"+p.Fading)
		}
		return a
	}
	no := p.No_dBHz
	if p.SSBFiltOff {
		no -= ssbfiltRealNoiseDB
	}
	a := []string{
		"--No", fmt.Sprintf("%.2f", no),
		"--freq", fmt.Sprintf("%.2f", p.FreqOffsetHz),
		"--gain", fmt.Sprintf("%.4f", p.Gain),
	}
	if p.Fading != "" {
		a = append(a, "--"+p.Fading)
	}
	if p.SSBFiltOff {
		a = append(a, "--ssbfilt", "0")
	}
	return a
}

// buildWatterson builds utils/watterson_test (the fixed Watterson HF channel)
// and returns its path.  Used when MERCURY_CH_ENGINE=watterson.
func buildWatterson(repoRoot string) (string, error) {
	dst := filepath.Join(repoRoot, "utils", "watterson_test")
	cmd := exec.Command("make", "watterson_test")
	cmd.Dir = filepath.Join(repoRoot, "utils")
	out, err := cmd.CombinedOutput()
	if err != nil {
		return "", fmt.Errorf("build watterson_test: %v\n%s", err, string(out))
	}
	if !executableExists(dst) {
		return "", fmt.Errorf("watterson_test built but not found at %s", dst)
	}
	return dst, nil
}

// chFadingFile maps ch's multipath profiles to the sample file each one loads
// (see MPG/MPP/MPD_FADING_FILE_NAME in modem/freedv/ch.c).
var chFadingFile = map[string]string{
	"mpg": "slow_fading_samples.float",   // 0.1 Hz Doppler, 0.5 ms delay
	"mpp": "fast_fading_samples.float",   // 1.0 Hz Doppler, 2.0 ms delay
	"mpd": "faster_fading_samples.float", // 2.0 Hz Doppler, 4.0 ms delay
}

// requireChFading fails loudly when a requested multipath profile has no sample
// file, instead of letting the run produce meaningless results.
//
// This is worth a preflight check because of how ch fails: given --mpg with no
// slow_fading_samples.float, it prints octave instructions and EXITS.  The
// bridge then carries no audio at all, every mode fails at every SNR, and the
// run looks exactly like a channel too harsh to decode.  A sweep was read that
// way once -- five "fading breaks broadcast" results that were really five
// missing-file errors.  Only the repo's 1.0 Hz file ships, so --mpg and --mpd
// hit this by default.
//
// Only the ch engine loads these files.  watterson and pathsim take their own
// profile names (good, moderate, poor, ...), so checking those against ch's
// table rejected every fading run on those engines as an unknown profile.
//
// The watterson engine gets its own preflight (requireWattersonFading): the
// tool is run once on an empty input with the exact arguments the bench will
// pass, and the test fails with the tool's stderr if it exits non-zero.  The
// bridge cannot do this check itself: it respawns a dead child and would run
// a misspelt preset as a channel carrying no audio at all.
func requireChFading(t *testing.T, repoRoot string, params ChannelParams) {
	t.Helper()
	if params.Engine == "watterson" {
		requireWattersonFading(t, repoRoot, params)
		return
	}
	fading := params.Fading
	if fading == "" || (params.Engine != "" && params.Engine != "ch") {
		return
	}
	name, ok := chFadingFile[fading]
	if !ok {
		t.Fatalf("unknown ch fading profile %q (want mpg, mpp or mpd)", fading)
	}
	path := filepath.Join(repoRoot, "modem", "freedv", "unittest", name)
	if _, err := os.Stat(path); err != nil {
		t.Skipf("ch fading profile %q needs %s, which is not present.\n"+
			"Generate it (~100 MB, needs octave + the signal package) with:\n"+
			"  cd modem/freedv/original_docs/octave && octave --no-gui -qf --eval "+
			"'pkg load signal; ch_fading(\"%s\", 8000, %s, 8000*800)'",
			fading, path, path, chFadingDoppler[fading])
	}
}

var chFadingDoppler = map[string]string{"mpg": "0.1", "mpp": "1.0", "mpd": "2.0"}

// requireWattersonFading checks every watterson preset name this run will use
// (params.Fading and the MERCURY_CH_FADING_FWD / _REV overrides) by running
// utils/watterson_test with it on an empty input.  Fails the test with the
// tool's stderr if the tool exits non-zero.
func requireWattersonFading(t *testing.T, repoRoot string, params ChannelParams) {
	t.Helper()
	names := map[string]bool{}
	if params.Fading != "" {
		names[params.Fading] = true
	}
	for _, k := range []string{"MERCURY_CH_FADING_FWD", "MERCURY_CH_FADING_REV"} {
		if v := os.Getenv(k); v != "" && v != "none" {
			names[v] = true
		}
	}
	if len(names) == 0 {
		return
	}
	bin, err := buildWatterson(repoRoot)
	if err != nil {
		t.Fatal(err)
	}
	for name := range names {
		if err := wattersonPreflight(bin, name); err != nil {
			t.Fatalf("watterson fading profile %q: %v", name, err)
		}
		if note := legacyWattersonNote(name); note != "" {
			t.Logf("%s", note)
		}
	}
}

// legacyWattersonChannels describes the three watterson presets whose names
// collide with ch's profiles: the tool's own legacy Butterworth channels (delay
// of the second path, Butterworth cutoff) against ch's sample files of the same
// name (delay, Gaussian Doppler spread; see chFadingFile and chFadingDoppler).
var legacyWattersonChannels = map[string]struct{ watterson, ch string }{
	"mpg": {"0.5 ms, 0.1 Hz cutoff", "0.5 ms, 0.1 Hz spread"},
	"mpp": {"1 ms, 1.0 Hz cutoff", "2 ms, 1.0 Hz spread"},
	"mpd": {"2 ms, 2.0 Hz cutoff", "4 ms, 2.0 Hz spread"},
}

// legacyWattersonNote returns a warning for a watterson run on mpg, mpp or
// mpd, and "" for every other name.  The three names are accepted so that
// results measured on them stay reproducible, but they are easy to mistake
// for ch's profiles or for the standard channels, and they are neither.
func legacyWattersonNote(name string) string {
	c, ok := legacyWattersonChannels[name]
	if !ok {
		return ""
	}
	return fmt.Sprintf("WARNING: watterson --%s is this tool's LEGACY channel: two paths, %s, Butterworth-shaped taps.\n"+
		"  It is NOT codec2 ch's %s (%s, Gaussian Doppler taps from ch's sample file)\n"+
		"  and NOT a CCIR 520-2 / ITU-R F.1487 channel.  The standard set is ccir-good, ccir-moderate,\n"+
		"  ccir-poor, ccir-flutter and itur-* (utils/watterson_test --list-presets); see docs/CHANNEL-MODEL.md.",
		name, c.watterson, strings.ToUpper(name), c.ch)
}

// TestWattersonLegacyNote: the three legacy mp* names get the warning and
// carry the standard names; every other preset name gets none.
func TestWattersonLegacyNote(t *testing.T) {
	for _, name := range []string{"mpg", "mpp", "mpd"} {
		note := legacyWattersonNote(name)
		for _, want := range []string{"--" + name, "LEGACY", "Butterworth", "ccir-poor", "NOT codec2 ch"} {
			if !strings.Contains(note, want) {
				t.Errorf("%s: note lacks %q:\n%s", name, want, note)
			}
		}
	}
	for _, name := range []string{"ccir-poor", "itur-mm", "poor", "good", ""} {
		if note := legacyWattersonNote(name); note != "" {
			t.Errorf("%q: unexpected note:\n%s", name, note)
		}
	}
}

// wattersonPreflight runs the watterson tool on an empty input with the preset
// given the way ChannelParams.args passes it (--NAME) and returns an error
// carrying the tool's stderr when it exits non-zero.  The tool rejects unknown
// names, abbreviations (--itur-m) and mixed spectra with exit status 1, so a
// name that passes here is the channel the bench will run.  Takes a few ms.
func wattersonPreflight(bin, name string) error {
	cmd := exec.Command(bin, os.DevNull, os.DevNull, "--"+name, "--No", "-20")
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("%s %s %s --%s --No -20: %v\n%s",
			filepath.Base(bin), os.DevNull, os.DevNull, name, err, stderr.String())
	}
	return nil
}

// boundedBuffer keeps the first limit bytes written to it and counts the rest.
// It holds a channel process's stderr, which is a few report lines per run.
type boundedBuffer struct {
	buf     bytes.Buffer
	limit   int
	dropped int
}

func (b *boundedBuffer) Write(p []byte) (int, error) {
	room := b.limit - b.buf.Len()
	switch {
	case room <= 0:
		b.dropped += len(p)
	case len(p) <= room:
		b.buf.Write(p)
	default:
		b.buf.Write(p[:room])
		b.dropped += len(p) - room
	}
	return len(p), nil
}

func (b *boundedBuffer) String() string {
	if b.dropped > 0 {
		return fmt.Sprintf("%s... (%d more bytes dropped)", b.buf.String(), b.dropped)
	}
	return b.buf.String()
}

func buildCh(repoRoot string) (string, error) {
	dir := filepath.Join(repoRoot, "modem", "freedv")
	dst := filepath.Join(dir, "ch")
	// Rebuild when ch.c or the library is newer: a ch left from before an
	// option was added (--seed) would refuse the run.
	if executableExists(dst) && !newerThan(dst, filepath.Join(dir, "ch.c"), filepath.Join(dir, "libfreedvdata.a")) {
		return dst, nil
	}
	// Other test processes can start ch while we rebuild it. Keep the
	// previous executable in place until the linker has finished.
	tmp, err := os.MkdirTemp(dir, ".ch-build-")
	if err != nil {
		return "", fmt.Errorf("prepare ch build: %w", err)
	}
	defer os.RemoveAll(tmp)
	cmd := exec.Command("gcc", "-Wall", "-O2", "-std=gnu11", "-I.", "-o",
		filepath.Join(filepath.Base(tmp), "ch"), "ch.c", "-L.", "-lfreedvdata", "-lm")
	cmd.Dir = dir
	out, err := cmd.CombinedOutput()
	if err != nil {
		return "", fmt.Errorf("build ch: %v\n%s", err, string(out))
	}
	if err := os.Rename(filepath.Join(tmp, "ch"), dst); err != nil {
		return "", fmt.Errorf("publish ch: %w", err)
	}
	return dst, nil
}

// directionParams splits a link into its two directions, each with its own
// seed salt and the MERCURY_CH_*_FWD / _REV overrides, for both the FIFO
// bridge and the sock bench.
func directionParams(params ChannelParams) (fwd, rev ChannelParams) {
	// Per-direction No override to reproduce an ASYMMETRIC link, e.g. the OTA
	// estacao6<->estacao10 case (workable forward, ~5 dB weaker reverse that
	// kills ACK survival).  A->B is forward (caller's data); B->A is reverse
	// (callee's ACKs).  MERCURY_CH_NO_FWD / MERCURY_CH_NO_REV (dBHz) override
	// each direction; unset = symmetric params.No_dBHz.  ch: SNR3k = -No - 14.82.
	fwd, rev = params, params
	fwd.SeedSalt, rev.SeedSalt = 1, 2
	if v := os.Getenv("MERCURY_CH_NO_FWD"); v != "" {
		if f, err := strconv.ParseFloat(v, 64); err == nil {
			fwd.No_dBHz = f
		}
	}
	if v := os.Getenv("MERCURY_CH_NO_REV"); v != "" {
		if f, err := strconv.ParseFloat(v, 64); err == nil {
			rev.No_dBHz = f
		}
	}
	// Per-direction fading profile (any name the engine accepts, see
	// ChannelParams.Fading; "none" disables fading on that direction).  Mimics
	// the OTA: a workable forward path and a harsher-faded reverse/ACK path.
	if v := os.Getenv("MERCURY_CH_FADING_FWD"); v != "" {
		fwd.Fading = v
		if v == "none" {
			fwd.Fading = ""
		}
	}
	if v := os.Getenv("MERCURY_CH_FADING_REV"); v != "" {
		rev.Fading = v
		if v == "none" {
			rev.Fading = ""
		}
	}
	// Per-direction carrier offset (Hz): the transmitter's frequency error as
	// the receiver sees it, passed to the channel process as --freq.  A real
	// mistuned link is asymmetric -- two radios with independent references
	// put the offset on one direction only -- and that is the case the
	// acquisition's capture window is about (docs/ACQUISITION-WINDOWS.md).
	if v := os.Getenv("MERCURY_CH_FREQ_FWD"); v != "" {
		if f, err := strconv.ParseFloat(v, 64); err == nil {
			fwd.FreqOffsetHz = f
		}
	}
	if v := os.Getenv("MERCURY_CH_FREQ_REV"); v != "" {
		if f, err := strconv.ParseFloat(v, 64); err == nil {
			rev.FreqOffsetHz = f
		}
	}
	return fwd, rev
}

// newerThan: is any of srcs modified after dst?
func newerThan(dst string, srcs ...string) bool {
	d, err := os.Stat(dst)
	if err != nil {
		return true
	}
	for _, src := range srcs {
		if st, err := os.Stat(src); err == nil && st.ModTime().After(d.ModTime()) {
			return true
		}
	}
	return false
}

type channelBridge struct {
	cancel context.CancelFunc
	wg     sync.WaitGroup
}

func startChannelBridge(ctx context.Context, chBin string,
	aTX, bRX, bTX, aRX string, params ChannelParams) *channelBridge {

	bridgeCtx, cancel := context.WithCancel(ctx)
	cb := &channelBridge{cancel: cancel}

	fwd, rev := directionParams(params)

	cb.wg.Add(2)
	go func() { defer cb.wg.Done(); runChannelDir(bridgeCtx, chBin, aTX, bRX, fwd) }()
	go func() { defer cb.wg.Done(); runChannelDir(bridgeCtx, chBin, bTX, aRX, rev) }()

	return cb
}

func (cb *channelBridge) Close() {
	cb.cancel()
	cb.wg.Wait()
}

const blockSamples = 160
const blockS32 = blockSamples * 4 // 640 bytes s32le
const blockS16 = blockSamples * 2 // 320 bytes int16 s16le

func runChannelDir(ctx context.Context, chBin, txPath, rxPath string, params ChannelParams) {
	for {
		if err := runChannelDirOnce(ctx, chBin, txPath, rxPath, params); err != nil {
			return
		}
		select {
		case <-ctx.Done():
			return
		default:
		}
	}
}

func runChannelDirOnce(ctx context.Context, chBin, txPath, rxPath string, params ChannelParams) error {
	txFD, err := waitForFIFOOpen(ctx, txPath, syscall.O_RDONLY|syscall.O_NONBLOCK)
	if err != nil {
		return err
	}

	rxFD, err := waitForFIFOOpen(ctx, rxPath, syscall.O_WRONLY|syscall.O_NONBLOCK)
	if err != nil {
		syscall.Close(txFD)
		return err
	}

	// Use "-" (stdin/stdout) for BOTH engines.  Passing "/dev/stdout" made
	// watterson_test fopen() a SEPARATE fully-buffered stream, so its
	// `if (fout == stdout) fflush()` guard was false and output was never
	// flushed — it dribbled out only when the 4 KB stdio buffer filled, adding
	// ~seconds of latency that broke the real-time connect handshake.  With "-"
	// fout == stdout, the per-block fflush fires, and watterson streams like ch.
	inArg, outArg := "-", "-"
	chCmd := exec.CommandContext(ctx, chBin, inArg, outArg)
	chCmd.Args = append(chCmd.Args, params.args()...)
	chCmd.Dir = filepath.Dir(chBin) // so --fading_dir 'unittest' resolves
	// Keep the child's stderr: its banner (the fading seed, which is how an
	// unpinned run is replayed), its path report and exit summary, and the
	// reason if it refuses to start.  Printed when the child exits.
	chStderr := &boundedBuffer{limit: 16 * 1024}
	chCmd.Stderr = chStderr
	// Each direction its own noise and fading realisation (see SeedSalt and
	// seed_test.go).
	seedArgs, seedEnv := params.seedArgsEnv()
	chCmd.Args = append(chCmd.Args, seedArgs...)
	if seedEnv != nil {
		chCmd.Env = seedEnv
	}

	chStdin, err := chCmd.StdinPipe()
	if err != nil {
		syscall.Close(txFD)
		syscall.Close(rxFD)
		return err
	}
	chStdout, err := chCmd.StdoutPipe()
	if err != nil {
		chStdin.Close()
		syscall.Close(txFD)
		syscall.Close(rxFD)
		return err
	}
	if err := chCmd.Start(); err != nil {
		chStdin.Close()
		chStdout.Close()
		syscall.Close(txFD)
		syscall.Close(rxFD)
		return err
	}

	done := make(chan struct{})
	go func() {
		select {
		case <-ctx.Done():
			chStdin.Close()
			chStdout.Close()
			syscall.Close(txFD)
			syscall.Close(rxFD)
		case <-done:
		}
	}()

	// Two independent streaming pumps instead of a write/read lockstep:
	// ch consumes and produces 160-sample blocks but its internal pipe
	// buffering must not be coupled to our scheduling.  The TX pump reads
	// whatever Mercury wrote (a whole burst arrives much faster than real
	// time), converts s32le→s16le and streams it into ch; the RX pump
	// streams ch output back as s32le into the peer's capture FIFO.

	var inBytes, outBytes, droppedBytes int64
	pumpDone := make(chan error, 2)

	// Diagnosis: is the bridge itself falling behind real time?  inBytes is
	// s32 read off the sender's TX FIFO, outBytes s32 written to the peer's
	// capture FIFO; both are 4 bytes per 8 kHz sample, so their difference is
	// audio that entered the channel and has not been delivered yet.
	if os.Getenv("MERCURY_CH_DIAG") != "" {
		t0 := time.Now()
		go func() {
			tk := time.NewTicker(time.Second)
			defer tk.Stop()
			for {
				select {
				case <-ctx.Done():
					return
				case <-tk.C:
					in := atomic.LoadInt64(&inBytes)
					out := atomic.LoadInt64(&outBytes)
					fmt.Printf("CHDIAG %-14s %7.3f keyed=%.2fs delivered=%.2fs dropped=%.2fs\n",
						filepath.Base(txPath), time.Since(t0).Seconds(),
						float64(in)/4/8000, float64(out)/4/8000,
						float64(atomic.LoadInt64(&droppedBytes))/4/8000)
				}
			}
		}()
	}

	go func() { // TX FIFO -> ch stdin, paced at real-time 8 kHz
		// A sound card consumes 8 kHz continuously whether or not the
		// operator is transmitting, so the channel -- and the receiver
		// behind it -- sees an unbroken sample stream.  Feed ch the same
		// way: one 160-sample block every 20 ms, taken from Mercury's TX
		// FIFO when it has audio and silence when it does not.
		//
		// Handing ch only the bursts, as this pump used to, leaves the
		// peer's demodulator holding the tail of each burst: it needs a
		// whole nin() block to run, the burst ends part-way through one,
		// and no further audio arrives to complete it until the next
		// transmission -- a full retry period later.  That is not a
		// throughput detail, it inverts the connect handshake.  Measured
		// on this harness at seed 6: the answerer had every sample of the
		// caller's CALL by t=4.0 s, decoded it at t=12.2 s (when the
		// caller's *second* CALL began arriving), and keyed its ACCEPT at
		// t=12.9 s -- inside the caller's 11.7-15.4 s transmission, where
		// a half-duplex radio is deaf. Every round, so the connect never
		// completed and the failure looked like a modem bug.
		//
		// Feeding silence also advances the fading process in wall-clock
		// time instead of only while somebody transmits, which is what
		// the Watterson model assumes.
		buf := make([]byte, 64*1024)
		s16 := make([]byte, blockS16)
		var pending []byte // s16le drained from the FIFO, not yet fed to ch
		carry := 0
		deadline := time.Now()

		for {
			select {
			case <-ctx.Done():
				pumpDone <- ctx.Err()
				return
			default:
			}

			// Drain whatever Mercury has written; a whole burst lands
			// far faster than real time and queues up here.
			for {
				n, err := syscall.Read(txFD, buf[carry:])
				if n > 0 {
					n += carry
					whole := n &^ 3 // s32le sample alignment
					for i := 0; i < whole/4; i++ {
						v := int32(binary.LittleEndian.Uint32(buf[i*4 : i*4+4]))
						var b [2]byte
						binary.LittleEndian.PutUint16(b[:], uint16(int16(v>>16)))
						pending = append(pending, b[0], b[1])
					}
					atomic.AddInt64(&inBytes, int64(whole))
					carry = n - whole
					copy(buf[:carry], buf[whole:n])
					continue
				}
				if err == syscall.EAGAIN || (err == nil && n == 0) {
					break // nothing queued right now
				}
				pumpDone <- err
				return
			}

			// One block per 20 ms on an absolute clock.
			now := time.Now()
			if deadline.Before(now) {
				deadline = now
			}
			time.Sleep(deadline.Sub(now))
			deadline = deadline.Add(20 * time.Millisecond)

			if len(pending) >= blockS16 {
				copy(s16, pending[:blockS16])
				pending = pending[blockS16:]
				if len(pending) == 0 {
					pending = nil
				}
			} else {
				// Idle (or a burst that ends mid-block): silence.
				n := copy(s16, pending)
				for i := n; i < blockS16; i++ {
					s16[i] = 0
				}
				pending = nil
			}

			if _, werr := chStdin.Write(s16); werr != nil {
				pumpDone <- werr
				return
			}
		}
	}()

	go func() { // ch stdout -> RX FIFO
		// The TX pump above already meters audio into ch at 8 kHz, so ch
		// emits at real time and this side only has to forward.  The
		// absolute-clock sleep is kept as a backstop against ch emitting a
		// burst of blocks after a scheduling hiccup: without it the peer
		// could decode and reply while the sender still holds PTT, and the
		// half-duplex RX path would discard the reply.
		s16 := make([]byte, blockS16)
		s32 := make([]byte, blockS32)
		deadline := time.Now()
		for {
			n, err := io.ReadFull(chStdout, s16)
			if n > 0 {
				whole := n &^ 1
				for i := 0; i < whole/2; i++ {
					v := int16(binary.LittleEndian.Uint16(s16[i*2 : i*2+2]))
					binary.LittleEndian.PutUint32(s32[i*4:i*4+4], uint32(int32(v)<<16))
				}
				// Absolute-clock pacing: one 160-sample block per 20 ms.
				now := time.Now()
				if deadline.Before(now) {
					deadline = now // idle gap: restart the pacing clock
				}
				time.Sleep(deadline.Sub(now))
				deadline = deadline.Add(20 * time.Millisecond)

				// Deliver, or DROP -- never queue.  A receiver that is not
				// listening (half-duplex: it is transmitting) loses the audio
				// on a real link; there is no buffer in the air holding it
				// back for later.  Retrying here until the peer drains turns
				// the FIFO into exactly such a buffer: the peer stops reading
				// while it transmits, this pump stalls, and the backlog is
				// handed over AFTER its PTT drops -- past the flush that was
				// meant to discard it.  The peer then decodes a burst that
				// left the air seconds earlier and answers into a window that
				// has already closed.  This is a fidelity principle, not a
				// measured regression: a radio has no such buffer.
				//
				// So write what the kernel takes and discard the rest, which
				// is what the radio does.
				written := 0
				for written < whole*2 {
					wn, werr := syscall.Write(rxFD, s32[written:whole*2])
					if wn > 0 {
						written += wn
						continue
					}
					if werr == syscall.EAGAIN {
						atomic.AddInt64(&droppedBytes, int64(whole*2-written))
						break
					}
					if werr != nil {
						pumpDone <- werr
						return
					}
				}
				atomic.AddInt64(&outBytes, int64(written))
			}
			if err != nil {
				pumpDone <- err
				return
			}
		}
	}()

	err = <-pumpDone
	fmt.Printf("channel bridge %s->%s: %d bytes in, %d bytes out (%v)\n",
		filepath.Base(txPath), filepath.Base(rxPath),
		atomic.LoadInt64(&inBytes), atomic.LoadInt64(&outBytes), err)

	close(done)
	chStdin.Close()
	chStdout.Close()
	chCmd.Process.Kill()
	chCmd.Wait()
	syscall.Close(txFD)
	syscall.Close(rxFD)
	if s := chStderr.String(); s != "" {
		fmt.Printf("channel process %s %v stderr:\n%s", filepath.Base(chBin), chCmd.Args, s)
	}

	select {
	case <-ctx.Done():
		return ctx.Err()
	default:
	}
	// A child that ended by itself with a non-zero status (not our Kill
	// above, which shows as a signal) refused its arguments or hit an error;
	// it would do the same on every respawn.  Stop this direction and say so,
	// instead of respawning it hundreds of times per second with no trace, a
	// run that then looks exactly like a channel too harsh to decode.
	if st := chCmd.ProcessState; st != nil && st.Exited() && st.ExitCode() != 0 {
		err := fmt.Errorf("channel process %s exited with status %d; not respawning",
			filepath.Base(chBin), st.ExitCode())
		fmt.Printf("channel bridge %s->%s: %v\n", filepath.Base(txPath), filepath.Base(rxPath), err)
		return err
	}
	return nil
}

func s32toS16block(s32, s16 []byte) {
	for i := 0; i < blockSamples; i++ {
		v := int32(binary.LittleEndian.Uint32(s32[i*4 : i*4+4]))
		binary.LittleEndian.PutUint16(s16[i*2:i*2+2], uint16(int16(v>>16)))
	}
}

// The filter-off arm's --No is ssbfiltRealNoiseDB lower, so a filter-on and
// a filter-off arm at one No_dBHz carry the same in-band SNR
// (ChannelParams.SSBFiltOff).  Pinned: a regression here silently makes every
// SSB-filter A/B 3 dB apart, which is what the #717 review found.
func TestChannelArgsPairTheSSBFilterArms(t *testing.T) {
	on := ChannelParams{No_dBHz: -24, Gain: 1}.args()
	off := ChannelParams{No_dBHz: -24, Gain: 1, SSBFiltOff: true}.args()
	if got := chanArgValue(t, on, "--No"); got != "-24.00" {
		t.Fatalf("filter on: --No %s, want -24.00", got)
	}
	if got := chanArgValue(t, off, "--No"); got != "-27.01" {
		t.Fatalf("filter off: --No %s, want -27.01", got)
	}
	if got := chanArgValue(t, off, "--ssbfilt"); got != "0" {
		t.Fatalf("filter off: --ssbfilt %s, want 0", got)
	}
	// pathsim speaks --snr and takes no --ssbfilt: args() must not emit the
	// flag for it, whatever SSBFiltOff says (the transfer test refuses the mix).
	ps := ChannelParams{No_dBHz: 10, Engine: "pathsim", SSBFiltOff: true}.args()
	for _, a := range ps {
		if a == "--ssbfilt" {
			t.Fatalf("pathsim args carry --ssbfilt: %v", ps)
		}
	}
	if got := chanArgValue(t, ps, "--snr"); got != "10.00" {
		t.Fatalf("pathsim: --snr %s, want 10.00", got)
	}
}

func chanArgValue(t *testing.T, args []string, flag string) string {
	t.Helper()
	for i, a := range args {
		if a == flag && i+1 < len(args) {
			return args[i+1]
		}
	}
	t.Fatalf("%s not in %v", flag, args)
	return ""
}

func s16toS32block(s16, s32 []byte) {
	for i := 0; i < blockSamples; i++ {
		v := int16(binary.LittleEndian.Uint16(s16[i*2 : i*2+2]))
		binary.LittleEndian.PutUint32(s32[i*4:i*4+4], uint32(int32(v)<<16))
	}
}

package integration

// Receive diversity on the FIFO bridge (#532, docs/RX-DIVERSITY.md).
//
// MERCURY_TEST_DIVERSITY=1 gives station B a second receiver, as an SDR on
// the LAN would be: A's transmissions reach it through their OWN channel
// process (the forward channel's settings, its own fading seed: an antenna
// that fades independently), B's own transmissions reach it at full strength
// (it sits next to B's transmitter), and the mix goes to B's [diversity]
// input after a delay standing for the SDR's buffering and the network:
// as GQRX sends it (raw 48 kHz S16LE mono, 20 ms per datagram), or with
// MERCURY_TEST_DIVERSITY=rtp as a ka9q-radio channel does (RTP, 48 kHz
// S16BE mono, 20 ms per packet).
//
//   MERCURY_TEST_DIVERSITY=1        turn it on (FIFO transport only)
//   MERCURY_TEST_DIVERSITY=rtp      ...with the RTP input
//   MERCURY_TEST_DIV_DELAY_MS=250   the extra receiver's delay
//   MERCURY_TEST_DIV_NO=<dBHz>      its noise (default: the forward channel's)
//
// The main path is untouched: A's and B's TX FIFOs are teed, and the bridge
// reads the copies.  So the same seed with and without diversity runs the
// main path over the same channel, which is the comparison that matters.

import (
	"context"
	"encoding/binary"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"
)

const divSeedSalt = 7 // the extra antenna's fading, unlike the forward channel's (1)

func diversityRequested() bool { return os.Getenv("MERCURY_TEST_DIVERSITY") != "" }
func diversityRTP() bool       { return os.Getenv("MERCURY_TEST_DIVERSITY") == "rtp" }

type diversityTap struct {
	cancel context.CancelFunc
	wg     sync.WaitGroup
	sent   int64
	mu     sync.Mutex
}

func (d *diversityTap) Close() {
	d.cancel()
	d.wg.Wait()
}

// freeUDPPort finds a UDP port nobody holds right now.
func freeUDPPort(t *testing.T) int {
	t.Helper()
	c, err := net.ListenPacket("udp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("udp port: %v", err)
	}
	p := c.LocalAddr().(*net.UDPAddr).Port
	c.Close()
	return p
}

// writeDiversityIni writes B's config: everything default but [diversity].
func writeDiversityIni(t *testing.T, port int) string {
	t.Helper()
	path := filepath.Join(t.TempDir(), "mercury-b-diversity.ini")
	body := fmt.Sprintf("[diversity]\nenabled = true\nudp_port = %d\nudp_bind = 127.0.0.1\n"+
		"sample_rate = 48000\nchannels = 1\ndelay_ms = 300\n", port)
	if diversityRTP() {
		body = fmt.Sprintf("[diversity]\nenabled = true\ninput = rtp\nrtp_group = 127.0.0.1\n"+
			"rtp_port = %d\nsample_rate = 48000\nchannels = 1\ndelay_ms = 300\n", port)
	}
	if err := os.WriteFile(path, []byte(body), 0600); err != nil {
		t.Fatalf("write %s: %v", path, err)
	}
	return path
}

// startDiversityTap tees aTX and bTX (the FIFOs the stations write) and
// returns the FIFOs the bridge must read instead.
func startDiversityTap(ctx context.Context, t *testing.T, chBin, dir string,
	aTX, bTX string, fwd ChannelParams, udpPort int) (aMain, bMain string, tap *diversityTap) {
	t.Helper()
	aMain = filepath.Join(dir, "a_tx_main.fifo")
	bMain = filepath.Join(dir, "b_tx_main.fifo")
	aDiv := filepath.Join(dir, "a_tx_div.fifo")
	bDiv := filepath.Join(dir, "b_tx_div.fifo")
	aHeard := filepath.Join(dir, "div_rx_a.fifo") // A as the extra antenna hears it
	bHeard := filepath.Join(dir, "div_rx_b.fifo") // B's own TX at the extra antenna
	for _, p := range []string{aMain, bMain, aDiv, bDiv, aHeard, bHeard} {
		if err := syscall.Mkfifo(p, 0600); err != nil {
			t.Fatalf("mkfifo %s: %v", p, err)
		}
	}

	delay := 250 * time.Millisecond
	if v := os.Getenv("MERCURY_TEST_DIV_DELAY_MS"); v != "" {
		ms, err := strconv.Atoi(v)
		if err != nil || ms < 0 {
			t.Fatalf("bad MERCURY_TEST_DIV_DELAY_MS %q", v)
		}
		delay = time.Duration(ms) * time.Millisecond
	}
	divParams := fwd
	divParams.SeedSalt = divSeedSalt
	if v := os.Getenv("MERCURY_TEST_DIV_NO"); v != "" {
		no, err := strconv.ParseFloat(v, 64)
		if err != nil {
			t.Fatalf("bad MERCURY_TEST_DIV_NO %q", v)
		}
		divParams.No_dBHz = no
	}
	// B's own signal: no fading, next to no noise.
	ownParams := ChannelParams{No_dBHz: -100, Gain: 1.0, Engine: fwd.Engine,
		SeedSalt: divSeedSalt + 1, SeedMode: fwd.SeedMode, Seed: fwd.Seed}
	if ownParams.Engine == "pathsim" {
		ownParams.No_dBHz = 60 // pathsim takes --snr in dB
	}
	proto := "udp"
	if diversityRTP() {
		proto = "rtp"
	}
	t.Logf("diversity: extra receiver on %s %d, delay %v, its channel %v", proto, udpPort, delay, divParams.args())

	tctx, cancel := context.WithCancel(ctx)
	tap = &diversityTap{cancel: cancel}
	tap.wg.Add(5)
	go func() { defer tap.wg.Done(); teeFIFO(tctx, aTX, aMain, aDiv) }()
	go func() { defer tap.wg.Done(); teeFIFO(tctx, bTX, bMain, bDiv) }()
	go func() { defer tap.wg.Done(); runChannelDir(tctx, chBin, aDiv, aHeard, divParams) }()
	go func() { defer tap.wg.Done(); runChannelDir(tctx, chBin, bDiv, bHeard, ownParams) }()
	go func() { defer tap.wg.Done(); tap.forward(tctx, aHeard, bHeard, udpPort, delay) }()
	return aMain, bMain, tap
}

// teeFIFO copies everything written to src into both dst FIFOs, as it comes.
func teeFIFO(ctx context.Context, src string, dsts ...string) {
	in, err := waitForFIFOOpen(ctx, src, syscall.O_RDONLY|syscall.O_NONBLOCK)
	if err != nil {
		return
	}
	defer syscall.Close(in)
	outs := make([]int, len(dsts))
	for i := range outs {
		outs[i] = -1
	}
	defer func() {
		for _, fd := range outs {
			if fd >= 0 {
				syscall.Close(fd)
			}
		}
	}()
	buf := make([]byte, 64*1024)
	for ctx.Err() == nil {
		n, err := syscall.Read(in, buf)
		if n <= 0 {
			if err != nil && err != syscall.EAGAIN {
				return
			}
			time.Sleep(5 * time.Millisecond)
			continue
		}
		for i, d := range dsts {
			writeAllFIFO(ctx, &outs[i], d, buf[:n])
		}
	}
}

// writeAllFIFO writes p to the FIFO at path, (re)opening it as its reader
// (the channel pump) comes and goes.
func writeAllFIFO(ctx context.Context, fd *int, path string, p []byte) {
	for len(p) > 0 && ctx.Err() == nil {
		if *fd < 0 {
			f, err := waitForFIFOOpen(ctx, path, syscall.O_WRONLY|syscall.O_NONBLOCK)
			if err != nil {
				return
			}
			*fd = f
		}
		n, err := syscall.Write(*fd, p)
		if n > 0 {
			p = p[n:]
			continue
		}
		if err == syscall.EAGAIN {
			time.Sleep(2 * time.Millisecond)
			continue
		}
		syscall.Close(*fd) // EPIPE: the pump respawned; reopen
		*fd = -1
	}
}

// forward mixes the two paced channel outputs, delays the mix and sends it
// to B's extra receiver as GQRX would (48 kHz S16LE mono, 20 ms a datagram)
// or, for MERCURY_TEST_DIVERSITY=rtp, as a ka9q-radio channel would (the
// same in RTP, S16BE).
func (d *diversityTap) forward(ctx context.Context, aPath, bPath string, port int, delay time.Duration) {
	fa, err := waitForFIFOOpenReader(ctx, aPath)
	if err != nil {
		return
	}
	defer syscall.Close(fa)
	fb, err := waitForFIFOOpenReader(ctx, bPath)
	if err != nil {
		return
	}
	defer syscall.Close(fb)
	conn, err := net.DialUDP("udp", nil, &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: port})
	if err != nil {
		fmt.Printf("diversity tap: %v\n", err)
		return
	}
	defer conn.Close()

	var accA, accB []int32 // s32 samples drained, not yet mixed
	drain := func(fd int, acc *[]int32) {
		buf := make([]byte, 64*1024)
		for {
			n, _ := syscall.Read(fd, buf)
			if n <= 0 {
				return
			}
			for i := 0; i+4 <= n; i += 4 {
				*acc = append(*acc, int32(binary.LittleEndian.Uint32(buf[i:i+4])))
			}
		}
	}
	take := func(acc *[]int32, n int) []int32 {
		out := make([]int32, n)
		m := copy(out, *acc)
		*acc = (*acc)[m:]
		if len(*acc) > 4000 { // more than 0.5 s behind: catch up
			*acc = (*acc)[len(*acc)-blockSamples:]
		}
		return out
	}

	delayBlocks := int(delay / (20 * time.Millisecond))
	var line [][]int16 // the delay line, in 160-sample blocks
	prev := int16(0)
	rtp := diversityRTP()
	hdr := 0
	if rtp {
		hdr = 12
	}
	pkt := make([]byte, hdr+blockSamples*6*2)
	seq, ts, ssrc := uint16(1), uint32(1000), uint32(0x6d657263)
	deadline := time.Now()
	for ctx.Err() == nil {
		now := time.Now()
		if deadline.Before(now) {
			deadline = now
		}
		time.Sleep(deadline.Sub(now))
		deadline = deadline.Add(20 * time.Millisecond)

		drain(fa, &accA)
		drain(fb, &accB)
		a, b := take(&accA, blockSamples), take(&accB, blockSamples)
		blk := make([]int16, blockSamples)
		for i := range blk {
			v := int64(a[i]>>16) + int64(b[i]>>16)
			if v > 32767 {
				v = 32767
			} else if v < -32768 {
				v = -32768
			}
			blk[i] = int16(v)
		}
		line = append(line, blk)
		if len(line) <= delayBlocks {
			continue
		}
		out := line[0]
		line = line[1:]
		if rtp {
			pkt[0], pkt[1] = 0x80, 122 // V=2; a dynamic payload type
			binary.BigEndian.PutUint16(pkt[2:], seq)
			binary.BigEndian.PutUint32(pkt[4:], ts)
			binary.BigEndian.PutUint32(pkt[8:], ssrc)
			seq++
			ts += uint32(blockSamples * 6)
		}
		// 8 kHz -> 48 kHz, linear interpolation.
		for i, s := range out {
			for k := 0; k < 6; k++ {
				v := int32(prev) + (int32(s)-int32(prev))*int32(k+1)/6
				o := pkt[hdr+(i*6+k)*2:]
				if rtp {
					binary.BigEndian.PutUint16(o, uint16(int16(v)))
				} else {
					binary.LittleEndian.PutUint16(o, uint16(int16(v)))
				}
			}
			prev = s
		}
		if _, err := conn.Write(pkt); err == nil {
			d.mu.Lock()
			d.sent++
			d.mu.Unlock()
		}
	}
}

// waitForFIFOOpenReader opens a FIFO for reading without blocking, so the
// pump that writes it (which waits for a reader) can start.
func waitForFIFOOpenReader(ctx context.Context, path string) (int, error) {
	return waitForFIFOOpen(ctx, path, syscall.O_RDONLY|syscall.O_NONBLOCK)
}

// Datagrams sent so far, for the test's report.
func (d *diversityTap) Sent() int64 {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.sent
}

// reportDiversity checks B ran its extra receiver and says what it did: how
// many frames only it decoded, how many both did (the duplicates the filter
// dropped), and the delay it measured.
func reportDiversity(t *testing.T, logPath string, fail func(string, ...interface{})) {
	t.Helper()
	var b []byte
	for end := time.Now().Add(2 * time.Second); time.Now().Before(end); time.Sleep(100 * time.Millisecond) {
		b, _ = os.ReadFile(logPath)
		if strings.Contains(string(b), "extra receiver: audio arriving") {
			break
		}
	}
	log := string(b)
	if !strings.Contains(log, "receive diversity ON") {
		fail("B's log never said receive diversity started")
	}
	if !strings.Contains(log, "extra receiver: audio arriving") {
		fail("B's extra receiver never got audio")
	}
	// Frames the extra receiver decoded first, less those the main radio
	// decoded after it: with a fast extra receiver (MERCURY_TEST_DIV_DELAY_MS
	// near 0) it often decodes first.
	only := strings.Count(log, "frame from the extra receiver") -
		strings.Count(log, "the main radio decoded it too")
	own := strings.Count(log, "our own frame, heard back")
	t.Logf("DIVERSITY: %d of B's own frames heard back and dropped", own)
	measured := strings.Contains(log, "behind the main radio")
	t.Logf("DIVERSITY: %d frames only the extra receiver decoded; delay measured: %v", only, measured)
	for _, l := range strings.Split(log, "\n") {
		if strings.Contains(l, "frame from the extra receiver") || strings.Contains(l, "behind the main radio") ||
			strings.Contains(l, "the main radio decoded it too") {
			t.Logf("  %s", strings.TrimSpace(l))
		}
	}
	// On a clean channel both receivers decode every frame of A's, so the
	// filter must have paired at least one: that is what proves the extra
	// receiver decodes the same frames as the main radio.
	clean := os.Getenv("MERCURY_CH_FADING") == "" && os.Getenv("MERCURY_CH_NO") == "" &&
		os.Getenv("MERCURY_CH_NO_FWD") == "" && os.Getenv("MERCURY_TEST_DIV_NO") == ""
	if clean && !measured {
		fail("clean channel, yet no frame was decoded by both receivers")
	}
	// Our own frames must never come back through the extra receiver: it
	// hears B's transmissions at full strength (the tap mixes them in), and
	// only the TX guard keeps them out.  On a clean channel the main radio
	// decodes every frame of A's too (not always first), so any frame the
	// extra receiver delivered alone there would be one of B's own.
	if clean && only > 0 {
		fail("clean channel, yet the extra receiver delivered %d frames alone: B's own transmissions leaked past the TX guard", only)
	}
}

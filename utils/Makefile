# Compiler and flags
include ../config.mk

# -MMD is stripped here on purpose, and there is no -include of .d files.
#
# Every rule below compiles and links in ONE step.  With several sources and a
# single -o, gcc writes a .d per source but names them all after the OUTPUT, so
# each overwrites the last: the surviving file says "test_foo: last_unit.c" and
# records no headers at all.  It buys nothing.
#
# It also actively broke the build.  Including such a .d makes its contents a
# prerequisite of the binary, and a bare $^ then handed a .h to the compiler as
# a source ("unknown type name 'uint8_t'" out of a perfectly good header).  It
# only bit on a REBUILD -- a clean checkout has no .d, so the first build
# succeeds and creates it and the second fails -- which is exactly why it got
# through CI.
#
# Real header tracking here would mean compiling to .o first; these binaries
# are cheap to rebuild, so they are simply rebuilt.  The $(filter) in each
# recipe stays as a guard in case a .d ever reappears.

CFLAGS = $(filter-out -MMD -MP,$(COMMON_CFLAGS)) -Wextra -I../common -I../modem -I../modem/mfsk -I.. -I../modem/freedv
LDFLAGS = -pthread $(FFTW3F_LDFLAGS)

ifeq ($(OS),Windows_NT)
LDFLAGS += -lws2_32
endif

 OUT = broadcast_test broadcast_diag_tx broadcast_diag_rx watterson_test acquire_vs_decode acq_tuning_sweep qam16_papr_sweep rung_sweep diversity_sweep resync_gap_probe burst_train_probe psk_sweep psk_file

# CPU-cost instruments.  Linux/macOS only: they time with
# clock_gettime(CLOCK_PROCESS_CPUTIME_ID), which mingw-w64 does not provide
# (undefined reference to clock_gettime at link).  They are development tools
# for profiling the RX path, so there is nothing to gain from porting them to
# the Windows build -- just exclude them and keep the cross-compile green.
ifneq ($(OS),Windows_NT)
OUT += resampler_bench rxcost_bench idle_cpu_probe modem_cpu_probe ldpc_speed acq_fold_paired

# bcast_file_tool talks to Mercury's broadcast port with BSD sockets
# (<arpa/inet.h>, <netinet/tcp.h>, unistd read/write), which mingw-w64 does not
# have -- Windows wants winsock2.  It is a development/diagnostic tool for
# driving a broadcast file transfer without the UI, so there is nothing to gain
# from porting it; the UI on Windows uses the same code in-process over CGo.
OUT += bcast_file_tool
endif

# Keys for the optional encryption: only where this build found libsodium
# (config.mk, ARQ_CRYPTO).
ifneq ($(findstring ARQ_HAVE_CRYPTO,$(CRYPTO_CFLAGS)),)
OUT += mercury_keygen
endif

# Default target
all: $(OUT)

# Rebuild the tools when their flags change (BUILD_CONFIG, see config.mk).  The
# recipes filter $^, so these never reach the compiler.
$(OUT): $(BUILD_CONFIG)

broadcast_test: broadcast_test.c ../datalink_broadcast/kiss.c
	$(CC) $(CFLAGS) -I../datalink_broadcast -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

broadcast_diag_tx: broadcast_diag_tx.c ../datalink_broadcast/kiss.c ../modem/framer.c
	$(CC) $(CFLAGS) -I../datalink_broadcast -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

broadcast_diag_rx: broadcast_diag_rx.c ../datalink_broadcast/kiss.c ../modem/framer.c
	$(CC) $(CFLAGS) -I../datalink_broadcast -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

watterson_test: watterson_test.c ../common/watterson.c ../common/mercury_prng.c
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

mercury_keygen: mercury_keygen.c
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) $(CRYPTO_LDFLAGS)

# Clean up build artifacts
clean:
	rm -f $(OUT) mercury_keygen $(addsuffix .exe, $(OUT)) *.d

# Run the program
run: broadcast_test
	./broadcast_test 127.0.0.1 8300

# Drives the real freedv OFDM modems (not a model) to separate acquisition
# failures from decode failures.  chanutil puts it on the project's own
# Watterson channel so its numbers are comparable with other instruments'.
acquire_vs_decode: acquire_vs_decode.c bench_common.c chanutil.c ../common/watterson.c ../common/mercury_prng.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) ../modem/freedv/libfreedvdata.a $(LDFLAGS) -lm

# Sweeps the acquisition knobs (timing_mx_thresh, bad_uw_errors) around the
# ofdm_mode.c defaults and reports acq/del per SNR with a noise-only
# false-sync control per row.  The companion to the findings doc: below the
# fringe, acquisition is the floor, and this is where its tuning lives.
acq_tuning_sweep: acq_tuning_sweep.c bench_common.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) ../modem/freedv/libfreedvdata.a $(LDFLAGS) -lm

# Sweeps a baseband frequency offset through the acquisition search and
# reports, per offset, the acquisition rate, the acceptance metric and the
# frequency estimate the search produced.  The offset question the
# threshold sweep left open.
offset_acq_sweep: offset_acq_sweep.c bench_common.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) ../modem/freedv/libfreedvdata.a $(LDFLAGS) -lm

# Self-check for the analytic frequency shift: a pure tone, whose shifted
# form is known in closed form.  The offset study's instrument has to pass
# this before any offset number is believed.
shift_selftest: shift_selftest.c bench_common.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) ../modem/freedv/libfreedvdata.a $(LDFLAGS) -lm

# QAM16C2 under the peak-limited-radio model: TX clip variants generated
# in-chain via freedv_set_tx_clip_config, compared at EQUAL PEAK with the
# stock (unclipped) waveform and DATAC17.  Measures PAPR, delivery,
# acquisition and the modem SNR estimate per variant.  Companion to the
# findings doc; see its header for the question.
qam16_papr_sweep: qam16_papr_sweep.c bench_common.c chanutil.c ../common/watterson.c ../common/mercury_prng.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) ../modem/freedv/libfreedvdata.a $(LDFLAGS) -lm

# A shipped mode, or a candidate rung in codec2's custom slot (carriers, modem
# frames per packet, LDPC code), as a peak-limited transmitter sends it:
# delivery and goodput against the S/N of a steady carrier at the same peak.
rung_sweep: rung_sweep.c bench_common.c chanutil.c ../common/watterson.c ../common/mercury_prng.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) ../modem/freedv/libfreedvdata.a $(LDFLAGS) -lm

# Selection diversity (discussion #532): every burst through two Watterson
# channels that differ only in their fading seed, one receiver each; delivery
# by receiver A, B, and either.
diversity_sweep: diversity_sweep.c bench_common.c chanutil.c ../common/watterson.c ../common/mercury_prng.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) ../modem/freedv/libfreedvdata.a $(LDFLAGS) -lm

# The PSK rungs (modem/psk): psk_sweep, delivery against S/N on the
# project's Watterson channel; psk_file, known frames to and from raw audio
# for on-air recordings.
psk_file: psk_file.c ../modem/psk/mpsk.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -I../modem/psk -o $@ $(filter %.c %.a %.o,$^) ../modem/freedv/libfreedvdata.a $(LDFLAGS) -lm

psk_sweep: psk_sweep.c bench_common.c chanutil.c ../common/watterson.c ../common/mercury_prng.c ../modem/psk/mpsk.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -I../modem/psk -o $@ $(filter %.c %.a %.o,$^) ../modem/freedv/libfreedvdata.a $(LDFLAGS) -lm

# Does the payload decoder hear a data burst that follows a control burst, and
# where may the control-plane resync (g_payload_resync_req) land?
resync_gap_probe: resync_gap_probe.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# Does one payload decoder hear N same-mode bursts sent back to back in one
# keydown (the carousel ARQ's round), and how much gap do they need?
burst_train_probe: burst_train_probe.c chanutil.c ../common/watterson.c ../common/mercury_prng.c
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) ../modem/freedv/libfreedvdata.a $(LDFLAGS) -lm

# Perf instruments for issue #162 (idle CPU on a 48 kHz Pi 4).
resampler_bench: resampler_bench.c ../audioio/resampler.c
	$(CC) $(CFLAGS) -I../audioio -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

rxcost_bench: rxcost_bench.c
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) ../modem/freedv/libfreedvdata.a $(LDFLAGS) -lm

# Idle-listen CPU per acquisition threshold (PR #455 merge condition): noise
# in, CPU seconds / false syncs / decode attempts out, per audio second so a
# Pi 4 and a desktop make directly comparable tables.
# This directory's -Wextra warns about modem_freedv.c intentionally leaving an
# advanced-open struct field unset; suppress it only for these two rules.
idle_cpu_probe: idle_cpu_probe.c bench_common.c ../modem/modem_freedv.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -Wno-missing-field-initializers -I../modem -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) ../modem/freedv/libfreedvdata.a $(LDFLAGS) -lm

modem_cpu_probe: modem_cpu_probe.c bench_common.c ../modem/modem_freedv.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -Wno-missing-field-initializers -I../modem -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) ../modem/freedv/libfreedvdata.a $(LDFLAGS) -lm

# CPU per decode of each OFDM LDPC code, failing and converging: the stock
# decoder against the fast one and each of its kernels (docs/LDPC-FAST-FINDINGS.md)
ldpc_speed: ldpc_speed.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# Regenerates modem/freedv/ldpc_phi0_lut.c from phi0.c (not part of the build):
#   make -C utils gen_phi0_lut && utils/gen_phi0_lut > modem/freedv/ldpc_phi0_lut.c
gen_phi0_lut: gen_phi0_lut.c ../modem/freedv/phi0.c
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ $^

# Feeds one generated stream to a fold-off and a fold-on receiver and
# compares them window by window.
acq_fold_paired: acq_fold_paired.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) ../modem/freedv/libfreedvdata.a $(LDFLAGS) -lm

.PHONY: all clean run

# MFSK waveform sweeps (pure DSP; no modem vtable, no ARQ)
MFSK_DSP_SRC = ../modem/mfsk/mfsk.c ../modem/mfsk/mfsk_ofdm.c ../modem/mfsk/mfsk_sync.c \
               ../modem/mfsk/mfsk_ldpc.c ../modem/mfsk/mfsk_ldpc_1_16.c ../modem/mfsk/mfsk_ldpc_2_16.c \
               ../modem/mfsk/mfsk_ldpc_3_16.c ../modem/mfsk/mfsk_ldpc_5_16.c ../modem/mfsk/mfsk_ldpc_8_16.c ../modem/mfsk/mfsk_ldpc_10_16.c ../modem/mfsk/mfsk_ldpc_4_20.c

# Both link libfreedvdata.a: they exercise the MFSK waveform against the
# FreeDV LDPC codes, so they need encode(), run_ldpc_decoder() and
# ldpc_codes_list() -- which live in codec2.c, mpdecode_core.c and
# ldpc_codes.c respectively.  Without the archive these compile and then fail
# at link, which is how they sat broken.
shortframe_sweep: shortframe_sweep.c ../modem/mfsk/mfsk.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -I../modem -I../modem/mfsk -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) -lm

# Also needs chanutil (and the Watterson channel it drives), the same set
# acquire_vs_decode links -- it sweeps the hail suffix over a faded channel.
hail_suffix_sweep: hail_suffix_sweep.c ../modem/mfsk/mfsk.c ../modem/mfsk/mfsk_ofdm.c ../modem/mfsk/mfsk_sync.c \
                   chanutil.c ../common/watterson.c ../common/mercury_prng.c ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -I../modem -I../modem/mfsk -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# The pattern detector's curves, false alarms and CPU (the NAV header's basis).
pattern_probe: pattern_probe.c ../modem/modem_mfsk.c $(MFSK_DSP_SRC) ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -O2 -I../modem -I../modem/mfsk -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# The MFSK receiver as a listening station runs it: decodes against SNR, and
# idle CPU on noise.  A cheaper receiver must keep the first.
mfsk_rx_probe: mfsk_rx_probe.c ../modem/modem_mfsk.c $(MFSK_DSP_SRC) ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -O2 -I../modem -I../modem/mfsk -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# One MFSK burst through a channel tool by file (utils/mfsk_channel_sweep.sh).
mfsk_burst_file: mfsk_burst_file.c ../modem/modem_mfsk.c $(MFSK_DSP_SRC) ../modem/freedv/libfreedvdata.a
	$(CC) $(CFLAGS) -O2 -I../modem -I../modem/mfsk -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

mfsk_puncture_sweep: mfsk_puncture_sweep.c ../modem/mfsk/mfsk_ldpc.c ../modem/mfsk/mfsk_ldpc_8_16.c
	$(CC) $(CFLAGS) -I../modem -I../modem/mfsk -o $@ $(filter %.c %.a %.o,$^) -lm
# Broadcast a file to Mercury, or receive one, over the broadcast TCP/KISS port.
BCAST_RQ_SRC = $(wildcard ../datalink_broadcast/raptorq/lib/*.c) \
               $(wildcard ../datalink_broadcast/raptorq/deps/obl/*.c)
bcast_file_tool: bcast_file_tool.c ../datalink_broadcast/bcast_file.c \
                 ../datalink_broadcast/bcast_aead.c $(BCAST_RQ_SRC)
	$(CC) $(CFLAGS) -I../datalink_broadcast -I../datalink_broadcast/raptorq/include \
	      -I../datalink_broadcast/raptorq/deps -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) \
	      $(CRYPTO_LDFLAGS) -lm

# Pull in the header dependencies generated by -MMD (see config.mk).  Each tool
# is compiled+linked in one step, so -MMD writes a .d named after the binary;
# include only those (paths are relative to this directory).

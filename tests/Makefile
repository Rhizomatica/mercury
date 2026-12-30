# Makefile for WebSocket-based UI communication
#
# Copyright (C) 2026 Rhizomatica
# Author: Pedro Messetti <pedromessetti.rhizomatica@gmail.com>
#
# This is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; either version 3, or (at your option)
# any later version.
#
# This software is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this software; see the file COPYING.  If not, write to
# the Free Software Foundation, Inc., 51 Franklin Street,
# Boston, MA 02110-1301, USA.
#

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

# Test framework
UNITY_SRC = unity/unity.c
UNITY_INC = -Iunity -Ifff
UNITY_CFLAGS = -DUNITY_SUPPORT_64

# Project includes
PROJECT_INC = -I../common -I../modem -I../modem/mfsk -I../datalink_arq -I../datalink_broadcast \
              -I../data_interfaces -I../gui_interface -I../radio_io -I../audioio/ffaudio \
              $(INIPARSER_CFLAGS)

CFLAGS = $(filter-out -MMD -MP,$(COMMON_CFLAGS)) $(UNITY_CFLAGS) $(UNITY_INC) $(PROJECT_INC)
# The carousel's payload-compression backend (#506): the vendored PPMd7.
CAR_COMP_SRC = ../datalink_arq/car_comp.c ../datalink_arq/ppmd7/Ppmd7.c ../datalink_arq/ppmd7/Ppmd7Enc.c \
               ../datalink_arq/ppmd7/Ppmd7Dec.c
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
LDFLAGS = -lpthread -lm $(SAN_LDFLAGS) $(CRYPTO_LDFLAGS) $(FFTW3F_LDFLAGS)
else
LDFLAGS = -lpthread -lrt -lm $(SAN_LDFLAGS) $(ATOMIC_LDFLAGS) $(CRYPTO_LDFLAGS) $(FFTW3F_LDFLAGS)
endif

# ARQ session encryption.  Its tests need the libsodium backend (config.mk);
# without one noise_kk.c compiles to nothing and there is nothing to test.
ARQ_CRYPTO_SRC = ../datalink_arq/arq_crypto.c ../common/noise_kk.c

# Shared mock stubs for ARQ tests
ARQ_STUBS = datalink_arq/arq_test_stubs.c

# Test executables
TEST_BINS = test_ring_buffer test_arq_protocol test_car_comp test_arq_compression test_mode_table test_arq_timing test_arq_fsm test_arq_reactor_lock \
            test_tcp_interfaces test_resampler test_pcm24 test_cap_recover test_play_recover test_device_resolve test_audio_fallback test_arq_sim \
            test_arq_conn test_arq_modem test_cfg_utils test_arq_tnc test_channel_busy \
            test_freedv_harq test_sock_wire test_rtp_wire test_rx_extra test_hl2_wire test_hl2_dsp test_virtual_clock test_watterson \
            test_mercury_prng test_bcast_file test_car_short_msg test_car_deaf_ack test_car_held_poll test_car_floor_mark \
            test_ofdm_acq test_ofdm_acq_fold test_acq_fold_switch test_rx_notch test_rx_blanker test_rx_filters_ladder test_ldpc_early_stop test_ldpc_flat test_ldpc_one_decoder test_qam64 test_tx_bpf test_acq_rotate_mul test_quisk_filter test_crc_seed test_ui_status test_ui_devices test_ui_ptt_persist test_sock_listen test_tx_pacing test_radio_port test_net_probe \
            test_radio_io_frequency test_mfsk test_rs_erasure test_carousel test_carousel_sim test_car_explore test_car_poll_size test_car_drop_rung test_car_pattern_late test_car_probe_up test_car_empty_queue test_car_rung7 test_car_deaf_mfsk_keep test_car_first_poll \
            test_mfsk_harq test_mfsk_modem test_psk_modem test_ctl_modem test_rx_inflight test_rx_metrics test_pattern_ack_detection \
            test_message_store test_message_store_io test_chan test_ui_history test_ws_protocol \
            test_monitor_frame test_rx_diversity test_gw_beacon test_station_id test_hermes_log test_audio_rt test_host test_api_host test_bcast_carousel test_bcast_rx_host
ifneq ($(strip $(CRYPTO_CFLAGS)),)
TEST_BINS += test_noise_kk test_arq_crypto test_bcast_aead
endif

# Windows unit tests: the tests below, cross-built with mingw and run under
# Wine (CI: the ut-windows-wine job in ut.yml).  The Windows build is compiled
# on every PR but never run otherwise, so this is what exercises the _WIN32
# paths (os_interop.c's mutex and event waits, among others).
#
# Only tests built from .c files alone are listed.  One that links a prebuilt
# library (FREEDV_LIB, an .o) would rebuild that library with mingw in the
# tree the native build shares.  Also left out:
#   test_hermes_log   assumes POSIX paths (/tmp, an absolute path starts '/')
#   test_bcast_aead, test_noise_kk, test_arq_crypto
#                     need libsodium, which the cross build does not link
#   the rest          do not build for Windows as they stand: POSIX-only calls
#                     (setenv, mkdtemp, poll.h, arpa/inet.h), or a recipe that
#                     does not link os_interop.c, where MUTEX_LOCK and the
#                     other Windows sync wrappers live
#
# -static goes in through EXTRA_CFLAGS, not LDFLAGS, because some recipes do
# not use LDFLAGS: without it a test needs mingw's runtime DLLs, and Wine
# exits with 53 (STATUS_DLL_NOT_FOUND) before printing anything.  mingw's gcc
# names its output test_foo.exe, so these never overwrite the native binaries.
WIN_CC ?= x86_64-w64-mingw32-gcc
WINE ?= wine
WIN_TEST_BINS = test_ring_buffer test_arq_protocol test_arq_timing test_arq_fsm test_arq_sim test_arq_conn test_arq_modem \
                test_arq_tnc test_cfg_utils test_channel_busy test_cap_recover test_play_recover test_device_resolve test_pcm24 test_dev_name test_audio_fallback \
                test_resampler test_freedv_harq test_sock_wire test_rtp_wire test_hl2_wire test_hl2_dsp \
                test_virtual_clock test_watterson test_mercury_prng test_car_short_msg test_car_deaf_ack test_car_held_poll test_car_floor_mark \
                test_carousel_sim test_car_poll_size test_car_drop_rung test_car_probe_up test_car_empty_queue test_mfsk test_mfsk_harq test_rs_erasure \
                test_rx_inflight test_rx_metrics test_sock_listen test_tx_pacing test_radio_port test_radio_io_frequency test_ui_status \
                test_ui_devices test_ui_ptt_persist test_ui_history test_ws_protocol test_message_store test_message_store_io test_chan \
                test_monitor_frame test_gw_beacon test_station_id test_api_host

.PHONY: all test test-windows clean

test-windows:
	$(MAKE) -B OS=Windows_NT CC=$(WIN_CC) EXTRA_CFLAGS=-static LDFLAGS="-lpthread -lm -lws2_32" \
	    $(WIN_TEST_BINS)
	@printf "\n=== Running Windows Unit Tests (Wine) ===\n\n"
	@fail=0; \
	for t in $(WIN_TEST_BINS); do \
		echo "--- Running $$t.exe ---"; \
		WINEDEBUG=-all $(WINE) ./$$t.exe || fail=1; \
	done; \
	if [ $$fail -ne 0 ]; then echo "WINDOWS TESTS FAILED"; exit 1; fi
	@printf "\n=== All Windows Tests Passed ===\n\n"

all: test

# Rebuild the tests when their flags change (BUILD_CONFIG, see config.mk).  The
# recipes filter $^, so these never reach the compiler.
$(TEST_BINS): $(BUILD_CONFIG)

test: $(TEST_BINS)
	@printf "\n=== Running Unit Tests ===\n\n"
	@fail=0; \
	for t in $(TEST_BINS); do \
		echo "--- Running $$t ---"; \
		./$$t || fail=1; \
	done; \
	if [ $$fail -ne 0 ]; then echo "TESTS FAILED"; exit 1; fi
	@printf "\n=== All Tests Passed ===\n\n"

# Common module tests
test_mfsk: modem/test_mfsk.c $(UNITY_SRC) ../common/mercury_prng.c ../modem/mfsk/mfsk.c ../modem/mfsk/mfsk_ofdm.c ../modem/mfsk/mfsk_sync.c ../modem/mfsk/mfsk_ldpc.c ../modem/mfsk/mfsk_ldpc_1_16.c ../modem/mfsk/mfsk_ldpc_2_16.c ../modem/mfsk/mfsk_ldpc_3_16.c ../modem/mfsk/mfsk_ldpc_5_16.c ../modem/mfsk/mfsk_ldpc_8_16.c ../modem/mfsk/mfsk_ldpc_4_20.c
	$(CC) $(CFLAGS) -I../modem -I../modem/mfsk -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

test_ring_buffer: common/test_ring_buffer.c $(UNITY_SRC) ../common/ring_buffer_posix.c ../common/os_interop.c ../common/shm_posix.c
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# Audio resampler test (offline, no sound card)
test_resampler: audioio/test_resampler.c $(UNITY_SRC) ../audioio/resampler.c
	$(CC) $(CFLAGS) -I../audioio -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# Hermes-Lite 2 transport: SSB modem and protocol-1 wire codec (offline)
test_hl2_dsp: audioio/test_hl2_dsp.c $(UNITY_SRC) ../audioio/hl2_dsp.c
	$(CC) $(CFLAGS) -I../audioio -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

test_hl2_wire: audioio/test_hl2_wire.c $(UNITY_SRC)
	$(CC) $(CFLAGS) -I../audioio -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# 24-bit packed PCM conversion test (offline, no sound card)
test_cap_recover: audioio/test_cap_recover.c $(UNITY_SRC) ../audioio/cap_recover.c
	$(CC) $(CFLAGS) -I../audioio -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

test_play_recover: audioio/test_play_recover.c $(UNITY_SRC) ../audioio/play_recover.c \
                   ../common/ring_buffer_posix.c ../common/os_interop.c ../common/shm_posix.c
	$(CC) $(CFLAGS) -I../audioio -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

test_device_resolve: audioio/test_device_resolve.c $(UNITY_SRC) ../audioio/device_resolve.c
	$(CC) $(CFLAGS) -I../audioio -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

test_pcm24: audioio/test_pcm24.c $(UNITY_SRC)
	$(CC) $(CFLAGS) -I../audioio -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# Windows device names compared without the instance number (offline)
test_dev_name: audioio/test_dev_name.c $(UNITY_SRC)
	$(CC) $(CFLAGS) -I../audioio -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

test_audio_fallback: audioio/test_audio_fallback.c $(UNITY_SRC) ../audioio/audio_fallback.c
	$(CC) $(CFLAGS) -I../audioio -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# ARQ protocol tests (frame encode/decode, utilities)
test_arq_protocol: datalink_arq/test_arq_protocol.c $(UNITY_SRC) $(ARQ_STUBS) \
                   ../common/virtual_clock.c ../datalink_arq/arq_protocol.c ../datalink_arq/arith.c
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# Monitor-mode frame reporter: a real CALL/CQ/broadcast frame in, the MONITOR
# line out.  Shares the protocol/framer stubs with the ARQ tests above.
test_monitor_frame: modem/test_monitor_frame.c $(UNITY_SRC) $(ARQ_STUBS) \
                    ../common/virtual_clock.c ../datalink_arq/arq_protocol.c ../datalink_arq/arith.c \
                    ../modem/monitor_frame.c ../modem/gw_beacon.c ../modem/station_id.c
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# Gateway beacon: frame layout and schedule (discussion #553).
test_gw_beacon: modem/test_gw_beacon.c $(UNITY_SRC) ../modem/gw_beacon.c
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# Station ID frame: the layout-3 station message (#754).
test_station_id: modem/test_station_id.c $(UNITY_SRC) ../modem/station_id.c \
                 ../modem/gw_beacon.c
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# ARQ timing tests (instrumentation recording)
test_arq_timing: datalink_arq/test_arq_timing.c $(UNITY_SRC) $(ARQ_STUBS) \
                 ../datalink_arq/arq_timing.c ../common/virtual_clock.c \
                 ../datalink_arq/arq_protocol.c \
                 ../datalink_arq/arith.c
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# The payload-compression backend (PPMd7, #506)
test_car_comp: datalink_arq/test_car_comp.c $(UNITY_SRC) $(CAR_COMP_SRC) ../datalink_arq/car_comp.h
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# What the payload compression costs a CPU (not part of `make test`): run it on
# the machine that matters (a Pi 4):  ./car_comp_bench [file ...]
car_comp_bench: datalink_arq/car_comp_bench.c $(CAR_COMP_SRC) ../datalink_arq/car_comp.h
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# The FSM test includes car_comp.c to inject model allocation failures.
# Keep it as a prerequisite, but don't compile it a second time.
test_arq_fsm: datalink_arq/test_arq_fsm.c $(UNITY_SRC) $(ARQ_STUBS) \
              ../datalink_arq/arq_fsm.c ../datalink_arq/carousel.c ../datalink_arq/rs_erasure.c $(CAR_COMP_SRC) ../common/virtual_clock.c \
              ../datalink_arq/arq_protocol.c ../datalink_arq/arq_timing.c \
              ../datalink_arq/arith.c ../datalink_arq/car_comp.h
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ $(filter-out %/car_comp.c,$(filter %.c %.a %.o,$^)) $(LDFLAGS)

# TCP TNC interface tests (command parsing, status emitters, broadcast framing)
# Uses #include "tcp_interfaces.c" — framer.c provides write_frame_header
# arq_tnc.c needed because interfaces_init() calls arq_set_tnc_callbacks()
# ../data_interfaces/tcp_interfaces.c is a PREREQUISITE, not a link argument:
# the test #includes it directly (see the top of the .c), so without it here
# make does not relink when the implementation changes and the suite silently
# re-runs the previous binary -- which is exactly how a mutation check passes
# when it should fail.  It stays off the link line ($(filter %.c %.a %.o,$^) would compile it twice).
# ../common/mercury_modes.c carries the -m/MODE index table; linking the real
# one (rather than a copy in the test) is the point -- the MODE tests assert on
# specific indexes, which is only meaningful against the shipping table.
test_tcp_interfaces: data_interfaces/test_tcp_interfaces.c $(UNITY_SRC) ../modem/framer.c \
                     ../datalink_arq/arq_tnc.c ../data_interfaces/tcp_interfaces.c \
                     ../common/ring_buffer_posix.c ../common/shm_posix.c ../common/os_interop.c \
                     ../common/mercury_modes.c $(ARQ_CRYPTO_SRC) $(CAR_COMP_SRC)
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ \
	    data_interfaces/test_tcp_interfaces.c $(UNITY_SRC) ../modem/framer.c \
	    ../datalink_arq/arq_tnc.c ../common/shm_posix.c ../common/os_interop.c \
	    ../common/mercury_modes.c $(ARQ_CRYPTO_SRC) $(CAR_COMP_SRC) $(LDFLAGS)

# Noise_KK_25519_ChaChaPoly_SHA256 against the published test vector.
test_noise_kk: common/test_noise_kk.c common/noise_kk_vectors.h $(UNITY_SRC) \
               ../common/noise_kk.c ../common/noise_kk.h
	$(CC) $(CFLAGS) -Icommon -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# Broadcast object encryption, shared with hermes-broadcast's broadcast_daemon.
test_bcast_aead: datalink_broadcast/test_bcast_aead.c $(UNITY_SRC) \
                 ../datalink_broadcast/bcast_aead.c ../datalink_broadcast/bcast_aead.h
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# ARQ session encryption: handshake sequencing, records, negotiation, overhead.
test_arq_crypto: datalink_arq/test_arq_crypto.c $(UNITY_SRC) $(ARQ_CRYPTO_SRC) $(CAR_COMP_SRC) \
                 ../common/hermes_log.c ../datalink_arq/arq_crypto.h
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# Reed-Solomon erasure code of the carousel data plane
test_rs_erasure: sim/test_rs_erasure.c ../datalink_arq/rs_erasure.c ../datalink_arq/rs_erasure.h $(UNITY_SRC)
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# The carousel data plane on the sim's channel (not run by `make test`; a
# bench, like ab_bench):  ./carousel_bench <seed> <channel> [bidir]
CAROUSEL_SIM_SRC = sim/carousel_sim.c ../datalink_arq/carousel.c ../datalink_arq/rs_erasure.c $(CAR_COMP_SRC) \
                   sim/sim_channel.c $(ARQ_STUBS) \
                   ../datalink_arq/arq_protocol.c ../datalink_arq/arith.c ../common/virtual_clock.c
# The rung a short message is asked on, on carousel.c's own static functions
test_car_short_msg: sim/test_car_short_msg.c ../datalink_arq/carousel.c $(filter-out sim/carousel_sim.c ../datalink_arq/carousel.c,$(CAROUSEL_SIM_SRC)) $(UNITY_SRC)
	$(CC) $(CFLAGS) -Isim -I../datalink_arq -I../modem/freedv -o $@ $(filter-out ../datalink_arq/carousel.c,$(filter %.c %.a %.o,$^)) $(LDFLAGS)

test_car_deaf_ack: sim/test_car_deaf_ack.c ../datalink_arq/carousel.c $(filter-out sim/carousel_sim.c ../datalink_arq/carousel.c,$(CAROUSEL_SIM_SRC)) $(UNITY_SRC)
	$(CC) $(CFLAGS) -Isim -I../datalink_arq -I../modem/freedv -o $@ $(filter-out ../datalink_arq/carousel.c,$(filter %.c %.a %.o,$^)) $(LDFLAGS)

test_car_held_poll: sim/test_car_held_poll.c ../datalink_arq/carousel.c $(filter-out sim/carousel_sim.c ../datalink_arq/carousel.c,$(CAROUSEL_SIM_SRC)) $(UNITY_SRC)
	$(CC) $(CFLAGS) -Isim -I../datalink_arq -I../modem/freedv -o $@ $(filter-out ../datalink_arq/carousel.c,$(filter %.c %.a %.o,$^)) $(LDFLAGS)

test_car_floor_mark: sim/test_car_floor_mark.c ../datalink_arq/carousel.c $(filter-out sim/carousel_sim.c ../datalink_arq/carousel.c,$(CAROUSEL_SIM_SRC)) $(UNITY_SRC)
	$(CC) $(CFLAGS) -Isim -I../datalink_arq -I../modem/freedv -o $@ $(filter-out ../datalink_arq/carousel.c,$(filter %.c %.a %.o,$^)) $(LDFLAGS)

# Every loss and sensing-failure pattern up to k on a short transfer
# (sim/car_explore.c); CAR_EXPLORE_BYTES=4000 make -B test_car_explore for a
# longer one.
test_car_explore: sim/car_explore.c $(CAROUSEL_SIM_SRC)
	$(CC) $(CFLAGS) -DCAR_SIM_BYTES=$${CAR_EXPLORE_BYTES:-600} -Isim -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# An upper bound for carousel_bench on the same channel (sim/carousel_bound.c).
carousel_bound: sim/carousel_bound.c $(CAROUSEL_SIM_SRC)
	$(CC) $(CFLAGS) -Isim -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

carousel_bench: sim/carousel_bench.c $(CAROUSEL_SIM_SRC)
	$(CC) $(CFLAGS) -Isim -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# How long a sender goes on after its receiver has everything (sim/done_tail.c):
#   ./done_tail 1 50 ctlloss:-9:-3:0.6
done_tail: sim/done_tail.c $(CAROUSEL_SIM_SRC)
	$(CC) $(CFLAGS) -Isim -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# Idle sessions at the floor, with patterns: the runs a station went 240 s
# without hearing its peer (a bench, not run by `make test`):
#   CAR_CS_DECODABLE=1 CAR_SCRIPT='A30,B30+1800000' ./floor_idle 1 100 cliff:-9:0.2
floor_idle: sim/floor_idle.c $(CAROUSEL_SIM_SRC)
	$(CC) $(CFLAGS) -Isim -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# The carousel's invariants: completes, delivers intact, never keys over the peer
test_carousel: sim/test_carousel.c $(CAROUSEL_SIM_SRC) $(UNITY_SRC)
	$(CC) $(CFLAGS) -Isim -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# A pattern keyed on time is heard when its receiver learns its own keydown's end late
test_car_pattern_late: sim/test_car_pattern_late.c $(CAROUSEL_SIM_SRC) $(UNITY_SRC)
	$(CC) $(CFLAGS) -Isim -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# The size of a poll, on carousel.c's own static functions
test_car_poll_size: sim/test_car_poll_size.c ../datalink_arq/carousel.c $(filter-out sim/carousel_sim.c ../datalink_arq/carousel.c,$(CAROUSEL_SIM_SRC)) $(UNITY_SRC)
	$(CC) $(CFLAGS) -Isim -I../datalink_arq -I../modem/freedv -o $@ $(filter-out ../datalink_arq/carousel.c,$(filter %.c %.a %.o,$^)) $(LDFLAGS)

# A bad round sends the next one a rung lower, on carousel.c's own static functions
test_car_drop_rung: sim/test_car_drop_rung.c ../datalink_arq/carousel.c $(filter-out sim/carousel_sim.c ../datalink_arq/carousel.c,$(CAROUSEL_SIM_SRC)) $(UNITY_SRC)
	$(CC) $(CFLAGS) -Isim -I../datalink_arq -I../modem/freedv -o $@ $(filter-out ../datalink_arq/carousel.c,$(filter %.c %.a %.o,$^)) $(LDFLAGS)

# A queue emptied between the check and the read, on carousel.c's own static functions
test_car_empty_queue: sim/test_car_empty_queue.c ../datalink_arq/carousel.c $(filter-out sim/carousel_sim.c ../datalink_arq/carousel.c,$(CAROUSEL_SIM_SRC)) $(UNITY_SRC)
	$(CC) $(CFLAGS) -Isim -I../datalink_arq -I../modem/freedv -o $@ $(filter-out ../datalink_arq/carousel.c,$(filter %.c %.a %.o,$^)) $(LDFLAGS)

# A receiver does not probe a faster rung from one that has delivered nothing
test_car_probe_up: sim/test_car_probe_up.c ../datalink_arq/carousel.c $(filter-out sim/carousel_sim.c ../datalink_arq/carousel.c,$(CAROUSEL_SIM_SRC)) $(UNITY_SRC)
	$(CC) $(CFLAGS) -Isim -I../datalink_arq -I../modem/freedv -o $@ $(filter-out ../datalink_arq/carousel.c,$(filter %.c %.a %.o,$^)) $(LDFLAGS)

# [arq] deaf_mfsk_keep, on carousel.c's own statics and a whole session in the sim
test_car_deaf_mfsk_keep: sim/test_car_deaf_mfsk_keep.c ../datalink_arq/carousel.c $(filter-out ../datalink_arq/carousel.c,$(CAROUSEL_SIM_SRC)) $(UNITY_SRC)
	$(CC) $(CFLAGS) -Isim -I../datalink_arq -I../modem/freedv -o $@ $(filter-out ../datalink_arq/carousel.c,$(filter %.c %.a %.o,$^)) $(LDFLAGS)

test_car_rung7: sim/test_car_rung7.c ../datalink_arq/carousel.c $(filter-out sim/carousel_sim.c ../datalink_arq/carousel.c,$(CAROUSEL_SIM_SRC)) $(UNITY_SRC)
	$(CC) $(CFLAGS) -Isim -I../datalink_arq -I../modem/freedv -o $@ $(filter-out ../datalink_arq/carousel.c,$(filter %.c %.a %.o,$^)) $(LDFLAGS)

# Two-FSM ARQ simulation harness
SIM_SRC = sim/sim_clock.c sim/sim_channel.c sim/sim_endpoint.c \
          sim/sim_translate.c sim/sim_core.c sim/sim_props.c
test_arq_sim: sim/test_arq_sim.c $(UNITY_SRC) $(ARQ_STUBS) $(SIM_SRC) \
              ../datalink_arq/arq_fsm.c ../datalink_arq/carousel.c ../datalink_arq/rs_erasure.c $(CAR_COMP_SRC) ../common/virtual_clock.c \
              ../datalink_arq/arq_protocol.c \
              ../datalink_arq/arq_timing.c ../datalink_arq/arith.c
	$(CC) $(CFLAGS) -Isim -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# [arq] first_poll_floor, on a caller alone and on two whole stations
test_car_first_poll: sim/test_car_first_poll.c ../datalink_arq/carousel.c $(UNITY_SRC) $(ARQ_STUBS) $(SIM_SRC) \
              ../datalink_arq/arq_fsm.c ../datalink_arq/rs_erasure.c $(CAR_COMP_SRC) ../common/virtual_clock.c \
              ../datalink_arq/arq_protocol.c ../datalink_arq/arq_timing.c ../datalink_arq/arith.c
	$(CC) $(CFLAGS) -Isim -I../datalink_arq -I../modem/freedv -o $@ $(filter-out ../datalink_arq/carousel.c,$(filter %.c %.a %.o,$^)) $(LDFLAGS)

# The carousel data plane through the real FSM on the two-FSM sim
test_carousel_sim: sim/test_carousel_sim.c $(UNITY_SRC) $(ARQ_STUBS) $(SIM_SRC) \
              ../datalink_arq/arq_fsm.c ../datalink_arq/carousel.c ../datalink_arq/rs_erasure.c $(CAR_COMP_SRC) ../common/virtual_clock.c \
              ../datalink_arq/arq_protocol.c \
              ../datalink_arq/arq_timing.c ../datalink_arq/arith.c
	$(CC) $(CFLAGS) -Isim -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# Deterministic A/B bench (not part of `make test`):
#   SIM_CS=400 ./ab_bench <seed> <channel> [bidir]
ab_bench: sim/ab_bench.c $(ARQ_STUBS) $(SIM_SRC) \
          ../datalink_arq/arq_fsm.c ../datalink_arq/carousel.c ../datalink_arq/rs_erasure.c $(CAR_COMP_SRC) ../common/virtual_clock.c \
          ../datalink_arq/arq_protocol.c \
          ../datalink_arq/arq_timing.c ../datalink_arq/arith.c
	$(CC) $(CFLAGS) -Isim -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# Connect/disconnect times over the two-FSM sim (not part of `make test`):
#   ./conn_bench <seed> <channel> [callee]
conn_bench: sim/conn_bench.c $(ARQ_STUBS) $(SIM_SRC) \
          ../datalink_arq/arq_fsm.c ../datalink_arq/carousel.c ../datalink_arq/rs_erasure.c $(CAR_COMP_SRC) ../common/virtual_clock.c \
          ../datalink_arq/arq_protocol.c \
          ../datalink_arq/arq_timing.c ../datalink_arq/arith.c
	$(CC) $(CFLAGS) -Isim -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# The connect handshake as a trace of what specs/connect/ConnectHandshake.tla
# models, for trace validation (specs/connect/trace_check.sh; not run by
# `make test`):  ./connect_trace <seed> [per] [connects] [calls]
connect_trace: sim/connect_trace.c $(ARQ_STUBS) $(SIM_SRC) \
          ../datalink_arq/arq_fsm.c ../datalink_arq/carousel.c ../datalink_arq/rs_erasure.c $(CAR_COMP_SRC) ../common/virtual_clock.c \
          ../datalink_arq/arq_protocol.c \
          ../datalink_arq/arq_timing.c ../datalink_arq/arith.c
	$(CC) $(CFLAGS) -Isim -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# The end of a session, as a trace of what specs/teardown/SessionTeardown.tla
# models (specs/teardown/trace_check.sh; not run by `make test`):
#   ./teardown_trace <seed> [per] [who] [sessions]
teardown_trace: sim/teardown_trace.c $(ARQ_STUBS) $(SIM_SRC) \
          ../datalink_arq/arq_fsm.c ../datalink_arq/carousel.c ../datalink_arq/rs_erasure.c $(CAR_COMP_SRC) ../common/virtual_clock.c \
          ../datalink_arq/arq_protocol.c \
          ../datalink_arq/arq_timing.c ../datalink_arq/arith.c
	$(CC) $(CFLAGS) -Isim -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# Idle sessions under the full FSM: how often the lost-peer watchdog ends one
# while frames are lost (a bench, not run by `make test`):
#   ./idle_drop <snr_db> <per> <seeds> <idle_s> [fade_hz]
idle_drop: sim/idle_drop.c $(ARQ_STUBS) $(SIM_SRC) \
          ../datalink_arq/arq_fsm.c ../datalink_arq/carousel.c ../datalink_arq/rs_erasure.c $(CAR_COMP_SRC) ../common/virtual_clock.c \
          ../datalink_arq/arq_protocol.c \
          ../datalink_arq/arq_timing.c ../datalink_arq/arith.c
	$(CC) $(CFLAGS) -Isim -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# arq_conn accessor correctness tests (single-threaded; locking verified by TSan)
test_arq_conn: datalink_arq/test_arq_conn.c $(UNITY_SRC) \
               datalink_arq/arq_conn_accessors.c
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

test_arq_modem: datalink_arq/test_arq_modem.c $(UNITY_SRC) ../datalink_arq/arq_modem.c
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

test_cfg_utils: common/test_cfg_utils.c $(UNITY_SRC) \
                ../common/cfg_utils.c ../radio_io/cm108_ptt.c \
                ../common/hermes_log.c \
                ../common/iniparser/iniparser.c ../common/iniparser/dictionary.c
	$(CC) $(CFLAGS) -I../radio_io -I../audioio \
	    -DCFG_UTILS_H_PATH='"$(abspath ../common/cfg_utils.h)"' \
	    -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# #481: real-time audio scheduling, off by default and a no-op when off
test_audio_rt: common/test_audio_rt.c $(UNITY_SRC) ../common/audio_rt.c ../common/hermes_log.c
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# A -L path that cannot be opened must say so, not fail silently.
# The test supplies the clock, to take the log past 0000Z.
test_hermes_log: common/test_hermes_log.c $(UNITY_SRC) ../common/hermes_log.c
	$(CC) $(CFLAGS) -Dclock_gettime=test_clock_gettime -Dfclose=test_fclose -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# ARQ→TNC seam test (standalone TU, no threads/bus)
# #579 regression: the TCP reactor never waits on g_sess_lock while the event
# loop holds it, blocked on a full RX ring.  Includes arq.c for its statics.
test_arq_reactor_lock: datalink_arq/test_arq_reactor_lock.c $(UNITY_SRC) ../datalink_arq/arq.c \
                       ../datalink_arq/arq_fsm.c ../datalink_arq/carousel.c ../datalink_arq/rs_erasure.c $(CAR_COMP_SRC) \
                       ../datalink_arq/arq_protocol.c ../datalink_arq/arq_timing.c ../datalink_arq/arith.c \
                       ../datalink_arq/arq_channels.c ../datalink_arq/arq_trace.c ../datalink_arq/arq_tnc.c \
                       ../common/ring_buffer_posix.c ../common/os_interop.c ../common/shm_posix.c \
                       ../common/virtual_clock.c ../common/hermes_log.c ../common/message_store.c \
                       ../common/chan.c ../common/queue.c ../modem/framer.c ../modem/station_id.c \
                       ../modem/freedv/libfreedvdata.a \
                       $(ARQ_CRYPTO_SRC)
	$(CC) $(CFLAGS) -I../modem/freedv -I.. -o $@ $(filter-out ../datalink_arq/arq.c,$(filter %.c %.a %.o,$^)) $(LDFLAGS)

# The compression negotiation in the session glue (arq.c included for its statics, #506)
test_arq_compression: datalink_arq/test_arq_compression.c $(UNITY_SRC) ../datalink_arq/arq.c \
                       ../datalink_arq/arq_fsm.c ../datalink_arq/carousel.c ../datalink_arq/rs_erasure.c $(CAR_COMP_SRC) \
                       ../datalink_arq/arq_protocol.c ../datalink_arq/arq_timing.c ../datalink_arq/arith.c \
                       ../datalink_arq/arq_channels.c ../datalink_arq/arq_trace.c ../datalink_arq/arq_tnc.c \
                       ../common/ring_buffer_posix.c ../common/os_interop.c ../common/shm_posix.c \
                       ../common/virtual_clock.c ../common/hermes_log.c ../common/message_store.c \
                       ../common/chan.c ../common/queue.c ../modem/framer.c ../modem/station_id.c \
                       ../modem/freedv/libfreedvdata.a \
                       $(ARQ_CRYPTO_SRC)
	$(CC) $(CFLAGS) -I../modem/freedv -I.. -o $@ $(filter-out ../datalink_arq/arq.c,$(filter %.c %.a %.o,$^)) $(LDFLAGS)

test_arq_tnc: datalink_arq/test_arq_tnc.c $(UNITY_SRC) ../datalink_arq/arq_tnc.c
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# Channel-busy classifier test (pure state machine, virtual clock)
test_channel_busy: modem/test_channel_busy.c $(UNITY_SRC) ../modem/channel_busy.c
	$(CC) $(CFLAGS) -I../modem -I../modem/mfsk -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# A listener's port is its own, on Windows too
test_sock_listen: common/test_sock_listen.c $(UNITY_SRC)
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# -x sock wire codec: byte-exact pin of the lockstep frame layout
test_sock_wire: audioio/test_sock_wire.c $(UNITY_SRC)
	$(CC) $(CFLAGS) -I../audioio -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# -x rtp wire codec: RTP/PT 125 layout, end packet, ka9q status TLVs
test_rtp_wire: audioio/test_rtp_wire.c $(UNITY_SRC)
	$(CC) $(CFLAGS) -I../audioio -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# The extra receiver's input (receive diversity): UDP and RTP over loopback
test_rx_extra: audioio/test_rx_extra.c $(UNITY_SRC) ../audioio/rx_extra.c ../audioio/rtp_sock.c \
               ../audioio/resampler.c ../common/ring_buffer_posix.c ../common/os_interop.c \
               ../common/shm_posix.c ../common/hermes_log.c
	$(CC) $(CFLAGS) -I../audioio -I../common -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# Virtual clock (time base for -x sock); hermes_uptime_ms stubbed in-test
test_virtual_clock: common/test_virtual_clock.c $(UNITY_SRC) ../common/virtual_clock.c
	$(CC) $(CFLAGS) -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# Channel model: pins that fading stays finite across sample rates (-I.. because
# the test includes common/watterson.h by path).
test_watterson: common/test_watterson.c $(UNITY_SRC) ../common/watterson.c ../common/mercury_prng.c
	$(CC) $(CFLAGS) -I.. -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# The channel's random source.  Pins actual output values, because the whole
# point is that a seed means the same fade on every platform.
test_mercury_prng: common/test_mercury_prng.c $(UNITY_SRC) ../common/mercury_prng.c
	$(CC) $(CFLAGS) -I.. -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# Persistent message store (JSONL append, feed/append/count/get, reload).
test_message_store: common/test_message_store.c $(UNITY_SRC) ../common/message_store.c
	$(CC) $(CFLAGS) -o $@ common/test_message_store.c $(UNITY_SRC) ../common/message_store.c $(LDFLAGS)

# The same with read and write errors (message_store.c is built in).
test_message_store_io: common/test_message_store_io.c $(UNITY_SRC) ../common/message_store.c
	$(CC) $(CFLAGS) -o $@ common/test_message_store_io.c $(UNITY_SRC) $(LDFLAGS)

# UI history frame builder (pure string function; no engine/websocket deps).
# host/: the daemon build's audio, radio and UI modules (MERCURY_HOST=daemon).
test_api_host: host/test_api_host.c $(UNITY_SRC) ../host/api_host.c
	$(CC) $(CFLAGS) -I../host -I../datalink_broadcast -I../data_interfaces -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

test_host: host/test_host.c $(UNITY_SRC) ../host/audio_host.c ../host/radio_host.c ../host/ui_host.c \
           ../common/ring_buffer_posix.c ../common/shm_posix.c ../common/hermes_log.c \
           ../gui_interface/websocket/ws_json.c
	$(CC) $(CFLAGS) -I../host -I../audioio -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

test_ui_history: gui_interface/test_ui_history.c $(UNITY_SRC) ../gui_interface/ui_history.c
	$(CC) $(CFLAGS) -I../gui_interface -o $@ gui_interface/test_ui_history.c $(UNITY_SRC) ../gui_interface/ui_history.c $(LDFLAGS)

# Broadcast file TX: the frames must decode in a hermes-broadcast receiver, so
# the test drives a full carousel through simulated loss and requires the file
# back byte-for-byte.
RAPTORQ_SRC = $(wildcard ../datalink_broadcast/raptorq/lib/*.c) \
              $(wildcard ../datalink_broadcast/raptorq/deps/obl/*.c)
test_bcast_carousel: datalink_broadcast/test_bcast_carousel.c $(UNITY_SRC) \
                     ../datalink_broadcast/bcast_carousel.c ../datalink_broadcast/bcast_file.c ../datalink_broadcast/bcast_aead.c \
                     ../common/ring_buffer_posix.c ../common/shm_posix.c ../common/hermes_log.c $(RAPTORQ_SRC)
	$(CC) $(CFLAGS) -I.. -I../datalink_broadcast -I../datalink_broadcast/raptorq/include \
	      -I../datalink_broadcast/raptorq/deps -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

test_bcast_rx_host: datalink_broadcast/test_bcast_rx_host.c $(UNITY_SRC) \
                    ../datalink_broadcast/bcast_rx_host.c ../datalink_broadcast/bcast_file.c ../datalink_broadcast/bcast_aead.c \
                    ../common/ring_buffer_posix.c ../common/shm_posix.c ../common/hermes_log.c $(RAPTORQ_SRC)
	$(CC) $(CFLAGS) -I.. -I../datalink_broadcast -I../datalink_broadcast/raptorq/include \
	      -I../datalink_broadcast/raptorq/deps -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

test_bcast_file: datalink_broadcast/test_bcast_file.c $(UNITY_SRC) \
                 ../datalink_broadcast/bcast_file.c ../datalink_broadcast/bcast_aead.c \
                 $(RAPTORQ_SRC)
	$(CC) $(CFLAGS) -I.. -I../datalink_broadcast -I../datalink_broadcast/raptorq/include \
	      -I../datalink_broadcast/raptorq/deps -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# OFDM acquisition: the FFT search must agree with brute force, fringe included.
# libfreedvdata.a is a PREREQUISITE, not just a link argument: leave it off the
# left-hand side and make will not relink when the library changes, which
# silently tests the previous build.
FREEDV_LIB = ../modem/freedv/libfreedvdata.a

# ...and it needs a rule, because CI runs `make -C tests test` on a clean tree
# without building the main project first.  Without this, the prerequisite above
# is unbuildable there ("No rule to make target") even though it resolves on a
# developer box that has already run the top-level make.
.PHONY: $(FREEDV_LIB)
$(FREEDV_LIB):
	$(MAKE) -C ../modem/freedv

# HARQ combined-decode acceptance gate (drives the real DATAC15 LDPC decoder)
# Linked as the other freedv tests are: the test, Unity and the library, which
# holds mpdecode_core, phi0 and the code tables.  (The rule used to compile
# mpdecode_core.c, phi0.c and a code table next to the library, which links
# only while no library member needing a symbol that only the archive's own
# copy defines is pulled in: it now has ldpc_flat.o behind mpdecode_core.o.)
test_freedv_harq: modem/test_freedv_harq.c $(UNITY_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ modem/test_freedv_harq.c $(UNITY_SRC) $(FREEDV_LIB) $(LDFLAGS) -lm

test_ofdm_acq: modem/test_ofdm_acq.c $(UNITY_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ modem/test_ofdm_acq.c $(UNITY_SRC) $(FREEDV_LIB) $(LDFLAGS) -lm

test_ofdm_acq_fold: modem/test_ofdm_acq_fold.c $(UNITY_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ modem/test_ofdm_acq_fold.c $(UNITY_SRC) $(FREEDV_LIB) $(LDFLAGS) -lm

# The automatic carrier notch (modem/rx_notch.c).
test_rx_notch: modem/test_rx_notch.c ../modem/rx_notch.c ../modem/rx_notch.h $(UNITY_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem -I../modem/freedv -o $@ $(filter %.c %.a,$^) $(LDFLAGS) -lm

# The impulse noise blanker (modem/rx_blanker.c).
test_rx_blanker: modem/test_rx_blanker.c ../modem/rx_blanker.c ../modem/rx_blanker.h $(UNITY_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem -I../modem/freedv -o $@ $(filter %.c %.a,$^) $(LDFLAGS) -lm

test_ldpc_early_stop: modem/test_ldpc_early_stop.c ../modem/modem_freedv.c $(UNITY_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ modem/test_ldpc_early_stop.c ../modem/modem_freedv.c $(UNITY_SRC) $(FREEDV_LIB) $(LDFLAGS) -lm

test_acq_fold_switch: modem/test_acq_fold_switch.c ../modem/modem_freedv.c $(UNITY_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem -I../modem/freedv -o $@ modem/test_acq_fold_switch.c ../modem/modem_freedv.c $(UNITY_SRC) $(FREEDV_LIB) $(LDFLAGS) -lm

test_qam64: modem/test_qam64.c $(UNITY_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ modem/test_qam64.c $(UNITY_SRC) $(FREEDV_LIB) $(LDFLAGS) -lm

# The flat LDPC decoder: every kernel this CPU runs against the stock decoder,
# bit for bit, on every code; and the decoder behind its switch on real bursts.
test_ldpc_flat: modem/test_ldpc_flat.c modem/fp_exact.h modem/ldpc_stock_ref.c modem/ldpc_stock_ref.h $(UNITY_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ modem/test_ldpc_flat.c modem/ldpc_stock_ref.c $(UNITY_SRC) $(FREEDV_LIB) $(LDFLAGS) -lm

test_ldpc_one_decoder: modem/test_ldpc_one_decoder.c ../modem/modem_freedv.c $(UNITY_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem -I../modem/freedv -o $@ modem/test_ldpc_one_decoder.c ../modem/modem_freedv.c $(UNITY_SRC) $(FREEDV_LIB) $(LDFLAGS) -lm

test_acq_rotate_mul: modem/test_acq_rotate_mul.c $(UNITY_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ modem/test_acq_rotate_mul.c $(UNITY_SRC) $(FREEDV_LIB) $(LDFLAGS) -lm

test_tx_bpf: modem/test_tx_bpf.c $(UNITY_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ modem/test_tx_bpf.c $(UNITY_SRC) $(FREEDV_LIB) $(LDFLAGS) -lm

test_quisk_filter: modem/test_quisk_filter.c $(UNITY_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ modem/test_quisk_filter.c $(UNITY_SRC) $(FREEDV_LIB) $(LDFLAGS) -lm

test_crc_seed: modem/test_crc_seed.c $(UNITY_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem/freedv -o $@ modem/test_crc_seed.c $(UNITY_SRC) $(FREEDV_LIB) $(LDFLAGS) -lm

# TX burst pacing (pure header; simulated coarse timer, no sleeping).
# Receive diversity's duplicate filter (#532): pure logic, no audio or ARQ.
test_rx_diversity: modem/test_rx_diversity.c $(UNITY_SRC) ../modem/rx_diversity.c ../modem/rx_diversity.h
	$(CC) $(CFLAGS) -I../modem -o $@ modem/test_rx_diversity.c ../modem/rx_diversity.c $(UNITY_SRC) $(LDFLAGS)

# tx_pacing.h is a PREREQUISITE: the logic under test lives entirely in the
# header, so without it make will not relink and the mutation check silently
# re-runs the previous binary.
test_tx_pacing: modem/test_tx_pacing.c $(UNITY_SRC) ../modem/tx_pacing.h
	$(CC) $(CFLAGS) -I../modem -I../modem/mfsk -o $@ modem/test_tx_pacing.c $(UNITY_SRC) $(LDFLAGS)

# radio_device vs the rig's port type (pure header; no hamlib needed).
# radio_port.h is a PREREQUISITE -- the logic under test lives in the header.
test_radio_port: radio_io/test_radio_port.c $(UNITY_SRC) ../radio_io/radio_port.h
	$(CC) $(CFLAGS) -I../radio_io -o $@ radio_io/test_radio_port.c $(UNITY_SRC) $(LDFLAGS)

# The bounded reachability probe a Hamlib reopen runs first (header-only).
test_net_probe: radio_io/test_net_probe.c $(UNITY_SRC) ../radio_io/net_probe.h
	$(CC) $(CFLAGS) -I../radio_io -o $@ radio_io/test_net_probe.c $(UNITY_SRC) $(LDFLAGS)

# Optional CAT telemetry must return its cache immediately while PTT or another
# timing-sensitive radio operation owns the shared mutex.
#
# -U HAVE_HAMLIB -U HAVE_HERMES_SHM: this suite stubs serial/CM108 and installs a
# fake backend, so it must be independent of the hamlib and shared-memory radio
# backends too.  The parent make passes its full CFLAGS (including -DHAVE_HAMLIB
# / -DHAVE_HERMES_SHM when those are detected) down to the sub-make; without
# undefining them here, radio_io.c compiles in its real hamlib/shm calls and the
# link fails on undefined rig_* / shm_* symbols (this test links no -lhamlib and
# no sbitx_io).
test_radio_io_frequency: radio_io/test_radio_io_frequency.c $(UNITY_SRC) \
                         ../radio_io/radio_io.c ../common/hermes_log.c
	$(CC) $(CFLAGS) -U HAVE_HAMLIB -U HAVE_HERMES_SHM -DRADIO_IO_TEST -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS)

# WebSocket wire format (RFC 6455).  Mercury speaks this protocol with its own
# code since the vendored GPL-2.0-only library was removed, so the handshake
# digest and the frame codec are ours to keep correct.  Pure functions only --
# no sockets, no threads.
test_ws_protocol: gui_interface/test_ws_protocol.c $(UNITY_SRC) \
                  ../gui_interface/websocket/ws_crypto.c \
                  ../gui_interface/websocket/ws_frame.c \
                  ../gui_interface/websocket/ws_json.c \
                  ../gui_interface/websocket/ws_crypto.h \
                  ../gui_interface/websocket/ws_frame.h \
                  ../gui_interface/websocket/ws_json.h
	$(CC) $(CFLAGS) -I../gui_interface/websocket -o $@ \
	    gui_interface/test_ws_protocol.c $(UNITY_SRC) \
	    ../gui_interface/websocket/ws_crypto.c \
	    ../gui_interface/websocket/ws_frame.c \
	    ../gui_interface/websocket/ws_json.c $(LDFLAGS)

# UI status wire format (embedded struct vs remote JSON must not drift)
# ui_status.h is a PREREQUISITE: the device-id widths under test are #defines
# in the header, so without it make will not rebuild and the test silently
# re-runs the previous binary (which is exactly how a mutation check passes
# when it should fail).
test_ui_status: gui_interface/test_ui_status.c $(UNITY_SRC) ../gui_interface/ui_status.c ../gui_interface/ui_status.h
	$(CC) $(CFLAGS) -I../gui_interface -I../datalink_arq -I../modem -I../modem/mfsk -I../common -o $@ \
	    gui_interface/test_ui_status.c $(UNITY_SRC) ../gui_interface/ui_status.c $(LDFLAGS)

# UI device labelling (issue #189: two identical-looking USB codecs).
# ui_communication.h/ui_status.h are PREREQUISITES: the behaviour under test is
# in ui_devices.c but the types are in the headers, and without them make will
# not relink and a mutation check silently re-runs the previous binary.
test_ui_devices: gui_interface/test_ui_devices.c $(UNITY_SRC) \
                 ../gui_interface/ui_devices.c ../gui_interface/ui_communication.h \
                 ../gui_interface/ui_status.h
	$(CC) $(CFLAGS) -I../gui_interface -I../datalink_arq -I../modem -I../modem/mfsk -I../common -o $@ \
	    gui_interface/test_ui_devices.c $(UNITY_SRC) ../gui_interface/ui_devices.c $(LDFLAGS)

MFSK_SRC = ../modem/mfsk/mfsk.c ../modem/mfsk/mfsk_ofdm.c ../modem/mfsk/mfsk_sync.c ../modem/mfsk/mfsk_ldpc.c \
           ../modem/mfsk/mfsk_ldpc_1_16.c ../modem/mfsk/mfsk_ldpc_2_16.c ../modem/mfsk/mfsk_ldpc_3_16.c \
           ../modem/mfsk/mfsk_ldpc_5_16.c ../modem/mfsk/mfsk_ldpc_8_16.c ../modem/mfsk/mfsk_ldpc_4_20.c

# arq_mode_table against the modem's own sample counts and the broadcast path
test_mode_table: datalink_arq/test_mode_table.c $(UNITY_SRC) ../common/virtual_clock.c \
                 ../datalink_arq/arq_protocol.c ../datalink_arq/arith.c ../modem/framer.c \
                 ../modem/modem_mfsk.c $(MFSK_SRC) ../modem/modem_psk.c ../modem/psk/mpsk.c $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem -I../modem/psk -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# Chase combining across separated MFSK bursts: does summing LLRs from copies
# that individually fail actually decode?
test_mfsk_harq: modem/test_mfsk_harq.c ../modem/mfsk/mfsk_ldpc.c ../modem/mfsk/mfsk_ldpc_8_16.c
	$(CC) $(CFLAGS) -I../modem -o $@ $(filter %.c %.a %.o,$^) -lm

# Receiver sample positions and the age of an in-flight lock (header only)
test_rx_inflight: modem/test_rx_inflight.c ../modem/rx_inflight.h $(UNITY_SRC)
	$(CC) $(CFLAGS) -I../modem -o $@ $(filter %.c,$^) $(LDFLAGS)

test_rx_metrics: modem/test_rx_metrics.c ../modem/rx_metrics.h $(UNITY_SRC)
	$(CC) $(CFLAGS) -I../modem -o $@ $(filter %.c,$^) $(LDFLAGS)

# MFSK modem backend (burst TX/RX through the vtable); links libfreedvdata for CRC16
test_mfsk_modem: modem/test_mfsk_modem.c $(UNITY_SRC) ../modem/modem_mfsk.c $(MFSK_SRC) \
                 ../utils/bench_common.c ../common/watterson.c ../common/mercury_prng.c $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I.. -I../utils -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# PSK modem backend (round trip through the vtable, CRC seed, noise)
test_psk_modem: modem/test_psk_modem.c $(UNITY_SRC) ../modem/modem_psk.c ../modem/psk/mpsk.c $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem -I../modem/psk -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# The notch against the PSK, MFSK, BW500 and BW2750 rungs, each through its backend.
test_rx_filters_ladder: modem/test_rx_filters_ladder.c ../modem/rx_notch.c ../modem/rx_notch.h $(UNITY_SRC) \
           ../modem/modem_mfsk.c $(MFSK_SRC) ../modem/modem_psk.c ../modem/psk/mpsk.c $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem -I../modem/psk -I../modem/freedv -o $@ $(filter %.c %.a,$^) $(LDFLAGS) -lm

# The control plane's codec (control mode and the short control frame)
test_ctl_modem: modem/test_ctl_modem.c $(UNITY_SRC) ../modem/modem_ctl.c ../modem/modem_ctl.h \
                ../modem/modem_freedv.c ../modem/modem_psk.c ../modem/psk/mpsk.c $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem -I../modem/psk -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# Pattern ACK DSP (mfsk_pattern_tx/detect: noise rejects, real detects)
test_pattern_ack_detection: modem/test_pattern_ack_detection.c $(UNITY_SRC) \
           ../modem/modem_mfsk.c $(MFSK_SRC) $(FREEDV_LIB)
	$(CC) $(CFLAGS) -I../modem -I../modem/freedv -o $@ $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

# A PTT change from the UI must be applied AND written to the INI (issue #219).
# ui_communication.c and the real INI code are linked; the radio backend, audio,
# modem, ARQ and websocket are stubbed in the test.  ui_communication.h and
# cfg_utils.h are PREREQUISITES so a header change relinks the test.
# -U HAVE_HAMLIB -U HAVE_HERMES_SHM: this suite stubs the radio backend, so it
# must be independent of the hamlib and shared-memory backends too.  The parent
# make passes its full CFLAGS (including -DHAVE_HAMLIB / -DHAVE_HERMES_SHM when
# those are detected) down to the sub-make; without undefining them here,
# ui_communication.c compiles in its real ui_comm_preload_radio_list() -> hamlib
# preload_radio_list() call and the link fails on that undefined symbol (this
# test links no -lhamlib and no rigctl_parse.c).
test_ui_ptt_persist: gui_interface/test_ui_ptt_persist.c $(UNITY_SRC) \
                     ../gui_interface/ui_communication.c ../common/cfg_utils.c \
                     ../common/iniparser/iniparser.c ../common/iniparser/dictionary.c \
                     ../gui_interface/ui_communication.h ../common/cfg_utils.h
	$(CC) $(CFLAGS) -U HAVE_HAMLIB -U HAVE_HERMES_SHM -I../gui_interface -I../datalink_arq -I../modem -I../modem/freedv \
	    -I../common -I../common/iniparser -I../data_interfaces -I../audioio -I../radio_io -o $@ \
	    $(filter %.c %.a %.o,$^) $(LDFLAGS) -lm

test_chan: common/test_chan.c $(UNITY_SRC) ../common/chan.c ../common/queue.c ../common/chan.h ../common/queue.h
	$(CC) $(CFLAGS) -I../common -o $@ $(filter %.c,$^) $(LDFLAGS)

clean:
	rm -f $(TEST_BINS) *.exe *.d

# Pull in the header dependencies generated by -MMD (see config.mk).  Each test
# binary is compiled+linked in one step, so -MMD writes a .d named after the
# binary; include only those (paths are relative to this directory).

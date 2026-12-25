# Fuzz-target build for Mercury's untrusted-byte parsers.
#
# Copyright (C) 2026 Rhizomatica
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Requires clang with libFuzzer. gcc (the tree default) cannot build these.
#   make -C tests/fuzz            # build all targets
#   make -C tests/fuzz check      # build + short smoke run over seed corpora
#
# Override the compiler if clang is not named "clang":
#   make -C tests/fuzz CC=clang-18

# clang is mandatory here regardless of the tree's default CC.
# On macOS, Apple's clang (from Command Line Tools) ships without the fuzzer
# runtime (libclang_rt.fuzzer_osx.a). The Homebrew LLVM package provides it.
# Auto-detect: prefer the Homebrew LLVM clang if the system clang lacks it.
ifeq ($(origin FUZZ_CC),undefined)
  _BREW_CLANG := /opt/homebrew/opt/llvm/bin/clang
  ifneq ($(wildcard $(_BREW_CLANG)),)
    FUZZ_CC := $(_BREW_CLANG)
  else
    FUZZ_CC := clang
  endif
endif

# Base flags mirror ../../config.mk, plus the fuzzer + sanitizers.
FUZZ_SAN     = -fsanitize=fuzzer,address,undefined
FUZZ_CFLAGS  = -Wall -O1 -g -std=gnu11 -D_GNU_SOURCE $(FUZZ_SAN) \
                -ffunction-sections
FUZZ_LDFLAGS = $(FUZZ_SAN) -lm -lpthread

PROJECT_INC = -I../../common -I../../modem -I../../datalink_arq \
              -I../../datalink_broadcast -I../../data_interfaces \
              -I../../gui_interface -I../../radio_io \
              -I../../audioio/ffaudio -I../../modem/freedv \
              -I../../gui_interface/websocket

# Populated by later tasks.
FUZZ_BINS = fuzz_arq_hdr fuzz_frame_header fuzz_kiss fuzz_arith fuzz_ws_json fuzz_car_comp fuzz_car_segments

# fuzz_arq_crypto_comp needs libsodium (as the tree's own crypto does, config.mk); `all`
# reads FUZZ_BINS where it is declared, so the choice is made before it.
HAVE_SODIUM := $(shell pkg-config --exists libsodium 2>/dev/null && echo 1)
ifneq ($(HAVE_SODIUM),)
FUZZ_BINS += fuzz_arq_crypto_comp
endif

# Number of iterations for the smoke `check` run (kept short: this is a
# build+no-crash gate, not a fuzzing campaign).
CHECK_RUNS ?= 20000

.PHONY: all check preflight clean print-bins
all: preflight $(FUZZ_BINS)

print-bins:
	@echo $(FUZZ_BINS)

# Fail loudly and early if the chosen compiler cannot do libFuzzer.
preflight:
	@echo 'int LLVMFuzzerTestOneInput(const unsigned char*b,unsigned long n){(void)b;(void)n;return 0;}' > .preflight.c
	@if ! $(FUZZ_CC) $(FUZZ_SAN) .preflight.c -o .preflight.bin >/dev/null 2>&1; then \
	  rm -f .preflight.c .preflight.bin; \
	  echo "ERROR: $(FUZZ_CC) cannot build -fsanitize=fuzzer targets."; \
	  echo "  On macOS: brew install llvm, then retry (auto-detected via /opt/homebrew/opt/llvm/bin/clang)."; \
	  echo "  Or pass FUZZ_CC=/path/to/clang to override."; \
	  exit 1; \
	fi
	@rm -f .preflight.c .preflight.bin
	@echo "libFuzzer preflight OK ($(FUZZ_CC))"

check: all
	@fail=0; \
	for t in $(FUZZ_BINS); do \
	  echo "--- smoke-fuzzing $$t ($(CHECK_RUNS) runs) ---"; \
	  mkdir -p .check-corpus/$$t; \
	  ./$$t -runs=$(CHECK_RUNS) .check-corpus/$$t corpus/$$t || fail=1; \
	  if [ -n "$$(ls -A regressions/$$t 2>/dev/null | grep -v '^.gitkeep$$')" ]; then \
	    echo "--- replaying saved regressions for $$t ---"; \
	    for f in regressions/$$t/*; do \
	      [ "$$(basename $$f)" = ".gitkeep" ] && continue; \
	      ./$$t "$$f" || fail=1; \
	    done; \
	  fi; \
	done; \
	if [ $$fail -ne 0 ]; then echo "FUZZ SMOKE FAILED"; exit 1; fi; \
	printf '\n=== All fuzz smoke runs passed ===\n\n'

clean:
	rm -f $(FUZZ_BINS) .preflight.c .preflight.bin crash-* leak-* oom-* timeout-*
	rm -rf out merged .check-corpus

fuzz_arq_hdr: fuzz_arq_hdr.c ../../datalink_arq/arq_protocol.c \
              ../../datalink_arq/arith.c ../../modem/framer.c \
              ../../common/virtual_clock.c ../../common/hermes_log.c
	$(FUZZ_CC) $(FUZZ_CFLAGS) $(PROJECT_INC) -o $@ $^ $(FUZZ_LDFLAGS)

fuzz_frame_header: fuzz_frame_header.c ../../modem/framer.c
	$(FUZZ_CC) $(FUZZ_CFLAGS) $(PROJECT_INC) -o $@ $^ $(FUZZ_LDFLAGS)

fuzz_kiss: fuzz_kiss.c ../../datalink_broadcast/kiss.c
	$(FUZZ_CC) $(FUZZ_CFLAGS) $(PROJECT_INC) -o $@ $^ $(FUZZ_LDFLAGS)

fuzz_arith: fuzz_arith.c ../../datalink_arq/arith.c
	$(FUZZ_CC) $(FUZZ_CFLAGS) $(PROJECT_INC) -o $@ $^ $(FUZZ_LDFLAGS)

# Reachable by anything that can open the UI port, which is unauthenticated.
fuzz_ws_json: fuzz_ws_json.c ../../gui_interface/websocket/ws_json.c
	$(FUZZ_CC) $(FUZZ_CFLAGS) $(PROJECT_INC) -o $@ $^ $(FUZZ_LDFLAGS)

# The record layer of an encrypted session that compresses (#803): the target includes
# arq_crypto.c for its statics and holds both ends' keys.  It needs libsodium, as the
# tree's own crypto does (config.mk); without it the target is left out.  The models are
# 256 KB, not 4 MB: a run builds four of them, and a small one also fills and restarts
# inside an input.
CAR_COMP_SRC = ../../datalink_arq/car_comp.c ../../datalink_arq/ppmd7/Ppmd7.c \
               ../../datalink_arq/ppmd7/Ppmd7Enc.c ../../datalink_arq/ppmd7/Ppmd7Dec.c

ifneq ($(HAVE_SODIUM),)
fuzz_arq_crypto_comp: fuzz_arq_crypto_comp.c ../../common/noise_kk.c ../../common/hermes_log.c \
                      $(CAR_COMP_SRC)
	$(FUZZ_CC) $(FUZZ_CFLAGS) $(PROJECT_INC) -DARQ_HAVE_CRYPTO -DCAR_COMP_MEM='(256u<<10)' \
	  $(shell pkg-config --cflags libsodium) -o $@ $^ $(FUZZ_LDFLAGS) $(shell pkg-config --libs libsodium)
endif

# The payload-compression backend's decoder and round trip (#803), and a compressed
# block's receive path in carousel.c (the target includes carousel.c for its statics).
fuzz_car_comp: fuzz_car_comp.c $(CAR_COMP_SRC)
	$(FUZZ_CC) $(FUZZ_CFLAGS) $(PROJECT_INC) -o $@ $^ $(FUZZ_LDFLAGS)

fuzz_car_segments: fuzz_car_segments.c ../../datalink_arq/rs_erasure.c $(CAR_COMP_SRC) \
                   ../../datalink_arq/arq_protocol.c ../../datalink_arq/arith.c \
                   ../../common/virtual_clock.c ../datalink_arq/arq_test_stubs.c
	$(FUZZ_CC) $(FUZZ_CFLAGS) $(PROJECT_INC) -I../../datalink_arq -o $@ $^ $(FUZZ_LDFLAGS)

# HERMES Modem
#
# Copyright (C) 2024-2025 Rhizomatica
# Author: Rafael Diniz <rafael@riseup.net>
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


HAMLIB_W64_DIR = radio_io/hamlib-w64
HAMLIB_W64_LIBS = $(wildcard $(HAMLIB_W64_DIR)/lib/libhamlib*.a)

# Vendored universal (x86_64+arm64) static hamlib+libusb for macOS, mirroring
# hamlib-w64 for Windows — self-contained, no Homebrew dependency.
HAMLIB_MACOS_DIR = radio_io/hamlib-macos
HAMLIB_MACOS_LIBS = $(wildcard $(HAMLIB_MACOS_DIR)/lib/libhamlib*.a)
MACOS_HAMLIB_FRAMEWORKS = -framework IOKit -framework CoreFoundation -framework Security

# The oldest macOS this build has to run on: MACOS_MIN when given (set for the
# universal targets below), else MACOSX_DEPLOYMENT_TARGET, else the build host.
# Before each link that uses the vendored hamlib/libusb, check they are not
# built for a newer macOS (#819: a Monterey build tripped over the 15.0 copies).
MACOS_TARGET = $(or $(MACOSX_DEPLOYMENT_TARGET),$(shell sw_vers -productVersion 2>/dev/null))
HAMLIB_MACOS_CHECK = $(if $(and $(filter Darwin,$(UNAME_S)),$(HAMLIB_MACOS_LIBS)),\
	sh macos/check-hamlib-minos.sh "$(MACOS_TARGET)" $(HAMLIB_MACOS_DIR)/lib/libhamlib.a $(HAMLIB_MACOS_DIR)/lib/libusb-1.0.a)

HAVE_HERMES_SHM = 0

ifeq ($(OS),Windows_NT)
	FFAUDIO_LINKFLAGS += -lole32
	FFAUDIO_LINKFLAGS += -ldsound -ldxguid
	FFAUDIO_LINKFLAGS += -lws2_32
	FFAUDIO_LINKFLAGS += -static-libgcc -static-libstdc++ -l:libwinpthread.a
	ifneq ($(strip $(HAMLIB_W64_LIBS)),)
		HAVE_HAMLIB = 1
		HAMLIB_CFLAGS = -I$(HAMLIB_W64_DIR)/include -DHAVE_HAMLIB
		HAMLIB_LDFLAGS = -L$(HAMLIB_W64_DIR)/lib -lhamlib
	else
		HAVE_HAMLIB = 0
		HAMLIB_CFLAGS =
		HAMLIB_LDFLAGS =
	endif
else
    UNAME_S := $(shell uname -s)
    ifeq ($(UNAME_S),Linux)
	FFAUDIO_LINKFLAGS += -lpulse
	FFAUDIO_LINKFLAGS += -lasound -lpthread -lrt
	HAVE_HERMES_SHM = 1
    endif
    ifeq ($(UNAME_S),Darwin)
	FFAUDIO_LINKFLAGS := -framework CoreFoundation -framework CoreAudio
    endif
    ifeq ($(UNAME_S),FreeBSD)
	FFAUDIO_LINKFLAGS := -lm
    endif
    ifeq ($(UNAME_S),Darwin)
    # macOS: prefer the vendored universal static hamlib+libusb (self-contained,
    # no Homebrew) when present, mirroring the Windows hamlib-w64 vendoring;
    # otherwise fall back to pkg-config / Homebrew.
    ifneq ($(strip $(HAMLIB_MACOS_LIBS)),)
    HAVE_HAMLIB := 1
    HAMLIB_CFLAGS := -I$(HAMLIB_MACOS_DIR)/include -DHAVE_HAMLIB
    HAMLIB_LDFLAGS := $(HAMLIB_MACOS_DIR)/lib/libhamlib.a $(HAMLIB_MACOS_DIR)/lib/libusb-1.0.a $(MACOS_HAMLIB_FRAMEWORKS)
    else
    HAVE_HAMLIB := $(shell pkg-config --exists hamlib 2>/dev/null && echo 1)
    ifeq ($(HAVE_HAMLIB),1)
    HAMLIB_CFLAGS := $(shell pkg-config --cflags hamlib) -DHAVE_HAMLIB
    HAMLIB_LDFLAGS := $(shell pkg-config --libs hamlib)
    endif
    endif
    else
    # Linux / FreeBSD: pkg-config detection (unchanged).
    HAVE_HAMLIB := $(shell pkg-config --exists hamlib 2>/dev/null && echo 1)
    ifeq ($(HAVE_HAMLIB),1)
    HAMLIB_CFLAGS := $(shell pkg-config --cflags hamlib) -DHAVE_HAMLIB
    HAMLIB_LDFLAGS := $(shell pkg-config --libs hamlib)
    else
    HAMLIB_CFLAGS =
    HAMLIB_LDFLAGS =
    endif
    endif
endif

# The daemon build takes PTT from its host program: no hamlib, sbitx SHM
# keying or hidapi of its own.
ifeq ($(MERCURY_HOST),daemon)
HAVE_HAMLIB := 0
HAMLIB_CFLAGS :=
HAMLIB_LDFLAGS :=
HAVE_HERMES_SHM := 0
endif

# Android (TARGET_ANDROID, from the NDK compiler's target in config.mk).  Audio
# goes through AAudio.  Hamlib is the vendored radio_io/hamlib-android: an app
# reaches the rig's USB-serial chip only through Java's UsbManager, and that
# Hamlib drives the chip itself ("usbfd:N").  No CM108 or Mercury serial PTT,
# and no POSIX shared memory (bionic has no shm_open).  config.mk, which also
# tells, comes later than the hamlib probe below, so ask the compiler here.
ifneq ($(findstring android,$(shell $(CC) -dumpmachine 2>/dev/null)),)
FFAUDIO_LINKFLAGS := -laaudio -llog -lm
HAMLIB_ANDROID_DIR := radio_io/hamlib-android/$(if $(findstring x86_64,$(shell $(CC) -dumpmachine 2>/dev/null)),x86_64,arm64-v8a)
ifneq ($(wildcard $(HAMLIB_ANDROID_DIR)/lib/libhamlib.a),)
HAVE_HAMLIB := 1
HAMLIB_CFLAGS := -I$(HAMLIB_ANDROID_DIR)/include -DHAVE_HAMLIB
HAMLIB_LDFLAGS := $(HAMLIB_ANDROID_DIR)/lib/libhamlib.a -ldl
else
HAVE_HAMLIB := 0
HAMLIB_CFLAGS :=
HAMLIB_LDFLAGS :=
endif
HAVE_HERMES_SHM := 0
endif

# pkg-config can report a hamlib that is not actually usable: the .pc file is
# installed but the headers it points at are missing or broken.  The build then
# gets all the way into radio_io before dying on
#
#     hamlib/rig.h: No such file or directory
#
# with libhamlib-dev apparently installed and pkg-config apparently happy --
# which is a confusing place to start debugging, and was reported as a Mercury
# build bug (issue #272) rather than a broken package.
#
# So probe the header with the compiler that is about to use it, and if it is
# not there, fail immediately saying which of the two things to do.  Skipped
# when HAVE_HAMLIB was set on the command line: that is someone overriding
# detection deliberately, and they do not need to be second-guessed.
ifeq ($(HAVE_HAMLIB),1)
ifneq ($(origin HAVE_HAMLIB),command line)
# -include rather than a piped '#include' line: make eats '#' as a comment, and
# escaping it through both make and the shell produced a probe that failed on a
# perfectly good system -- a check that breaks working builds is worse than no
# check at all.  /dev/null is the (empty) translation unit.
HAMLIB_HEADER_OK := $(shell $(CC) $(HAMLIB_CFLAGS) -fsyntax-only \
    -include hamlib/rig.h -xc /dev/null >/dev/null 2>&1 && echo 1)
ifneq ($(HAMLIB_HEADER_OK),1)
$(warning pkg-config reports hamlib, but <hamlib/rig.h> cannot be compiled with)
$(warning the flags it gives: $(HAMLIB_CFLAGS))
$(warning )
$(warning The hamlib package looks installed but its headers are missing or broken.)
$(warning Either reinstall it:      sudo apt reinstall libhamlib-dev)
$(warning or build without hamlib:  make HAVE_HAMLIB=0)
$(error hamlib headers not usable -- see the messages above)
endif
endif
endif

# hidapi: OPTIONAL, and preferred when present.  It is what gives the CM108
# GPIO PTT backend Windows and macOS support; without it the backend falls back
# to talking to /dev/hidraw directly, which works on Linux only.  Deliberately
# not a hard dependency -- a minimal Raspberry Pi build should not need another
# package to key a radio.  hidraw first: on Linux it needs no libusb detach and
# co-exists with the kernel's own driver.
HAVE_HIDAPI :=
HIDAPI_CFLAGS =
HIDAPI_LDFLAGS =
HIDAPI_OBJS =
HIDAPI_W64_DIR = radio_io/hidapi-w64
HIDAPI_MACOS_DIR = radio_io/hidapi-macos
ifeq ($(OS),Windows_NT)
  # Vendored, like hamlib-w64: pkg-config on a cross-build would find the HOST
  # hidapi and link something that cannot run on the target.  hidapi's Windows
  # backend is self-contained source over setupapi/cfgmgr32, so it builds with
  # the rest of the tree rather than needing a prebuilt library.
  ifneq ($(wildcard $(HIDAPI_W64_DIR)/src/hid.c),)
    HAVE_HIDAPI := 1
    HIDAPI_CFLAGS := -I$(HIDAPI_W64_DIR)/include -DHAVE_HIDAPI
    HIDAPI_LDFLAGS := -lsetupapi -lcfgmgr32 -lhid
    HIDAPI_OBJS := $(HIDAPI_W64_DIR)/hid.o
  endif
else
  # macOS: vendored first, like hamlib-macos.  A stock macOS has neither
  # Homebrew nor pkg-config, so a pkg-config-only probe silently compiles the
  # CM108 backend out, and the binary then tells the user CM108 is "Linux only"
  # -- on a platform we claim to support.  hidapi's macOS backend is
  # self-contained source over IOKit, so it builds with the rest of the tree.
  ifeq ($(UNAME_S),Darwin)
    ifneq ($(wildcard $(HIDAPI_MACOS_DIR)/src/hid.c),)
      HAVE_HIDAPI := 1
      HIDAPI_CFLAGS := -I$(HIDAPI_MACOS_DIR)/include -DHAVE_HIDAPI
      HIDAPI_LDFLAGS := -framework IOKit -framework CoreFoundation -framework AppKit
      HIDAPI_OBJS := $(HIDAPI_MACOS_DIR)/hid.o
    endif
  endif
  # Linux, and macOS without the vendored copy: system package via pkg-config.
  ifneq ($(HAVE_HIDAPI),1)
    HIDAPI_PC := $(firstword $(foreach m,hidapi-hidraw hidapi-libusb hidapi,\
                   $(shell pkg-config --exists $(m) 2>/dev/null && echo $(m))))
    ifneq ($(strip $(HIDAPI_PC)),)
      HAVE_HIDAPI := 1
      HIDAPI_CFLAGS := $(shell pkg-config --cflags $(HIDAPI_PC)) -DHAVE_HIDAPI
      HIDAPI_LDFLAGS := $(shell pkg-config --libs $(HIDAPI_PC))
    endif
  endif
endif

ifeq ($(MERCURY_HOST),daemon)
HAVE_HIDAPI :=
HIDAPI_CFLAGS =
HIDAPI_LDFLAGS =
HIDAPI_OBJS =
endif

export HAVE_HAMLIB
export HAVE_HERMES_SHM
export HAVE_HIDAPI
export HIDAPI_CFLAGS
export HIDAPI_LDFLAGS
export HIDAPI_OBJS

include config.mk

# iOS (TARGET_IOS, from the compiler's target in config.mk).  Audio goes through
# AudioToolbox's RemoteIO and the AVFoundation audio session.  No hamlib (the
# vendored hamlib-macos is a macOS library), no CM108 PTT (iOS apps get no USB
# HID or serial ports), and no OpenSSL (none for iOS here).
ifeq ($(TARGET_IOS),1)
FFAUDIO_LINKFLAGS := -framework AudioToolbox -framework AVFoundation -framework Foundation -framework CoreFoundation
HAVE_HAMLIB := 0
HAMLIB_CFLAGS :=
HAMLIB_LDFLAGS :=
HAVE_HIDAPI :=
HIDAPI_CFLAGS :=
HIDAPI_LDFLAGS :=
HIDAPI_OBJS :=
WS_TLS_CFLAGS :=
WS_TLS_LDFLAGS :=
endif
ifeq ($(TARGET_ANDROID),1)
HAVE_HIDAPI :=
HIDAPI_CFLAGS :=
HIDAPI_LDFLAGS :=
HIDAPI_OBJS :=
endif

# GPIO PTT via libgpiod (Linux standalone only).
HAVE_LIBGPIOD :=
LIBGPIOD_CFLAGS :=
LIBGPIOD_LDFLAGS :=

ifeq ($(MERCURY_HOST),standalone)
ifeq ($(UNAME_S),Linux)
ifneq ($(TARGET_ANDROID),1)
ifneq ($(TARGET_IOS),1)
ifneq ($(OS),Windows_NT)
ifneq ($(shell pkg-config --atleast-version=2.0 libgpiod 2>/dev/null && echo yes),)
HAVE_LIBGPIOD := 1
LIBGPIOD_CFLAGS := $(shell pkg-config --cflags libgpiod) -DHAVE_LIBGPIOD
LIBGPIOD_LDFLAGS := $(shell pkg-config --libs libgpiod)
endif
endif
endif
endif
endif
endif

export HAVE_LIBGPIOD LIBGPIOD_CFLAGS LIBGPIOD_LDFLAGS

MINGW_CC  = x86_64-w64-mingw32-gcc
MINGW_AR  = x86_64-w64-mingw32-ar

FYNE_UI_DIR   = gui_interface/fyne-ui
FYNE_UI_BIN   = mercury-ui.exe
MINGW_GO_CC   = x86_64-w64-mingw32-gcc

.PHONY: check-host-link host-ldflags ios-app fyne-ui-ios fyne-ui-ios-ipa fyne-ui-android fyne-ui-android-aab android-prep
.PHONY: all install internal_deps utils clean doxygen doxygen-clean windows windows-zip windows-installer-signed windows-installer-stage check-installer-names fyne-ui fyne-ui-test fyne-ui-appimage fyne-ui-macos fyne-ui-macos-dmg macos-universal fyne-ui-macos-universal fyne-ui-macos-universal-dmg fyne-ui-macos-appstore-pkg sign-macos-bin macos-notarize-dmg fyne-ui-windows windows-installer test integration-test integration-test-random tla tla-quick FORCE

prefix ?= /usr
bindir ?= $(prefix)/bin
mandir ?= $(prefix)/share/man

DOXYGEN ?= doxygen
DOXYFILE ?= Doxyfile

ifeq ($(HAVE_HERMES_SHM),1)
HERMES_SHM_CFLAGS = -DHAVE_HERMES_SHM
endif

CFLAGS = $(COMMON_CFLAGS) -I. -Imodem/freedv -Imodem/mfsk -Imodem -Idatalink_broadcast -Idata_interfaces -Idatalink_arq -Iaudioio -Iaudioio/ffaudio -Icommon -Igui_interface -Iradio_io $(HAMLIB_CFLAGS) $(HERMES_SHM_CFLAGS)

ifeq ($(OS),Windows_NT)
BINARY = mercury.exe
else
BINARY = mercury
endif

# The carousel's payload-compression backend (#506): PPMd7 from the LZMA SDK,
# vendored, so there is no library and no build flag.
CAR_COMP_OBJ = datalink_arq/car_comp.o datalink_arq/ppmd7/Ppmd7.o datalink_arq/ppmd7/Ppmd7Enc.o \
               datalink_arq/ppmd7/Ppmd7Dec.o
LDFLAGS=$(FFAUDIO_LINKFLAGS) -lm $(HAMLIB_LDFLAGS) $(HIDAPI_LDFLAGS) $(ATOMIC_LDFLAGS) $(WS_TLS_LDFLAGS) $(CRYPTO_LDFLAGS) $(FFTW3F_LDFLAGS) $(LIBGPIOD_LDFLAGS)

# The modules a host program can replace, one implementation per build
# (MERCURY_HOST, config.mk).  Each has one interface: audioio/audioio.h,
# radio_io/radio_io.h, gui_interface/ui_transport.h, iniparser.h, and the
# hermes_shm rings (ring_buffer_posix.h, shm_posix.h), which the daemon
# carries an identical copy of.
ifeq ($(MERCURY_HOST),standalone)
HOST_AUDIO_OBJS = audioio/audioio.a
HOST_RADIO_OBJS = radio_io/radio_io.o radio_io/serial_ptt.o radio_io/cm108_ptt.o radio_io/gpio_ptt.o $(HIDAPI_OBJS)
ifeq ($(HAVE_HERMES_SHM),1)
HOST_RADIO_OBJS += radio_io/sbitx_io.o radio_io/shm_utils.o
endif
ifeq ($(HAVE_HAMLIB),1)
HOST_RADIO_OBJS += radio_io/rigctl_parse.o
endif
HOST_UI_OBJS = gui_interface/websocket/mercury_websocket.o gui_interface/websocket/ws_server.o \
	gui_interface/websocket/ws_crypto.o gui_interface/websocket/ws_frame.o \
	gui_interface/websocket/ws_tls.o gui_interface/websocket/web_packed.o
HOST_INI_OBJS = common/iniparser/iniparser.o common/iniparser/dictionary.o
HOST_SHM_OBJS = common/ring_buffer_posix.o common/shm_posix.o
else
# daemon: the host program supplies audio, PTT and the UI transport through
# host/mercury_host.h, and its own iniparser and hermes_shm rings.
HOST_AUDIO_OBJS = host/audio_host.o
HOST_RADIO_OBJS = host/radio_host.o
HOST_UI_OBJS = host/ui_host.o
HOST_INI_OBJS =
HOST_SHM_OBJS =
endif
# The host API (host/mercury_host.h: chat, broadcast, beacon) needs only the
# core, so both builds carry it: the daemon for hermes-radio-daemon, the core
# archive for the UI's engine.
HOST_API_OBJS = host/api_host.o
HOST_API_OBJS_W64 = host/api_host.w64.o

MERCURY_LINK_INPUTS = \
	main.o common/cfg_utils.o $(HOST_INI_OBJS) \
	datalink_arq/arq.o datalink_arq/arq_trace.o datalink_arq/arq_tnc.o datalink_arq/arith.o datalink_arq/arq_channels.o \
	datalink_arq/arq_fsm.o datalink_arq/arq_protocol.o datalink_arq/arq_timing.o datalink_arq/arq_modem.o datalink_arq/arq_crypto.o common/noise_kk.o \
	datalink_arq/carousel.o datalink_arq/rs_erasure.o $(CAR_COMP_OBJ) \
	datalink_broadcast/broadcast.o datalink_broadcast/kiss.o modem/modem.o \
	modem/modem_freedv.o modem/modem_mfsk.o modem/mfsk/mfsk.o modem/mfsk/mfsk_ofdm.o modem/mfsk/mfsk_sync.o \
	modem/mfsk/mfsk_ldpc.o modem/mfsk/mfsk_ldpc_1_16.o modem/mfsk/mfsk_ldpc_2_16.o modem/mfsk/mfsk_ldpc_3_16.o \
	modem/mfsk/mfsk_ldpc_5_16.o modem/mfsk/mfsk_ldpc_8_16.o modem/mfsk/mfsk_ldpc_4_20.o modem/modem_psk.o modem/modem_ctl.o modem/psk/mpsk.o modem/framer.o modem/channel_busy.o modem/monitor_frame.o modem/rx_notch.o modem/rx_blanker.o modem/rx_diversity.o modem/gw_beacon.o modem/station_id.o modem/freedv/libfreedvdata.a \
	$(HOST_AUDIO_OBJS) common/os_interop.o $(HOST_SHM_OBJS) common/crc6.o common/hermes_log.o common/virtual_clock.o common/audio_rt.o \
	common/chan.o common/queue.o common/mercury_engine.o audioio/audio_fallback.o common/mercury_cli.o common/mercury_modes.o common/message_store.o data_interfaces/tcp_interfaces.o data_interfaces/net.o \
	gui_interface/ui_communication.o gui_interface/ui_status.o gui_interface/ui_devices.o gui_interface/ui_history.o \
	gui_interface/websocket/ws_json.o $(HOST_UI_OBJS) \
	$(HOST_RADIO_OBJS)

# Windows version information (product name and version, shown in the file's
# Properties and checked by the code-signing service's metadata rules).
# mercury.exe links it as an object; the Go UI picks up a .syso placed in its
# package directory.  Same product name and version in both programs and in
# the installer (installer.iss MyAppName/MyAppVersion).
MINGW_WINDRES ?= x86_64-w64-mingw32-windres
WIN_PRODUCT    = Mercury HF Modem
WIN_VERNUM     = $(subst .,$(comma),$(MERCURY_VERSION))$(comma)0
WIN_VERSION_RES = mercury_version_w64.o
WIN_UI_VERSION_RES = $(FYNE_UI_DIR)/rsrc_windows_amd64.syso
# win_version_res <file name> <description> <output>
win_version_res = sed -e 's/@VERSION@/$(MERCURY_VERSION)/g' -e 's/@VERNUM@/$(WIN_VERNUM)/g' \
	-e 's/@PRODUCT@/$(WIN_PRODUCT)/g' -e 's/@NAME@/$(1)/g' -e 's/@DESC@/$(2)/g' \
	windows-installer/version.rc.in > $(3).rc && \
	$(MINGW_WINDRES) -O coff -i $(3).rc -o $(3) && rm -f $(3).rc
ifeq ($(OS),Windows_NT)
MERCURY_LINK_INPUTS += $(WIN_VERSION_RES)
endif

all: internal_deps utils
ifeq ($(HAVE_HAMLIB),1)
	@echo "HAMLIB support: enabled"
else
	@echo "HAMLIB support: disabled (install libhamlib-dev and pkg-config to enable)"
endif
	$(MAKE) $(BINARY)
	$(MAKE) -C utils

docdir ?= $(prefix)/share/doc/mercury

install: all
	install -D -m 755 $(BINARY) $(DESTDIR)$(bindir)/mercury
	# The key tool, where this build has the encryption (utils/Makefile).
	if [ -x utils/mercury_keygen ]; then install -D -m 755 utils/mercury_keygen $(DESTDIR)$(bindir)/mercury-keygen; fi
	install -D -m 644 mercury.1 $(DESTDIR)$(mandir)/man1/mercury.1
	install -D -m 644 mercury.ini.example $(DESTDIR)$(docdir)/mercury.ini.example

$(BINARY): $(MERCURY_LINK_INPUTS)
	$(HAMLIB_MACOS_CHECK)
	$(CC) $(COMMON_LDFLAGS) -o $(BINARY)  \
		$(MERCURY_LINK_INPUTS) $(LDFLAGS) $(SAN_LDFLAGS)

# Stamp file: written only when GIT_HASH changes so the objects that embed it
# (main.o and common/mercury_cli.o) are rebuilt exactly when needed (FORCE makes
# the recipe always run; the recipe only touches the file when the content
# actually differs).  internal_deps depends on it so it is refreshed BEFORE the
# sub-makes compile, not lazily at link time when it would be too late.
.git_hash_stamp: FORCE
	@if [ ! -f $@ ] || [ "$$(cat $@)" != "$(GIT_HASH)" ]; then \
		printf '%s' "$(GIT_HASH)" > $@; \
	fi

FORCE:

main.o: main.c .git_hash_stamp
	$(CC) $(CFLAGS) -c main.c

# Vendored hidapi for the Windows cross-build (see the detection block above).
# Built with $(MINGW_CC) rather than $(CC) so it is correct both for the native
# `windows` target (where CC is already $(MINGW_CC)) and for the
# `fyne-ui-windows` cross-build (whose host context would otherwise compile a
# native ELF object that the mingw linker rejects).
$(HIDAPI_W64_DIR)/hid.o: $(HIDAPI_W64_DIR)/src/hid.c
	$(MINGW_CC) -MMD -MP -O2 -I$(HIDAPI_W64_DIR)/include -I$(HIDAPI_W64_DIR)/src -c $< -o $@

# Vendored hidapi for macOS: the IOKit backend, built from source so a stock
# macOS with only the Xcode command line tools still gets CM108 PTT.
$(HIDAPI_MACOS_DIR)/hid.o: $(HIDAPI_MACOS_DIR)/src/hid.c
	$(CC) -MMD -MP -O2 -I$(HIDAPI_MACOS_DIR)/include -c $< -o $@

audioio/audio_fallback.o: audioio/audio_fallback.c audioio/audio_fallback.h
	$(MAKE) -C audioio audio_fallback.o

internal_deps: .git_hash_stamp
	$(MAKE) -C modem
	$(MAKE) -C datalink_arq
	$(MAKE) -C datalink_broadcast
	$(MAKE) -C data_interfaces
	$(MAKE) -C common
	$(MAKE) -C gui_interface
ifeq ($(MERCURY_HOST),standalone)
	$(MAKE) -C audioio
	$(MAKE) -C radio_io
endif

windows:
	$(MAKE) clean OS=Windows_NT CC=$(MINGW_CC) AR=$(MINGW_AR)
	JOBS=$$(nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4); \
	$(MAKE) -j$$JOBS OS=Windows_NT CC=$(MINGW_CC) AR=$(MINGW_AR)

MERCURY_VERSION ?= $(shell grep 'define MERCURY_VERSION "' common/mercury_version.h | head -1 | sed 's/.*"\(.*\)".*/\1/')
WINDOWS_DIR = mercury-$(MERCURY_VERSION)
WINDOWS_ZIP = $(WINDOWS_DIR)-w64-$(GIT_HASH).zip

# RaptorQ (vendored nanorq) and the broadcast file carousel.  Only
# libmercury_core needs these -- the standalone daemon does not transmit files.
RAPTORQ_SRCS = $(wildcard datalink_broadcast/raptorq/lib/*.c) \
               $(wildcard datalink_broadcast/raptorq/deps/obl/*.c)
RAPTORQ_CFLAGS = -Idatalink_broadcast/raptorq/include -Idatalink_broadcast/raptorq/deps

# Native and Windows objects go to DIFFERENT paths.
#
# The cross build compiles the same sources with the mingw compiler, and if both
# wrote to %.o the second build would leave the first's archive full of objects
# for the wrong platform -- silently, because make sees an .o newer than its .c
# and considers it up to date.  That shows up much later as a pile of
# "undefined reference to __imp__assert" at link time.  Distinct suffixes make
# the two builds simply independent.
RAPTORQ_OBJS     = $(patsubst %.c,%.o,$(RAPTORQ_SRCS))
RAPTORQ_OBJS_W64 = $(patsubst %.c,%.w64.o,$(RAPTORQ_SRCS))
BCAST_FILE_OBJS     = datalink_broadcast/bcast_file.o datalink_broadcast/bcast_carousel.o datalink_broadcast/bcast_rx_host.o datalink_broadcast/bcast_aead.o $(RAPTORQ_OBJS)
BCAST_FILE_OBJS_W64 = datalink_broadcast/bcast_file.w64.o datalink_broadcast/bcast_carousel.w64.o datalink_broadcast/bcast_rx_host.w64.o datalink_broadcast/bcast_aead.w64.o $(RAPTORQ_OBJS_W64)

$(RAPTORQ_OBJS): %.o: %.c
	$(CC) $(CFLAGS) $(RAPTORQ_CFLAGS) -c $< -o $@

$(RAPTORQ_OBJS_W64): %.w64.o: %.c
	$(MINGW_CC) $(CFLAGS) $(RAPTORQ_CFLAGS) -c $< -o $@

datalink_broadcast/bcast_file.o: datalink_broadcast/bcast_file.c
	$(CC) $(CFLAGS) $(RAPTORQ_CFLAGS) -c $< -o $@

datalink_broadcast/bcast_file.w64.o: datalink_broadcast/bcast_file.c
	$(MINGW_CC) $(CFLAGS) $(RAPTORQ_CFLAGS) -c $< -o $@

datalink_broadcast/bcast_carousel.o: datalink_broadcast/bcast_carousel.c
	$(CC) $(CFLAGS) -c $< -o $@

datalink_broadcast/bcast_rx_host.o: datalink_broadcast/bcast_rx_host.c
	$(CC) $(CFLAGS) -c $< -o $@

datalink_broadcast/bcast_carousel.w64.o: datalink_broadcast/bcast_carousel.c
	$(MINGW_CC) $(CFLAGS) -c $< -o $@

datalink_broadcast/bcast_rx_host.w64.o: datalink_broadcast/bcast_rx_host.c
	$(MINGW_CC) $(CFLAGS) -c $< -o $@

# Modem objects that no sub-make builds.  The top-level implicit rule compiles
# them, but only as prerequisites of something that names them: the CLI binary
# does (MERCURY_LINK_INPUTS), the core archives must say so too, or on a clean
# checkout `make fyne-ui` reaches `ar` with none of them built.
MODEM_TOP_OBJS = modem/modem_freedv.o modem/modem_mfsk.o modem/mfsk/mfsk.o modem/mfsk/mfsk_ofdm.o modem/mfsk/mfsk_sync.o \
	modem/mfsk/mfsk_ldpc.o modem/mfsk/mfsk_ldpc_1_16.o modem/mfsk/mfsk_ldpc_2_16.o modem/mfsk/mfsk_ldpc_3_16.o \
	modem/mfsk/mfsk_ldpc_5_16.o modem/mfsk/mfsk_ldpc_8_16.o modem/mfsk/mfsk_ldpc_4_20.o modem/modem_psk.o modem/modem_ctl.o modem/psk/mpsk.o

datalink_broadcast/bcast_aead.o: datalink_broadcast/bcast_aead.c
	$(CC) $(CFLAGS) -c $< -o $@

datalink_broadcast/bcast_aead.w64.o: datalink_broadcast/bcast_aead.c
	$(MINGW_CC) $(CFLAGS) -c $< -o $@

MERCURY_CORE_OBJS = \
	common/cfg_utils.o $(HOST_INI_OBJS) \
	datalink_arq/arq.o datalink_arq/arq_trace.o datalink_arq/arq_tnc.o datalink_arq/arith.o datalink_arq/arq_channels.o \
	datalink_arq/arq_fsm.o datalink_arq/arq_protocol.o datalink_arq/arq_timing.o datalink_arq/arq_modem.o datalink_arq/arq_crypto.o common/noise_kk.o \
	datalink_arq/carousel.o datalink_arq/rs_erasure.o $(CAR_COMP_OBJ) \
	datalink_broadcast/broadcast.o datalink_broadcast/kiss.o \
	modem/modem.o modem/modem_freedv.o modem/modem_mfsk.o modem/mfsk/mfsk.o modem/mfsk/mfsk_ofdm.o modem/mfsk/mfsk_sync.o \
	modem/mfsk/mfsk_ldpc.o modem/mfsk/mfsk_ldpc_1_16.o modem/mfsk/mfsk_ldpc_2_16.o modem/mfsk/mfsk_ldpc_3_16.o \
	modem/mfsk/mfsk_ldpc_5_16.o modem/mfsk/mfsk_ldpc_8_16.o modem/mfsk/mfsk_ldpc_4_20.o modem/modem_psk.o modem/modem_ctl.o modem/psk/mpsk.o modem/framer.o modem/channel_busy.o modem/monitor_frame.o modem/rx_notch.o modem/rx_blanker.o modem/rx_diversity.o modem/gw_beacon.o modem/station_id.o \
	common/os_interop.o $(HOST_SHM_OBJS) common/crc6.o common/hermes_log.o common/virtual_clock.o common/audio_rt.o \
	common/chan.o common/queue.o common/mercury_engine.o audioio/audio_fallback.o common/mercury_cli.o common/mercury_modes.o common/message_store.o \
	data_interfaces/tcp_interfaces.o data_interfaces/net.o \
	gui_interface/ui_communication.o gui_interface/ui_status.o gui_interface/ui_devices.o gui_interface/ui_history.o \
	gui_interface/websocket/ws_json.o $(HOST_UI_OBJS) \
	$(HOST_RADIO_OBJS)

# Simply-expanded (:=), so the dedupe below can refer to it without make
# complaining that the variable references itself.
MERCURY_CORE_OBJS_W64 := $(filter-out radio_io/sbitx_io.o radio_io/shm_utils.o,$(MERCURY_CORE_OBJS))

# rigctl_parse.o may already be here, inherited from MERCURY_CORE_OBJS when the
# HOST has hamlib.  Adding it unconditionally put it in the archive twice --
# two identical members, which GNU ld tolerates but a stricter linker need not,
# and which is simply wrong either way.  Add it only when it is not already
# present, so the Windows archive is correct whether or not the host has hamlib.
ifneq ($(strip $(HAMLIB_W64_LIBS)),)
MERCURY_CORE_OBJS_W64 += $(filter-out $(MERCURY_CORE_OBJS_W64),radio_io/rigctl_parse.o)
endif

# $(HIDAPI_OBJS) is listed in MERCURY_CORE_OBJS but is NOT built by
# internal_deps -- the vendored hidapi object has its own top-level rule, and
# radio_io's sub-make does not build it either.  Without it as a prerequisite
# the archive step just assumed the file was lying around from an earlier
# build, which it was until `clean` started removing it properly:
#     ar: radio_io/hidapi-macos/hid.o: No such file or directory
# $(BINARY) already declares it via MERCURY_LINK_INPUTS, which is why the CLI
# build was unaffected and only the .app/.dmg packaging path broke.
libmercury_core.a: internal_deps $(HIDAPI_OBJS) $(BCAST_FILE_OBJS) $(MODEM_TOP_OBJS) $(HOST_API_OBJS)
	$(CC) $(CFLAGS) $(RAPTORQ_CFLAGS) -I. -c $(FYNE_UI_DIR)/engine/mercury_bridge.c -o $(FYNE_UI_DIR)/engine/mercury_bridge.o
	# Remove a stale archive first: macOS ar (cctools) refuses to update an
	# existing *fat* .a in place, so a leftover universal build would wedge the
	# next native build ("is a fat file"). Fresh create is identical on Linux.
	rm -f $@
	$(AR) rcs $@ $(MERCURY_CORE_OBJS) $(BCAST_FILE_OBJS) $(HOST_API_OBJS) $(FYNE_UI_DIR)/engine/mercury_bridge.o

# The daemon build: everything but the host-replaceable modules, plus host/,
# for a program that links Mercury in (hermes-radio-daemon).  Link it with
# modem/freedv/libfreedvdata.a, -liniparser and, where this build found
# libsodium (config.mk, ARQ_CRYPTO), -lsodium; the host also provides the
# hermes_shm rings (ring_buffer_posix, shm_posix).  It runs the engine through
# the bridge's mercury_init/mercury_shutdown and host/mercury_host.h.
HOST_CFLAGS = $(CFLAGS) -Ihost $(INIPARSER_CFLAGS)

host/%.o: host/%.c host/mercury_host.h
	$(CC) $(HOST_CFLAGS) -c $< -o $@

host/api_host.w64.o: host/api_host.c host/mercury_host.h
	$(MINGW_CC) $(HOST_CFLAGS) -c $< -o $@

libmercury_host.a: internal_deps audioio/audio_fallback.o $(BCAST_FILE_OBJS) $(MODEM_TOP_OBJS) $(HOST_AUDIO_OBJS) $(HOST_RADIO_OBJS) $(HOST_UI_OBJS) $(HOST_API_OBJS)
ifneq ($(MERCURY_HOST),daemon)
	$(error libmercury_host.a is the daemon build: make libmercury_host.a MERCURY_HOST=daemon)
endif
	$(CC) $(CFLAGS) $(RAPTORQ_CFLAGS) -I. -c $(FYNE_UI_DIR)/engine/mercury_bridge.c -o $(FYNE_UI_DIR)/engine/mercury_bridge.o
	rm -f $@
	$(AR) rcs $@ $(MERCURY_CORE_OBJS) $(HOST_AUDIO_OBJS) $(HOST_API_OBJS) $(BCAST_FILE_OBJS) $(FYNE_UI_DIR)/engine/mercury_bridge.o

# What this build of libmercury_host.a adds to the host program's link line,
# beyond freedv's archive and -liniparser: -lsodium where the encryption is
# built in (config.mk, ARQ_CRYPTO), nothing otherwise.  For the host's
# Makefile, so the two never disagree:
#   $(shell $(MAKE) -s -C vendor/mercury host-ldflags MERCURY_HOST=daemon)
host-ldflags:
	@echo $(CRYPTO_LDFLAGS) $(FFTW3F_LDFLAGS)

# Links every object of libmercury_host.a into a program, with what a host
# supplies (iniparser, the hermes_shm rings) taken from our own copies: a
# function the core calls that host/ doesn't define fails here, not in the
# host's build (1.9.24: #534's two audioio calls).
check-host-link: libmercury_host.a
	echo 'int main(void) { return 0; }' > .check_host_link.c
	$(CC) -o .check_host_link .check_host_link.c -Wl,--whole-archive libmercury_host.a -Wl,--no-whole-archive \
		modem/freedv/libfreedvdata.a common/iniparser/iniparser.o common/iniparser/dictionary.o \
		common/ring_buffer_posix.o common/shm_posix.o -lm -lpthread $(ATOMIC_LDFLAGS) $(CRYPTO_LDFLAGS) $(FFTW3F_LDFLAGS)
	rm -f .check_host_link .check_host_link.c

# The OS=Windows_NT internal_deps sub-make compiles cm108_ptt.o with
# -DHAVE_HIDAPI, so the archive must carry the matching vendored hidapi object.
# It can't come from $(HIDAPI_OBJS): that is evaluated in this (host) context,
# where it is empty on Linux.  Resolve the vendored object directly, mirroring
# the wildcard guard in the hidapi detection block above.
HIDAPI_W64_OBJ :=
ifneq ($(wildcard $(HIDAPI_W64_DIR)/src/hid.c),)
HIDAPI_W64_OBJ := $(HIDAPI_W64_DIR)/hid.o
endif

libmercury_core_w64.a: $(HIDAPI_W64_OBJ)
	$(MAKE) internal_deps OS=Windows_NT CC=$(MINGW_CC) AR=$(MINGW_AR) HAVE_HERMES_SHM=0
	# The modem objects no sub-make builds (see MODEM_TOP_OBJS), cross-compiled.
	$(MAKE) $(MODEM_TOP_OBJS) OS=Windows_NT CC=$(MINGW_CC) AR=$(MINGW_AR) HAVE_HERMES_SHM=0
	# The bridge calls bcast_file_*, so the RaptorQ objects belong in this
	# archive too -- built with the cross compiler into their own .w64.o paths,
	# so a native build afterwards is not left linking Windows objects.
	$(MAKE) $(BCAST_FILE_OBJS_W64) $(HOST_API_OBJS_W64) OS=Windows_NT HAVE_HERMES_SHM=0
	$(MINGW_CC) $(CFLAGS) $(RAPTORQ_CFLAGS) -I. -c $(FYNE_UI_DIR)/engine/mercury_bridge.c -o $(FYNE_UI_DIR)/engine/mercury_bridge_w64.o
	$(MINGW_AR) rcs $@ $(MERCURY_CORE_OBJS_W64) $(HIDAPI_W64_OBJ) $(BCAST_FILE_OBJS_W64) $(HOST_API_OBJS_W64) $(FYNE_UI_DIR)/engine/mercury_bridge_w64.o

# HIDAPI_LDFLAGS is passed through CGO_LDFLAGS rather than hardcoded in
# mercury_link_linux.go's #cgo directive, because hidapi is OPTIONAL: only this
# Makefile knows whether pkg-config found it.  Without this, cm108_ptt.o's
# hid_* references go unresolved on any host that HAS hidapi installed.
#
# WS_TLS_LDFLAGS rides along for the same reason: whether the websocket server
# has an OpenSSL backend is decided by pkg-config in config.mk, so only the
# Makefile knows whether ws_tls.o carries SSL_* references.  It is empty on
# Windows and macOS, which build without TLS.
#
# LIBGPIOD_LDFLAGS: the same again for gpio_ptt.o, built with libgpiod only
# when pkg-config finds libgpiod >= 2 (Linux).
#
# FYNE_UI_TAGS: build tags added to mercury_embedded.  Sailfish OS has no X11
# and no libGL, and runs the GPU driver through libhybris:
#   make fyne-ui FYNE_UI_TAGS=wayland,gles2,egl,hybris EXTRA_CFLAGS="-g -O2 -fPIE"
# (sailfish/build-mercury-ui.sh does the rest of the setup).
FYNE_UI_TAGS ?=
comma := ,
FYNE_NATIVE_LDFLAGS = $(COMMON_LDFLAGS) $(HIDAPI_LDFLAGS) $(WS_TLS_LDFLAGS) $(CRYPTO_LDFLAGS) $(FFTW3F_LDFLAGS) $(LIBGPIOD_LDFLAGS)

fyne-ui: libmercury_core.a
	@echo "Building Mercury UI (native: Linux or macOS)..."
	$(HAMLIB_MACOS_CHECK)
	cd $(FYNE_UI_DIR) && CGO_ENABLED=1 \
		CGO_CPPFLAGS="$(EXTRA_CPPFLAGS)" \
		CGO_CFLAGS="$(or $(strip $(EXTRA_CFLAGS)),-g -O2)" \
		CGO_LDFLAGS="$(FYNE_NATIVE_LDFLAGS)" \
		go build -buildmode=pie -tags mercury_embedded$(if $(FYNE_UI_TAGS),$(comma)$(FYNE_UI_TAGS)) \
		-ldflags "-X main.coreBuildID=$$(cksum $(abspath libmercury_core.a) | cut -d' ' -f1)" \
		-o $(abspath mercury-ui) .
	@echo "  -> mercury-ui"

# The UI package's unit tests link the same C libraries as the binary, so they
# need the same CGO_LDFLAGS.  A bare `go test` in that directory misses
# sodium, gpiod, fftw3f, hidapi and the TLS libraries and fails to link.
fyne-ui-test: libmercury_core.a
	@echo "Testing Mercury UI package..."
	cd $(FYNE_UI_DIR) && CGO_ENABLED=1 \
		CGO_CPPFLAGS="$(EXTRA_CPPFLAGS)" \
		CGO_CFLAGS="$(or $(strip $(EXTRA_CFLAGS)),-g -O2)" \
		CGO_LDFLAGS="$(FYNE_NATIVE_LDFLAGS)" \
		go test -count=1 -tags mercury_embedded$(if $(FYNE_UI_TAGS),$(comma)$(FYNE_UI_TAGS)) ./...

# Linux AppImage bundle (x86_64 or aarch64).  Bundles mercury-ui and its
# non-system shared libraries into Mercury-<version>-<arch>.AppImage.
fyne-ui-appimage: fyne-ui
	packaging/appimage/build-appimage.sh

# Package the native executable in Mercury.app with its Info.plist and icon.
# Requires the tool:  go install fyne.io/tools/cmd/fyne@latest
PLIST_BUDDY    ?= /usr/libexec/PlistBuddy
FYNE           ?= fyne
MACOS_APP_NAME ?= Mercury
MACOS_APP_ID   ?= org.rhizomatica.mercury

fyne-ui-macos: fyne-ui
	@command -v $(FYNE) >/dev/null 2>&1 || { \
		echo "error: '$(FYNE)' not found — install it with:"; \
		echo "  go install fyne.io/tools/cmd/fyne@latest"; \
		exit 1; }
	@echo "Packaging $(MACOS_APP_NAME).app (macOS)..."
	cd $(FYNE_UI_DIR) && $(FYNE) package -os darwin -tags mercury_embedded \
		-name $(MACOS_APP_NAME) -appID $(MACOS_APP_ID) -icon mercury-ui.png \
		-executable $(abspath mercury-ui)
	$(PLIST_BUDDY) -c "Add :NSMicrophoneUsageDescription string 'Mercury needs access to the radio audio to listen for data signals'" $(FYNE_UI_DIR)/$(MACOS_APP_NAME).app/Contents/Info.plist
	$(if $(MACOS_MIN_GIVEN),plutil -replace LSMinimumSystemVersion -string $(MACOS_MIN) $(FYNE_UI_DIR)/$(MACOS_APP_NAME).app/Contents/Info.plist)
	@echo "  -> $(FYNE_UI_DIR)/$(MACOS_APP_NAME).app"

# Wrap the .app in a compressed, drag-to-install .dmg (Applications symlink).
# Run on macOS after fyne-ui-macos.  Unsigned — Gatekeeper will warn on first
# open (right-click → Open), which is expected for an unnotarised build.
# Version-stamped, like the Windows artifacts (mercury-$(MERCURY_VERSION)-w64-*.zip
# and Mercury_$(MERCURY_VERSION)_Setup.exe).  A bare Mercury.dmg is impossible to
# tell apart from the previous one in a downloads folder or on a release page.
MACOS_DMG           ?= $(MACOS_APP_NAME)-$(MERCURY_VERSION).dmg
MACOS_DMG_UNIVERSAL ?= $(MACOS_APP_NAME)-$(MERCURY_VERSION)-universal.dmg
MACOS_CLI_PARK       = mercury-cli-universal

# ---- macOS code signing (rcodesign) --------------------------------------
# github.com/indygreg/apple-platform-rs -- a pure-Rust reimplementation that
# signs Mach-O binaries, BUNDLES, .dmg images and .pkg archives, and notarizes
# and staples, with no Mac, no Xcode and no keychain.  Used instead of Apple's
# codesign so the signing certificate never has to reach a macOS runner, and
# instead of anchore/quill, which cannot sign bundles or disk images at all
# (anchore/quill#815, #550, both open) -- the two things Gatekeeper judges.
#
# Verified: a Mercury.app signed by rcodesign 0.28.0 on Linux passes Apple's
# own `codesign --verify --deep --strict` on macOS 15.7.7 ("valid on disk",
# "satisfies its Designated Requirement"), with CodeResources written and the
# universal Mach-O sealed.
#
# NOTE this does not remove macOS from the release entirely: hdiutil builds the
# .dmg and is Apple-only.  What moves off the Mac is signing and notarization.
#
#   MACOS_SIGN_P12 / MACOS_SIGN_P12_PASSWORD    Developer ID cert
#
# Opt-in, same shape as win_sign: with no certificate the build still completes
# and says so, keeping developer builds unchanged.  0.28.0 is the version
# pinned by indygreg/apple-code-sign-action.
RCODESIGN ?= rcodesign

# Hardened runtime entitlements for the .app.  The runtime is mandatory for
# notarization and denies audio input and USB HID by default, so without these
# a perfectly notarized Mercury cannot hear the radio or key it over CM108 --
# a failure that appears on the user's machine, never in the build.  The CLI
# binary and the .dmg do not take entitlements.
MACOS_ENTITLEMENTS ?= $(CURDIR)/macos/entitlements.plist

# $(call macos_sign,<mach-o | bundle dir | dmg>[,<identifier>][,<entitlements>])
# --code-signature-flags runtime is the hardened runtime, which notarization
# requires; Apple rejects the upload without it.
define macos_sign
	@if [ -n "$(MACOS_SIGN_P12)" ]; then \
		command -v $(RCODESIGN) >/dev/null 2>&1 || { \
			echo "error: MACOS_SIGN_P12 is set but '$(RCODESIGN)' is not installed"; \
			echo "  https://github.com/indygreg/apple-platform-rs/releases"; \
			exit 1; }; \
		echo "Signing (rcodesign): $(1)"; \
		$(RCODESIGN) sign \
			--p12-file "$(MACOS_SIGN_P12)" \
			--p12-password "$(MACOS_SIGN_P12_PASSWORD)" \
			--code-signature-flags runtime \
			$(if $(2),--binary-identifier "$(2)",) \
			$(if $(3),--entitlements-xml-file "$(3)",) \
			"$(1)" || exit 1; \
	else \
		echo "WARNING: MACOS_SIGN_P12 unset — $(1) is unsigned"; \
	fi
endef

# ---- iOS app ---------------------------------------------------------------
# Mercury for iOS: the daemon, unchanged, inside a minimal UIKit app
# (ios/MercuryHost.m) that runs it on a thread of its own.  iOS gives the
# microphone, and background running, only to an app.  Build with an iOS
# compiler, e.g. on a Mac:
#   make ios-app CC="xcrun -sdk iphonesimulator clang -arch x86_64 -mios-simulator-version-min=17.0"
#   make ios-app CC="xcrun -sdk iphoneos clang -arch arm64 -miphoneos-version-min=17.0"
# The simulator build is signed ad hoc; a device build needs signing with a
# development or distribution identity before it installs.
IOS_APP ?= ios/Mercury.app
ifeq ($(TARGET_IOS_SIM),1)
IOS_PLATFORM = iPhoneSimulator
else
IOS_PLATFORM = iPhoneOS
endif
IOS_CORE_INPUTS = $(filter-out main.o,$(MERCURY_LINK_INPUTS))

ios/mercury_main.o: main.c .git_hash_stamp
	$(CC) $(CFLAGS) -Dmain=mercury_main -c main.c -o $@

ios/MercuryHost.o: ios/MercuryHost.m
	$(CC) $(CFLAGS) -fobjc-arc -c ios/MercuryHost.m -o $@

ios-app:
ifneq ($(TARGET_IOS),1)
	$(error ios-app needs an iOS compiler: CC="xcrun -sdk iphonesimulator clang ...")
endif
	$(MAKE) internal_deps
	$(MAKE) ios/mercury_main.o ios/MercuryHost.o $(MODEM_TOP_OBJS)
	mkdir -p $(IOS_APP)
	$(CC) $(COMMON_LDFLAGS) -o $(IOS_APP)/Mercury ios/MercuryHost.o ios/mercury_main.o \
		$(IOS_CORE_INPUTS) $(LDFLAGS) -framework UIKit $(SAN_LDFLAGS)
	sed -e 's/@VERSION@/$(MERCURY_VERSION)/' -e 's/@PLATFORM@/$(IOS_PLATFORM)/' \
		ios/Info.plist.in > $(IOS_APP)/Info.plist
	codesign --force --sign - $(IOS_APP)
	@echo "  -> $(IOS_APP)  ($(IOS_PLATFORM))"

# Mercury for iOS with its GUI: the Fyne UI with the engine embedded, the iOS
# counterpart of fyne-ui-macos.  Same compiler arguments as ios-app.  It is
# built with go build (GOOS=ios) and bundled here rather than with
# `fyne package -os ios`, which insists on a signing identity even for the
# simulator; a device build still needs signing before it installs.
IOS_UI_APP ?= ios/MercuryUI.app

fyne-ui-ios:
ifneq ($(TARGET_IOS),1)
	$(error fyne-ui-ios needs an iOS compiler: CC="xcrun -sdk iphonesimulator clang ...")
endif
	$(MAKE) libmercury_core.a
	mkdir -p $(IOS_UI_APP)
	cd $(FYNE_UI_DIR) && CGO_ENABLED=1 GOOS=ios GOARCH=$(TARGET_GOARCH) CC="$(CC)" CXX="$(CC)" \
		CGO_LDFLAGS="$(strip $(CGO_LDFLAGS) $(FFTW3F_LDFLAGS))" \
		go build -tags mercury_embedded \
		-ldflags "-X main.coreBuildID=$$(cksum $(abspath libmercury_core.a) | cut -d' ' -f1)" \
		-o $(abspath $(IOS_UI_APP))/Mercury .
	sed -e 's/@VERSION@/$(MERCURY_VERSION)/' -e 's/@PLATFORM@/$(IOS_PLATFORM)/' \
		ios/Info.plist.in > $(IOS_UI_APP)/Info.plist
	codesign --force --sign - $(IOS_UI_APP)
	@echo "  -> $(IOS_UI_APP)  ($(IOS_PLATFORM), $(TARGET_GOARCH))"

# Mercury for Android with its GUI: the Fyne UI with the engine embedded, as
# an .apk to sideload (Sailfish OS runs it too, through Android App Support),
# or as an .aab for Google Play.  CC is the NDK's clang for the target ABI and
# API level 26 (AAudio):
#   NDK=~/Android/android-ndk-r27d
#   make fyne-ui-android ANDROID_NDK_HOME=$NDK ANDROID_HOME=~/Android/sdk \
#        CC=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android26-clang \
#        AR=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-ar
# fyne links the Go side at API 21, where there is no libaaudio, so the link
# is pointed at the API 26 stubs, through a generated Go file: fyne's release
# build (the .aab) replaces CGO_LDFLAGS with its own.  The app needs Android 8
# or newer, and Play offers it to every phone its minSdkVersion admits, so it
# is built with fyne's tool at minSdkVersion 26 (FYNE_ANDROID, below).  The
# versionCode is 10 * (MAJOR*10000 + MINOR*100 + PATCH) (1.9.24 -> 109240): the
# last digit is for a rebuild of the same version, as Play needs a new
# versionCode for every upload (1.9.20 to 1.9.23 had MAJOR*10000 + MINOR*100 +
# PATCH, and Play has 10924).  Without ANDROID_RELEASE=1 the .apk is
# debuggable and signed with fyne's debug key, which is public.  A release is
# signed again (v1-v3) with our own key:
#   ANDROID_KEYSTORE=release.jks [ANDROID_KEY_ALIAS=mercury], and the
#   keystore password in the environment variable ANDROID_KEYSTORE_PASS.
# Every update must carry the same key, or Android refuses to install it.
ANDROID_APK ?= Mercury-$(MERCURY_VERSION).apk
ANDROID_API = 26
ANDROID_BUILD ?= $(shell echo $(MERCURY_VERSION) | awk -F. '{ print 10 * ($$1 * 10000 + $$2 * 100 + $$3) }')
ANDROID_TRIPLE = $(if $(filter amd64,$(TARGET_GOARCH)),x86_64,aarch64)-linux-android
ANDROID_KEY_ALIAS ?= mercury
ANDROID_BUILD_TOOLS ?= $(lastword $(sort $(wildcard $(ANDROID_HOME)/build-tools/*)))
ANDROID_SYSROOT_LIB = $(ANDROID_NDK_HOME)/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/$(ANDROID_TRIPLE)/$(ANDROID_API)
ANDROID_LINK_GO = $(FYNE_UI_DIR)/zz_ndk_link_android.go

# fyne's own tool (fyne.io/tools) with its minSdkVersion (binres.MinSDK, 21)
# at ANDROID_API: it is the only value it writes there, and a manifest that
# declares uses-sdk itself is refused.  Built once into .fyne-android/.
#
# The tool carries the app's Java as a dex (dex.go: GoNativeActivity and its
# helpers), with no way to add classes of our own.  Ours (ANDROID_JAVA: the
# foreground service, and the activity through which another app starts and
# stops Mercury) are compiled against the SDK's android.jar and merged into
# that dex with d8, from the build-tools.  Its manifest compiler needs a
# patch for them (below).
FYNE_CLI_VERSION ?= v1.7.3
FYNE_ANDROID = .fyne-android/fyne-$(FYNE_CLI_VERSION)-api$(ANDROID_API)-svc
ANDROID_JAVA = android/ModemService.java android/ControlActivity.java
ANDROID_JAR ?= $(lastword $(sort $(wildcard $(ANDROID_HOME)/platforms/android-*/android.jar)))
JAVAC ?= javac
$(FYNE_ANDROID): $(ANDROID_JAVA) android/fyne-manifest.patch
	@test -f "$(ANDROID_JAR)" || { echo "no android.jar: set ANDROID_HOME (the SDK, with a platform)"; exit 1; }
	@test -x "$(ANDROID_BUILD_TOOLS)/d8" || { echo "no d8: set ANDROID_HOME (the SDK, with build-tools)"; exit 1; }
	rm -rf .fyne-android/src && mkdir -p .fyne-android
	cd .fyne-android && src=$$(GOFLAGS= go mod download -json fyne.io/tools@$(FYNE_CLI_VERSION) | \
		sed -n 's/^[[:space:]]*"Dir": "\(.*\)",$$/\1/p') && cp -R "$$src" src && chmod -R u+w src
	sed -e 's/^const MinSDK = 21$$/const MinSDK = $(ANDROID_API)/' \
		.fyne-android/src/cmd/fyne/internal/mobile/binres/sdk.go > .fyne-android/sdk.go
	grep -q '^const MinSDK = $(ANDROID_API)$$' .fyne-android/sdk.go
	mv .fyne-android/sdk.go .fyne-android/src/cmd/fyne/internal/mobile/binres/sdk.go
	rm -rf .fyne-android/dex && mkdir -p .fyne-android/dex/classes .fyne-android/dex/out
	grep -o '`[^`]*`' .fyne-android/src/cmd/fyne/internal/mobile/dex.go | tr -d '`\n' | \
		base64 -d > .fyne-android/dex/fyne.dex
	$(JAVAC) -source 11 -target 11 -nowarn -classpath "$(ANDROID_JAR)" -d .fyne-android/dex/classes $(ANDROID_JAVA)
	"$(ANDROID_BUILD_TOOLS)/d8" --min-api $(ANDROID_API) --lib "$(ANDROID_JAR)" --output .fyne-android/dex/out \
		.fyne-android/dex/fyne.dex .fyne-android/dex/classes/org/rhizomatica/mercury/*.class
	{ printf '// Code generated by the Makefile (fyne dex + $(notdir $(ANDROID_JAVA))). DO NOT EDIT.\n\npackage mobile\n\nvar dexStr = `'; \
		base64 < .fyne-android/dex/out/classes.dex | tr -d '\n'; printf '`\n'; } > .fyne-android/dex/dex.go
	mv .fyne-android/dex/dex.go .fyne-android/src/cmd/fyne/internal/mobile/dex.go
	# Its manifest compiler has no entry for the service's foregroundServiceType
	# (newer than its attribute table, which cannot be regenerated from a
	# current SDK), and writes attributes in an order in which Android misses
	# some, ControlActivity's permission among them: android/fyne-manifest.patch.
	patch -d .fyne-android/src -p1 < android/fyne-manifest.patch
	# A host tool: none of the target's CC, GOOS or cgo flags.
	cd .fyne-android/src && env -u CC -u CXX -u AR -u GOOS -u GOARCH -u CGO_CFLAGS -u CGO_LDFLAGS \
		CGO_ENABLED=0 go build -o ../$(notdir $@) ./cmd/fyne

# Both Android builds: the engine for the target, the manifest, and the link
# to the API 26 libraries.
android-prep: $(FYNE_ANDROID)
ifneq ($(TARGET_ANDROID),1)
	$(error the Android builds need the NDK's compiler: CC=.../aarch64-linux-android26-clang)
endif
ifeq ($(ANDROID_NDK_HOME),)
	$(error the Android builds need ANDROID_NDK_HOME (and ANDROID_HOME, the SDK))
endif
	$(MAKE) internal_deps
	$(MAKE) libmercury_core.a
	sed -e 's/@VERSION@/$(MERCURY_VERSION)/' -e 's/@BUILD@/$(ANDROID_BUILD)/' \
		-e 's/@DEBUG@/$(if $(filter 1,$(ANDROID_RELEASE)),false,true)/' \
		android/AndroidManifest.xml.in > $(FYNE_UI_DIR)/AndroidManifest.xml
	printf '//go:build android\n\npackage main\n\n// #cgo LDFLAGS: -L%s %s\nimport "C"\n' \
		"$(ANDROID_SYSROOT_LIB)" "$(FFTW3F_LDFLAGS)" > $(ANDROID_LINK_GO)

fyne-ui-android: android-prep
	cd $(FYNE_UI_DIR) && $(CURDIR)/$(FYNE_ANDROID) package -os android/$(TARGET_GOARCH) -tags mercury_embedded \
		--app-id org.rhizomatica.mercury --name Mercury --icon mercury-ui.png \
		--app-version $(MERCURY_VERSION) --app-build $(ANDROID_BUILD) \
		$(if $(filter 1,$(ANDROID_RELEASE)),--release)
	rm -f $(FYNE_UI_DIR)/AndroidManifest.xml $(ANDROID_LINK_GO)
	# Aligned, or Android cannot map the dex from the .apk and unpacks it at
	# every start ("please zipalign to 4 bytes").  apksigner signs after the
	# alignment; the debug .apk keeps fyne's signature, which zipalign leaves
	# valid (v1 only).
	$(ANDROID_BUILD_TOOLS)/zipalign -f -p 4 $(FYNE_UI_DIR)/Mercury.apk $(ANDROID_APK)
	rm -f $(FYNE_UI_DIR)/Mercury.apk
ifneq ($(ANDROID_KEYSTORE),)
	$(ANDROID_BUILD_TOOLS)/apksigner sign --ks $(ANDROID_KEYSTORE) --ks-key-alias $(ANDROID_KEY_ALIAS) \
		--ks-pass env:ANDROID_KEYSTORE_PASS $(ANDROID_APK)
	$(ANDROID_BUILD_TOOLS)/apksigner verify $(ANDROID_APK)
endif
	@echo "  -> $(ANDROID_APK)  (android/$(TARGET_GOARCH), versionCode $(ANDROID_BUILD))"

# The .aab for Google Play: fyne's release build (target SDK 36, 16 KB pages),
# signed with the Play upload key; Google signs what it serves with the
# release key (Play App Signing).  Needs bundletool on PATH, the upload key in
# ANDROID_UPLOAD_KEYSTORE [ANDROID_UPLOAD_KEY_ALIAS=upload], and its password
# in the environment variable ANDROID_UPLOAD_KEYSTORE_PASS.
ANDROID_AAB ?= Mercury-$(MERCURY_VERSION).aab
ANDROID_UPLOAD_KEY_ALIAS ?= upload
fyne-ui-android-aab: ANDROID_RELEASE = 1
fyne-ui-android-aab: android-prep
ifeq ($(ANDROID_UPLOAD_KEYSTORE),)
	$(error fyne-ui-android-aab needs ANDROID_UPLOAD_KEYSTORE (and ANDROID_UPLOAD_KEYSTORE_PASS))
endif
	# jarsigner takes the password as an argument: fyne passes no other way.
	cd $(FYNE_UI_DIR) && $(CURDIR)/$(FYNE_ANDROID) release -os android/$(TARGET_GOARCH) --tags mercury_embedded \
		--app-id org.rhizomatica.mercury --name Mercury --icon mercury-ui.png \
		--app-version $(MERCURY_VERSION) --app-build $(ANDROID_BUILD) \
		--keystore $(abspath $(ANDROID_UPLOAD_KEYSTORE)) --key-name $(ANDROID_UPLOAD_KEY_ALIAS) \
		--keystore-pass "$$ANDROID_UPLOAD_KEYSTORE_PASS"
	rm -f $(FYNE_UI_DIR)/AndroidManifest.xml $(ANDROID_LINK_GO)
	mv $(FYNE_UI_DIR)/Mercury.aab $(ANDROID_AAB)
	@echo "  -> $(ANDROID_AAB)  (android/$(TARGET_GOARCH), versionCode $(ANDROID_BUILD))"

# The device build as an .ipa for App Store Connect (and from there Apple's
# notarization for alternative distribution, e.g. AltStore PAL): fyne-ui-ios
# built with the iphoneos compiler, plus what Xcode would add -- the icon
# compiled into an asset catalog, the SDK keys App Store Connect checks, the
# privacy manifest, the embedded provisioning profile -- signed for
# distribution.
#   make fyne-ui-ios-ipa CC="xcrun -sdk iphoneos clang -arch arm64 -miphoneos-version-min=17.0" \
#        IOS_SIGN_IDENTITY="Apple Distribution: ..." IOS_PROFILE=path/to/profile.mobileprovision \
#        [IOS_BUILD=<build number>]
# IOS_BUILD is CFBundleVersion: every upload of the same version needs a new one.
# Without IOS_SIGN_IDENTITY it is the sideload .ipa (SideStore, AltStore
# Classic): signed ad hoc, no profile, which the installer re-signs with its
# user's Apple ID.
IOS_IPA ?= Mercury-$(MERCURY_VERSION)$(if $(IOS_SIGN_IDENTITY),,-ios-sideload).ipa
IOS_BUILD ?= $(MERCURY_VERSION)
IOS_ASSETS = ios/build-assets

fyne-ui-ios-ipa: fyne-ui-ios
ifeq ($(TARGET_IOS_SIM),1)
	$(error an .ipa is a device build: use the iphoneos compiler)
endif
	@test -z "$(IOS_SIGN_IDENTITY)" -o -f "$(IOS_PROFILE)" || { \
		echo "error: IOS_SIGN_IDENTITY (an Apple Distribution identity) needs IOS_PROFILE (its .mobileprovision)"; exit 1; }
	rm -rf $(IOS_ASSETS) && mkdir -p $(IOS_ASSETS)/Assets.xcassets/AppIcon.appiconset
	cp ios/AppIcon.appiconset/Contents.json $(FYNE_UI_DIR)/mercury-ui.png $(IOS_ASSETS)/Assets.xcassets/AppIcon.appiconset/
	xcrun actool --compile $(IOS_UI_APP) --platform iphoneos --minimum-deployment-target 17.0 \
		--app-icon AppIcon --target-device iphone --target-device ipad \
		--output-partial-info-plist $(IOS_ASSETS)/icon.plist $(IOS_ASSETS)/Assets.xcassets >/dev/null
	$(PLIST_BUDDY) -c "Merge $(IOS_ASSETS)/icon.plist" $(IOS_UI_APP)/Info.plist
	# The SDK and toolchain keys Xcode writes into every app; App Store Connect
	# rejects an upload without them.
	P=$(IOS_UI_APP)/Info.plist; V=$$(xcrun --sdk iphoneos --show-sdk-version); B=$$(xcrun --sdk iphoneos --show-sdk-build-version); \
	XV=$$(xcodebuild -version | sed -n 's/^Xcode \([0-9]*\)\.\([0-9]*\).*/\1\20/p'); XB=$$(xcodebuild -version | sed -n 's/^Build version //p'); \
	$(PLIST_BUDDY) -c "Add :DTPlatformName string iphoneos" -c "Add :DTPlatformVersion string $$V" \
		-c "Add :DTSDKName string iphoneos$$V" -c "Add :DTSDKBuild string $$B" -c "Add :DTPlatformBuild string $$B" \
		-c "Add :DTXcode string $$XV" -c "Add :DTXcodeBuild string $$XB" \
		-c "Add :DTCompiler string com.apple.compilers.llvm.clang.1_0" \
		-c "Add :BuildMachineOSBuild string $$(sw_vers -buildVersion)" \
		-c "Add :UIRequiredDeviceCapabilities array" -c "Add :UIRequiredDeviceCapabilities:0 string arm64" \
		-c "Set :CFBundleVersion $(IOS_BUILD)" $$P
	cp ios/PrivacyInfo.xcprivacy $(IOS_UI_APP)/
ifeq ($(IOS_SIGN_IDENTITY),)
	codesign --force --sign - $(IOS_UI_APP)
else
	cp "$(IOS_PROFILE)" $(IOS_UI_APP)/embedded.mobileprovision
	# Entitlements from the profile's app ID and team.  The profile's own
	# keychain group is a wildcard (TEAM.*), which is not valid in an app's
	# signature, so it is not copied.
	security cms -D -i "$(IOS_PROFILE)" > $(IOS_ASSETS)/profile.plist
	A=$$($(PLIST_BUDDY) -c "Print :Entitlements:application-identifier" $(IOS_ASSETS)/profile.plist); \
	T=$$($(PLIST_BUDDY) -c "Print :TeamIdentifier:0" $(IOS_ASSETS)/profile.plist); \
	E=$(IOS_ASSETS)/entitlements.plist; rm -f $$E; \
	$(PLIST_BUDDY) -c "Add :application-identifier string $$A" -c "Add :com.apple.developer.team-identifier string $$T" \
		-c "Add :get-task-allow bool false" -c "Add :beta-reports-active bool true" $$E >/dev/null
	codesign --force --sign "$(IOS_SIGN_IDENTITY)" --entitlements $(IOS_ASSETS)/entitlements.plist $(IOS_UI_APP)
endif
	codesign --verify --deep --strict $(IOS_UI_APP)
	mkdir -p $(IOS_ASSETS)/Payload && cp -R $(IOS_UI_APP) $(IOS_ASSETS)/Payload/
	rm -f $(IOS_IPA) && cd $(IOS_ASSETS) && zip -qry $(abspath $(IOS_IPA)) Payload
	@echo "  -> $(IOS_IPA)  (version $(MERCURY_VERSION), build $(IOS_BUILD))"

# Sign an already-built artifact by hand (binary, .app or .dmg):
#   make sign-macos-bin BIN=mercury MACOS_SIGN_P12=cert.p12 MACOS_SIGN_P12_PASSWORD=...
sign-macos-bin:
	$(call macos_sign,$(BIN))
fyne-ui-macos-dmg: fyne-ui-macos
	@echo "Building $(MACOS_DMG)..."
	rm -f $(abspath $(MACOS_DMG))
	rm -rf $(FYNE_UI_DIR)/dmg-stage
	mkdir -p $(FYNE_UI_DIR)/dmg-stage
	cp -R $(FYNE_UI_DIR)/$(MACOS_APP_NAME).app $(FYNE_UI_DIR)/dmg-stage/
	ln -s /Applications $(FYNE_UI_DIR)/dmg-stage/Applications
	hdiutil create -volname "$(MACOS_APP_NAME)" -srcfolder $(FYNE_UI_DIR)/dmg-stage \
		-ov -format UDZO "$(abspath $(MACOS_DMG))"
	rm -rf $(FYNE_UI_DIR)/dmg-stage
	@echo "  -> $(abspath $(MACOS_DMG))"

# ---- Universal (x86_64 + arm64) macOS builds ----
# Each arch is built separately (clang -arch A -> thin objects/binary) and the
# two binaries are lipo-combined; a single -arch x86_64 -arch arm64 link fails
# because intermediate ar archives would hold fat members. The vendored fat
# static hamlib/libusb let ld pick the matching slice for each per-arch link.
#
# OpenSSL is deliberately NOT used here (WS_TLS=0): a Homebrew libssl is built
# for one architecture, so the slice that does not match fails to link, and a
# universal binary that only builds on half the Macs is worse than one without
# wss://.  A single-arch `make fyne-ui-macos` still picks up OpenSSL if the
# system has it.  libsodium (ARQ_CRYPTO=0) and FFTW3 (FREEDV_FFTW=0) the
# same: Homebrew's are one architecture too.

# The oldest macOS the universal builds run on: the vendored Hamlib and libusb
# (radio_io/hamlib-macos) are built for 15.0.  Without a deployment target
# clang and the linker target the build machine's macOS (a release built on
# macos-latest needed macOS 26, #622), and fyne writes 10.11 into Info.plist.
#
# The host-architecture targets build for the host's macOS unless MACOS_MIN is
# given, e.g. `make fyne-ui-macos MACOS_MIN=12.0` on a newer Mac for one on
# Monterey (with hamlib/libusb rebuilt for it: docs/MACOS-UNIVERSAL.md).
ifneq ($(origin MACOS_MIN),undefined)
MACOS_MIN_GIVEN := 1
$(BINARY) fyne-ui fyne-ui-macos fyne-ui-macos-dmg: export MACOSX_DEPLOYMENT_TARGET = $(MACOS_MIN)
endif
MACOS_MIN ?= 15.0
macos-universal fyne-ui-macos-universal: export MACOSX_DEPLOYMENT_TARGET = $(MACOS_MIN)

# Universal, self-contained mercury CLI (pure C).
macos-universal:
	@for A in x86_64 arm64; do \
		echo "== building mercury slice: $$A =="; \
		$(MAKE) clean >/dev/null; \
		$(MAKE) internal_deps CC="clang -arch $$A" WS_TLS=0 ARQ_CRYPTO=0 FREEDV_FFTW=0 || exit 1; \
		$(MAKE) $(BINARY) CC="clang -arch $$A" WS_TLS=0 ARQ_CRYPTO=0 FREEDV_FFTW=0 || exit 1; \
		mv $(BINARY) mercury-$$A || exit 1; \
	done
	lipo -create mercury-x86_64 mercury-arm64 -output $(BINARY)
	rm -f mercury-x86_64 mercury-arm64
	@echo "  -> $(BINARY)  (universal)"
	@lipo -archs $(BINARY)

# Universal, self-contained Mercury.app: build each arch's mercury-ui against
# the matching per-arch core, lipo the two, then package the prebuilt binary.
fyne-ui-macos-universal:
	@command -v $(FYNE) >/dev/null 2>&1 || { \
		echo "error: '$(FYNE)' not found — install it with:"; \
		echo "  go install fyne.io/tools/cmd/fyne@latest"; \
		exit 1; }
	@for A in x86_64 arm64; do \
		case $$A in x86_64) GOA=amd64;; arm64) GOA=arm64;; esac; \
		echo "== building mercury-ui slice: $$A =="; \
		$(MAKE) clean >/dev/null; \
		$(MAKE) libmercury_core.a CC="clang -arch $$A" WS_TLS=0 ARQ_CRYPTO=0 FREEDV_FFTW=0 || exit 1; \
		$(or $(HAMLIB_MACOS_CHECK),:) || exit 1; \
		( cd $(FYNE_UI_DIR) && CGO_ENABLED=1 GOOS=darwin GOARCH=$$GOA CC="clang -arch $$A" \
			go build -tags mercury_embedded \
			-ldflags "-X main.coreBuildID=$$(cksum $(abspath libmercury_core.a) | cut -d' ' -f1)" \
			-o $(abspath mercury-ui-$$A) . ) || exit 1; \
	done
	lipo -create $(abspath mercury-ui-x86_64) $(abspath mercury-ui-arm64) -output $(abspath mercury-ui)
	rm -f $(abspath mercury-ui-x86_64) $(abspath mercury-ui-arm64)
	@echo "Packaging universal $(MACOS_APP_NAME).app..."
	cd $(FYNE_UI_DIR) && $(FYNE) package -os darwin -tags mercury_embedded \
		-name $(MACOS_APP_NAME) -appID $(MACOS_APP_ID) -icon mercury-ui.png \
		-executable $(abspath mercury-ui)
	$(PLIST_BUDDY) -c "Add :NSMicrophoneUsageDescription string 'Mercury needs access to the radio audio to listen for data signals'" $(FYNE_UI_DIR)/$(MACOS_APP_NAME).app/Contents/Info.plist
	@# fyne writes version 0.0.1 and 10.11; the app's own version and floor
	P=$(FYNE_UI_DIR)/$(MACOS_APP_NAME).app/Contents/Info.plist; \
	plutil -replace CFBundleShortVersionString -string $(MERCURY_VERSION) $$P && \
	plutil -replace CFBundleVersion -string $(MACOS_BUILD) $$P && \
	plutil -replace LSMinimumSystemVersion -string $(MACOS_MIN) $$P
	@echo "  -> $(FYNE_UI_DIR)/$(MACOS_APP_NAME).app  (universal, macOS $(MACOS_MIN)+)"
	@lipo -archs $(FYNE_UI_DIR)/$(MACOS_APP_NAME).app/Contents/MacOS/* || true

# Universal .app wrapped in a drag-to-install .dmg.  The finished .dmg lands at
# the repo top level (e.g. ./Mercury-1.9.11-universal.dmg) — the artifact to
# upload.
#
# The image also carries the headless CLI, which it did not before: the Windows
# zip has always shipped mercury.exe next to the GUI, but the Mac image held
# only Mercury.app, so a Mac operator wanting a TNC/uucp station had nothing to
# install.  The GUI is built -tags mercury_embedded (the modem is linked into
# it), so the CLI is a genuinely separate artifact, not a duplicate of it.
#
# It is staged NEXT TO the .app rather than inside Contents/MacOS: a drag-install
# still copies exactly one thing, and stray executables inside a bundle are the
# kind of thing that complicates signing/notarisation later.
#
# Ordering here is deliberate and cannot be expressed as prerequisites: BOTH
# universal targets run `make clean` between their two arch slices, and clean
# removes `mercury` AND Mercury.app — so whichever ran second would delete what
# the first produced.  Build the CLI first, park it under a name clean does not
# match, then package the .app.
fyne-ui-macos-universal-dmg:
	rm -f $(MACOS_CLI_PARK)
	$(MAKE) macos-universal
	mv $(BINARY) $(MACOS_CLI_PARK)
	$(MAKE) fyne-ui-macos-universal
	@echo "Building universal $(MACOS_DMG_UNIVERSAL)..."
	rm -f $(abspath $(MACOS_DMG_UNIVERSAL))
	rm -rf $(FYNE_UI_DIR)/dmg-stage
	mkdir -p $(FYNE_UI_DIR)/dmg-stage
	cp -R $(FYNE_UI_DIR)/$(MACOS_APP_NAME).app $(FYNE_UI_DIR)/dmg-stage/
	ln -s /Applications $(FYNE_UI_DIR)/dmg-stage/Applications
	mkdir -p "$(FYNE_UI_DIR)/dmg-stage/Command Line"
	cp $(abspath $(MACOS_CLI_PARK)) "$(FYNE_UI_DIR)/dmg-stage/Command Line/$(BINARY)"
	$(call macos_sign,$(FYNE_UI_DIR)/dmg-stage/Command Line/$(BINARY))
	cp mercury.ini.example "$(FYNE_UI_DIR)/dmg-stage/Command Line/"
	printf '%s\n' \
	  'Mercury $(MERCURY_VERSION) - command-line (headless) modem' \
	  '' \
	  'Mercury.app next to this folder is the GUI and needs nothing else.' \
	  'This folder is for running Mercury headless: as a TNC for Winlink/BPQ32,' \
	  'or under uucp.' \
	  '' \
	  'Install:' \
	  '  sudo cp mercury /usr/local/bin/' \
	  '  mkdir -p ~/.config/mercury' \
	  '  cp mercury.ini.example ~/.config/mercury/mercury.ini   # then edit for your radio' \
	  '  mercury -h                                              # options' \
	  '' \
	  'Universal binary (Intel + Apple Silicon).  If this build is unsigned, the' \
	  'first run needs:  xattr -d com.apple.quarantine /usr/local/bin/mercury' \
	  > "$(FYNE_UI_DIR)/dmg-stage/Command Line/README.txt"
	@# Seal the bundle before it goes into the image: rcodesign recurses into
	@# nested Mach-Os and writes Contents/_CodeSignature/CodeResources.
	@# Signing the image afterwards does NOT sign what is inside it.
	$(call macos_sign,$(FYNE_UI_DIR)/dmg-stage/$(MACOS_APP_NAME).app,,$(MACOS_ENTITLEMENTS))
	@# Staple BEFORE hdiutil: once the .dmg is built it is read-only, and the
	@# app inside it can never be given a ticket.  Skipped when no notary key
	@# is configured, so an ordinary developer build is unaffected.
	@if [ -n "$(MACOS_NOTARY_KEY)" ] && [ "$(MACOS_STAPLE_APP)" != "0" ]; then \
		RCODESIGN="$(RCODESIGN)" $(CURDIR)/macos/notarize.sh \
			"$(FYNE_UI_DIR)/dmg-stage/$(MACOS_APP_NAME).app" "$(MACOS_NOTARY_KEY)" \
			$(MACOS_NOTARY_WAIT) $(MACOS_NOTARY_RETRIES) || exit 1; \
	else \
		echo "NOTE: .app not stapled (no MACOS_NOTARY_KEY); Gatekeeper will check online"; \
	fi
	hdiutil create -volname "$(MACOS_APP_NAME) $(MERCURY_VERSION)" \
		-srcfolder $(FYNE_UI_DIR)/dmg-stage \
		-ov -format UDZO "$(abspath $(MACOS_DMG_UNIVERSAL))"
	$(call macos_sign,$(abspath $(MACOS_DMG_UNIVERSAL)),$(MACOS_APP_ID))
	rm -rf $(FYNE_UI_DIR)/dmg-stage
	rm -f $(abspath $(MACOS_CLI_PARK))
	@echo "  -> $(abspath $(MACOS_DMG_UNIVERSAL))  (universal, GUI + CLI)"

# ---- Mac App Store ---------------------------------------------------------
# The universal Mercury.app sandboxed (macos/entitlements-appstore.plist),
# signed for the Mac App Store and wrapped in the installer package App Store
# Connect takes.  On a Mac, with both identities in the keychain:
#   make fyne-ui-macos-appstore-pkg \
#        MACOS_APPSTORE_IDENTITY="Apple Distribution: ..." \
#        MACOS_INSTALLER_IDENTITY="3rd Party Mac Developer Installer: ..." \
#        MACOS_APPSTORE_PROFILE=path/to/profile.provisionprofile [MACOS_BUILD=<n>]
# then upload it: xcrun altool --upload-app -t macos -f Mercury-<ver>.pkg ...
# MACOS_BUILD is CFBundleVersion: at most three integers on macOS, higher on
# every upload, so MAJOR.MINOR.PATCH*100 (1.9.21 -> 1.9.2100), and a re-upload
# of the same version adds one (1.9.2101).  The headless CLI is not in it: the
# store takes one sandboxed app.
MACOS_APPSTORE_IDENTITY  ?=
MACOS_INSTALLER_IDENTITY ?=
MACOS_APPSTORE_PROFILE   ?=
MACOS_BUILD              ?= $(shell echo $(MERCURY_VERSION) | awk -F. '{ print $$1 "." $$2 "." $$3 * 100 }')
MACOS_PKG                ?= $(MACOS_APP_NAME)-$(MERCURY_VERSION).pkg
MACOS_STORE_STAGE         = $(FYNE_UI_DIR)/appstore-stage

fyne-ui-macos-appstore-pkg:
	@test -n "$(MACOS_APPSTORE_IDENTITY)" -a -n "$(MACOS_INSTALLER_IDENTITY)" -a -f "$(MACOS_APPSTORE_PROFILE)" || { \
		echo "error: needs MACOS_APPSTORE_IDENTITY, MACOS_INSTALLER_IDENTITY and MACOS_APPSTORE_PROFILE"; exit 1; }
	$(MAKE) fyne-ui-macos-universal
	rm -rf $(MACOS_STORE_STAGE) && mkdir -p $(MACOS_STORE_STAGE)
	cp -R $(FYNE_UI_DIR)/$(MACOS_APP_NAME).app $(MACOS_STORE_STAGE)/
	P=$(MACOS_STORE_STAGE)/$(MACOS_APP_NAME).app/Contents/Info.plist; \
	plutil -replace LSApplicationCategoryType -string public.app-category.utilities $$P && \
	plutil -replace ITSAppUsesNonExemptEncryption -bool NO $$P
	# Readable by all: a profile kept 0600 with the other secrets is refused at
	# upload (ITMS-90255, files only root can read).
	install -m 0644 "$(MACOS_APPSTORE_PROFILE)" $(MACOS_STORE_STAGE)/$(MACOS_APP_NAME).app/Contents/embedded.provisionprofile
	# The sandbox entitlements plus the application and team identifiers of
	# the profile, as Xcode would sign it.
	security cms -D -i "$(MACOS_APPSTORE_PROFILE)" > $(MACOS_STORE_STAGE)/profile.plist
	E=$(MACOS_STORE_STAGE)/entitlements.plist; cp macos/entitlements-appstore.plist $$E; \
	A=$$($(PLIST_BUDDY) -c "Print :Entitlements:com.apple.application-identifier" $(MACOS_STORE_STAGE)/profile.plist); \
	T=$$($(PLIST_BUDDY) -c "Print :TeamIdentifier:0" $(MACOS_STORE_STAGE)/profile.plist); \
	$(PLIST_BUDDY) -c "Add :com.apple.application-identifier string $$A" \
		-c "Add :com.apple.developer.team-identifier string $$T" $$E >/dev/null
	codesign --force --options runtime --entitlements $(MACOS_STORE_STAGE)/entitlements.plist \
		--sign "$(MACOS_APPSTORE_IDENTITY)" $(MACOS_STORE_STAGE)/$(MACOS_APP_NAME).app
	codesign --verify --deep --strict $(MACOS_STORE_STAGE)/$(MACOS_APP_NAME).app
	rm -f $(abspath $(MACOS_PKG))
	productbuild --component $(MACOS_STORE_STAGE)/$(MACOS_APP_NAME).app /Applications \
		--sign "$(MACOS_INSTALLER_IDENTITY)" $(abspath $(MACOS_PKG))
	@echo "  -> $(abspath $(MACOS_PKG))  (version $(MERCURY_VERSION), build $(MACOS_BUILD), Mac App Store)"

# ---- Notarization (rcodesign; network, no Mac) ---------------------------
# Separate from signing on purpose: signing is local and offline, this uploads
# to Apple, waits for the verdict and staples the ticket into the image so
# Gatekeeper accepts it offline afterwards.
#
# Credentials are an App Store Connect API key, encoded once into a JSON file:
#   rcodesign encode-app-store-connect-api-key -o ~/.mercury-notary.json \
#       <issuer-id> <key-id> /path/to/AuthKey_<key-id>.p8
#
# then:  make macos-notarize-dmg MACOS_NOTARY_KEY=~/.mercury-notary.json
MACOS_NOTARY_KEY ?=
# Apple's notary service is not quick, and rcodesign gives up after 600s by
# default -- which fails the build even though the submission is still
# progressing perfectly well.  Measured on a 52 MB .dmg: still "InProgress"
# past 600s, so the default is not a safe margin, it is a coin toss.  Waiting
# longer costs nothing when the service is fast.
MACOS_NOTARY_WAIT ?= 3600

# Submitting and waiting are separate operations on purpose.  rcodesign's
# combined `notary-submit --staple` aborts the whole thing if a single poll
# request fails, and Apple's service is slow enough (observed: still processing
# at 55 minutes on a 52 MB .dmg, and longer for a team's first ever submission)
# that a ~1 hour poll is long enough for one transient HTTP error to be likely.
# Measured failure:
#
#   waiting up to 3600s for package upload 80db453b... to finish processing
#   Error: error sending request for url (.../notary/v2/submissions/80db453b...)
#
# That threw away a 30 minute universal build for a submission Apple was still
# processing perfectly happily.  So: submit once, then retry only the waiting,
# and staple as its own step.
#
# A rejection is NOT retried -- "Invalid" is Apple's verdict, not a hiccup.
#
# Pass MACOS_NOTARY_SUBMISSION=<id> to skip submitting and resume waiting on an
# existing submission, so a timed-out or interrupted run can be finished
# without rebuilding.
MACOS_NOTARY_RETRIES ?= 5
MACOS_NOTARY_SUBMISSION ?=

# Notarize + staple the .app as well as the .dmg.  Stapling only the .dmg
# leaves the app the user drags out with no ticket, so Gatekeeper has to ask
# Apple online at first launch -- exactly the wrong failure mode for stations
# deployed on poor or no connectivity.  Costs a second Apple round trip; set
# to 0 to skip it.
MACOS_STAPLE_APP ?= 1

macos-notarize-dmg:
	@[ -n "$(MACOS_NOTARY_KEY)" ] || { \
		echo "error: set MACOS_NOTARY_KEY to an encoded App Store Connect key"; \
		echo "  rcodesign encode-app-store-connect-api-key -o key.json <issuer> <key-id> AuthKey.p8"; \
		exit 1; }
	@[ -f "$(MACOS_DMG_UNIVERSAL)" ] || { \
		echo "error: $(MACOS_DMG_UNIVERSAL) not built yet"; exit 1; }
	RCODESIGN="$(RCODESIGN)" $(CURDIR)/macos/notarize.sh \
		"$(abspath $(MACOS_DMG_UNIVERSAL))" "$(MACOS_NOTARY_KEY)" \
		$(MACOS_NOTARY_WAIT) $(MACOS_NOTARY_RETRIES) $(MACOS_NOTARY_SUBMISSION)

# ---- Authenticode signing (Windows binaries) ----
# Two modes:
#   A) WIN_SIGN_PFX  set → sign with a local .pfx file via osslsigncode (self-signed test or OV/EV cert).
#   B) WIN_SIGN_PFX  unset, sign script available → sign via Certum SimplySign cloud (PKCS#11).
#   C) Neither → unsigned build (default, no behaviour change).
#
# For mode B, the in-repo script at SIGN_SCRIPT (code-signing/sign.sh) automates
# the SimplySign Desktop login (Xvfb + xdotool + TOTP) and signs over PKCS#11
# with jsign (SunPKCS11 — the SimplySign module is not enumerable by OpenSC).
# It is OPT-IN: it only runs when CERTUM_EMAIL is set in the environment
# (together with CERTUM_OTP_URI_FILE), so plain `windows-zip` stays unsigned by
# default even though the script is present.  See docs/WINDOWS-SIGNING.md.
#
WIN_SIGN_PFX  ?=
WIN_SIGN_PASS ?=
WIN_SIGN_TS   ?= http://timestamp.digicert.com
WIN_SIGN_NAME ?= Mercury HF Modem
WIN_SIGN_URL  ?= https://github.com/Rhizomatica/mercury
SIGN_SCRIPT   ?= $(CURDIR)/code-signing/sign.sh
SIGN_LOGOUT   ?= $(CURDIR)/code-signing/sign-logout.sh

# $(call win_sign,file) — sign in place if a signing method is available.
define win_sign
	@if [ -n "$(WIN_SIGN_PFX)" ]; then \
		echo "Signing (pfx): $(1)"; \
		osslsigncode sign -pkcs12 "$(WIN_SIGN_PFX)" -pass "$(WIN_SIGN_PASS)" \
			-n "$(WIN_SIGN_NAME)" -i "$(WIN_SIGN_URL)" -h sha256 -ts "$(WIN_SIGN_TS)" \
			-in "$(1)" -out "$(1).signed" && mv -f "$(1).signed" "$(1)"; \
	elif [ -x "$(SIGN_SCRIPT)" ] && [ -n "$$CERTUM_EMAIL" ]; then \
		echo "Signing (SimplySign cloud): $(1)"; \
		$(SIGN_SCRIPT) "$(1)"; \
	else \
		echo "WARNING: no signing method available — $(1) is unsigned"; \
	fi
endef

# ---- Windows Authenticode signing targets ----
# Sign the already-built mercury.exe (SimplySign cloud via PKCS#11).
# Requires: sign.sh script, xvfb, fluxbox, xdotool, opensc, osslsigncode.
sign-windows: mercury.exe
	$(call win_sign,mercury.exe)

# Sign an arbitrary .exe (e.g. make sign-windows-bin BIN=mercury-ui.exe)
sign-windows-bin:
	$(call win_sign,$(BIN))

# Build + sign both payload .exe files + zip.
windows-zip-signed: windows fyne-ui-windows
	rm -rf $(WINDOWS_DIR) $(WINDOWS_ZIP)
	mkdir -p $(WINDOWS_DIR)
	cp mercury.exe $(WINDOWS_DIR)/
	cp $(WINDOWS_INSTALLER_DIR)/$(FYNE_UI_BIN) $(WINDOWS_DIR)/
	$(call win_sign,$(WINDOWS_DIR)/mercury.exe)
	$(call win_sign,$(WINDOWS_DIR)/$(FYNE_UI_BIN))
	@[ -x "$(SIGN_LOGOUT)" ] && [ -n "$$CERTUM_EMAIL" ] && $(SIGN_LOGOUT) || true
	cp mercury.ini.example $(WINDOWS_DIR)/
	if ls $(HAMLIB_W64_DIR)/bin/*.dll >/dev/null 2>&1; then \
		cp $(HAMLIB_W64_DIR)/bin/*.dll $(WINDOWS_DIR)/; \
	fi
	zip -9r $(WINDOWS_ZIP) $(WINDOWS_DIR)
	rm -rf $(WINDOWS_DIR)
	@echo "Created $(WINDOWS_ZIP) (signed)"

# Build + sign the installer, PAYLOAD FIRST.
#
# The order is the whole point.  windows-installer stages mercury-ui.exe into
# $(WINDOWS_INSTALLER_DIR) and ISCC packs whatever is sitting there, so signing
# only the finished Setup.exe ships a signed installer that installs an
# UNSIGNED program: the publisher shows on the download, then disappears at the
# moment the user actually runs the thing.  Sign the payload, then build, then
# sign the installer — and do it in one SimplySign session.
#
# ISCC is the Inno Setup compiler, a Windows program: on Linux set ISCC_RUN=wine
# alongside it.  Both are quoted at the point of use, so the default install
# path — which contains a space AND parentheses, "Program Files (x86)" — works
# without the caller escaping anything.  (Passing one combined command string
# does not: the unquoted parens are a shell syntax error.)
#
#   make windows-installer-signed ISCC_RUN=wine \
#        ISCC="$HOME/.wine/drive_c/Program Files (x86)/Inno Setup 6/ISCC.exe"
#
# Leave ISCC unset to stop after signing the payload and print the two commands
# to finish on a Windows box.
ISCC     ?=
ISCC_RUN ?=
# installer.iss sets OutputDir=.. so the installer lands in the project root,
# beside the release ZIP.  Located by glob after the build rather than
# hardcoded, so a version change cannot leave us signing a stale file — or
# nothing at all.
WINDOWS_SETUP_GLOB = Mercury_*_Setup.exe

windows-installer-signed: windows-installer
	$(call win_sign,$(WINDOWS_INSTALLER_DIR)/$(FYNE_UI_BIN))
	$(call win_sign,$(WINDOWS_INSTALLER_DIR)/mercury.exe)
	@rm -f $(WINDOWS_SETUP_GLOB)
	@if [ -z "$(ISCC)" ]; then \
		[ -x "$(SIGN_LOGOUT)" ] && [ -n "$$CERTUM_EMAIL" ] && $(SIGN_LOGOUT) || true; \
		echo ""; \
		echo "Payloads $(FYNE_UI_BIN) + mercury.exe staged in $(WINDOWS_INSTALLER_DIR)/ (see the signing results above)."; \
		echo "ISCC is not set, so the installer itself was not built.  Finish with:"; \
		echo "  ISCC $(WINDOWS_INSTALLER_DIR)/installer.iss"; \
		echo "  make sign-windows-bin BIN=Mercury_\$$(VERSION)_Setup.exe"; \
		echo ""; \
	else \
		echo "Building installer with ISCC..."; \
		if [ -n "$(ISCC_RUN)" ]; then \
			"$(ISCC_RUN)" "$(ISCC)" "$(WINDOWS_INSTALLER_DIR)/installer.iss" || exit 1; \
		else \
			"$(ISCC)" "$(WINDOWS_INSTALLER_DIR)/installer.iss" || exit 1; \
		fi; \
		setup=$$(ls $(WINDOWS_SETUP_GLOB) 2>/dev/null | head -1); \
		if [ -z "$$setup" ]; then \
			echo "ERROR: ISCC produced no $(WINDOWS_SETUP_GLOB)"; exit 1; \
		fi; \
		$(MAKE) --no-print-directory sign-windows-bin BIN="$$setup" || exit 1; \
		[ -x "$(SIGN_LOGOUT)" ] && [ -n "$$CERTUM_EMAIL" ] && $(SIGN_LOGOUT) || true; \
		if [ -n "$$CERTUM_EMAIL" ] || [ -n "$(WIN_SIGN_PFX)" ]; then \
			echo "Created $$setup (payload and installer signed)"; \
		else \
			echo "Created $$setup — UNSIGNED: no signing method configured"; \
			echo "  (set CERTUM_EMAIL for SimplySign, or WIN_SIGN_PFX for a local .pfx)"; \
		fi; \
	fi

windows-zip: windows fyne-ui-windows
	rm -rf $(WINDOWS_DIR) $(WINDOWS_ZIP)
	mkdir -p $(WINDOWS_DIR)
	cp mercury.exe $(WINDOWS_DIR)/
	cp $(WINDOWS_INSTALLER_DIR)/$(FYNE_UI_BIN) $(WINDOWS_DIR)/
	$(call win_sign,$(WINDOWS_DIR)/mercury.exe)
	$(call win_sign,$(WINDOWS_DIR)/$(FYNE_UI_BIN))
	cp mercury.ini.example $(WINDOWS_DIR)/
	if ls $(HAMLIB_W64_DIR)/bin/*.dll >/dev/null 2>&1; then \
		cp $(HAMLIB_W64_DIR)/bin/*.dll $(WINDOWS_DIR)/; \
	fi
	zip -9r $(WINDOWS_ZIP) $(WINDOWS_DIR)
	rm -rf $(WINDOWS_DIR)
	@echo "Created $(WINDOWS_ZIP)"

WINDOWS_INSTALLER_DIR = windows-installer

$(WIN_VERSION_RES): windows-installer/version.rc.in common/mercury_version.h
	$(call win_version_res,mercury.exe,Mercury HF modem,$@)

$(WIN_UI_VERSION_RES): windows-installer/version.rc.in common/mercury_version.h
	$(call win_version_res,mercury-ui.exe,Mercury HF modem user interface,$@)

fyne-ui-windows: libmercury_core_w64.a $(WIN_UI_VERSION_RES)
	$(MAKE) fyne-ui-windows-link OS=Windows_NT CC="$(MINGW_CC)"

# Detect optional libraries with the compiler that built the Windows core.
.PHONY: fyne-ui-windows-link
fyne-ui-windows-link:
	@echo "Building single-binary Mercury UI for Windows..."
	cd $(FYNE_UI_DIR) && CGO_LDFLAGS="$(strip $(CGO_LDFLAGS) $(FFTW3F_LDFLAGS))" \
		CGO_ENABLED=1 GOOS=windows GOARCH=amd64 CC=$(MINGW_GO_CC) \
		go build -tags mercury_embedded -buildvcs=false -ldflags="-s -w -H windowsgui -X main.coreBuildID=$$(cksum $(abspath libmercury_core_w64.a) | cut -d' ' -f1)" -o $(abspath $(WINDOWS_INSTALLER_DIR)/$(FYNE_UI_BIN)) .
	@echo "  -> $(WINDOWS_INSTALLER_DIR)/$(FYNE_UI_BIN)"

# Stage everything the installer packs, WITHOUT rebuilding the binaries.
# Split out so a signing environment can reuse payloads it has just signed:
# the release pipeline signs in a container that has the certificate but no
# mingw/Go toolchain, so it must be able to pack without triggering a rebuild
# (which would also discard the signatures it just applied).
# Windows rejects \ / : * ? " < > | in file names, and Inno Setup only finds
# out at INSTALL time — ISCC compiles a bad shortcut name happily and the user
# gets "IPersistFile::Save failed; code 0x80070003" halfway through Setup.
# Nothing in CI installs the installer, so check the names statically.
check-installer-names:
	@awk -F'"' '/^Name: "\{(group|autodesktop|commondesktop|userdesktop)\}/ { \
		n = $$2; sub(/.*\\/, "", n); \
		if (n ~ /[\/:*?<>|]/) { \
			printf("%s:%d: illegal character in shortcut name: %s\n", FILENAME, NR, n); \
			rc = 1 } } \
	    END { exit rc }' $(WINDOWS_INSTALLER_DIR)/installer.iss

windows-installer-stage: check-installer-names
	cp mercury.exe $(WINDOWS_INSTALLER_DIR)/
	cp mercury.ini.example $(WINDOWS_INSTALLER_DIR)/mercury.ini
	sed -i 's/ui_enabled = false/ui_enabled = true/g' $(WINDOWS_INSTALLER_DIR)/mercury.ini
	sed -i 's/sound_system = auto/sound_system = wasapi/g' $(WINDOWS_INSTALLER_DIR)/mercury.ini
	if ls $(HAMLIB_W64_DIR)/bin/*.dll >/dev/null 2>&1; then \
		cp $(HAMLIB_W64_DIR)/bin/*.dll $(WINDOWS_INSTALLER_DIR)/; \
	fi
	@echo "windows-installer staged."

windows-installer: windows fyne-ui-windows windows-installer-stage
	@echo "windows-installer ready."
	@echo ""
	@echo "Build the installer (Windows or Wine):"
	@echo "  ISCC $(WINDOWS_INSTALLER_DIR)/installer.iss"
	@echo ""
	@echo "Then sign the resulting .exe on Linux:"
	@echo "  make sign-windows-bin BIN=Mercury_\$$(VERSION)_Setup.exe"
	@echo ""

clean:
	rm -f mercury mercury.exe *.o *.d .git_hash_stamp .mercury_host mercury-*.zip libmercury_core.a libmercury_core_w64.a libmercury_host.a
	rm -f host/*.o host/*.d
	rm -rf ios/*.o ios/*.d ios/Mercury.app ios/MercuryUI.app ios/build-assets Mercury-*.ipa Mercury-*.apk Mercury-*.aab
	rm -rf mercury-[0-9]*
	rm -f $(WINDOWS_INSTALLER_DIR)/$(FYNE_UI_BIN)
	rm -f $(FYNE_UI_DIR)/engine/mercury_bridge.o $(FYNE_UI_DIR)/engine/mercury_bridge_w64.o
	rm -f $(WIN_UI_VERSION_RES)
	rm -f $(FYNE_UI_DIR)/engine/mercury_bridge.d $(FYNE_UI_DIR)/engine/mercury_bridge_w64.d
	rm -f mercury-ui $(FYNE_UI_DIR)/mercury-ui $(FYNE_UI_DIR)/mercury-fyne-ui
	rm -f $(MACOS_DMG) $(FYNE_UI_DIR)/$(MACOS_DMG)
	rm -f $(MACOS_DMG_UNIVERSAL) $(FYNE_UI_DIR)/$(MACOS_DMG_UNIVERSAL)
	@# NOT $(MACOS_CLI_PARK): the dmg recipe parks the CLI there precisely so it
	@# survives the `clean` that fyne-ui-macos-universal runs between its arch
	@# slices.  Cleaning it here deletes the binary mid-build.  The recipe removes
	@# it itself on success, and clears it before starting so a leftover from a
	@# failed run can never be staged as if it were fresh.
	rm -rf $(FYNE_UI_DIR)/$(MACOS_APP_NAME).app $(FYNE_UI_DIR)/dmg-stage
	rm -rf AppDir Mercury-*.AppImage Mercury-*.AppImage.zsync
	$(MAKE) -C modem clean
	@# The top-level rule builds these, so the modem sub-make's clean misses
	@# modem/mfsk/ (and the same paths hold mingw objects after a w64 build).
	rm -f $(MODEM_TOP_OBJS) $(MODEM_TOP_OBJS:.o=.d)
	$(MAKE) -C datalink_arq clean
	$(MAKE) -C datalink_broadcast clean
	$(MAKE) -C data_interfaces clean
	$(MAKE) -C audioio clean
	$(MAKE) -C common clean
	$(MAKE) -C gui_interface clean
	$(MAKE) -C radio_io clean
	$(MAKE) -C utils clean

doxygen:
	@command -v $(DOXYGEN) >/dev/null 2>&1 || { echo "ERROR: doxygen not found"; exit 1; }
	mkdir -p docs
	$(DOXYGEN) $(DOXYFILE)

doxygen-clean:
	rm -rf docs

test:
	$(MAKE) -C tests test

# -count=1: go caches test results keyed on the test binary's inputs, and those
# inputs do not include the mercury binary the tests spawn.  Without it a rerun
# after changing C code can print a cached pass for code that was never run.
# go test's own limit (10 min by default) is tighter than the CI job's:
# the suite took 577-581 s with #451's two cross-bandwidth connect tests, and
# 1270-1307 s by 1.9.25, when 25 min left a slow runner too little room.
integration-test:
	cd tests/integration && go test -count=1 -timeout 60m -v ./...

# The same suite on a new channel seed per test, to find what the fixed
# channel hides; every seed lands in tests/integration/seed-history.log.
# INTEGRATION_COUNT=N repeats it.
integration-test-random:
	cd tests/integration && MERCURY_TEST_SEED=random go test -count=$(or $(INTEGRATION_COUNT),1) -timeout 60m -v ./...

# The TLA+ models (specs/): TLC on each configuration, its result checked
# against the one its README gives (specs/tlc.list).  Needs java and
# tla2tools.jar: TLA2TOOLS=/path/to/tla2tools.jar.  tla-quick runs the
# configurations that finish in a minute or two (a few minutes in all on 4
# workers, TLC_WORKERS=N); tla adds the long ones, hours.  TLA_ONLY=turns/
# (or Mut_, or a config's name) runs only the lines that contain it.  The few
# that are not exhausted (class huge) run only when TLA_ONLY names one
# exactly (turns/CarouselTurns_close).
tla:
	sh specs/tlc.sh all $(TLA_ONLY)

tla-quick:
	sh specs/tlc.sh quick $(TLA_ONLY)

# Pull in the header dependencies generated by -MMD (see config.mk).  Include
# only the .d files next to the objects THIS Makefile compiles: paths inside a
# .d are relative to the directory the compiler ran in, so they only resolve
# correctly from the Makefile that built them.  The top level compiles main.o,
# the RaptorQ + bcast_file objects, the modem objects no sub-make builds
# (MODEM_TOP_OBJS), the host and iOS objects, the fyne-ui engine bridge, and
# the vendored hidapi objects -- and must NOT sweep in the sub-makes' .d files
# (common/*.d, datalink_arq/*.d, ...), whose relative paths would be resolved
# wrongly here.  Without MODEM_TOP_OBJS, a field added to modem_backend_t left
# modem_freedv.o built against the old struct, and every session went deaf.
TOP_DEPS := main.d \
	$(MODEM_TOP_OBJS:.o=.d) host/*.d ios/*.d \
	datalink_broadcast/bcast_file.d datalink_broadcast/bcast_file.w64.d \
	datalink_broadcast/raptorq/lib/*.d datalink_broadcast/raptorq/deps/obl/*.d \
	$(FYNE_UI_DIR)/engine/mercury_bridge.d $(FYNE_UI_DIR)/engine/mercury_bridge_w64.d \
	$(HIDAPI_W64_DIR)/hid.d $(HIDAPI_MACOS_DIR)/hid.d
-include $(wildcard $(TOP_DEPS))
# ...and rebuild those same objects when their flags change (BUILD_CONFIG, see
# config.mk).
$(wildcard $(TOP_DEPS:.d=.o)): $(BUILD_CONFIG)

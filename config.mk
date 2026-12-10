# config.mk - Shared build configuration for HERMES Modem
#
# All Makefiles include this file to get consistent CC, AR, and base CFLAGS.
# Each subdirectory appends its own local include paths and extra flags.
#
# Override on the command line for cross-compilation, e.g.:
#   make CC=arm-linux-gnueabihf-gcc
#   make CC=clang COMMON_CFLAGS="-Wall -O2 -std=gnu11 -march=armv7-a"
#
# Platform-specific tuning (detected from the compiler target for aarch64,
# or set PLATFORM=):
#   make PLATFORM=rpi4          # Raspberry Pi 4 (Cortex-A72)
#   make PLATFORM=rpi5          # Raspberry Pi 5 (Cortex-A76)

ifeq ($(origin CC),default)
CC = gcc
endif

ifeq ($(origin AR),default)
AR = ar
endif

# The caller's CPPFLAGS, CFLAGS and LDFLAGS, e.g. dpkg-buildflags' hardening
# (-D_FORTIFY_SOURCE, -fstack-protector-strong, -Wl,-z,relro -Wl,-z,now).
# Capture them once, in the top-level make, and hand them down: the Makefiles
# overwrite CFLAGS and LDFLAGS with their own, and make exports a variable that
# came from the environment with its overwritten value, so a sub-make (every
# directory, and the final link of mercury, which "all" runs as
# $(MAKE) $(BINARY)) would otherwise capture the parent's include paths and
# libraries instead of the caller's flags.
ifeq ($(origin EXTRA_CPPFLAGS),undefined)
EXTRA_CPPFLAGS := $(CPPFLAGS)
export EXTRA_CPPFLAGS
endif
ifeq ($(origin EXTRA_CFLAGS),undefined)
EXTRA_CFLAGS := $(CFLAGS)
export EXTRA_CFLAGS
endif
ifeq ($(origin EXTRA_LDFLAGS),undefined)
EXTRA_LDFLAGS := $(LDFLAGS)
export EXTRA_LDFLAGS
endif

COMMON_CFLAGS ?= -Wall -O2 -std=gnu11 -pthread -D_GNU_SOURCE
COMMON_CFLAGS += $(EXTRA_CPPFLAGS) $(EXTRA_CFLAGS)

# Link flags for the binaries we ship: every link line puts them before its
# objects and libraries, where order-sensitive flags such as -Wl,--as-needed
# take effect.
COMMON_LDFLAGS ?=
COMMON_LDFLAGS += $(EXTRA_LDFLAGS)

# Which implementation of the modules a host program can replace (the list is
# in the top-level Makefile, under MERCURY_HOST):
#   standalone  Mercury's own: audioio, radio_io, its websocket server and the
#               vendored iniparser.  The mercury binary and the Fyne UI.
#   daemon      provided by a program that links Mercury in
#               (hermes-radio-daemon), which builds `libmercury_host.a`.
MERCURY_HOST ?= standalone
export MERCURY_HOST
ifeq ($(filter standalone daemon,$(MERCURY_HOST)),)
$(error MERCURY_HOST must be standalone or daemon, not '$(MERCURY_HOST)')
endif

# The source tree's top, as a path from the directory make runs in: this
# file's own directory, taken while it is the file being read.
MERCURY_TOP := $(patsubst %/,%,$(dir $(lastword $(MAKEFILE_LIST))))

# iniparser: the vendored copy, or the system's (the stations run 4.2.6,
# whose API the vendored copy matches) so that a daemon already linking
# -liniparser does not get a second copy.
ifeq ($(MERCURY_HOST),daemon)
INIPARSER_CFLAGS := $(shell pkg-config --cflags iniparser 2>/dev/null || echo -I/usr/include/iniparser)
else
INIPARSER_CFLAGS = -I$(MERCURY_TOP)/common/iniparser
endif

# Header dependency tracking.
#
# Without this, editing a header does NOT rebuild the objects that include it,
# and make happily links a binary from a mix of old and new layouts.  Adding a
# field to arq_session_t in arq_fsm.h and rebuilding incrementally produced a
# mercury whose ARQ event loop read deadline_ms at the wrong offset: it started
# a CALL and then sat forever, looking exactly like a protocol bug.  Two
# separate measurements were built on such binaries and had to be thrown away.
#
# -MMD writes a .d beside each .o listing the headers it used; -MP adds a
# phony target for each header so a DELETED or renamed header does not wedge
# the build with "no rule to make target".  Each Makefile then -includes the
# .d files next to its own objects (paths in a .d are relative to the
# directory the compiler ran in, so they must be included from there).
COMMON_CFLAGS += -MMD -MP

# Rebuild objects when the build configuration changes.
#
# -MMD tracks headers, not flags: an object depends on its source and headers
# only, so changing a compile flag -- here or in the Makefile that compiles it
# -- leaves every existing object "up to date".  5ea3356 added a packed-web
# compile flag for the old vendored web server together with a generated
# web_packed.o, in a Makefile-only change.  An incremental build of an older
# tree kept a library object that still carried the library's own stub
# versions of the unpack hooks, linked it beside the generated ones, and
# failed with "multiple definition".  The same trap applies to WS_TLS_CFLAGS
# below: it decides whether ws_tls.o has an OpenSSL backend at all.
#
# BUILD_CONFIG is the including Makefile plus this file (MAKEFILE_LIST as it
# stands here).  Each Makefile makes the objects it compiles depend on it, next
# to its -include of .d files.  Only objects already on disk are named: one
# that does not exist yet gets built regardless.  Variables given on the
# command line (make CC=..., OS=Windows_NT) are still not tracked, except
# MERCURY_HOST, below.
BUILD_CONFIG := $(MAKEFILE_LIST)

# MERCURY_HOST is given on the command line, and it changes compile flags
# (HAVE_HAMLIB, HAVE_HERMES_SHM, the iniparser headers).  A standalone `make`
# followed by `make libmercury_host.a MERCURY_HOST=daemon` in one tree put the
# standalone mercury_cli.o (built with -DHAVE_HERMES_SHM) in the daemon
# archive.  .mercury_host holds the mode the objects were built for; it is
# rewritten only when the mode changes, which then rebuilds them.  The
# top-level make writes it before any sub-make reads it.  A make that only
# cleans does not write it: `make clean` would otherwise leave it behind
# (its sub-makes run after the top-level rm), and dpkg-source refuses a
# Debian build whose clean tree differs from the source.
MERCURY_HOST_STAMP := $(MERCURY_TOP)/.mercury_host
ifneq ($(if $(MAKECMDGOALS),$(filter-out clean distclean doxygen-clean,$(MAKECMDGOALS)),all),)
ifneq ($(shell cat $(MERCURY_HOST_STAMP) 2>/dev/null),$(MERCURY_HOST))
$(shell echo $(MERCURY_HOST) > $(MERCURY_HOST_STAMP))
endif
endif
BUILD_CONFIG += $(MERCURY_HOST_STAMP)

# Detect the compiler target so cross-compiling armhf from an aarch64 host
# doesn't inherit aarch64-only flags from uname -m.
CC_MACHINE := $(strip $(shell $(CC) -dumpmachine 2>/dev/null))
TARGET_MACHINE := $(if $(CC_MACHINE),$(CC_MACHINE),$(shell uname -m 2>/dev/null))

# iOS, device or simulator.  The build host is a Mac either way, so uname
# cannot tell, and neither can the triple: clang's -dumpmachine ignores -arch
# and -miphoneos-version-min and prints the host's (x86_64-apple-darwin25.6.0
# for an iOS simulator compiler).  What does tell is the macro clang predefines
# for every iOS target, device and simulator alike.  Asked only of a compiler
# that targets Apple, so other builds do not pay for the extra invocation.
TARGET_IOS :=
TARGET_IOS_SIM :=
ifneq ($(findstring apple,$(TARGET_MACHINE)),)
  APPLE_MACROS := $(shell echo | $(CC) -dM -E -x c - 2>/dev/null)
  ifneq ($(findstring __ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__,$(APPLE_MACROS)),)
    TARGET_IOS := 1
  endif
  # ...and the simulator, which a device build does not define.
  ifneq ($(findstring __APPLE_EMBEDDED_SIMULATOR__,$(APPLE_MACROS)),)
    TARGET_IOS_SIM := 1
  endif
  # The architecture, for Go (GOARCH): an Intel Mac's simulator is x86_64,
  # everything else arm64.
  TARGET_GOARCH := $(if $(findstring __x86_64__,$(APPLE_MACROS)),amd64,arm64)
endif

# Android: the NDK's clang names its target (aarch64-unknown-linux-android26).
# Its sysroot has no pulse, ALSA, hamlib or hidapi, and the build host's
# pkg-config would answer for the host.
TARGET_ANDROID :=
ifneq ($(findstring android,$(TARGET_MACHINE)),)
  TARGET_ANDROID := 1
  TARGET_GOARCH := $(if $(findstring x86_64,$(TARGET_MACHINE)),amd64,arm64)
  ANDROID_ABI := $(if $(findstring x86_64,$(TARGET_MACHINE)),x86_64,arm64-v8a)
endif

# --- Platform-specific flags for aarch64 targets ---
ifneq ($(filter aarch64%,$(TARGET_MACHINE)),)
  # Runtime-dispatched atomics: uses LSE on ARMv8.1+ cores, falls back to
  # LL/SC on older cores.  Safe and correct on all aarch64 (GCC 10+).
  COMMON_CFLAGS += -moutline-atomics

  ifeq ($(PLATFORM),rpi4)
    COMMON_CFLAGS += -mcpu=cortex-a72
  else ifeq ($(PLATFORM),rpi5)
    COMMON_CFLAGS += -mcpu=cortex-a76
  else ifndef PLATFORM
    # Auto-detect Raspberry Pi model from device tree
    _PI_MODEL := $(shell cat /sys/firmware/devicetree/base/model 2>/dev/null)
    ifneq ($(findstring Raspberry Pi 4,$(_PI_MODEL)),)
      COMMON_CFLAGS += -mcpu=cortex-a72
    else ifneq ($(findstring Raspberry Pi 5,$(_PI_MODEL)),)
      COMMON_CFLAGS += -mcpu=cortex-a76
    endif
  endif
endif

# 32-bit ARM (armhf / armv7) has no native 64-bit atomic instructions on the
# baseline this ships for, so GCC lowers 64-bit _Atomic loads/stores to
# libatomic calls (__atomic_load_8, __atomic_store_8, ...).  Link libatomic
# there.  64-bit targets inline these, and libatomic is absent on some
# platforms (e.g. macOS), so keep it scoped.
#
# Match arm% rather than the narrower "arm-% armv%": the value here is normally
# $(CC) -dumpmachine (arm-linux-gnueabihf), but anyone who overrides it by hand
# reaches for the name of the port -- "armhf" -- which matched NEITHER this rule
# nor the aarch64 one above, silently dropping -latomic on the one target that
# needs it (issue #200).  Exclude arm64 explicitly: Apple Clang reports targets
# such as arm64-apple-darwin, and macOS does not provide a separate libatomic.
ATOMIC_LDFLAGS =
ifneq ($(filter arm%,$(TARGET_MACHINE)),)
ifeq ($(filter arm64%,$(TARGET_MACHINE)),)
  ATOMIC_LDFLAGS = -latomic
endif
endif
# m68k is 32-bit with no native 64-bit atomics, so it needs libatomic for the
# same reason as 32-bit ARM.  This used to live inside the arm% block above,
# where it could never match (m68k is not arm) and m68k silently linked without
# libatomic.
ifneq ($(filter m68k%,$(TARGET_MACHINE)),)
  ATOMIC_LDFLAGS = -latomic
endif

# --- Optional TLS (wss://) for the UI web server ---
#
# The built-in WebSocket server can serve wss:// through OpenSSL, which is
# Apache-2.0 and so compatible with Mercury's GPL-3.0-or-later.  Default is to
# USE IT WHEREVER THE SYSTEM HAS IT -- detected with pkg-config, the same way
# hamlib and hidapi are.  A build without it still works: the server serves
# plain ws:// and refuses wss:// at startup with a clear message, rather than
# failing per connection.
#
# Windows is the one exception, and not by preference: that build is a mingw
# cross-compile, where a bare `pkg-config --exists openssl` answers for the
# HOST.  Believing it would link an ELF shared library into a PE, so it is
# skipped unless someone points PKG_CONFIG_LIBDIR at a real mingw OpenSSL and
# asks for it with WS_TLS=1.
#
# That exception is a "not yet", not a "never": the way to give Windows and
# universal macOS wss:// is to vendor a static OpenSSL the way radio_io already
# vendors hamlib-w64 and the fat hamlib-macos, and then drop the guard below.
#
#   WS_TLS=0   never use OpenSSL
#   WS_TLS=1   use it if pkg-config finds it (default), Windows included
WS_TLS ?= 1
WS_TLS_CFLAGS :=
WS_TLS_LDFLAGS :=

WS_TLS_CROSS_SAFE := 1
ifeq ($(OS),Windows_NT)
ifneq ($(origin WS_TLS),command line)
  WS_TLS_CROSS_SAFE := 0
endif
endif
# iOS and Android are cross-compiles too: pkg-config answers for the build host.
ifneq ($(TARGET_IOS)$(TARGET_ANDROID),)
ifneq ($(origin WS_TLS),command line)
  WS_TLS_CROSS_SAFE := 0
endif
endif

ifeq ($(WS_TLS),1)
ifeq ($(WS_TLS_CROSS_SAFE),1)
  WS_OPENSSL_OK := $(shell pkg-config --exists openssl 2>/dev/null && echo 1)
  ifeq ($(WS_OPENSSL_OK),1)
    WS_TLS_CFLAGS := -DWS_HAVE_OPENSSL=1 $(shell pkg-config --cflags openssl)
    WS_TLS_LDFLAGS := $(shell pkg-config --libs openssl)
  endif
endif
endif

# --- Optional ARQ session encryption (libsodium) ---
#
# [crypto] mode = optional | required needs libsodium (ISC licence, GPL-
# compatible), for X25519, ChaCha20-Poly1305 and SHA-256.  Same rule as TLS
# above: used wherever pkg-config finds it, with the cross-builds (mingw, iOS,
# Android) the exceptions, for the same host-versus-target reason.  Without it Mercury still
# builds and runs with crypto off, and refuses mode != off at startup rather
# than silently sending in the clear.
#
# The define goes into COMMON_CFLAGS so that every translation unit agrees on
# it.  arq_xs_t has the same layout either way, but anything compiled from
# arq_crypto.c or noise_kk.c -- the daemon and the tests alike -- must see
# the same answer to "is there a backend".
#
#   ARQ_CRYPTO=0   never use libsodium
#   ARQ_CRYPTO=1   use it if pkg-config finds it (default)
ARQ_CRYPTO ?= 1
CRYPTO_CFLAGS :=
CRYPTO_LDFLAGS :=

ARQ_CRYPTO_CROSS_SAFE := 1
ifeq ($(OS),Windows_NT)
ifneq ($(origin ARQ_CRYPTO),command line)
  ARQ_CRYPTO_CROSS_SAFE := 0
endif
endif

# iOS and Android, as for TLS above: pkg-config answers for the build host.
ifneq ($(TARGET_IOS)$(TARGET_ANDROID),)
ifneq ($(origin ARQ_CRYPTO),command line)
  ARQ_CRYPTO_CROSS_SAFE := 0
endif
endif

ifeq ($(ARQ_CRYPTO),1)
ifeq ($(ARQ_CRYPTO_CROSS_SAFE),1)
  SODIUM_OK := $(shell pkg-config --exists libsodium 2>/dev/null && echo 1)
  ifeq ($(SODIUM_OK),1)
    CRYPTO_CFLAGS := -DARQ_HAVE_CRYPTO $(shell pkg-config --cflags libsodium)
    CRYPTO_LDFLAGS := $(shell pkg-config --libs libsodium)
  endif
endif
endif
COMMON_CFLAGS += $(CRYPTO_CFLAGS)

# --- Optional FFTW3 float FFTs (acquisition) ---
#
# Where pkg-config finds fftw3f, the FFT-accelerated acquisition search uses
# it (several times faster than the vendored kiss_fft); without it kiss_fft
# runs as always. Cross builds skip it unless FREEDV_FFTW is given on the
# command line (pkg-config there answers for the host), exactly as for
# crypto above.
#   FREEDV_FFTW=0   never use FFTW
FREEDV_FFTW ?= 1
FFTW3F_CFLAGS :=
FFTW3F_LDFLAGS :=
FREEDV_FFTW_CROSS_SAFE := 1
ifeq ($(OS),Windows_NT)
ifneq ($(origin FREEDV_FFTW),command line)
  FREEDV_FFTW_CROSS_SAFE := 0
endif
endif
ifneq ($(TARGET_IOS)$(TARGET_ANDROID),)
ifneq ($(origin FREEDV_FFTW),command line)
  FREEDV_FFTW_CROSS_SAFE := 0
endif
endif
# Generic cross (e.g. armhf from x86_64) without an explicit pkg-config
# sysroot: the host's fftw3f.pc would offer the host library to a foreign
# linker.  A sysroot given via PKG_CONFIG_LIBDIR/PKG_CONFIG_PATH (as CI
# sets for its cross jobs) counts as safe, as the multiarch .pc intends.
# NB: not HOST_ARCH/TARGET_ARCH -- TARGET_ARCH is a predefined implicit-rule
# variable (make's builtin COMPILE.c appends $(TARGET_ARCH)), so defining
# it here would inject the arch name into every builtin-rule compile.
FFTW_HOST_ARCH := $(shell uname -m 2>/dev/null)
FFTW_TARGET_ARCH := $(firstword $(subst -, ,$(CC_MACHINE)))
ifneq ($(FFTW_HOST_ARCH),$(FFTW_TARGET_ARCH))
ifeq ($(PKG_CONFIG_LIBDIR)$(PKG_CONFIG_PATH),)
  FREEDV_FFTW_CROSS_SAFE := 0
endif
endif
ifeq ($(FREEDV_FFTW),1)
ifeq ($(FREEDV_FFTW_CROSS_SAFE),1)
  HAVE_FFTW3F := $(shell pkg-config --exists fftw3f 2>/dev/null && echo 1)
  ifeq ($(HAVE_FFTW3F),1)
    FFTW3F_CFLAGS := -DHAVE_FFTW3F $(shell pkg-config --cflags fftw3f)
    FFTW3F_LDFLAGS := $(shell pkg-config --libs fftw3f)
  endif
endif
endif
COMMON_CFLAGS += $(FFTW3F_CFLAGS)

# The commit the build is from.  A source archive (GitHub's "Download ZIP" of a
# branch, a release's tarball) has no .git, and a build from one said
# "unknown000"; git archive writes the commit into .git_archive_hash
# (export-subst in .gitattributes), and that comes first: an archive unpacked
# inside another repository would otherwise take that repository's HEAD.  In a
# checkout the file still holds its Format placeholder, which is no hash.
GIT_ARCHIVE_HASH := $(shell sed -n 's/^\([0-9a-f]\{8\}\)[0-9a-f]*$$/\1/p' $(MERCURY_TOP)/.git_archive_hash 2>/dev/null)
GIT_HASH ?= $(or $(GIT_ARCHIVE_HASH),$(shell git rev-parse --short=8 HEAD 2>/dev/null || echo unknown000))
COMMON_CFLAGS += -DGIT_HASH=\"$(GIT_HASH)\"

# Optional: enable DIAG I/O debug logging (default: off)
# Enable with: make DEBUG_IO=1
DEBUG_IO ?= 0
ifeq ($(DEBUG_IO),1)
  COMMON_CFLAGS += -DDEBUG_IO
endif

# Optional: build with sanitizers (default: off). Mutually exclusive.
# Enable with:  make SANITIZE_TSAN=1 ...        (ThreadSanitizer)
#          or:  make SANITIZE_ASAN_UBSAN=1 ...  (Address + UndefinedBehavior)
# Sanitizer flags must reach the linker too, so they are also collected into
# SAN_LDFLAGS, which every link line appends (the binary link uses LDFLAGS,
# not CFLAGS, so COMMON_CFLAGS alone would not instrument the final link).
SAN_LDFLAGS =

SANITIZE_TSAN ?= 0
SANITIZE_ASAN_UBSAN ?= 0

ifeq ($(SANITIZE_TSAN),1)
  ifeq ($(SANITIZE_ASAN_UBSAN),1)
    $(error SANITIZE_TSAN and SANITIZE_ASAN_UBSAN are mutually exclusive)
  endif
  SAN_FLAGS := -fsanitize=thread -g -O1 -fno-omit-frame-pointer
  COMMON_CFLAGS += $(SAN_FLAGS)
  SAN_LDFLAGS += -fsanitize=thread
endif

ifeq ($(SANITIZE_ASAN_UBSAN),1)
  SAN_FLAGS := -fsanitize=address,undefined -fno-sanitize-recover=undefined \
               -g -O1 -fno-omit-frame-pointer
  COMMON_CFLAGS += $(SAN_FLAGS)
  SAN_LDFLAGS += -fsanitize=address,undefined
endif

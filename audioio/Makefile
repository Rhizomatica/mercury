# Audio subsystem
#
# Copyright (C) 2024 Rhizomatica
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

include ../config.mk

ifeq ($(OS),Windows_NT)
       OBJS += ffaudio/ffaudio/wasapi.o
       OBJS += ffaudio/ffaudio/dsound.o
else ifeq ($(TARGET_ANDROID),1)
       OBJS = ffaudio/ffaudio/aaudio.o
else
    UNAME_S := $(shell uname -s)
    ifeq ($(UNAME_S),Linux)
               OBJS += ffaudio/ffaudio/pulse.o
               OBJS += ffaudio/ffaudio/alsa.o
               # ffaudio's OSS backend needs the OSSv4 API (oss_audioinfo,
               # SNDCTL_AUDIOINFO_EX, SNDCTL_DSP_HALT ...).  Stock Linux ships
               # only the OSS3 stub in linux/soundcard.h, which lacks all of
               # them -- oss.c cannot compile there.  The OSSv4 headers arrive
               # with 4Front OSS (oss4-dev on Debian, which *diverts*
               # linux/soundcard.h), so probe for the API instead of guessing
               # from the OS.  No OSSv4 -> no OSS backend, and audioio.c
               # reports the subsystem as unavailable at runtime.
               HAVE_OSS4 := $(shell $(CC) -fsyntax-only oss4-probe.c >/dev/null 2>&1 && echo 1)
        ifeq ($(HAVE_OSS4),1)
               OBJS += ffaudio/ffaudio/oss.o
               OSS_CFLAGS = -DHAVE_OSS4
        endif
    endif
    ifeq ($(UNAME_S),Darwin)
        ifeq ($(TARGET_IOS),1)
               # iOS has no CoreAudio HAL: a RemoteIO unit on the current
               # route, and the audio session (Objective-C) beside it.
               OBJS=ffaudio/ffaudio/coreaudio-ios.o ffaudio/ffaudio/coreaudio-ios-session.o
        else
               OBJS=ffaudio/ffaudio/coreaudio.o
        endif
    endif
    ifeq ($(UNAME_S),FreeBSD)
               OBJS=ffaudio/ffaudio/oss.o
    endif
endif


CFLAGS = $(COMMON_CFLAGS) -Wno-unused -I./ffbase/ -I./ffaudio/ -I../common $(OSS_CFLAGS)

LDFLAGS=$(FFAUDIO_LINKFLAGS)

.PHONY: all

all: audioio.a

ffaudio/ffaudio/dsound.o: ffaudio/ffaudio/dsound.c
	$(CC) $(CFLAGS) -std=gnu11 -c ffaudio/ffaudio/dsound.c -o ffaudio/ffaudio/dsound.o

ffaudio/ffaudio/coreaudio.o: ffaudio/ffaudio/coreaudio.c
	$(CC) $(CFLAGS) -std=gnu11 -c ffaudio/ffaudio/coreaudio.c -o ffaudio/ffaudio/coreaudio.o

ffaudio/ffaudio/coreaudio-ios.o: ffaudio/ffaudio/coreaudio-ios.c
	$(CC) $(CFLAGS) -std=gnu11 -c ffaudio/ffaudio/coreaudio-ios.c -o ffaudio/ffaudio/coreaudio-ios.o

ffaudio/ffaudio/coreaudio-ios-session.o: ffaudio/ffaudio/coreaudio-ios-session.m
	$(CC) $(CFLAGS) -fobjc-arc -c ffaudio/ffaudio/coreaudio-ios-session.m -o ffaudio/ffaudio/coreaudio-ios-session.o

ffaudio/ffaudio/pulse.o: ffaudio/ffaudio/pulse.c
	$(CC) $(CFLAGS) -std=gnu11 -c ffaudio/ffaudio/pulse.c -o ffaudio/ffaudio/pulse.o

ffaudio/ffaudio/wasapi.o: ffaudio/ffaudio/wasapi.c
	$(CC) $(CFLAGS) -std=gnu11 -c ffaudio/ffaudio/wasapi.c -o ffaudio/ffaudio/wasapi.o

ffaudio/ffaudio/alsa.o: ffaudio/ffaudio/alsa.c
	$(CC) $(CFLAGS) -std=gnu11 -c ffaudio/ffaudio/alsa.c -o ffaudio/ffaudio/alsa.o

ffaudio/ffaudio/oss.o: ffaudio/ffaudio/oss.c
	$(CC) $(CFLAGS) -std=gnu11 -c ffaudio/ffaudio/oss.c -o ffaudio/ffaudio/oss.o

audioio.o: audioio.c std.h $(OBJS)
	$(CC) $(CFLAGS) -std=gnu11 -c audioio.c -o audioio.o

resampler.o: resampler.c resampler.h
	$(CC) $(CFLAGS) -std=gnu11 -c resampler.c -o resampler.o

hl2.o: hl2.c hl2.h hl2_wire.h hl2_dsp.h
	$(CC) $(CFLAGS) -std=gnu11 -c hl2.c -o hl2.o

cap_recover.o: cap_recover.c cap_recover.h audio_dev_limits.h
	$(CC) $(CFLAGS) -std=gnu11 -c cap_recover.c -o cap_recover.o

play_recover.o: play_recover.c play_recover.h
	$(CC) $(CFLAGS) -std=gnu11 -c play_recover.c -o play_recover.o

audio_fallback.o: audio_fallback.c audio_fallback.h
	$(CC) $(CFLAGS) -std=gnu11 -c audio_fallback.c -o audio_fallback.o

hl2_dsp.o: hl2_dsp.c hl2_dsp.h
	$(CC) $(CFLAGS) -std=gnu11 -c hl2_dsp.c -o hl2_dsp.o

rtp_sock.o: rtp_sock.c rtp_sock.h
	$(CC) $(CFLAGS) -std=gnu11 -c rtp_sock.c -o rtp_sock.o

rx_extra.o: rx_extra.c rx_extra.h resampler.h rtp_sock.h rtp_wire.h
	$(CC) $(CFLAGS) -std=gnu11 -c rx_extra.c -o rx_extra.o

device_resolve.o: device_resolve.c device_resolve.h audio_dev_limits.h audioio.h dev_name.h
	$(CC) $(CFLAGS) -std=gnu11 -c device_resolve.c -o device_resolve.o

audioio.a: audioio.o resampler.o cap_recover.o play_recover.o audio_fallback.o hl2.o hl2_dsp.o rx_extra.o rtp_sock.o device_resolve.o $(OBJS)
	$(AR) rc audioio.a audioio.o resampler.o cap_recover.o play_recover.o audio_fallback.o hl2.o hl2_dsp.o rx_extra.o rtp_sock.o device_resolve.o $(OBJS)

.PHONY: clean
clean:
	rm -f *.o *.d *.a ffaudio/ffaudio/*.o ffaudio/ffaudio/*.d

# Pull in the header dependencies generated by -MMD (see config.mk).  Include
# only the .d files next to the objects THIS Makefile compiles: paths inside a
# .d are relative to the directory the compiler ran in, so they only resolve
# correctly from the Makefile that built them.
-include $(wildcard *.d ffaudio/ffaudio/*.d)
# ...and rebuild them when their flags change (BUILD_CONFIG, see config.mk).
$(wildcard *.o ffaudio/ffaudio/*.o): $(BUILD_CONFIG)

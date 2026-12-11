include ../../config.mk

CFLAGS = $(COMMON_CFLAGS) -Wno-strict-overflow -I.

LIBNAME = libfreedvdata.a

OBJS_COMMON = freedv_api.o ofdm.o freedv_fsk.o cohpsk.o fsk.o kiss_fft.o freedv_1600.o fdmdv.o \
              codec2_fft.o codec2.o pack.o kiss_fftr.o newamp1.o quantise.o lsp.o lpc.o mbest.o \
              phase.o sine.o varicode.o freedv_700.o freedv_vhf_framing.o fmfsk.o filter.o \
              freedv_data_channel.o ldpc_codes.o mpdecode_core.o interldpc.o golay23.o linreg.o \
              nlp.o codebooknewamp1.o codebooknewamp1_energy.o codebooknewamp2.o codebooknewamp2_energy.o \
              postfilter.o interp.o codebook.o codebookd.o codebookge.o codebookjmv.o ofdm_mode.o \
              HRA_112_112.o HRA_56_56.o HRAb_396_504.o H_256_768_22.o H_256_512_4.o HRAa_1536_512.o \
              H_128_256_5.o H_2064_516_sparse.o H_4096_8192_3d.o H_16200_9720.o H_IRA_3072_2304.o H_IRA_3072_2048.o H_IRA_3072_1536.o H_IRA_2048_1024.o H_IRA_2172_1080.o H_IRA_648_128.o H_IRA_4164_2072.o H_IRA_5520_2752.o H_16200_6480.o H_16200_7200.o H_16200_10800.o H_16200_11880.o H_16200_12600.o H_1024_2048_4f.o \
              H_212_158.o phi0.o gp_interleaver.o modem_stats.o \
              ldpc_flat.o ldpc_phi0_lut.o ldpc_simd_layout.o ldpc_simd_sse2.o ldpc_simd_avx2.o \
              ldpc_simd_avx512.o ldpc_simd_neon.o

all: freedv_data_tx freedv_data_rx freedv_data_raw_tx freedv_data_raw_rx

$(LIBNAME): $(OBJS_COMMON)
	$(AR) rcs $(LIBNAME) $(OBJS_COMMON)


freedv_data_tx: freedv_data_tx.o $(LIBNAME)
	$(CC) $(CFLAGS) -o $@ freedv_data_tx.o $(LIBNAME) -lm $(FFTW3F_LDFLAGS)

freedv_data_rx: freedv_data_rx.o $(LIBNAME)
	$(CC) $(CFLAGS) -o $@ freedv_data_rx.o $(LIBNAME) -lm $(FFTW3F_LDFLAGS)

freedv_data_raw_tx: freedv_data_raw_tx.o modem_stats.o $(LIBNAME)
	$(CC) $(CFLAGS) -o $@ freedv_data_raw_tx.o modem_stats.o $(LIBNAME) -lm $(FFTW3F_LDFLAGS)

freedv_data_raw_rx: freedv_data_raw_rx.o modem_stats.o octave.o $(LIBNAME)
	$(CC) $(CFLAGS) -o $@ freedv_data_raw_rx.o modem_stats.o octave.o $(LIBNAME) -lm $(FFTW3F_LDFLAGS)


freedv_data_tx.o: freedv_data_tx.c freedv_api.h
	$(CC) $(CFLAGS) -c freedv_data_tx.c

freedv_data_rx.o: freedv_data_rx.c freedv_api.h
	$(CC) $(CFLAGS) -c freedv_data_rx.c

freedv_data_raw_tx.o: freedv_data_raw_tx.c freedv_api.h
	$(CC) $(CFLAGS) -c freedv_data_raw_tx.c

freedv_data_raw_rx.o: freedv_data_raw_rx.c freedv_api.h
	$(CC) $(CFLAGS) -c freedv_data_raw_rx.c

freedv_api.o: freedv_api.c freedv_api.h
	$(CC) $(CFLAGS) -c freedv_api.c

# ofdm.o carries the FFTW-or-kiss choice in a -D flag, which make cannot
# see: toggling FREEDV_FFTW without this stamp leaves a stale object and
# the next link fails on fftwf_* (or silently runs the wrong backend).
# The stamp's content changes only when the resolved backend changes.
FREEDV_BACKEND := $(if $(HAVE_FFTW3F),fftw3f,kiss)
fftw_backend.stamp: FORCE
	@if [ "$$(cat $@ 2>/dev/null)" != "$(FREEDV_BACKEND)" ]; then \
		tmp="$@.$$$$"; printf '%s\n' '$(FREEDV_BACKEND)' > "$$tmp" && mv "$$tmp" "$@"; \
	fi

FORCE:

.PHONY: FORCE

ofdm.o: ofdm.c fftw_backend.stamp
	$(CC) $(CFLAGS) -c ofdm.c

freedv_fsk.o: freedv_fsk.c freedv_api.h
	$(CC) $(CFLAGS) -c freedv_fsk.c

freedv_data_channel.o: freedv_data_channel.c freedv_api.h
	$(CC) $(CFLAGS) -c freedv_data_channel.c

cohpsk.o: cohpsk.c
	$(CC) $(CFLAGS) -c cohpsk.c

fsk.o: fsk.c
	$(CC) $(CFLAGS) -c fsk.c

fsk_mod.o: fsk_mod.c
	$(CC) $(CFLAGS) -c fsk_mod.c

fsk_demod.o: fsk_demod.c
	$(CC) $(CFLAGS) -c fsk_demod.c

kiss_fft.o: kiss_fft.c kiss_fft.h
	$(CC) $(CFLAGS) -c kiss_fft.c

freedv_1600.o: freedv_1600.c freedv_api.h
	$(CC) $(CFLAGS) -c freedv_1600.c

fdmdv.o: fdmdv.c freedv_api.h
	$(CC) $(CFLAGS) -c fdmdv.c

codec2_fft.o: codec2_fft.c codec2_fft.h
	$(CC) $(CFLAGS) -c codec2_fft.c

codec2.o: codec2.c codec2.h
	$(CC) $(CFLAGS) -c codec2.c

pack.o: pack.c
	$(CC) $(CFLAGS) -c pack.c

kiss_fftr.o: kiss_fftr.c kiss_fft.h
	$(CC) $(CFLAGS) -c kiss_fftr.c

newamp1.o: newamp1.c newamp1.h
	$(CC) $(CFLAGS) -c newamp1.c

quantise.o: quantise.c quantise.h
	$(CC) $(CFLAGS) -c quantise.c

lsp.o: lsp.c lsp.h
	$(CC) $(CFLAGS) -c lsp.c

lpc.o: lpc.c lpc.h
	$(CC) $(CFLAGS) -c lpc.c

mbest.o: mbest.c mbest.h
	$(CC) $(CFLAGS) -c mbest.c

phase.o: phase.c phase.h
	$(CC) $(CFLAGS) -c phase.c

sine.o: sine.c sine.h
	$(CC) $(CFLAGS) -c sine.c

varicode.o: varicode.c varicode.h
	$(CC) $(CFLAGS) -c varicode.c

freedv_700.o: freedv_700.c freedv_api.h
	$(CC) $(CFLAGS) -c freedv_700.c

freedv_vhf_framing.o: freedv_vhf_framing.c freedv_api.h
	$(CC) $(CFLAGS) -c freedv_vhf_framing.c

fmfsk.o: fmfsk.c fmfsk.h
	$(CC) $(CFLAGS) -c fmfsk.c

filter.o: filter.c filter.h
	$(CC) $(CFLAGS) -c filter.c

ldpc_codes.o: ldpc_codes.c ldpc_codes.h
	$(CC) $(CFLAGS) -c ldpc_codes.c

mpdecode_core.o: mpdecode_core.c mpdecode_core.h mpdecode_internal.h
	$(CC) $(CFLAGS) -c mpdecode_core.c

interldpc.o: interldpc.c interldpc.h
	$(CC) $(CFLAGS) -c interldpc.c

golay23.o: golay23.c golay23.h
	$(CC) $(CFLAGS) -c golay23.c

linreg.o: linreg.c linreg.h
	$(CC) $(CFLAGS) -c linreg.c

nlp.o: nlp.c nlp.h
	$(CC) $(CFLAGS) -c nlp.c

codebooknewamp1.o: codebooknewamp1.c
	$(CC) $(CFLAGS) -c codebooknewamp1.c

codebooknewamp1_energy.o: codebooknewamp1_energy.c
	$(CC) $(CFLAGS) -c codebooknewamp1_energy.c

codebooknewamp2.o: codebooknewamp2.c
	$(CC) $(CFLAGS) -c codebooknewamp2.c

codebooknewamp2_energy.o: codebooknewamp2_energy.c
	$(CC) $(CFLAGS) -c codebooknewamp2_energy.c

postfilter.o: postfilter.c
	$(CC) $(CFLAGS) -c postfilter.c

interp.o: interp.c
	$(CC) $(CFLAGS) -c interp.c

codebook.o: codebook.c
	$(CC) $(CFLAGS) -c codebook.c

codebookd.o: codebookd.c
	$(CC) $(CFLAGS) -c codebookd.c

codebookge.o: codebookge.c
	$(CC) $(CFLAGS) -c codebookge.c

codebookjmv.o: codebookjmv.c
	$(CC) $(CFLAGS) -c codebookjmv.c

ofdm_mode.o: ofdm_mode.c
	$(CC) $(CFLAGS) -c ofdm_mode.c

HRA_112_112.o: HRA_112_112.c
	$(CC) $(CFLAGS) -c HRA_112_112.c

HRA_56_56.o: HRA_56_56.c
	$(CC) $(CFLAGS) -c HRA_56_56.c

HRAb_396_504.o: HRAb_396_504.c
	$(CC) $(CFLAGS) -c HRAb_396_504.c

H_256_768_22.o: H_256_768_22.c
	$(CC) $(CFLAGS) -c H_256_768_22.c

H_256_512_4.o: H_256_512_4.c
	$(CC) $(CFLAGS) -c H_256_512_4.c

HRAa_1536_512.o: HRAa_1536_512.c
	$(CC) $(CFLAGS) -c HRAa_1536_512.c

H_128_256_5.o: H_128_256_5.c
	$(CC) $(CFLAGS) -c H_128_256_5.c

H_2064_516_sparse.o: H_2064_516_sparse.c
	$(CC) $(CFLAGS) -c H_2064_516_sparse.c

H_4096_8192_3d.o: H_4096_8192_3d.c
	$(CC) $(CFLAGS) -c H_4096_8192_3d.c

H_16200_9720.o: H_16200_9720.c
	$(CC) $(CFLAGS) -c H_16200_9720.c
H_IRA_3072_2304.o: H_IRA_3072_2304.c
	$(CC) $(CFLAGS) -c H_IRA_3072_2304.c
H_IRA_3072_2048.o: H_IRA_3072_2048.c
	$(CC) $(CFLAGS) -c H_IRA_3072_2048.c
H_IRA_3072_1536.o: H_IRA_3072_1536.c
	$(CC) $(CFLAGS) -c H_IRA_3072_1536.c
H_IRA_2172_1080.o: H_IRA_2172_1080.c
	$(CC) $(CFLAGS) -c H_IRA_2172_1080.c

H_IRA_648_128.o: H_IRA_648_128.c
	$(CC) $(CFLAGS) -c H_IRA_648_128.c
H_IRA_4164_2072.o: H_IRA_4164_2072.c
	$(CC) $(CFLAGS) -c H_IRA_4164_2072.c
H_IRA_5520_2752.o: H_IRA_5520_2752.c
	$(CC) $(CFLAGS) -c H_IRA_5520_2752.c
H_IRA_2048_1024.o: H_IRA_2048_1024.c
	$(CC) $(CFLAGS) -c H_IRA_2048_1024.c
H_16200_6480.o: H_16200_6480.c
	$(CC) $(CFLAGS) -c H_16200_6480.c
H_16200_7200.o: H_16200_7200.c
	$(CC) $(CFLAGS) -c H_16200_7200.c
H_16200_10800.o: H_16200_10800.c
	$(CC) $(CFLAGS) -c H_16200_10800.c
H_16200_11880.o: H_16200_11880.c
	$(CC) $(CFLAGS) -c H_16200_11880.c
H_16200_12600.o: H_16200_12600.c
	$(CC) $(CFLAGS) -c H_16200_12600.c

H_1024_2048_4f.o: H_1024_2048_4f.c
	$(CC) $(CFLAGS) -c H_1024_2048_4f.c

H_212_158.o: H_212_158.c
	$(CC) $(CFLAGS) -c H_212_158.c

phi0.o: phi0.c phi0.h
	$(CC) $(CFLAGS) -c phi0.c

# The flat LDPC decoder and its SIMD kernels (docs/LDPC-FAST-FINDINGS.md): one
# object per instruction set, each built for exactly that set and with
# -ffp-contract=off so that no multiply-add is fused (the results are bit for
# bit the stock decoder's).  The x86 flags only on an x86 target that is not
# Apple's (universal builds): there AVX2 and AVX-512 compile empty, and SSE2,
# which every x86-64 compiler enables by default, is still built.  The other
# files compile to an empty kernel set
# and ldpc_flat.c picks at run time among what exists.  NEON is built for
# aarch64 only; 32-bit ARM runs the plain C loop (ldpc_simd_neon.c says why).
LDPC_SIMD_DEPS = ldpc_simd.h ldpc_simd_kernel.h mpdecode_internal.h phi0.h
LDPC_SIMD_X86 := $(and $(filter x86_64% i386% i486% i586% i686%,$(TARGET_MACHINE)),$(if $(findstring apple,$(TARGET_MACHINE)),,1))
# A Windows build whose compiler reports a non-x86 or Apple triple (e.g.
# MINGW_CC resolving to plain clang on a Mac) would compile the x86 kernels
# empty and ship a scalar-only decoder, with no diagnostic.  Fail loudly.
ifeq ($(OS),Windows_NT)
ifeq ($(LDPC_SIMD_X86),)
$(error Windows build but TARGET_MACHINE='$(TARGET_MACHINE)' is not an x86 non-Apple triple: the LDPC x86 kernels would compile empty. Check MINGW_CC)
endif
endif
ifneq ($(LDPC_SIMD_X86),)
LDPC_SSE2_FLAGS = -msse2
LDPC_AVX2_FLAGS = -mavx2
LDPC_AVX512_FLAGS = -mavx512f
endif

ldpc_flat.o: ldpc_flat.c ldpc_flat.h ldpc_simd.h mpdecode_internal.h phi0.h
	$(CC) $(CFLAGS) -c ldpc_flat.c
ldpc_phi0_lut.o: ldpc_phi0_lut.c ldpc_simd.h
	$(CC) $(CFLAGS) -c ldpc_phi0_lut.c
ldpc_simd_layout.o: ldpc_simd_layout.c ldpc_simd.h
	$(CC) $(CFLAGS) -c ldpc_simd_layout.c
ldpc_simd_sse2.o: ldpc_simd_sse2.c $(LDPC_SIMD_DEPS)
	$(CC) $(CFLAGS) $(LDPC_SSE2_FLAGS) -ffp-contract=off -c ldpc_simd_sse2.c
ldpc_simd_avx2.o: ldpc_simd_avx2.c $(LDPC_SIMD_DEPS)
	$(CC) $(CFLAGS) $(LDPC_AVX2_FLAGS) -ffp-contract=off -c ldpc_simd_avx2.c
ldpc_simd_avx512.o: ldpc_simd_avx512.c $(LDPC_SIMD_DEPS)
	$(CC) $(CFLAGS) $(LDPC_AVX512_FLAGS) -ffp-contract=off -c ldpc_simd_avx512.c
ldpc_simd_neon.o: ldpc_simd_neon.c $(LDPC_SIMD_DEPS)
	$(CC) $(CFLAGS) -ffp-contract=off -c ldpc_simd_neon.c

gp_interleaver.o: gp_interleaver.c gp_interleaver.h
	$(CC) $(CFLAGS) -c gp_interleaver.c

modem_stats.o: modem_stats.c modem_stats.h
	$(CC) $(CFLAGS) -c modem_stats.c

octave.o: octave.c octave.h
	$(CC) $(CFLAGS) -c octave.c

clean:
	rm -f freedv_data_tx freedv_data_rx freedv_data_raw_tx freedv_data_raw_rx
	rm -f *.o *.a *.d fftw_backend.stamp*

.PHONY: all clean

# Pull in the header dependencies generated by -MMD (see config.mk).  Include
# only the .d files next to the objects THIS Makefile compiles: paths inside a
# .d are relative to the directory the compiler ran in, so they only resolve
# correctly from the Makefile that built them.
-include $(wildcard *.d)
# ...and rebuild them when their flags change (BUILD_CONFIG, see config.mk).
$(wildcard *.o): $(BUILD_CONFIG)

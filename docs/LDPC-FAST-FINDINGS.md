# A faster LDPC decoder with the same results

The OFDM modes' LDPC decoder (`run_ldpc_decoder()`, sum-product) is most of
the receiver's CPU on a slow machine, and a frame that fails costs its whole
iteration limit. This decoder runs the same arithmetic in the same order over
flat arrays, several nodes at a time where the CPU has a vector unit. It
makes the receiver cheaper. It decodes nothing the stock decoder did not.

## One decoder

The flat-array decoder with its SIMD kernels is the library's only LDPC
decoder: `run_ldpc_decoder()` always runs it. There is no configuration key
and no environment variable. The decoder is built when the instance is
opened (`ldpc_flat_attach()`), so a decode allocates nothing and takes no
lock; the plain C loop is the fallback on any CPU, and the SIMD kernels are
picked by name at runtime. If the tables cannot be built for a code, the
open fails instead of running without a decoder.

The modem logs one INFO line immediately after `Initialized persistent mode
pool`, naming the kernel and how many instances got it, for example
`LDPC decoder: avx2 (13 instances)`. The 13 counts the control mode's
instance, which is held by a wrapper backend.

The stock decoder is gone from the library; it lives in
`tests/modem/ldpc_stock_ref.c` only, as the reference `test_ldpc_flat`
compares every kernel against.

## What it is

- `ldpc_flat.c`: the graph as contiguous arrays in check order, with an
  index table for the variable side, and a plain C loop over them that adds
  each node's messages in the stock order. It is the fallback on any CPU and
  the reference the kernels are tested against.
- `ldpc_simd_kernel.h`: one decoder body over a few vector primitives, and
  one file per instruction set giving those primitives: `ldpc_simd_sse2.c`
  (4 lanes), `_avx2.c` (8), `_avx512.c` (16, AVX512F only), `_neon.c` (4, aarch64 only).
  Each is built with only its own `-m` flag and with `-ffp-contract=off`.
  Nodes are grouped by degree and processed one node per lane; a node's
  edges are added in the scalar order, no FMA, no reassociation. The last
  vector of a group is padded with nodes that are never counted nor written
  back.
- phi0 is exact. `phi0.c` is a step function of `(int32)(x * 65536)`;
  `ldpc_phi0_lut.c` (written by `utils/gen_phi0_lut.c`) is a table of 1280
  rows indexed by the float's exponent and top six mantissa bits, each row
  holding at most one step. In the plain C loop phi0 is more than half of
  the time, so the table is a bigger part of the gain than the lanes.
- Both stops of the stock loop are followed: the one on the messages and,
  since `mercuryv2` gained it, the one that leaves when the hard decisions
  are a codeword (`decisions_are_codeword()`). Every kernel makes that test
  through one helper (`struct ldpc_cw`): the checks in the stock order, the
  decision taken as `posterior < 0.0f` as the stock code does, leaving at
  the first check that fails. The timings below were taken before that stop
  existed, in either decoder, and have not been taken again.
- Without VOLK, the kernel is the first of AVX2, AVX-512, SSE2, NEON that the build has
  and the CPU runs (`__builtin_cpu_supports` on x86; NEON is always there on
  aarch64), else the plain C loop. `ldpc_flat_new_variant()` takes a kernel by name:
  that is how the tests force each path.
- The AVX2 and SSE2 kernels use no hardware gathers. A version with
  `vgatherdps` was measured and left out: on a Ryzen 5 5600X it was 1.7x
  slower than the one here (and slower than SSE2), on the Intel machine
  below the two were within 4 %.


## VOLK backend

A VOLK build with the fused LDPC update and phi0 kernels can supply the
same decoder loop. The check and variable phases run inside one VOLK
operation per iteration. Mercury still builds the graph and handles
initialization and convergence. The existing native kernels remain
available for comparison and for builds without the VOLK extension.

Build the patched VOLK checkout with static dispatch, then give Mercury
the absolute install prefix. The static dispatch names are `avx2_64_mmx`
on AVX2 x86-64, `sse2_64_mmx` on baseline x86-64, `neonv8` on AArch64,
and `generic` for the portable path.

```sh
cmake -S /path/to/volk -B /tmp/volk-build \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/tmp/volk-ldpc \
    -DVOLK_STATIC_DISPATCH=avx2_64_mmx -DVOLK_CPU_FEATURES=OFF -DENABLE_TESTING=OFF \
    -DENABLE_UTILITY_APPS=OFF -DENABLE_MODTOOL=OFF
cmake --build /tmp/volk-build -j4
cmake --install /tmp/volk-build
make -C modem/freedv LDPC_VOLK_PREFIX=/tmp/volk-ldpc LDPC_VOLK_MACHINE=avx2
make -C tests LDPC_VOLK_PREFIX=/tmp/volk-ldpc LDPC_VOLK_MACHINE=avx2 test_ldpc_flat
make -C utils ldpc_speed
tests/test_ldpc_flat
utils/ldpc_speed 2.5 1 avx2,volk
utils/ldpc_speed 2.5 1 volk,avx2
```

For x86-64 SSE2, set `VOLK_STATIC_DISPATCH=sse2_64_mmx` and
`LDPC_VOLK_MACHINE=sse2`, then compare `sse2` and `volk`.
For a 32-bit x86 build, use the SSE2 machine listed by VOLK's configure
step (`sse2_mmx` in the GCC multilib build tested here). Mercury checks
SSE2 support at runtime. Under qemu-i386 the same binary selected scalar
on the Pentium III model and VOLK with SSE2 enabled.
On AArch64, use `neonv8` for both build settings and compare `neon` and
`volk`. Use `generic` for both settings to test the portable fallback.
The benchmark times failing and converging frames from the same
deterministic inputs. The identity test compares decoded bits, parity,
iterations, and posteriors across the available backends.

On a Raspberry Pi 4 Model B Rev 1.5 (AArch64, GCC 14.2, `-O2
-mcpu=cortex-a72`), the VOLK backend stayed within 3.5% of the original
#765 NEON decoder across all seven failing-frame cases. Each run pinned
one core and reversed the backend order on the repeat. The Pi reported
no throttling. On an Intel Core i7-6700HQ, the fused VOLK backend stayed
within 2% of Mercury's AVX2 backend in four paired runs from one binary.
On the same Intel host, an x86-64 SSE2 build passed all five decoder tests.
Across two runs in opposite backend orders, VOLK SSE2 used 1.0–5.4% less
CPU time per failing frame than native SSE2 across the seven codes.

| Host and failing frame | Native CPU ms | VOLK CPU ms |
|---|---:|---:|
| Pi 4, DATAC1 | 58.80 | 58.16 |
| Pi 4, DATAC17 | 190.57 | 192.41 |
| i7-6700HQ, DATAC1 | 15.37 | 15.16 |
| i7-6700HQ, DATAC17 | 39.85 | 40.27 |
| i7-6700HQ, SSE2, DATAC1 | 19.26 | 18.96 |
| i7-6700HQ, SSE2, DATAC17 | 55.95 | 55.30 |

These measurements cover individual LDPC decodes. They use the noise
case that runs 100 iterations.

## Timings

`utils/ldpc_speed 2.5 1 all`: CPU ms per decode of pure noise (a frame that
fails: every iteration runs), the same inputs for every column, fastest of
three rounds, one core. "plain C" is the flat decoder without a kernel.

x86-64, a shared VM with AVX-512, this branch:

| code | stock | plain C | sse2 | avx2 | avx512 |
|---|---|---|---|---|---|
| H_128_256_5 (DATAC0) | 0.62 | 0.54 | 0.30 | 0.22 | 0.17 |
| H_256_512_4 (DATAC13) | 1.19 | 1.01 | 0.52 | 0.36 | 0.29 |
| H_256_768_22 (DATAC15, DATAC16) | 3.59 | 2.82 | 0.70 | 0.48 | 0.40 |
| H_1024_2048_4f (DATAC3, DATAC4) | 18.18 | 12.49 | 3.12 | 2.11 | 1.86 |
| H_IRA_3072_1536 (QAM16N1) | 17.54 | 11.55 | 2.73 | 1.84 | 1.50 |
| H_4096_8192_3d (DATAC1) | 63.46 | 45.56 | 9.17 | 6.26 | 5.30 |
| H_16200_9720 (DATAC17, QAM16C2) | 177.91 | 102.25 | 25.44 | 17.46 | 15.54 |

A decode that converges (Eb/N0 2.5 dB) gains by about the same factor:
DATAC1 17.08 → 1.62 ms, DATAC17 26.62 → 2.39 ms.

The two machines below ran the same kernel sources on the development
branch this one was cut from, two days earlier (2026-12-02), not this
branch:

| code | Ryzen 5 5600X: stock | sse2 | avx2 | Raspberry Pi 3B+ (Cortex-A53, aarch64): stock | plain C | neon |
|---|---|---|---|---|---|---|
| H_128_256_5 | 0.68 | 0.25 | 0.19 | 9.53 | 6.22 | 2.75 |
| H_256_768_22 | 2.51 | 0.61 | 0.44 | 26.23 | 16.92 | 7.89 |
| H_1024_2048_4f | 12.30 | 2.70 | 1.92 | 123.63 | 73.93 | 36.60 |
| H_4096_8192_3d (DATAC1) | 60.13 | 7.93 | 5.72 | 654.35 | 230.28 | 116.87 |
| H_16200_9720 (DATAC17) | 148.09 | 22.67 | 16.12 | 2543.38 | 987.34 | 466.00 |

On the Pi a DATAC1 frame that fails costs 0.65 s of one core with the stock
decoder and 0.12 s with this one; a DATAC17 frame 2.5 s and 0.47 s. The Pi
had been under-voltage or throttled at some time before the run
(`throttled=0xd0000`), so its absolute figures may be low; the ratios are
between columns of one run.

### The whole modem on a Raspberry Pi 3B+

A whole-modem run used a Raspberry Pi 3 Model B Plus Rev 1.3 (aarch64, 4
cores, 926 MB, cc 14.2.0) at commit `99500ed`. The CPU clock was 1.2 GHz
before and after, with the soft temperature limit active at both samples; the
temperature was 62.3 C before and 68.8 C after. The sticky since-boot flags
for under-voltage, throttling and the soft temperature limit were identical
before and after, so they cannot be attributed to this run; under-voltage was
not present at either sample.

Receive CPU is CPU-s per audio-s, stock -> fast; delivered frames are out of
40, stock / fast:

| mode | 10 dB stock | 10 dB fast | delivered (10 dB) | 0 dB stock | 0 dB fast | delivered (0 dB) |
|---|---|---|---|---|---|---|
| DATAC3 | 0.025 | 0.024 | 40 / 40 | 0.026 | 0.024 | 40 / 40 |
| DATAC1 | 0.030 | 0.025 | 40 / 40 | 0.183 | 0.053 | 0 / 0 |
| DATAC17 | 0.041 | 0.027 | 40 / 40 | 0.515 | 0.112 | 0 / 0 |
| QAM16C2 | 0.139 | 0.054 | 40 / 40 | 0.576 | 0.200 | 0 / 0 |
| DATAC16 | 0.037 | 0.036 | 40 / 40 | 0.037 | 0.037 | 40 / 40 |
| DATAC15 | 0.034 | 0.034 | 40 / 40 | 0.034 | 0.034 | 40 / 40 |
| DATAC4 | 0.032 | 0.031 | 40 / 40 | 0.032 | 0.031 | 40 / 40 |

At 0 dB, DATAC1, DATAC17 and QAM16C2 deliver 0 of 40 frames with both
decoders, so every decode runs to the iteration limit, the worst case for CPU;
DATAC3, DATAC16, DATAC15 and DATAC4 are unchanged within 0.002 CPU-s per
audio-s at both SNRs. For QAM16C2, stock/fast is 2.6x at 10 dB and 2.9x at
0 dB; for DATAC17 it is 1.5x and 4.6x.

With the 18-mode pool open, `mercury` idle on the null audio backend used
60.3 % (stock) and 59.3 % (fast) of one core, unchanged by the decoder; RSS was
24320 kB -> 34328 kB (+10008 kB). The listening control (DATAC16, noise, 3
alternating runs, minimum CPU per threshold) was about 19.9 % with either
decoder at the stock threshold 0.40 (19.8 / 19.9 %); false syncs were
identical (0 / 0 at 0.40, 0 / 0 at 0.35, 5 / 5 at 0.30 and 45 / 45 at 0.25).

The run took 1420 s. It used an A/B script, `utils/ldpc_fast_measure.sh`, which went with the switch; the one decoder's cost is measured by `utils/ldpc_speed`, `utils/idle_cpu_probe` and `utils/modem_cpu_probe`.

## Memory

Each instance holds its decoder's tables for the life of the instance. Heap
in use per instance, `mallinfo2()` taken around the decoder's build at open
(allocator overhead included), AVX2 kernel, x86-64, bytes:

| mode (code) | first version | now |
|---|---|---|
| DATAC16, DATAC15 (H_256_768_22) | 108,000 | 46,300 |
| DATAC13 (H_256_512_4) | 76,600 | 34,200 |
| DATAC4, DATAC3 (H_1024_2048_4f) | 431,300 | 183,500 |
| DATAC1 (H_4096_8192_3d) | 1,265,800 | 530,500 |
| DATAC17, QAM16C2, DATAC17W, QAM16C2W (H_16200_9720) | 3,334,600 each | 1,371,000 each |
| DATAN1, QAM16N2 (H_IRA_3072_2048) | 413,800 | 176,100 |
| QAM16N1 (H_IRA_3072_1536) | 398,300 | 169,200 |
| **the 13 FreeDV modes of the pool** | **16,985,000** | **7,030,000** |

The heap total above is not the resident memory used by a station. On x86-64
with the AVX2 kernel, the heap figures from `ldpc_flat_bytes()` and the
`mallinfo2()` measurement above compare with whole-process RSS as follows.
RSS is for the whole `mercury` process on the null audio backend with the
18-mode pool open:

| measurement | result |
|---|---|
| heap, 13-mode pool, first version -> now | 16.99 MB -> 7.03 MB |
| whole-process RSS, development machine, stock -> fast | 23.9 MB -> 34.0 MB (+10.1 MB) |
| whole-process RSS, reviewer's laptop, stock -> fast | 29.6 MB -> 39.6 MB (+10.0 MB) |
| whole-process RSS, Raspberry Pi 3B+ (aarch64), stock -> fast | 24.3 MB -> 34.3 MB (+10.0 MB) |

RSS is what a station pays. It grows by more than the 7.03 MB heap figure
because of allocator overhead of the aligned blocks, fragmentation, and the
whole pages touched by the zeroed workspace, and because memory freed after
the kernel tables are built does not all return to the system. The script's
summary line labels its number as RSS of the whole process. The Raspberry Pi
3B+ figure in the table above was measured with the same script; the machine
is not a Pi 4.

The first version kept the scalar loop's graph and buffers next to the
kernel's own layout, plus tables only needed while the layout was built. For
H_16200_9720 (E = 71,279 edges, N = 16,200, M = 6,480), bytes by buffer:

| buffer | first version | now |
|---|---|---|
| scalar graph: check starts, variable starts, edge index | 375,844 | 0 |
| scalar messages: variable-to-check, signs, check-to-variable | 641,511 | 0 |
| scalar codeword test | 311,064 | 0 |
| layout: edge positions (`cpos`), variable starts, edge positions by variable (`vcp`) | 635,040 | 0 |
| layout: variable permutation, gather table, data-bit masks, groups, header | 358,436 | 358,412 |
| layout: workspace (messages, posterior, input, scratch) | 701,056 | 701,056 |
| layout: codeword test | 311,064 | 311,064 |
| the instance's own header | 96 | 96 |
| **total (requested bytes, no allocator overhead)** | **3,334,111** | **1,370,628** |

What changed: with a kernel the scalar graph and its buffers are not kept
(the kernel never reads them, and the scalar loop's own buffers are only
made when no kernel runs); `cpos` is local to the build; the first messages
are written through the gather table, so the second edge table (`vcp`) and
its variable starts go. The codeword test, which each of the two decoders
had, is now one. The scalar loop's instance is unchanged. The cost of
writing the first messages through the gather table, measured with
`utils/ldpc_speed 2.5 1 avx2`, best of two runs: a decode that converges
0.77 ms against 0.74 ms on DATAC1's code and 1.97 against 1.92 ms on
DATAC17's, about 3 %; one that fails, 5.95 against 6.11 ms and 17.1 against
17.4 ms, which is within the noise of the machine.

`ldpc_flat_bytes()` returns what an instance holds by its own count, and
`test_ldpc_flat` bounds it for every code and kernel by the scalar
instance's size, which a version that keeps both decoders breaks (seen by
keeping the scalar buffers on purpose: it fails on the first code).

What is still duplicated: instances of one code each hold their own copy of
what is read-only (the permutation, gather table, masks and codeword test:
669 KB of the 1.37 MB of H_16200_9720), because the four modes that use it
are four separate instances. Sharing it would save about 2 MB of the pool's
7 MB (three of the four H_16200_9720 copies and small parts of the pairs
DATAC15/16, DATAC3/4, DATAN1/QAM16N2). It was not done: the tables would need
an owner outside any instance (the code that opens the pool creates them
once per code and kernel and hands them to each instance, with a reference
count that is atomic because instances close on different threads), which
changes the open path of `modem.c`, `modem_freedv.c`, `freedv_api.c` and
`ldpc_flat_attach()`, and a static cache is out of the question here.

## Tests

`tests/modem/test_ldpc_flat.c`, every kernel the CPU has against the stock
reference in `tests/modem/ldpc_stock_ref.c`, `memcmp` on the decoded bits and on the input, equality of the
iteration count and of `parityCheckCount`:

- every code the OFDM modes use: noise, a codeword at the cliff and a clean
  one, early stop on and off, and three classes of absurd input (LLRs of
  1e3..1e6, zeros and 1e-6, infinities and NaN);
- every code of `ldpc_codes[]` (25) at its own cliff: the Eb/N0 where half
  the decodes fail is found by bisection, then 12 to 36 random codewords are
  decoded there, so that decodes converging late (up to iteration 98 of 100)
  and decodes failing are both compared;
- each kernel's phi0 against `phi0()` on 3,002,368 inputs: every x from
  -100000 to 800000 in units of 2^-16, the float either side of each, and
  random bit patterns. 0 differ;
- the kernel that is taken without a name is the first available of the
  order above, and a kernel asked for by name that the CPU lacks gives NULL;
- `ldpc_flat_attach()` builds an instance's decoder once and
  `ldpc_flat_detach()` frees it; `run_ldpc_decoder()` without one decodes
  nothing (a bug at open).

`tests/modem/test_ldpc_one_decoder.c`: every LDPC instance is opened with the
decoder and reports a kernel this build has; a decode goes through it (the
instance counts them); and DATAC1 and DATAC16 bursts near their cliffs through
`freedv_rawdatarx` decode frame for frame.

Each test was seen to fail on a broken build: an instance opened without its
decoder, one value of the phi table changed in its last bit, and one multiply
by 1.000001 in the plain C loop.

Both pass on x86-64 (all four paths: plain C, SSE2, AVX2, AVX-512) and
under ASan/UBSan and TSan (`test_ldpc_flat` took 63 s, about 200 s and
about 110 s before the repetitions were cut, below). The integration suite passes.

With the second stop in (2026-12-04) these were run again: `make -C tests
test` (66 suites, 966 tests, 0 failures), both tests on x86-64 with the four
paths, under ASan/UBSan and under TSan, and `test_ldpc_flat` with the NEON
kernel under `qemu-aarch64` (user mode). The integration suite was not run
again.

After the review (2026-12-05): the same suite (`make -C tests test`, 0
failures); `test_ldpc_flat` now takes 39 s on x86-64 (63 s before: 8 (3)
random codewords per code and class instead of 20 (4), 6 (2) decodes per cliff
point instead of 10 (3), a bisection of 6 steps of 4 (2) decodes instead of 7
of 6 (3), for n <= 8000 (> 8000); every code, kernel and early-stop setting is
still compared) and 117 s under ASan/UBSan with the library built with it
(about 200 s before); with the NEON kernel under `qemu-aarch64` it passes (all
five tests, 3 m 28 s); built with `gcc -m32` (x87) it passes with the slack of
the caveat below, 52 s. `test_ldpc_flat` also checks, for every code and
kernel, that an instance holds one decoder's tables (Memory above).

## Caveats

- **AArch64 NEON** was timed on the Pi 3B+ and on the Pi 4 described above.
  The every-code cliff test passed on Apple Silicon with native NEON
  and on the Pi 4 with both native and VOLK NEON.
  32-bit ARM does not get the NEON kernel and runs the plain C loop: ARMv7
  Advanced SIMD always flushes denormals to zero, while the scalar VFP code
  on Linux does not, so bit identity is not guaranteed there, and the
  identity tests have only run on aarch64.
- **i386 with x87 floating point is not bit-identical**, and cannot be: with
  `FLT_EVAL_METHOD` 2 the stock decoder's own results depend on which
  intermediates the compiler spills. Measured with `gcc -m32`: every decode
  that converged decided the same bits with the same parity count, one
  converged an iteration apart; every other difference was on pure noise, a
  frame that fails either way. With the codeword stop in, measured again:
  of 4088 converged comparisons 9 differed in the iteration count, by one
  (3) or two (6), none in bits or parity count. With the draws of the
  test as it is now (fewer decodes per code) one decode converging late (94 of 100 iterations) was five
  apart, bits and parity count equal; `test_ldpc_flat` allows five under x87.
  Under x87 the tests ask exactly that (`tests/modem/fp_exact.h`); they stay bit-exact everywhere
  else.
- AVX2 is taken before AVX-512, which stays available by name. AVX-512 was
  faster (by 11 % on DATAC17, 15 % on DATAC1) on the one machine it was timed
  on, an Intel VM. Its kernel uses hardware gathers and has not been timed
  on an AMD CPU with AVX-512, nor on an Intel part that lowers its clock
  under 512-bit code, so it is not taken without being asked for until it
  has been.
- On an Apple x86 target (universal builds) the Makefile adds no x86 flags:
  the AVX2 and AVX-512 kernels compile empty there, but every x86-64
  compiler defines `__SSE2__` by default, so an Apple x86-64 build does get
  the SSE2 kernel, which every x86-64 Mac runs.
- A CPU with no vector unit gets the plain C loop: 1.2-1.7x over stock on
  x86-64, 1.5-2.8x on the Cortex-A53.
- Every LDPC instance now gets the flat decoder: the OFDM modes, FSK_LDPC,
  the PSK rungs (modem/psk/mpsk.c) and the standalone FreeDV tools. The
  MFSK modes use their own LDPC code and are unaffected.
- The whole-modem Pi figures are from one run on a 3B+ held at 1.2 GHz, not
  its 1.4 GHz maximum, with the soft temperature limit active at both samples.
  The sticky since-boot flags for under-voltage, throttling and the soft
  temperature limit were set before the run and unchanged after it, so they
  cannot be attributed to this run; under-voltage was not present at either
  sample. The decode figures are one run of 40 frames per mode on a simulated
  AWGN channel; the 0 dB rows for DATAC1, DATAC17 and QAM16C2 are failing
  decodes. This is not a Pi 4; nothing is claimed for one, and a measurement
  on a Pi 4 is still wanted before the default changes.

# Fuzzing Mercury's byte-input parsers

These libFuzzer targets exercise the parsers that consume untrusted bytes off the
air, off the TCP/KISS link, or from the WebSocket UI. They are **opt-in**: they are
not part of the blocking CI gates and require clang with libFuzzer.

## Targets

| Target | Parses |
| --- | --- |
| `fuzz_arq_hdr` | ARQ frame headers off the air |
| `fuzz_frame_header` | modem framer headers |
| `fuzz_kiss` | KISS frames off the TCP link |
| `fuzz_arith` | the arithmetic coder |
| `fuzz_arq_crypto_comp` | the record layer of an encrypted session that compresses: the target includes `arq_crypto.c` for its statics and holds both ends' keys, so it can seal what a peer would send. An honest peer's stream must arrive intact (with CLEANTXBUFFER mid-stream), an authenticated peer's arbitrary record must stay inside the output buffer and fail closed, and an edited stream must deliver only a prefix of what was sent (#803). Needs libsodium |
| `fuzz_car_comp` | the carousel's payload-compression decoder: arbitrary coded bytes, and an encode/decode round trip across segments (#803) |
| `fuzz_car_segments` | a compressed carousel block as it arrives: the receive path in `carousel.c` that parses a block's segments (a 2-byte length each) and decodes them; the target includes `carousel.c` for its statics (#803) |
| `fuzz_ws_json` | UI commands off the WebSocket port (unauthenticated) |

## Build

    make -C tests/fuzz            # build all targets (needs clang)
    make -C tests/fuzz CC=clang-18  # if your clang is named differently

## Smoke test (build + short no-crash run over the seed corpus)

    make -C tests/fuzz check

This is what a reviewer runs to confirm the targets build and survive their seeds.
It is a gate on *no crash*, not a real campaign.  New inputs it finds go to
`.check-corpus/<target>/` (ignored by git, removed by `make clean`), so the
committed `corpus/` is left as it is.

## Real fuzzing run

    cd tests/fuzz
    ./fuzz_kiss corpus/fuzz_kiss            # runs until a crash or Ctrl-C
    ./fuzz_kiss -max_total_time=300 corpus/fuzz_kiss   # 5-minute campaign

libFuzzer writes new interesting inputs into the corpus dir and, on a finding,
drops a `crash-<sha1>` / `leak-<sha1>` file in the current directory.

## Triage a finding

1. Copy the reproducer into the regression corpus so it is replayed forever:
   `cp crash-<sha1> regressions/fuzz_kiss/`
2. Re-run just that input to confirm and to get the sanitizer stack:
   `./fuzz_kiss regressions/fuzz_kiss/crash-<sha1>`
3. Fix the parser, then confirm the reproducer now passes:
   `./fuzz_kiss regressions/fuzz_kiss/crash-<sha1>` exits 0.

`make check` replays every file under `regressions/<target>/` too (they live
alongside the seed corpus), so a fixed bug cannot silently regress.

## Not yet fuzzed

The TNC control-command parser (`process_control_bytes` /
`execute_control_command` in `data_interfaces/tcp_interfaces.c`) is intentionally
not covered here: it routes every command through `arq_submit_tcp_cmd()` and reads
several external ring buffers, so a target needs a stub layer. See the "Roadmap"
section below.


## Roadmap / future work

- **TNC control-command parser** (`process_control_bytes`): needs a stub layer for
  `arq_submit_tcp_cmd()`, the ARQ ring buffers, and socket state before it can be a
  clean target. Worth doing next - it parses attacker-influenced TCP text.
- **OSS-Fuzz onboarding**: these targets follow the standard libFuzzer entry-point
  shape (`LLVMFuzzerTestOneInput`), so an OSS-Fuzz `project.yaml` + `build.sh` that
  compiles `tests/fuzz/*.c` would give continuous cloud fuzzing for free. Good
  candidate given Mercury is open-source humanitarian comms infrastructure.
- **CI job**: done. `.github/workflows/fuzz.yml` runs weekly and on manual
  dispatch, never on PRs: `make check`, then a campaign per target, and uploads
  any reproducer as an artifact.  The corpus it grows is minimised and cached
  between runs.

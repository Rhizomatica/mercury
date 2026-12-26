# Mercury HF Modem — Diátaxis Curriculum & Video Series Map

> **Codebase verified at:** Mercury `v1.9.27` (Protocol 2.0, minor 3 — Receiver-Driven Erasure-Coded Carousel ARQ) on `mercuryv2`.
> **Target audience:** Millennials & Worldwide Ham Radio Operators across mixed technical and educational backgrounds.

## Why the Diátaxis Framework?

The [Diátaxis Framework](https://diataxis.fr/) separates technical education into four distinct user needs so beginners are never drowned in reference tables and experienced operators can jump straight to a recipe:

| Quadrant | Orientation | Core Question Answered | Episodes |
|---|---|---|---|
| **🎓 Tutorials** | Learning-oriented (hands-on) | *"Take me by the hand so I can understand and run Mercury today."* | **Ep 01, Ep 02** |
| **💡 Explanation** | Understanding-oriented (why/how) | *"How does Mercury push data through HF static without stalling?"* | **Ep 03, Ep 04, Ep 05, Ep 07** |
| **🛠️ How-To Guides** | Task-oriented (recipes) | *"How do I wire my DigiRig/HL2, connect Pat/BPQ32/Reticulum, or broadcast a file?"* | **Ep 06, Ep 07, Ep 08** |
| **📚 Reference** | Information-oriented (lookup) | *"What are all 21 modes, ports, TNC commands, and INI defaults?"* | **Ep 08** |

---

## Episode-by-Episode Curriculum Map

1. **Ep 01 — `[TUTORIAL]` Meet Mercury: Internet-Free Messaging Over HF Radio**
   - What Mercury does (turns any SSB radio into a TCP data pipe), HERMES/Rhizomatica mission, supported platforms (Linux/Pi, Windows, macOS, iOS, Android, Sailfish), and the 3 interfaces (`mercury-ui`, Web PWA, CLI).
2. **Ep 02 — `[TUTORIAL]` Your First Mercury Station: Sound, Waterfall & First Link**
   - Launching `mercury-ui` ("In app" mode leaves TCP ports free), soundcard selection, PTT testing (`-Q` and `TUNE`), reading the 1500 Hz waterfall & SNR, and making your first `MYCALL` → `LISTEN ON` → `CONNECT` session.
3. **Ep 03 — `[EXPLANATION]` The 7-Rung Speed Ladder: From −14 dB Whispers to 3.9 kbps**
   - Why HF multipath/fading breaks normal internet protocols; per-bandwidth 7-rung ladders (BW500 `MFSK500..QAM16N2`, BW2300 `MFSK/MFSK2K/PSK3..QAM16C2`, BW2750 `..DATAC17W/QAM16C2W`) + `DATAC16`/`PSKC` control plane; ±50 Hz OFDM vs ±100 Hz MFSK offset window.
4. **Ep 04 — `[EXPLANATION]` Inside the Carousel: Erasure Coding That Never Stalls**
   - Systematic Cauchy Reed-Solomon over GF(256) ("Magic Puzzle Pieces"), fixed 23/24-byte pieces, up to 8 open blocks, receiver-driven `POLL`s with no per-frame ACKs, goodput-based adaptation, session-seeded CRC-16 + fail-closed CRC-32.
5. **Ep 05 — `[EXPLANATION]` Zero Collisions in the Fog: Turns, Slots & Tone Patterns**
   - Caller as sole Timing Master (`M`) vs Callee as Responder (`S`) in anchored slots (0 collisions in 960 deep-fade sim runs, NAV disabled in carousel), 0.64 s session-keyed Welch-Costas ACK/BREAK patterns down to −14 dB, cross-BW CALL escalation, and TLA+ / TLAPS formal proofs.
6. **Ep 06 — `[HOW-TO]` Wiring Any Radio, SDR & App to Mercury**
   - DigiRig (`serial` RTS), AIOC (`serial`/`cm108`), Hamlib CAT & Direct USB, sBitx (`hermes_shm`), cable-free **Hermes-Lite 2** (`-x hl2`, `-F` safety lock), plus Winlink/Pat, BPQ32/LinBPQ scanning gateways, JNOS 2.0, vARIM, UUCP, and **Reticulum Mesh** on KISS port 8100 (`-m 0` DATAC1).
7. **Ep 07 — `[HOW-TO & EXPLANATION]` One-Way Broadcasting: RaptorQ Files & Beacons**
   - RaptorQ fountain coding ("Water Fountain & Bucket"), fixed 41-byte symbols, self-describing OTI frames, Z=1 single block, 1.44 MB cap, mode speed/SNR table (`DATAC4`..`QAM16C2`), GUI + `bcast_file_tool`, HERMES beacons (`0x07` / `BEACONMODE`), and remote Pi WebSocket/PWA (`-G`).
8. **Ep 08 — `[REFERENCE & LAB]` Operator Cheat Sheet, Troubleshooting & Experimental RX Lab**
   - All 21 modes (`0..20`), ports (`8300`/`8301`/`8100`/`10000`/UDP `1024`), protocol 2.0 minor 3 compatibility (`1.9.27` connects only to `1.9.27`), TNC commands (`DRIVELEVEL`, `ENCRYPT`), field troubleshooting (`call_mfsk500 = false`, `mfsk_tx_only`, `max_keydown_s`, `BUSYDETECT`, `MONITOR`, logs), optional Noise_KK encryption & `rx_notch`, Watterson ITU-R F.1487 bench, and opt-in experimental RX lab switches (all OFF by default).

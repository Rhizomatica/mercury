# Mercury HF Modem — Visual Tutorial Series (YouTube-Ready)

> **Status:** Verified against Mercury `v1.9.27` (Protocol 2.0 minor 3 — Receiver-Driven Erasure-Coded Carousel ARQ) on `mercuryv2`.
> **Live version:** Published via GitHub Pages at https://rhizomatica.github.io/mercury/visual-tutorial/ (or open `docs/visual-tutorial/index.html` directly in any browser over `file://`).

---

## Folder & Reusable Artifacts Map

```text
docs/visual-tutorial/
├── index.html                          # Episode Hub & Diátaxis playlist launcher
├── README.md                           # This guide (recording, subtitles, reuse)
├── mindmap/
│   ├── diataxis-mindmap.html           # Interactive clickable HTML+SVG Diátaxis mindmap
│   ├── mindmap.json                    # Canonical machine-readable topic tree
│   ├── mindmap.mmd                     # Mermaid mindmap source (for docs/slides)
│   └── mindmap.md                      # Structured Markdown curriculum map
├── assets/
│   ├── theme.css                       # 16:9 YouTube broadcast stage, radio-console palette & SVG keyframes
│   ├── player.js                       # Reusable voice-locked timeline/subtitle engine, Record Mode & .SRT/.VTT exporter
│   └── icons.svg                       # Reusable master SVG icon library
├── audio/
│   ├── ep01-meet-mercury.opus ... ep08 # Stitched 16 kbps mono Opus master narration tracks (Gemini TTS · Sulafat)
│   └── ep01-meet-mercury/cue-01.opus.. # 16 kbps mono Opus per-cue cache (regenerate only edited lines!)
├── scripts/
│   ├── generate_tts.py                 # Generates Gemini TTS (Sulafat) via OpenRouter + stitches Opus + measures timings
│   ├── validate_and_sync.py            # Syncs scripts/*.json into HTML episodes + verifies audio/SVG/link integrity
│   ├── generate_subtitles.py           # Compiles scripts/ep*.json → YouTube .srt & .vtt
│   ├── ep01-meet-mercury.{json,srt,vtt}
│   ├── ep02-first-station.{json,srt,vtt}
│   ├── ep03-speed-ladder.{json,srt,vtt}
│   ├── ep04-carousel-arq.{json,srt,vtt}
│   ├── ep05-turns-and-tones.{json,srt,vtt}
│   ├── ep06-radios-and-apps.{json,srt,vtt}
│   ├── ep07-broadcast-fountain.{json,srt,vtt}
│   └── ep08-reference-and-lab.{json,srt,vtt}
└── episodes/
    ├── ep01-meet-mercury.html          # [Tutorial]    Meet Mercury & Off-Grid HF
    ├── ep02-first-station.html         # [Tutorial]    Audio, Waterfall & First Link
    ├── ep03-speed-ladder.html          # [Explanation] 7-Rung Speed Ladder (MFSK → QAM16C2)
    ├── ep04-carousel-arq.html          # [Explanation] Erasure-Coded Carousel ARQ
    ├── ep05-turns-and-tones.html       # [Explanation] Zero-Collision Turns, Slots & Tone Patterns
    ├── ep06-radios-and-apps.html       # [How-To]      Radios, Hermes-Lite 2 & Apps/Reticulum
    ├── ep07-broadcast-fountain.html    # [How-To + 💡] RaptorQ Broadcast Files, Beacons & Remote Pi
    └── ep08-reference-and-lab.html     # [Reference]   21 Modes, TNC Sheet, Troubleshooting & RX Lab
```

---

## How to Watch or Record for YouTube

### 1. Open Directly in Any Browser (Zero Server Required)
Open `docs/visual-tutorial/index.html` in Chrome, Firefox, Edge, or Brave (works directly over `file://` with no CORS issues).

### 2. Keyboard Shortcuts Inside Any Episode
| Key | Action |
|---|---|
| `Space` | Play / Pause animated timeline |
| `←` / `→` | Jump to Previous / Next subtitle cue |
| `R` | Toggle **Clean Recording Mode** (hides all player controls, locks pure 16:9 frame) |
| `M` | Mute / Unmute **Sulafat** voice narration |
| `C` | Toggle burned-in subtitles ON/OFF |
| `F` | Enter / Exit Fullscreen |
| `[` / `]` | Slower / Faster playback (`0.75×`, `1×`, `1.25×`, `1.5×`) |

### 3. Recording 1080p YouTube Videos with OBS Studio
1. Open the episode with `?record=1` (or click **Clean Record** from `index.html`, or press `R` then `F`).
2. In OBS Studio, set canvas & output to `1920×1080`, `30 fps` (or `60 fps`), add a **Window Capture** or **Browser Source** pointing at the episode HTML.
3. Click **Start Recording**, then press `Space` to play.
4. **Two subtitle workflows:**
   - **Burned-in subtitles (zero post-production):** Leave subtitles ON (`CC: ON`).
   - **YouTube Closed Captions (best for worldwide multi-language viewers):** Open with `?record=1&autoplay=1&subs=0` to record clean video, then upload `scripts/epNN-*.srt` or `.vtt` in YouTube Studio → Subtitles (allowing viewers worldwide to translate into Spanish, Portuguese, Japanese, German, etc. automatically!).

### 4. Editing, Re-Narrating & Reusing Subtitles
Every episode's canonical timed script lives in `scripts/ep*.json`, and every individual cue's 16 kbps mono Opus clip is cached in `audio/<slug>/cue-NN.opus`.
After editing text (delete only the edited cue's `.opus` to avoid re-paying for unchanged lines), re-run:

```bash
python3 docs/visual-tutorial/scripts/generate_tts.py
python3 docs/visual-tutorial/scripts/validate_and_sync.py --sync
python3 docs/visual-tutorial/scripts/generate_subtitles.py
```

Each episode page also has live **⬇ .SRT** and **⬇ .VTT** export buttons right in the top bar.

---

## Verified Code-Level Accuracy Highlights (v1.9.27)

All explanations were cross-checked against Mercury's C and Go source code:
- **21 modes (`0..20`)**, with per-bandwidth 7-rung ladders: BW500 (`MFSK500..QAM16N2` up to 868 bps), BW2300 (`MFSK, MFSK2K, PSK3, DATAC3, DATAC1, DATAC17, QAM16C2` up to 3.3 kbps), and BW2750 (`..DATAC17W, QAM16C2W` up to 3.9 kbps), plus fast `PSKC` control frames (1.42 s ≥ +3 dB).
- **TX level:** `1.9.25+` transmits 4 dB louder (−2 dBFS peak), with `QAM16C2` clipped by default.
- **Windows default audio backend:** `WASAPI` (`audioio/audioio.c`); Linux `ALSA`; macOS `CoreAudio`; Android `AAudio` (on Google Play).
- **Carousel ARQ 2.0:** Stop-and-wait ARQ is gone; NAV headers are disabled in carousel sessions (`car_wants_nav() == false`) because the deterministic Caller (`M`) / Callee (`S`) slot protocol guarantees zero collisions.
- **On-air compatibility:** `1.9.27` (Protocol 2.0 minor 3) connects only to `1.9.27` (`1.9.25–1.9.26` minor 2 and `1.9.20–1.9.24` minor 1 are separate groups — upgrade both ends).
- **Optional encryption (`1.9.27`, OFF by default):** `[crypto] mode = off|optional|required` (Noise_KK for ARQ, XChaCha20-Poly1305 for broadcast files; libsodium builds only).
- **Broadcast files:** Fixed 41-byte RaptorQ symbols (`Z=1`), 53-byte minimum frame (`DATAC4..QAM16C2`), 1.44 MB cap; KISS `CMD_MODEM_FRAME (0x03)` is raw.
- **Opt-in RX features & experimental switches (all OFF by default):** `[audio] rx_notch` & `rx_early_stop`, plus `rx_chanest`, `rx_cp_recycle`, `rx_profile_track`, `rx_noise_weight`, `rx_blanker`, `rx_dd`, and `rx_known_bits`.

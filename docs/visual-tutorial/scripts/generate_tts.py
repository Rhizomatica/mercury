#!/usr/bin/env python3
"""Generate Gemini TTS (voice: Sulafat) narration via OpenRouter for all Mercury episodes.

Features:
- Uses OPENROUTER_API_KEY from the environment (never writes or logs the key).
- Caches per-cue 16 kbps mono Opus clips under `docs/visual-tutorial/audio/<slug>/cue-NN.opus`
  so re-runs never pay twice for unchanged cues (use `--force` to regenerate).
- Normalizes symbols (→, ±, dB, Hz, kHz, bps, ≥, –, etc.) for natural speech while
  leaving the visual on-screen subtitles untouched.
- Measures exact Opus duration via `ffprobe`, adds clean breathing pauses
  (0.35 s intra-scene, 0.65 s on scene transitions), and stitches each episode
  into a seamless 16 kbps mono Opus master track (`docs/visual-tutorial/audio/<slug>.opus`)
  using `ffmpeg` so the HTML player stays 100% frame-locked to the voice track.
- Updates `scripts/ep*.json` with exact `dur`, `audioDur`, `padAfter`, and `audio`
  metadata, ready for `validate_and_sync.py` and `generate_subtitles.py`.

Usage:
    python3 docs/visual-tutorial/scripts/generate_tts.py [--model google/gemini-3.8-flash-tts]
                                                        [--voice Sulafat]
                                                        [--episode ep01]
                                                        [--max-cues N]
                                                        [--force]
"""

import argparse
import glob
import html
import json
import os
import re
import subprocess
import sys
import time
import urllib.error
import urllib.request
from concurrent.futures import ThreadPoolExecutor, as_completed

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCRIPTS_DIR = os.path.join(ROOT, "scripts")
AUDIO_DIR = os.path.join(ROOT, "audio")

TAG_RE = re.compile(r"<[^>]+>")

INTRA_SCENE_PAD = 0.35
SCENE_CHANGE_PAD = 0.65
END_PAD = 0.80
OPUS_BITRATE = "16k"


def clean_for_speech(raw_html: str) -> str:
    """Convert subtitle HTML into natural, clear spoken English for Gemini TTS."""
    text = html.unescape(TAG_RE.sub("", raw_html)).strip()

    # Exact replacements for clean ham-radio & technical pronunciation
    replacements = [
        ("→", ", then "),
        ("—", " — "),
        ("≥", "at least "),
        ("≤", "at most "),
        ("<1.13", "before 1.13"),
        ("<1.8 kHz", "under 1.8 kilohertz"),
        ("±", "plus or minus "),
        ("×", " times"),
        ("~", "about "),
        ("v1.9.27", "version 1.9.27"),
        ("v1.9.23", "version 1.9.23"),
        ("1.9.20 through 1.9.23", "versions 1.9.20 through 1.9.23"),
        ("8300/8301", "8300 and 8301"),
        ("BW500/2300/2750", "B W 500, 2300, and 2750"),
        ("BW2300", "B W 2300"),
        ("BW2750", "B W 2750"),
        ("BW500", "B W 500"),
        ("35–45%", "35 to 45 percent"),
        ("2–4", "2 to 4"),
        ("0–20", "0 to 20"),
        ("0–12", "0 to 12"),
        ("1–2", "1 to 2"),
        ("−", "minus "),
        (" kHz", " kilohertz"),
        (" Hz", " hertz"),
        (" dB", " decibels"),
        (" kbps", " kilobits per second"),
        (" bps", " bits per second"),
        (" KB", " kilobytes"),
        (" MB", " megabytes"),
        ("0x07", "zero x zero seven"),
        ("1.42 s)", "1.42 seconds)"),
        ("60 s ", "60 second "),
        ("0.64 s ", "0.64 second "),
        ("1 kHz", "1 kilohertz"),
        ("500 Hz", "500 hertz"),
        ("1500 Hz", "1500 hertz"),
        ("200 Hz", "200 hertz"),
        ("2.4 kHz", "2.4 kilohertz"),
        ("2.25 kHz", "2.25 kilohertz"),
        ("2.1 kHz", "2.1 kilohertz"),
        ("1.8 kHz", "1.8 kilohertz"),
        ("3.9 kbps", "3.9 kilobits per second"),
        ("3.3 kbps", "3.3 kilobits per second"),
        ("3.1 kbps", "3.1 kilobits per second"),
        ("1.7 kbps", "1.7 kilobits per second"),
        ("utils/bcast_file_tool", "bcast file tool"),
        ("mercury-ui", "Mercury U I"),
        ("mercury -Q", "mercury dash Q"),
        ("mercury -G", "mercury dash G"),
        ("mercury -l", "mercury dash L"),
        ("mercury -v -d -L session.log -J", "mercury dash v, dash d, dash L session dot log, dash J"),
        ("mercury -x hl2 -i auto -F 7074000", "mercury dash x H L 2, dash i auto, dash F 7074000"),
        (" -m 0", " dash m zero"),
        (" -F ", " dash F "),
        ("call_mfsk500 = false", "call M F S K 500 equals false"),
        ("Noise_KK", "Noise K K"),
        ("rx_notch", "R X notch"),
        ("rx_chanest", "R X chan-est"),
        ("rx_cp_recycle", "R X C P recycle"),
        ("rx_profile_track", "R X profile track"),
        ("mfsk_tx_only = true", "M F S K T X only equals true"),
        ("max_keydown_s = 16", "max keydown seconds equals 16"),
        ("busy_detect", "busy detect"),
        ("log_utc = true", "log U T C equals true"),
        ("GF(256)", "G F 256"),
        ("ITU-R F.1487", "I T U R F 1487"),
        ("TLA+", "T L A plus"),
        ("TLAPS", "T L A P S"),
        ("BPQ32 / LinBPQ", "B P Q 32 and Lin B P Q"),
        ("BPQ32", "B P Q 32"),
        ("JNOS 2.0", "J-NOS 2.0"),
        ("vARIM", "V-ARIM"),
        ("QDX", "Q D X"),
        ("AIOC", "A I O C"),
        ("CM108", "C M 108"),
        ("GPIO 3", "G P I O 3"),
        ("IC-7300", "I C 7300"),
        ("FT-710", "F T 710"),
        ("PTT", "P T T"),
        ("SSB", "S S B"),
        ("TCP", "T C P"),
        ("UDP", "U D P"),
        ("SNR", "S N R"),
        ("OFDM", "O F D M"),
        ("MFSK500", "M F S K 500"),
        ("MFSK2K", "M F S K 2 K"),
        ("MFSK", "M F S K"),
        ("PSK3", "P S K 3"),
        ("PSKC", "P S K C"),
        ("QAM16C2W", "QAM 16 C 2 W"),
        ("QAM16N2", "QAM 16 N 2"),
        ("QAM16C2", "QAM 16 C 2"),
        ("ARQ", "A R Q"),
        ("MTU", "M T U"),
        ("OTI", "O T I"),
        ("PWA", "P W A"),
        ("CRC-16", "C R C 16"),
        ("CRC-32", "C R C 32"),
        ("API", "A P I"),
        ("rnsd", "R N S D"),
        (" & ", " and "),
        (" + ", " plus "),
    ]
    for old, new in replacements:
        text = text.replace(old, new)

    # Collapse extra spaces
    text = re.sub(r"\s+", " ", text).strip()
    return text


def probe_duration(path: str) -> float:
    out = subprocess.check_output(
        [
            "ffprobe",
            "-v", "error",
            "-show_entries", "format=duration",
            "-of", "default=noprint_wrappers=1:nokey=1",
            path,
        ],
        text=True,
    ).strip()
    return float(out)


def encode_to_opus(src_path: str, dst_path: str) -> None:
    """Transcode an audio clip to 16 kbps mono Opus."""
    subprocess.run(
        [
            "ffmpeg", "-y", "-v", "error",
            "-i", src_path,
            "-ac", "1",
            "-c:a", "libopus",
            "-b:a", OPUS_BITRATE,
            "-vbr", "on",
            "-compression_level", "10",
            "-application", "voip",
            dst_path,
        ],
        check=True,
    )


def call_openrouter_tts(api_key: str, model: str, voice: str, text: str, out_path: str) -> float:
    """Invoke OpenRouter /api/v1/audio/speech (WAV) and save 16 kbps mono Opus to out_path."""
    payload = json.dumps({
        "model": model,
        "input": text,
        "voice": voice,
        "response_format": "wav",
    }).encode("utf-8")

    headers = {
        "Authorization": f"Bearer {api_key}",
        "Content-Type": "application/json",
        "HTTP-Referer": "https://github.com/Rhizomatica/mercury",
        "X-Title": "Mercury HF Modem Visual Tutorials",
    }

    last_err = None
    for attempt in range(1, 5):
        req = urllib.request.Request(
            "https://openrouter.ai/api/v1/audio/speech",
            data=payload,
            headers=headers,
            method="POST",
        )
        try:
            with urllib.request.urlopen(req, timeout=90) as resp:
                data = resp.read()
                ctype = resp.headers.get("Content-Type", "")
                if len(data) < 500 or "json" in ctype.lower():
                    raise RuntimeError(f"Unexpected response ({ctype}, {len(data)} B): {data[:300]!r}")
                tmp_wav = out_path + ".tmp.wav"
                tmp_opus = out_path + ".tmp.opus"
                try:
                    with open(tmp_wav, "wb") as f:
                        f.write(data)
                    encode_to_opus(tmp_wav, tmp_opus)
                    os.replace(tmp_opus, out_path)
                finally:
                    for tmp in (tmp_wav, tmp_opus):
                        if os.path.exists(tmp):
                            os.remove(tmp)
                return probe_duration(out_path)
        except urllib.error.HTTPError as e:
            body = e.read().decode("utf-8", errors="replace")[:400]
            last_err = f"HTTP {e.code}: {body}"
            if e.code in (429, 500, 502, 503, 504):
                time.sleep(2.0 * attempt)
                continue
            raise RuntimeError(last_err) from e
        except Exception as e:
            last_err = str(e)
            time.sleep(2.0 * attempt)

    raise RuntimeError(f"TTS failed after retries: {last_err}")


def stitch_episode_audio(slug: str, cue_clips: list[tuple[str, float]], out_opus: str) -> float:
    """Concatenate per-cue Opus clips with exact silence pads into one 16 kbps mono Opus track."""
    filter_parts = []
    cmd = ["ffmpeg", "-y", "-v", "error"]
    for path, _pad in cue_clips:
        cmd.extend(["-i", path])

    concat_inputs = []
    for i, (_path, pad) in enumerate(cue_clips):
        # Resample to uniform 48000 Hz mono & append exact silence pad
        filter_parts.append(
            f"[{i}:a]aresample=48000,aformat=channel_layouts=mono,apad=pad_dur={pad:.4f}[a{i}]"
        )
        concat_inputs.append(f"[a{i}]")

    filter_complex = ";".join(filter_parts) + f";{''.join(concat_inputs)}concat=n={len(cue_clips)}:v=0:a=1[out]"
    cmd.extend([
        "-filter_complex", filter_complex,
        "-map", "[out]",
        "-c:a", "libopus",
        "-b:a", OPUS_BITRATE,
        "-vbr", "on",
        "-compression_level", "10",
        "-application", "voip",
        out_opus,
    ])
    subprocess.run(cmd, check=True)
    return probe_duration(out_opus)


def process_episode(
    json_path: str,
    api_key: str,
    model: str,
    voice: str,
    force: bool = False,
    max_cues: int | None = None,
    workers: int = 3,
) -> tuple[str, int, float]:
    with open(json_path, "r", encoding="utf-8") as f:
        data = json.load(f)

    slug = data["slug"]
    cues = data["cues"]
    if max_cues is not None:
        cues = cues[:max_cues]

    ep_audio_dir = os.path.join(AUDIO_DIR, slug)
    os.makedirs(ep_audio_dir, exist_ok=True)

    # Generate (or load cached) Opus clip for each cue in parallel
    results: dict[int, tuple[str, float, str]] = {}

    def work(idx: int, cue: dict) -> tuple[int, str, float, str, bool]:
        clip_path = os.path.join(ep_audio_dir, f"cue-{idx + 1:02d}.opus")
        spoken = clean_for_speech(cue["text"])
        prev_spoken = cue.get("spokenText", "")
        text_changed = bool(prev_spoken) and (prev_spoken != spoken)
        if not force and not text_changed and os.path.exists(clip_path) and os.path.getsize(clip_path) > 500:
            dur = probe_duration(clip_path)
            return idx, clip_path, dur, spoken, False
        dur = call_openrouter_tts(api_key, model, voice, spoken, clip_path)
        return idx, clip_path, dur, spoken, True

    any_regenerated = force
    with ThreadPoolExecutor(max_workers=workers) as ex:
        futs = [ex.submit(work, i, c) for i, c in enumerate(cues)]
        for fut in as_completed(futs):
            idx, clip_path, dur, spoken, regen = fut.result()
            results[idx] = (clip_path, dur, spoken)
            if regen:
                any_regenerated = True
                print(f"  [{slug}] REGEN cue {idx + 1:02d}/{len(cues):02d}: {dur:.2f}s | {spoken[:64]}")

    if max_cues is not None:
        return slug, len(cues), sum(v[1] for v in results.values())

    master_opus = os.path.join(AUDIO_DIR, f"{slug}.opus")
    if not any_regenerated and os.path.exists(master_opus):
        master_dur = probe_duration(master_opus)
        print(f"[SKIP] {slug}: unchanged ({master_dur:.2f}s)")
        return slug, len(data["cues"]), master_dur

    # Compute exact pads & update cue timings so slide durations match the narration!
    cue_clips: list[tuple[str, float]] = []
    for i, cue in enumerate(data["cues"]):
        clip_path, audio_dur, spoken = results[i]
        is_last = (i == len(data["cues"]) - 1)
        next_scene_diff = (not is_last) and (data["cues"][i + 1]["scene"] != cue["scene"])
        pad = END_PAD if is_last else (SCENE_CHANGE_PAD if next_scene_diff else INTRA_SCENE_PAD)
        cue["audioDur"] = round(audio_dur, 3)
        cue["padAfter"] = round(pad, 3)
        cue["dur"] = round(audio_dur + pad, 3)
        cue["spokenText"] = spoken
        cue_clips.append((clip_path, pad))

    master_dur = stitch_episode_audio(slug, cue_clips, master_opus)

    # Record episode-level audio metadata
    data["audio"] = f"../audio/{slug}.opus"
    data["ttsModel"] = model
    data["ttsVoice"] = voice
    data["totalAudioDur"] = round(master_dur, 3)

    # Adjust final cue dur slightly if Opus frame rounding shifted total by a few ms
    sum_cues = sum(c["dur"] for c in data["cues"])
    drift = round(master_dur - sum_cues, 3)
    if abs(drift) < 1.0:
        data["cues"][-1]["dur"] = round(data["cues"][-1]["dur"] + drift, 3)

    with open(json_path, "w", encoding="utf-8") as f:
        json.dump(data, f, indent=2, ensure_ascii=False)
        f.write("\n")

    print(f"[DONE] {slug}: {len(data['cues'])} cues stitched -> {master_opus} ({master_dur:.2f}s)")
    return slug, len(data["cues"]), master_dur


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate Sulafat TTS narration via OpenRouter")
    parser.add_argument("--model", default="google/gemini-3.8-flash-tts")
    parser.add_argument("--voice", default="Sulafat")
    parser.add_argument("--episode", default=None, help="Prefix filter, e.g. ep01")
    parser.add_argument("--max-cues", type=int, default=None, help="Limit cues (for smoke testing)")
    parser.add_argument("--workers", type=int, default=4)
    parser.add_argument("--force", action="store_true")
    args = parser.parse_args()

    api_key = os.environ.get("OPENROUTER_API_KEY", "").strip()
    if not api_key:
        print("ERROR: OPENROUTER_API_KEY is not set in the environment.", file=sys.stderr)
        return 1

    os.makedirs(AUDIO_DIR, exist_ok=True)
    files = sorted(glob.glob(os.path.join(SCRIPTS_DIR, "ep*.json")))
    if args.episode:
        files = [f for f in files if os.path.basename(f).startswith(args.episode)]
    if not files:
        print("No matching episode JSON files found.", file=sys.stderr)
        return 1

    total_sec = 0.0
    total_cues = 0
    for jf in files:
        _, cnt, dur = process_episode(
            jf, api_key, args.model, args.voice,
            force=args.force, max_cues=args.max_cues, workers=args.workers,
        )
        total_cues += cnt
        total_sec += dur

    print(f"\nALL DONE: {len(files)} episode(s), {total_cues} cues, {total_sec/60:.2f} min total narration.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

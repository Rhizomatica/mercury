#!/usr/bin/env python3
"""Compile Mercury visual tutorial storyboard JSON files into YouTube-ready .vtt and .srt subtitles.

Usage:
    python3 docs/visual-tutorial/scripts/generate_subtitles.py

Reads every `ep*.json` in `docs/visual-tutorial/scripts/`, checks subtitle pacing
for global readability (target <= 18 chars/sec), and writes matching `.vtt`
and `.srt` files next to each JSON file.
"""

import glob
import json
import os
import re
import sys

TAG_RE = re.compile(r"<[^>]+>")


def fmt_srt(sec: float) -> str:
    ms = int(round(sec * 1000))
    h, ms = divmod(ms, 3_600_000)
    m, ms = divmod(ms, 60_000)
    s, ms = divmod(ms, 1000)
    return f"{h:02d}:{m:02d}:{s:02d},{ms:03d}"


def fmt_vtt(sec: float) -> str:
    return fmt_srt(sec).replace(",", ".")


def compile_file(json_path: str) -> tuple[int, float, list[str]]:
    with open(json_path, "r", encoding="utf-8") as f:
        data = json.load(f)

    cues = data.get("cues", [])
    base = os.path.splitext(json_path)[0]
    srt_lines = []
    vtt_lines = ["WEBVTT", ""]
    warnings = []
    t = 0.0

    for idx, cue in enumerate(cues, start=1):
        dur = float(cue["dur"])
        text = TAG_RE.sub("", cue["text"]).strip()
        start = t
        end = t + dur
        t = end

        cps = len(text) / dur if dur > 0 else 999.0
        if cps > 21.0:
            warnings.append(f"  Cue {idx} fast reading speed ({cps:.1f} cps): {text[:55]}...")

        srt_lines.extend([str(idx), f"{fmt_srt(start)} --> {fmt_srt(end)}", text, ""])
        vtt_lines.extend([str(idx), f"{fmt_vtt(start)} --> {fmt_vtt(end)}", text, ""])

    with open(f"{base}.srt", "w", encoding="utf-8") as f:
        f.write("\n".join(srt_lines))
    with open(f"{base}.vtt", "w", encoding="utf-8") as f:
        f.write("\n".join(vtt_lines))

    return len(cues), t, warnings


def main() -> int:
    script_dir = os.path.dirname(os.path.abspath(__file__))
    files = sorted(glob.glob(os.path.join(script_dir, "ep*.json")))
    if not files:
        print("No episode JSON files found.", file=sys.stderr)
        return 1

    total_cues = 0
    total_sec = 0.0
    for path in files:
        count, dur, warns = compile_file(path)
        total_cues += count
        total_sec += dur
        name = os.path.basename(path)
        print(f"[OK] {name}: {count} cues, {dur:.1f}s -> .srt & .vtt generated")
        for w in warns:
            print(w)

    print(f"\nTotal: {len(files)} episodes, {total_cues} subtitle cues, {total_sec/60:.1f} minutes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

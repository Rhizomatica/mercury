#!/usr/bin/env python3
"""Validate all Mercury visual tutorial HTML+SVG episodes and sync scripts/*.json into them.

Checks performed:
1. Syncs `scripts/ep*.json` (including voice-measured durations & audio paths) into
   `window.EPISODE_DATA` inside each `episodes/ep*.html` when `--sync` is passed.
2. Verifies every scene ID and `reveal` key in `scripts/ep*.json` exists inside
   the matching SVG scene in `episodes/ep*.html`.
3. Verifies every relative `href` and `src` link resolves to an existing local file.
4. When `audio` is present in `scripts/ep*.json`, verifies the stitched Opus audio exists
   and its `ffprobe` duration matches `sum(cues.dur)` within 0.25 s.
5. Also updates runtime labels in `index.html` when `--sync` is passed.
"""

import glob
import json
import math
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TAG_RE = re.compile(r"<[^>]+>")
LINK_RE = re.compile(r'(?:href|src)="([^"]+)"')
EPDATA_RE = re.compile(r"window\.EPISODE_DATA\s*=\s*(\{.*?\});?\s*</script>", re.DOTALL)


def probe_duration(path: str) -> float:
    out = subprocess.check_output(
        [
            "ffprobe", "-v", "error",
            "-show_entries", "format=duration",
            "-of", "default=noprint_wrappers=1:nokey=1",
            path,
        ],
        text=True,
    ).strip()
    return float(out)


def fmt_mmss(sec: float) -> str:
    s = int(round(sec))
    return f"{s // 60}:{s % 60:02d}"


def check_links() -> list[str]:
    errors = []
    html_files = (
        [os.path.join(ROOT, "index.html")]
        + sorted(glob.glob(os.path.join(ROOT, "mindmap", "*.html")))
        + sorted(glob.glob(os.path.join(ROOT, "episodes", "*.html")))
    )
    for path in html_files:
        base_dir = os.path.dirname(path)
        with open(path, "r", encoding="utf-8") as f:
            html = f.read()
        for m in LINK_RE.finditer(html):
            target = m.group(1)
            if target.startswith(("http://", "https://", "#", "mailto:")):
                continue
            target_clean = target.split("?")[0].split("#")[0]
            resolved = os.path.normpath(os.path.join(base_dir, target_clean))
            if not os.path.exists(resolved):
                errors.append(f"Broken link in {os.path.relpath(path, ROOT)}: {target}")
    return errors


def sync_and_validate(do_sync: bool = False, auto_pace: bool = False) -> int:
    errors = check_links()
    json_files = sorted(glob.glob(os.path.join(ROOT, "scripts", "ep*.json")))
    index_durations: dict[int, str] = {}

    for jpath in json_files:
        with open(jpath, "r", encoding="utf-8") as f:
            data = json.load(f)

        slug = data["slug"]
        hpath = os.path.join(ROOT, "episodes", f"{slug}.html")
        if not os.path.exists(hpath):
            errors.append(f"Missing HTML episode for {slug}")
            continue

        json_changed = False
        has_audio = bool(data.get("audio"))
        for idx, cue in enumerate(data["cues"], start=1):
            clean = TAG_RE.sub("", cue["text"]).strip()
            dur = float(cue["dur"])
            cps = len(clean) / dur
            if auto_pace and not has_audio and cps > 18.5:
                new_dur = round(math.ceil((len(clean) / 18.0) * 10) / 10.0, 1)
                cue["dur"] = new_dur
                json_changed = True

        if json_changed:
            with open(jpath, "w", encoding="utf-8") as f:
                json.dump(data, f, indent=2, ensure_ascii=False)
                f.write("\n")

        with open(hpath, "r", encoding="utf-8") as f:
            html = f.read()

        if do_sync or json_changed:
            # Strip spokenText from inline HTML payload to keep HTML lean while keeping all timing & audio fields
            inline_data = dict(data)
            inline_data["cues"] = [
                {k: v for k, v in c.items() if k != "spokenText"}
                for c in data["cues"]
            ]
            replacement = f"window.EPISODE_DATA = {json.dumps(inline_data, indent=2, ensure_ascii=False)};\n</script>"
            new_html, count = EPDATA_RE.subn(lambda _: replacement, html, count=1)
            if count != 1:
                errors.append(f"Could not sync EPISODE_DATA in {slug}.html")
            else:
                html = new_html
                with open(hpath, "w", encoding="utf-8") as f:
                    f.write(html)

        # Verify every scene & reveal target exists in HTML
        for sc in data["scenes"]:
            sid = sc["id"]
            if f'data-scene="{sid}"' not in html:
                errors.append(f"{slug}.html missing scene div data-scene='{sid}'")

        for idx, cue in enumerate(data["cues"], start=1):
            rev = cue.get("reveal")
            if not rev:
                continue
            revs = rev if isinstance(rev, list) else [rev]
            for r in revs:
                if f'data-reveal="{r}"' not in html:
                    errors.append(f"{slug}.html cue {idx} missing data-reveal='{r}'")

        if 'viewBox="0 0 1280 720"' not in html:
            errors.append(f"{slug}.html missing 1280x720 SVG viewBox")

        # Verify audio file and timing alignment if audio is attached
        total_cue_dur = sum(float(c["dur"]) for c in data["cues"])
        index_durations[int(data["episodeNum"])] = fmt_mmss(total_cue_dur)
        if has_audio:
            audio_abs = os.path.normpath(os.path.join(ROOT, "episodes", data["audio"]))
            if not os.path.exists(audio_abs):
                errors.append(f"{slug}: missing audio file {audio_abs}")
            else:
                real_dur = probe_duration(audio_abs)
                if abs(real_dur - total_cue_dur) > 0.25:
                    errors.append(
                        f"{slug}: audio duration ({real_dur:.2f}s) != sum(cues.dur) ({total_cue_dur:.2f}s)"
                    )

    # Update durations in index.html if syncing
    if do_sync and index_durations:
        idx_path = os.path.join(ROOT, "index.html")
        with open(idx_path, "r", encoding="utf-8") as f:
            idx_html = f.read()
        for ep_num, mmss in index_durations.items():
            idx_html = re.sub(
                rf'(<span class="ep-num">EP {ep_num:02d} · )[0-9]+:[0-9]{{2}}(</span>)',
                rf'\g<1>{mmss}\g<2>',
                idx_html,
            )
        with open(idx_path, "w", encoding="utf-8") as f:
            f.write(idx_html)

    if errors:
        print("VALIDATION FAILED:")
        for e in errors:
            print("  -", e)
        return 1

    print(f"[PASS] All {len(json_files)} episodes, scenes, reveals, links, and audio timings validated cleanly!")
    return 0


if __name__ == "__main__":
    raise SystemExit(
        sync_and_validate(
            do_sync="--sync" in sys.argv,
            auto_pace="--auto-pace" in sys.argv,
        )
    )

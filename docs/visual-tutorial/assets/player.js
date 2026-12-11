/* Mercury Visual Tutorial — Reusable Animated Timeline, Voice & Subtitle Player
 * Supports:
 * - Voice-locked playback: when EPISODE_DATA.audio is present, HTMLAudioElement.currentTime
 *   is the master clock so slides, SVG reveals, and subtitles stay 100% locked to narration.
 * - Graceful fallback to requestAnimationFrame clock when audio is unavailable or blocked.
 * - YouTube-ready subtitles (with instant .VTT and .SRT export)
 * - Clean 16:9 Recording Mode (press R, or ?record=1&autoplay=1 for OBS / Playwright)
 * - Keyboard controls: Space (Play/Pause), Left/Right (Prev/Next Cue),
 *   M (Mute/Unmute), C (Subtitles), R (Record Mode), F (Fullscreen), [ / ] (Speed)
 */
(function () {
  "use strict";

  const data = window.EPISODE_DATA;
  if (!data || !Array.isArray(data.cues) || data.cues.length === 0) return;

  // Compute cumulative timestamps from voice-synced cue durations
  let cursor = 0;
  const cues = data.cues.map((c, idx) => {
    const start = cursor;
    const dur = c.dur || 5.0;
    cursor += dur;
    return {
      idx,
      start,
      end: cursor,
      dur,
      scene: c.scene,
      reveal: c.reveal || null,
      text: c.text
    };
  });
  const totalDur = cursor;

  // Build scene start lookup
  const sceneStarts = {};
  cues.forEach(c => {
    if (sceneStarts[c.scene] === undefined) sceneStarts[c.scene] = c.start;
  });

  // DOM elements
  const stage = document.getElementById("stage");
  const subtitleWrap = document.getElementById("subtitleWrap");
  const subtitleBox = document.getElementById("subtitleBox");
  const sceneTag = document.getElementById("stageSceneTag");
  const progressFill = document.getElementById("stageProgressFill");
  const scrubber = document.getElementById("scrubber");
  const timeReadout = document.getElementById("timeReadout");
  const playBtn = document.getElementById("playBtn");
  const speedBtn = document.getElementById("speedBtn");
  const subBtn = document.getElementById("subBtn");
  const recBtn = document.getElementById("recBtn");
  const fsBtn = document.getElementById("fsBtn");
  const dlSrtBtn = document.getElementById("dlSrtBtn");
  const dlVttBtn = document.getElementById("dlVttBtn");
  const scenePips = document.getElementById("scenePips");
  const recToast = document.getElementById("recToast");
  const controlsBar = document.querySelector(".controls-bar");

  // Audio narration setup (if episode has a generated voice track)
  let audio = null;
  let audioReady = false;
  let audioPlaying = false;
  let muteBtn = null;

  if (data.audio) {
    audio = new Audio(data.audio);
    audio.preload = "auto";
    audio.addEventListener("loadedmetadata", () => {
      audioReady = true;
    });
    audio.addEventListener("ended", () => {
      audioPlaying = false;
      renderAt(totalDur);
      setPlaying(false);
    });
    audio.addEventListener("error", () => {
      audioReady = false;
      audioPlaying = false;
    });

    if (controlsBar && subBtn) {
      muteBtn = document.createElement("button");
      muteBtn.className = "nav-btn";
      muteBtn.id = "muteBtn";
      muteBtn.title = "Mute / Unmute Sulafat voice narration (M)";
      muteBtn.textContent = "🔊 Voice";
      controlsBar.insertBefore(muteBtn, subBtn);
    }
  }

  const sceneEls = {};
  document.querySelectorAll(".scene[data-scene]").forEach(el => {
    sceneEls[el.dataset.scene] = el;
  });

  // Build chapter pips
  if (scenePips && Array.isArray(data.scenes)) {
    scenePips.innerHTML = "";
    data.scenes.forEach((sc, i) => {
      const btn = document.createElement("button");
      btn.className = "scene-pip";
      btn.textContent = `${i + 1}. ${sc.label}`;
      btn.dataset.scene = sc.id;
      btn.addEventListener("click", () => {
        if (sceneStarts[sc.id] !== undefined) seek(sceneStarts[sc.id] + 0.01);
      });
      scenePips.appendChild(btn);
    });
  }

  let currentTime = 0;
  let playing = false;
  let speedIdx = 1;
  const speeds = [0.75, 1.0, 1.25, 1.5];
  let lastFrameTs = null;
  let activeCueIdx = -1;
  let subsVisible = true;
  let toastTimer = null;

  function fmtClock(sec) {
    const s = Math.max(0, Math.floor(sec));
    const m = Math.floor(s / 60);
    const r = s % 60;
    return `${String(m).padStart(2, "0")}:${String(r).padStart(2, "0")}`;
  }

  function fmtSrtTime(sec) {
    const ms = Math.round(sec * 1000);
    const h = Math.floor(ms / 3600000);
    const m = Math.floor((ms % 3600000) / 60000);
    const s = Math.floor((ms % 60000) / 1000);
    const f = ms % 1000;
    return `${String(h).padStart(2, "0")}:${String(m).padStart(2, "0")}:${String(s).padStart(2, "0")},${String(f).padStart(3, "0")}`;
  }

  function fmtVttTime(sec) {
    return fmtSrtTime(sec).replace(",", ".");
  }

  function stripHtml(html) {
    return html.replace(/<[^>]+>/g, "");
  }

  function showToast(msg) {
    if (!recToast) return;
    recToast.textContent = msg;
    recToast.classList.add("show");
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => recToast.classList.remove("show"), 2800);
  }

  function findCue(t) {
    for (let i = 0; i < cues.length; i++) {
      if (t < cues[i].end) return i;
    }
    return cues.length - 1;
  }

  function renderAt(t) {
    currentTime = Math.max(0, Math.min(totalDur, t));
    const pct = totalDur > 0 ? (currentTime / totalDur) * 100 : 0;
    if (progressFill) progressFill.style.width = `${pct.toFixed(2)}%`;
    if (scrubber) scrubber.value = String(Math.round(pct * 10));
    if (timeReadout) timeReadout.textContent = `${fmtClock(currentTime)} / ${fmtClock(totalDur)}`;

    const cIdx = findCue(currentTime);
    if (cIdx !== activeCueIdx) {
      activeCueIdx = cIdx;
      const cue = cues[cIdx];

      // Activate matching SVG scene
      Object.entries(sceneEls).forEach(([id, el]) => {
        el.classList.toggle("active", id === cue.scene);
      });

      // Update scene tag & pips
      const sceneMeta = (data.scenes || []).find(s => s.id === cue.scene);
      if (sceneTag && sceneMeta) {
        sceneTag.textContent = `${sceneMeta.label}`;
      }
      if (scenePips) {
        scenePips.querySelectorAll(".scene-pip").forEach(pip => {
          pip.classList.toggle("active", pip.dataset.scene === cue.scene);
        });
      }

      // Apply cumulative reveal & current spotlight inside the active scene
      const activeSceneEl = sceneEls[cue.scene];
      if (activeSceneEl) {
        const revealedIds = new Set();
        for (let i = 0; i <= cIdx; i++) {
          if (cues[i].scene === cue.scene && cues[i].reveal) {
            const list = Array.isArray(cues[i].reveal) ? cues[i].reveal : [cues[i].reveal];
            list.forEach(r => revealedIds.add(r));
          }
        }
        const currentSpot = new Set(
          cue.reveal ? (Array.isArray(cue.reveal) ? cue.reveal : [cue.reveal]) : []
        );
        activeSceneEl.querySelectorAll("[data-reveal]").forEach(el => {
          const key = el.dataset.reveal;
          el.classList.toggle("revealed", revealedIds.has(key));
          el.classList.toggle("spotlight", currentSpot.has(key));
        });
      }

      // Render subtitle
      if (subtitleBox) {
        subtitleBox.innerHTML = cue.text;
      }
    }
  }

  function seek(t) {
    const clamped = Math.max(0, Math.min(totalDur, t));
    if (audio) {
      try {
        audio.currentTime = Math.min(clamped, isFinite(audio.duration) ? audio.duration : clamped);
      } catch (_) {}
    }
    renderAt(clamped);
  }

  function setSpeed(idx) {
    speedIdx = idx;
    const rate = speeds[speedIdx];
    if (speedBtn) speedBtn.textContent = `${rate}×`;
    if (audio) audio.playbackRate = rate;
  }

  function toggleMute() {
    if (!audio) return;
    audio.muted = !audio.muted;
    if (muteBtn) muteBtn.textContent = audio.muted ? "🔇 Muted" : "🔊 Voice";
  }

  function setPlaying(state) {
    playing = state;
    if (stage) stage.classList.toggle("paused", !playing);
    if (playBtn) playBtn.textContent = playing ? "⏸ Pause" : "▶ Play";

    if (playing) {
      if (currentTime >= totalDur - 0.05) seek(0);
      if (audio) {
        audio.playbackRate = speeds[speedIdx];
        try {
          if (Math.abs(audio.currentTime - currentTime) > 0.15) {
            audio.currentTime = currentTime;
          }
        } catch (_) {}
        const p = audio.play();
        if (p && typeof p.then === "function") {
          p.then(() => {
            audioPlaying = true;
          }).catch(() => {
            audioPlaying = false;
            showToast("Browser blocked autoplay audio — press Play or click to hear Sulafat voice");
          });
        } else {
          audioPlaying = true;
        }
      }
      lastFrameTs = performance.now();
      requestAnimationFrame(tick);
    } else {
      if (audio) {
        audio.pause();
        audioPlaying = false;
      }
      lastFrameTs = null;
    }
  }

  function tick(ts) {
    if (!playing) return;
    if (audio && audioPlaying && !audio.paused && !audio.ended) {
      // Lock visual timeline & subtitles directly to the Sulafat narration track
      renderAt(audio.currentTime);
    } else if (lastFrameTs !== null) {
      const dt = ((ts - lastFrameTs) / 1000) * speeds[speedIdx];
      renderAt(currentTime + dt);
      if (currentTime >= totalDur) {
        setPlaying(false);
        return;
      }
    }
    lastFrameTs = ts;
    requestAnimationFrame(tick);
  }

  function toggleRecordMode() {
    document.body.classList.toggle("record-mode");
    const on = document.body.classList.contains("record-mode");
    showToast(on ? "Clean Recording Mode ON — Press R to exit, Space to Play/Pause" : "Controls restored");
  }

  function toggleSubs() {
    subsVisible = !subsVisible;
    if (subtitleWrap) subtitleWrap.classList.toggle("hidden", !subsVisible);
    if (subBtn) subBtn.textContent = subsVisible ? "CC: ON" : "CC: OFF";
  }

  function exportSubtitles(ext) {
    let out = ext === "vtt" ? "WEBVTT\n\n" : "";
    cues.forEach((c, i) => {
      const clean = stripHtml(c.text);
      if (ext === "vtt") {
        out += `${i + 1}\n${fmtVttTime(c.start)} --> ${fmtVttTime(c.end)}\n${clean}\n\n`;
      } else {
        out += `${i + 1}\n${fmtSrtTime(c.start)} --> ${fmtSrtTime(c.end)}\n${clean}\n\n`;
      }
    });
    const blob = new Blob([out], { type: "text/plain;charset=utf-8" });
    const a = document.createElement("a");
    a.href = URL.createObjectURL(blob);
    a.download = `${data.slug || "mercury-episode"}.${ext}`;
    a.click();
    URL.revokeObjectURL(a.href);
  }

  // Bind UI buttons
  if (playBtn) playBtn.addEventListener("click", () => setPlaying(!playing));
  if (scrubber) {
    scrubber.max = "1000";
    scrubber.addEventListener("input", () => {
      seek((Number(scrubber.value) / 1000) * totalDur);
    });
  }
  if (speedBtn) speedBtn.addEventListener("click", () => setSpeed((speedIdx + 1) % speeds.length));
  if (muteBtn) muteBtn.addEventListener("click", toggleMute);
  if (subBtn) subBtn.addEventListener("click", toggleSubs);
  if (recBtn) recBtn.addEventListener("click", toggleRecordMode);
  if (fsBtn) {
    fsBtn.addEventListener("click", () => {
      if (!document.fullscreenElement) document.documentElement.requestFullscreen().catch(() => {});
      else document.exitFullscreen().catch(() => {});
    });
  }
  if (dlSrtBtn) dlSrtBtn.addEventListener("click", () => exportSubtitles("srt"));
  if (dlVttBtn) dlVttBtn.addEventListener("click", () => exportSubtitles("vtt"));

  // Keyboard shortcuts
  document.addEventListener("keydown", e => {
    if (e.target && (e.target.tagName === "INPUT" || e.target.tagName === "TEXTAREA")) return;
    if (e.code === "Space") { e.preventDefault(); setPlaying(!playing); }
    else if (e.code === "ArrowRight") {
      e.preventDefault();
      const next = Math.min(cues.length - 1, activeCueIdx + 1);
      seek(cues[next].start + 0.01);
    } else if (e.code === "ArrowLeft") {
      e.preventDefault();
      const prev = Math.max(0, activeCueIdx - 1);
      seek(cues[prev].start + 0.01);
    } else if (e.key === "r" || e.key === "R") { toggleRecordMode(); }
    else if (e.key === "c" || e.key === "C") { toggleSubs(); }
    else if (e.key === "m" || e.key === "M") { toggleMute(); }
    else if (e.key === "f" || e.key === "F") { if (fsBtn) fsBtn.click(); }
    else if (e.key === "]") { setSpeed(Math.min(speeds.length - 1, speedIdx + 1)); }
    else if (e.key === "[") { setSpeed(Math.max(0, speedIdx - 1)); }
  });

  // Support ?record=1&autoplay=1&subs=0&mute=1 for automated YouTube capture (OBS / Playwright)
  const params = new URLSearchParams(window.location.search);
  renderAt(0);
  if (params.get("subs") === "0") toggleSubs();
  if (params.get("mute") === "1") toggleMute();
  if (params.get("record") === "1") document.body.classList.add("record-mode");
  if (params.get("autoplay") === "1") {
    setPlaying(true);
  } else {
    if (stage) stage.classList.add("paused");
  }

  // Expose automation hook for headless video capture scripts
  window.MERCURY_PLAYER = {
    play: () => setPlaying(true),
    pause: () => setPlaying(false),
    seek,
    audio,
    totalDuration: totalDur,
    cues
  };
})();

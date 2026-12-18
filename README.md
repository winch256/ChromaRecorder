# VAAPI Recorder project

Standalone Geometry Dash recording mod for Linux/Wine/Bottles with a native AV1 VAAPI hardware-encoding helper.

**Status:** v0.11.0, protocol v11. The single-render capture plan is complete: opt-in single-render capture and preview-at-capture-rate are validated and remain default off (see `docs/SINGLE-RENDER-PLAN.md`). The 4K60 performance plan is closed: Tier 1 (1 MiB helper pipe, FIFO duplicate revert, queue/PBO defaults raised to 8/5) and Tier 2 (GPU BT.601 NV12 conversion + transport, verified at 60.37 dB plane PSNR vs swscale) are complete. In the original Step 2.6 gate configuration, Power Point captures 100% at 4K60; DEGAUSS captures 86.9% human-played / 94.1% bot+Hide-Preview with correct pacing — the residual bound there is that level's GPU load, not recorder transport (see the Step 2.6 result in the project history). Optional sparse tick-indexed CFR (Step 2.7) remains deferred. Audio-first AV1+FLAC recording works through Wine; deterministic in-game playtests cover the main matrix, with manual visual/audio feel checks still useful.

## Quick start

```sh
cd ~/gd-mod-workspace/vaapi-recorder

# One-time: build the local container image, then both artifacts
./container/build-all.sh

# Verify the host, sandbox, GPU, and Wine launch path
./container/preflight.sh

# Install into the Geometry-Dash bottle
./scripts/install.sh

# Launch GD (or use the Bottles GUI)
./scripts/launch-gd.sh
```

Use the small **REC** button at the top-left of a level's info screen to start playing and recording in one click. In a level, **Ctrl+Shift+R** resets to the beginning and starts recording; pressing it again stops and finalizes the video.

On a fresh install, recording works without editing any path settings. The `.geode` bundles the native helper (the only copy the mod uses), and the installer saves the detected wine prefix and output path as first-run fallbacks in `geode/config/wing.vaapi-recorder/install-defaults.json`. Path settings are Linux paths inside the Bottles sandbox; the mod also accepts `Z:\...` or `C:\...` paths and converts them for the helper.

## Current behavior

* **Capture/encoding:** Records the game's real framebuffer through an FBO, converts each frame to NV12 on the GPU, and reads it back through a 5-buffer PBO ring that issues `glReadPixels` asynchronously and copies the completed frame on the next tick. NV12+PBO is the only capture path; if that setup fails, recording start fails with an error instead of falling back. The optional **Single-Render Capture** path (opt-in, default off) renders the game layer once into the FBO, presents that same render to the screen, and reads it back for video, avoiding the second scene render; **Preview at Capture Rate** (only with Single-Render Capture) repeats the last rendered frame on non-capture display frames to match the capture FPS on high-refresh displays. The frames are encoded as AV1 with VAAPI (`av1_vaapi`) through a native helper launched by Wine `start /unix`, and the finalized MP4 is copied from `/dev/shm` to storage only after ffmpeg succeeds.
* **Audio:** Optional FMOD master-mix capture is on by default. PCM is tapped by a pass-through DSP into a lock-free ring, streamed on a dedicated socket with monotonic sample indices, and muxed as lossless 32-bit FLAC. Audio is the clock; video may duplicate frames when encoding falls behind, but PCM is not padded, resampled, or frame-paced.
* **Start/stop:** Level-menu **REC** arms recording, restart-and-record/stop keybind controls in-level recording, deaths/respawns discard the failed attempt and continue, exiting a level aborts the whole session, and output files never overwrite existing recordings (`_2`, `_3`, ...). Starting is asynchronous: the game thread only prepares capture and shows "Starting recording..." while a lifecycle worker launches the helper and completes the handshake. Starting again while a take is starting, recording, or finalizing is refused rather than overlapping.
* **Automatic stop:** By default the recorder waits for `endscreen-seconds`, then for GD's background music channel to stop. Disable **Wait for Music End** to stop as soon as the delay expires. The music wait has no timeout; the keybind is the manual escape hatch. Per-frame timing/visual settings are snapshotted at session start, so changes apply to the next recording.
* **Settings:** AV1 CQP (`-global_quality`, 1-51), async depth, B-frame depth, keyframe interval, optional tile layout, frame queue depth, force-TPS, hide-preview, single-render, preview-at-capture-rate, record-audio, and opt-in timing logs. NV12+PBO is the only readback path (GPU BT.601 conversion to NV12 before transfer). Output resolution always matches the game framebuffer.

## Known limitations

* **AMD VAAPI AV1 coded size:** This stack pads 1080p to a coded `1920x1082`. Nautilus and most video players report and display the coded size, including the padded rows.
* **Music-end mode tracks music, not effects:** The level-complete fanfare is an effect. If the level song is still playing, music-end mode captures the tail naturally; if the song already ended, auto-stop falls back to the end-screen delay.
* **FLAC in MP4:** ffmpeg/VLC handle it, but some older players may not.
* **Force TPS cost:** It uses fixed 240 Hz real-time substeps, so speed stays correct, but the PBO copy plus extra simulation can still reduce performance. At 4K keep it enabled — disabling it dropped capture to ~55% and desynced audio/video in testing. At lower resolutions, disable it or lower frame queue depth if needed.
* **Preview at capture rate:** This opt-in mode lowers game-layer preview smoothness to the capture FPS and adds up to about one capture frame of input latency (up to ~16.7 ms at 60 fps), and UI outside the level still updates at display rate. It repeats cleanly when the display refresh is a multiple of the capture FPS (120/240 Hz at 60 fps); 144 Hz at 60 fps judders because 144/60 is not an integer. Leave it off for normal play unless needed on a high-refresh display. **Hide Preview** is a visibility setting, not a performance lever, on the single-render path.
* **Paths:** Path settings are Linux paths inside the Bottles sandbox. `Z:\...` and `C:\...` paths are converted automatically, and helper/output paths may contain spaces and shell metacharacters; the mod passes them through a generated `Z:\tmp` bootstrap script rather than the `start /unix` command line. Very long paths are still limited by the sandbox filesystem.
* **Windows/Wine only:** The mod is a Geode Windows DLL; the helper is a native Linux ELF inside the Bottles sandbox.

## Layout

| Path | Purpose |
|---|---|
| `docs/DESIGN.md` | Design notes: goals, key decisions, status, risks |
| `docs/ARCHITECTURE.md` | Runtime process/data-flow design and failure handling |
| `docs/PROTOCOL.md` | Wire protocol layout, session flow, validation, and versioning |
| `docs/TESTING.md` | Verification checklist |
| `docs/PLAYTEST.md` | Deterministic in-game playtest automation using an embedded auto level |
| `docs/SINGLE-RENDER-PLAN.md` | Completed single-render capture plan: design, validation, and close-out decisions |
| `container/` | Podman scripts and local build image |
| `mod/` | Geode mod project (Win64, GD 2.2091, Geode 6.x) |
| `helper/` | Native Linux encoder helper project |
| `scripts/` | Install/launch helpers, protocol self-test, and in-game playtest runner |
| `shared/` | Shared wire protocol definitions |

## Build/install details

* Builds with `ghcr.io/geode-sdk/geode:windows` through Podman; no local compiler needed.
* Dependencies come from CPM; the Geode build image sets `CPM_SOURCE_CACHE=/cpm-cache`, and the persistent `mod/build-win/` directory keeps configured dependencies between builds.
* The helper is bundled in the `.geode` (staged from `helper/bin/` by `build-mod.sh`) and is the only copy the mod uses; `scripts/install.sh` installs only the `.geode`. It is launched by the Windows mod via Wine `start /unix`. It bundles libstdc++/libgcc but uses sandbox glibc — a fully static binary gets SIGSYS in this setup.
* Encoding runs inside the Bottles sandbox using its ffmpeg and `/dev/dri/renderD128`.
* Video IPC uses `ipc-port` (27183 by default); PCM uses the adjacent port (27184).
* `container/env.sh` centralizes bottle paths; update it if your bottle path differs.

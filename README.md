# VAAPI Recorder project

Standalone Geometry Dash recording mod for Linux/Wine/Bottles with a native AV1 VAAPI hardware-encoding helper.

**Status:** v1.0.0, protocol v13. First public release. v1.0.0 adds the Encoder Preset, Pre-Encode, and VBAQ controls (packed into ffmpeg `-compression_level`, defaulting to the AMD-recommended Balance/on/on combination), removes the Async Depth / B-frame Depth / Tile Layout settings, and adds FMOD pause-and-step audio lockstep for normal and slow recordings (`<= 1x`) plus opt-in Storage-backed temporary buffers. The visit-owned single-render capture pipeline is the only recording design. See `CHANGELOG.md` for the full history.

**Linux/Wine/Bottles only:** this mod runs Geometry Dash under Wine in a Linux Bottles prefix. Native Windows is not supported; the bundled helper is a native Linux ELF launched through Wine's `start /unix`.

## Installation (players)

1. Install [Geode](https://geode-sdk.org/) for Geometry Dash 2.2091 under Wine/Bottles.
2. Download `wing.vaapi-recorder.geode` from the latest GitHub release and place it in the game's `geode/mods` folder.
3. Record using the **REC** button on a level's info screen or **Ctrl+Shift+R** inside a level.

The `.geode` bundles the native helper; no path setup is needed. See **Requirements** below.

## Quick start (developers)

```sh
git clone https://github.com/winch256/vaapi-recorder.git
cd vaapi-recorder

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

* **Capture/encoding:** The active level is rendered once into an FBO; that same render is presented to the screen when preview is visible and converted to NV12 on the GPU for video. The NV12 planes are read back through a 5-buffer PBO ring that issues `glReadPixels` asynchronously and copies the completed frame on the next tick. The present pass, NV12 conversion, and PBO setup are required; if any fails, recording start fails with an error instead of falling back. **Preview at Capture Rate** optionally repeats the last rendered frame on non-capture display frames to match the capture FPS on high-refresh displays. The frames are encoded as AV1 with VAAPI (`av1_vaapi`) through a native helper launched by Wine `start /unix`. Temporary video, PCM, and mux files are buffered in `/dev/shm` by default, or in a hidden `.vaapi-recorder-tmp` folder in the output directory when **Temporary Buffer Location** is set to **Storage**; the finalized MP4 is published to the output path only after ffmpeg succeeds (a same-filesystem move in Storage mode).
* **Audio:** Optional FMOD master-mix capture is on by default. PCM is tapped by a pass-through DSP into a lock-free ring, streamed on a dedicated socket with monotonic sample indices, and muxed as lossless 32-bit FLAC. Audio is the clock; video may duplicate frames when encoding falls behind, but PCM is not padded, resampled, or frame-paced.
* **Start/stop:** Level-menu **REC** arms recording, restart-and-record/stop keybind controls in-level recording, deaths/respawns discard the failed attempt and continue, exiting a level aborts the whole session, and output files never overwrite existing recordings (`_2`, `_3`, ...). Starting is asynchronous: the game thread only prepares capture while a lifecycle worker launches the helper and completes the handshake. Starting again while a take is starting, recording, or finalizing is refused rather than overlapping.
* **Automatic stop:** By default the recorder waits for `endscreen-seconds`, then for GD's background music channel to stop. Disable **Wait for Music End** to stop as soon as the delay expires. The music wait has no timeout; the keybind is the manual escape hatch. Per-frame timing/visual settings are snapshotted at session start, so changes apply to the next recording.
* **Settings:** AV1 CQP (`-global_quality`, 1-51), encoder preset/pre-encode/VBAQ packed into `-compression_level`, keyframe interval, frame queue depth, force-TPS, preview-at-capture-rate, record-audio, temporary buffer location (RAM `/dev/shm` by default, or Storage using a hidden `.vaapi-recorder-tmp` folder in the output directory), and opt-in timing logs. Async depth, B-frame depth, and tile layout are not passed to ffmpeg, so ffmpeg uses its defaults. NV12+PBO is the only readback path (GPU BT.601 conversion to NV12 before transfer). Output resolution always matches the game framebuffer.

## Known limitations

* **AMD VAAPI AV1 coded size:** This stack pads 1080p to a coded `1920x1082`. Nautilus and most video players report and display the coded size, including the padded rows.
* **Laggy levels can extend the audio tail ([issue #4](https://github.com/winch256/vaapi-recorder/issues/4)):** because the game preview can fall behind the simulation when a level is heavily GPU-bound, level-end auto-stop can let audio run longer than the intended video length. Use the stop keybind as the manual escape hatch.
* **Music-end mode tracks music, not effects:** The level-complete fanfare is an effect. If the level song is still playing, music-end mode captures the tail naturally; if the song already ended, auto-stop falls back to the end-screen delay.
* **FLAC in MP4:** ffmpeg/VLC handle it, but some older players may not.
* **Fast speedhacks (`> 1x`):** Normal and slow recordings (`<= 1x`, including frame-pacing stalls) use FMOD pause-and-step lockstep so audio and video durations match. Fast speedhacks remain deferred because pausing FMOD cannot make it run faster than wall time; audio will be shorter than the simulation-time video there.
* **Force TPS cost:** It uses fixed 240 Hz real-time substeps, so speed stays correct, but the PBO copy plus extra simulation can still reduce performance. At 4K keep it enabled — disabling it dropped capture to ~55% and desynced audio/video in testing. At lower resolutions, disable it or lower frame queue depth if needed.
* **Preview at capture rate:** This opt-in mode lowers game-layer preview smoothness to the capture FPS and adds up to about one capture frame of input latency (up to ~16.7 ms at 60 fps), and UI outside the level still updates at display rate. It repeats cleanly when the display refresh is a multiple of the capture FPS (120/240 Hz at 60 fps); 144 Hz at 60 fps judders because 144/60 is not an integer. Leave it off for normal play unless needed on a high-refresh display.
* **Temporary buffer space:** RAM mode is limited by `/dev/shm` (and RAM). Storage mode removes that limit; while audio is muxed the encoded video, muxed MP4, and PCM coexist briefly, so allow roughly 2× the final video size plus ~23 MB/min for PCM. Publishing uses a same-filesystem move and needs no extra space. Files are private (`0600`) while temporary, and a startup sweep removes stale `vaapi-recorder-*` files older than 24 hours.
* **Paths:** Path settings are Linux paths inside the Bottles sandbox. `Z:\...` and `C:\...` paths are converted automatically, and helper/output paths may contain spaces and shell metacharacters; the mod passes them through a generated `Z:\tmp` bootstrap script rather than the `start /unix` command line. Very long paths are still limited by the sandbox filesystem.
* **Windows/Wine only:** The mod is a Geode Windows DLL; the helper is a native Linux ELF inside the Bottles sandbox. **Native Windows is not supported** and recording start fails with a clear notice outside Wine.

## Requirements

* Geometry Dash 2.2091 (Windows) under Wine in a Bottles prefix on Linux.
* A Linux VAAPI-capable AMD GPU with `/dev/dri/renderD128` accessible to Bottles.
* `ffmpeg` inside the Bottles sandbox with `av1_vaapi`.

## License

Eclipse Public License - v2.0. See `LICENSE.md`.

## Layout

| Path | Purpose |
|---|---|
| `CHANGELOG.md` | Release history and known limitations |
| `docs/DESIGN.md` | Design notes: goals, key decisions, status, risks |
| `docs/ARCHITECTURE.md` | Runtime process/data-flow design and failure handling |
| `docs/PROTOCOL.md` | Wire protocol layout, session flow, validation, and versioning |
| `docs/TESTING.md` | Verification checklist |
| `docs/PLAYTEST.md` | Deterministic in-game playtest automation using an embedded auto level |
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
* Native Windows is rejected at recording start with a notice instead of attempting to launch the bundled Linux helper.

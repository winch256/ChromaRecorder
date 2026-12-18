# Testing Checklist

Run these after each build, and again after changing protocol, capture, or encoder settings. Current coverage includes the protocol v11/session-hardening work (explicit FINAL counts, NV12-only transport), the frame queue, `/dev/shm` buffering, PBO readback, audio-first FMOD/FLAC capture, portable path conversion, bundled-helper packaging, and per-level/recorder state ownership.

For the automated version of the in-game checks using an embedded auto level, see `docs/PLAYTEST.md` and `scripts/playtest/run.sh`.

## 0. Build/test setup (host)

```sh
cd ~/gd-mod-workspace/vaapi-recorder
./container/build-image.sh
./container/build-all.sh
```

Expected:

* `mod/build-win/wing.vaapi-recorder.geode` exists.
* `helper/bin/vaapi-recorder-helper` is a native ELF with bundled C++ runtimes, owned by your user.

## 1. Preflight (host + Bottles sandbox)

```sh
./container/preflight.sh
```

Checks: Podman image, host/sandbox `av1_vaapi`, CQP `-global_quality` encode, Bottles paths, Wine `start /unix`, and bundled-helper staging state (`mod/resources/vaapi-recorder-helper`).

## 2. Helper protocol self-test

Launch the helper directly, then run the Python client:

```sh
source container/env.sh
OUT="$OUTPUT_DIR/protocol-test.mp4"
rm -f "$OUT"*
# The sandbox cannot see helper/bin, so stage a fresh copy into the bottle
# (the same staging run-helper-tests.sh does in Flatpak mode).
mkdir -p "$BOTTLE_PREFIX/drive_c/vaapi-recorder-helper-tests"
STAGED_HELPER="$BOTTLE_PREFIX/drive_c/vaapi-recorder-helper-tests/vaapi-recorder-helper"
install -m 0755 "$HELPER_BUILD" "$STAGED_HELPER"

flatpak run --command=sh "$BOTTLE_APP_ID" -c \
  "'$STAGED_HELPER' --port 27183 --audio-port 27184 --token 123456789 \
   --width 640 --height 360 --fps 60 --codec 2 --global-quality 20 \
   --async-depth 4 --b-depth 1 --gop 120 \
   --tiles 0x0 --tile-groups 1 --output '$OUT' \
   --ffmpeg /usr/bin/ffmpeg --device /dev/dri/renderD128" \
   >/tmp/opencode/helper-test.log 2>&1 &

python3 scripts/helper-selftest.py --port 27183 --audio-port 27184 --token 123456789 \
  --width 640 --height 360 --fps 60 --codec 2 --global-quality 20 \
  --async-depth 4 --b-depth 1 --gop 120 --tiles 0x0 --tile-groups 1 \
  --frames 120 --audio-rate 48000 --audio-channels 2 --output "$OUT"
```

Expected client output:

```
audio: 48000 Hz / 2 ch on port 27184
acknowledged output: .../protocol-test.mp4
final output: .../protocol-test.mp4
ok: True frames: 120 ffmpeg_exit: 0
```

Expected verification:

```sh
cat "$OUT.status.json"
ffprobe -v error -show_entries \
  stream=codec_name,codec_type,width,height,nb_frames,sample_rate,channels \
  -of default=nw=1 "$OUT"
```

`codec_name=av1`, `codec_type=video`, `640x360`, `nb_frames=120`, `duration=2.0`; also `codec_name=flac`, `codec_type=audio`, `sample_rate=48000`, `channels=2`, `duration=2.0`. The client generates a 440 Hz sine so audio is easy to identify. The client also verifies the ack path, the final status path over TCP, and that the final file exists on storage.

Additional protocol v11 cases, each with a fresh output path and helper process:

* `--audio-lead`: all PCM is sent before the first video frame. It must still succeed with 96,000 samples and no `gap` in the helper log; this proves audio is not paced by frame index.
* `--no-audio`: the helper must not open the PCM socket and the MP4 must have no audio stream.
* NV12 framing is the only transport (with and without audio): frame payloads are `w*h*3/2` bytes and the output is a valid AV1 MP4 (`nb_frames` matches, no audio stream for `--no-audio`). The scripted matrix also covers a 4K NV12 no-audio case.
* `--abort`: no MP4, `.status.json`, or `.ffmpeg.log` may be created, and the helper log must say `recording aborted`.
* Abort before the PCM client connects (e.g. video handshake followed immediately by `index=0xFFFFFFFD`): the helper must exit silently with `recording aborted before PCM client connected` and still leave no artifacts.
* `--reset-after 30 --reset-after 60`: only the final 60 frames/48,000 samples survive, with two `discarding attempt` lines.
* `--drop-without-final` (audio on and video-only): both sockets close without `FINAL`; the helper must publish nothing and leave no MP4/status/log artifact.
* `--kill-after N`: the client disappears mid-stream; no publish, no orphan, no `/dev/shm` leftovers.
* `--hung-client`: the client handshakes and then stops sending; the helper aborts within `--watchdog-seconds` and leaves no artifacts.
* `--final-count-mismatch frames|audio`: the helper rejects the `FINAL`, reports the mismatch, and publishes nothing.
* `--test-fail-restart --reset-after N`: simulates a helper-side encoder restart failure; the helper exits non-zero without `std::terminate` or a partial MP4.

Run the whole matrix, including the checks in section 3 that are scripted, with:

```sh
USE_FLATPAK=1 ./scripts/run-helper-tests.sh   # match the Bottles launch path
./scripts/run-helper-tests.sh                 # direct host run
```

Add `--debug-timing` to the helper to log the per-session timing line.

### Throughput baseline (prebuilt-frame sender)

`scripts/helper-selftest.py` builds each frame in Python and cannot measure
pipeline throughput at 4K. Use the prebuilt-frame sender instead; it launches a
real helper, sends one prebuilt NV12 frame repeatedly with the same
separate header/payload writes as the mod, and reports the helper's own
`receive=` rate:

```sh
./scripts/helper-throughput.py --flatpak                     # 4K, 240 frames
./scripts/helper-throughput.py --flatpak --width 1920 --height 1080
./scripts/helper-throughput.py --pattern zero                # host ffmpeg
```

Expected on the baseline machine: `ok=True`, 4K receive ~45–48 fps after the
Step 1.1 pipe enlargement (Step 1.4 median 46.45 fps, inside the expected
45–55 fps range; the pre-1.1 baseline was ~39–41 fps, see `docs/archive/BASELINE.md`),
1080p ~185–200 fps. (Historical Step 2.4 A/B, before NV12 became the only
transport: the same 4K sender measured a 173.11 fps NV12 median vs an RGBA
median of 49.22 fps the same session; do not compare future numbers against
the RGBA baselines.) The helper receive loop is no longer
the bottleneck at NV12 sizes. Run several times and compare medians; synthetic
content is a pipeline ceiling, not a DEGAUSS measurement. Artifacts are kept
under `<bottle>/drive_c/vaapi-recorder-throughput/`.

The baseline of record, including the measured in-game rows and the full
throughput table, is in `docs/archive/BASELINE.md`.

### RAM buffering check

```sh
ls /dev/shm/vaapi-recorder-* 2>/dev/null || echo 'no RAM temp files left'
```

Expected: no leftover `vaapi-recorder-*` files after the helper exits. While an audio recording is active, `/dev/shm/vaapi-recorder-XXXXXX` (video), `.pcm`, and `.log` should exist; the PCM file grows continuously on the dedicated audio socket, and after video finalization a `.mux.mp4` appears briefly. The helper log must report `PCM buffered: N samples, stale 0, gap 0` for a normal run. No output MP4 should appear in `OUTPUT_DIR` until ffmpeg and the RAM mux both succeed.

### Async IPC wrapper test

The Arc IPC socket wrappers can be exercised without Wine or the game:

```sh
./scripts/run-async-ipc-test.sh
```

The script builds `tests/async-ipc` in the container and runs it against
in-process mock video/audio helpers. It verifies the handshake and path ack,
1 MiB frame streaming with partial writes, discard/reset, `FINAL` status,
PCM/reset/final flow, and cancellation before and during connect. Expected
output ends with `async IPC wrapper test: ok`.

The lifecycle and audio workers run on the Arc runtime in every build. To run
the playtest suite against them, build and install a harness build:

```sh
VAAPI_PLAYTEST=1 ./container/build-mod.sh
./scripts/playtest/run.sh --install --case async-start
```

## 3. Direct-setting and suffix checks

* Repeat the self-test with `--global-quality 1 --async-depth 64 --b-depth 4 --gop 30`.
* Repeat with `--global-quality 51 --async-depth 1 --b-depth 1 --gop 600 --tiles 2x2`.
* Try `--tiles 4x2` and `--tiles 0x0`; both should encode successfully.
* Create a dummy existing output file and re-run: both the ack and final status should print a `_2.mp4` path, the new video should be written there, and the original should remain untouched.
* Confirm no warning like `No quality level set` appears in `<output>.ffmpeg.log` for valid qualities (1-51).
* Confirm invalid values (e.g. `--global-quality 0`) are rejected by the helper with exit code 2 and a CLI error message.

### Resolution regression check

* A 1920x1080 game window must log `Recording at game resolution 1920x1080`. Wine sometimes reports an odd framebuffer height; the mod rounds odd dimensions down instead of up to 1082.
* AMD VAAPI AV1 on this stack codes a requested 1920x1080 frame as 1920x1082. GStreamer/Nautilus report the coded AV1 height, so `1920 x 1082` in GNOME Files is expected and is not changed by rewriting `render_size` in the AV1 bitstream.
* FFmpeg/VLC decode and display the full coded frame, including the two padded rows:

  ```sh
  ffprobe -v error -select_streams v:0 -show_entries frame=width,height \
    -of csv=p=0 -read_intervals '%+#1' "$OUT"
  # 1920,1082

  ffmpeg -v error -i "$OUT" -map 0:v:0 -frames:v 1 \
    -pix_fmt rgba -f rawvideo - 2>/dev/null | wc -c
  # 8309760
  ```

### Discard/continue check

```sh
OUT="$OUTPUT_DIR/discard-test.mp4"
rm -f "$OUT"*
# launch the helper as in section 2, then:
python3 scripts/helper-selftest.py --port 27183 --audio-port 27184 --token 123456789 \
  --width 640 --height 360 --fps 60 --codec 2 --global-quality 20 \
  --async-depth 4 --b-depth 1 --gop 120 --tiles 0x0 --tile-groups 1 \
  --frames 120 --audio-rate 48000 --audio-channels 2 \
  --reset-after 30 --reset-after 60 --output "$OUT"
```

Expected client output includes `discarded 30 frames; continuing generation 1 at ...` then `discarded 60 frames; continuing generation 2 at ...`, with final `frames: 60` — only the surviving attempt. Confirm the final `.status.json` reports `ok: true`, the helper log contains two `discarding attempt` lines and `PCM buffered: 48000 samples, stale 0, gap 0`, the final MP4 has one video and one audio stream both one second long, no partial file from a discarded attempt remains in the output directory, and no stale `/dev/shm/vaapi-recorder-*` file remains. Omit the second `--reset-after` for a single discard, and repeat with `--no-audio` to check video-only discard.

## 4. Wine launch / IPC smoke test

With GD running in the bottle, start a recording and check:

* A `vaapi-recorder-helper` native process exists. The Geode log shows the generated
  `/tmp/vaapi-recorder-launch-<token>.sh` bootstrap path; that script removes
  itself before `exec`ing the helper, so no launch script is left behind.
* Geode log shows `Recording started ... AV1 CQP ..., async_depth ..., b_depth ..., gop ..., tiles ..., audio 48000 Hz/2 ch` (or `audio disabled`) and `Audio tap attached: ... s lock-free ring` when audio is enabled.
* The level info screen shows a small **REC** button in the top-left corner, below the back button, without covering level stats or play controls.
* Stopping produces an in-game "Recording saved: <filename>" notice with the path from `FinalStatus` (not just the earlier ack).
* `status.json` says `"ok": true`, the MP4 probes as AV1 plus FLAC, and playback contains both picture and game audio.
* Changing **CQP Quality**, **Async Depth**, **B-frame Depth**, **Keyframe Interval**, **Tile Layout**, or **Record Game Audio** in the Geode settings menu changes the next recording's helper log. Changing **Automatic Stop** or **Extra Seconds After Level End** changes when the Geode log reports the automatic stop.
* No orphan helper remains after GD exits.

## 5. In-game capture

### First-run and path checks

* Fresh bottle: install with `scripts/install.sh`, do not edit any path setting,
  and record. Confirm the bundled helper is used, `install-defaults.json` was
  written under `geode/config/wing.vaapi-recorder/` (only `winePrefix` and
  `outputDirectory`; there is no helper-path seed), and the MP4 appears in the
  installer-created output folder.
* Delete `install-defaults.json` and record again. Confirm recording still
  works with the bundled helper and the MP4 goes to `{mod_save_dir}/renders`
  without editing settings.
* Bundled-only check (Step 2 verification): seed `install-defaults.json` with
  a bogus `helperPath` and replace any stale installer-managed helper copy in
  the bottle with garbage, then record (e.g. playtest `flat-video`). Confirm
  both are ignored and the bundled helper records successfully — the mod has
  exactly one helper source, the copy bundled in the `.geode`.
* Set the output directory to a folder containing spaces and `&`. Confirm the
  exact path reaches the helper and recording still works. Enter the same
  folder as a `C:\...` path and again as a `Z:\...` path; both convert for
  the helper and record normally.
* A missing bundled helper cannot be produced through settings (there is no
  helper-path setting): the start path verifies the bundled resource is a
  regular file and fails immediately with reinstall advice instead of a
  socket timeout. `container/preflight.sh` covers the staged copy up front
  and warns to run `./container/build-all.sh` when it is missing. An
  unsupported UNC output path or a relative output path reports a conversion
  error the same way.
* Point the output directory at an existing regular file: starting a take
  reports that the output directory is not a directory.
* Point the output directory at a location that cannot be created: starting a
  take reports the directory creation error instead of failing later during
  finalization.

### Async start/cancel/overlap checks

Enable **Debug Timing** for the first two checks. The new `Start request` row is the
game-thread block; `startup total` is now request-to-recording and includes the
background helper launch.

* Start a recording and confirm the game stays responsive while "Starting
  recording..." is shown, then "Recording started." appears. The Geode log must
  show `Start request: N ms on the main thread` with `N` well under 50 ms, both
  for the first (cold helper) take and a warm take. Exception: at 4K with
  queue depth 8 the one-off slot zero-initialization measured 83.25 ms in the
  Step 1.4 take (20.92 ms at 1080p, same depth); see `docs/archive/BASELINE.md`.
* Press the stop keybind immediately after starting, before "Recording started."
  appears. Confirm "Recording cancelled; footage discarded.", no MP4/status/log
  artifact, no `vaapi-recorder-helper` process, and that Idle is reached without
  waiting for a helper timeout. Repeat while the log shows the helper has spawned
  but before the handshake completes.
* Stop a take and immediately start another. Confirm the start is refused with
  "Recording is still finalizing the previous take." (or queued, if the UI
  changes) and that only one helper/port pair is ever active. After the saved-file
  notice, start again and confirm the new take works and gets `_2.mp4`.
* Spam the keybind and the **REC** button during Starting, Recording, and
  Finalizing. Confirm there is never a second helper process, a second session
  log line, or an output file from an overlapping session.
* Change **Output FPS**, **Extra Seconds After Level End**, **Force High TPS**,
  **Hide Preview**, **Single-Render Capture**, or **Preview at Capture Rate**
  between two takes. The mod settings UI is not reachable while a take is
  running, so confirm instead that the next take uses the new values. Mid-take
  immutability is guaranteed by the session snapshot and needs no separate
  in-game check.
* Set the output directory to a directory containing spaces and `&`. Record
  and confirm the helper receives the exact path, the file is written there,
  and no shell error appears in the helper log.
* Quit GD while Starting and again while Recording. Confirm the helper exits and
  no `/dev/shm/vaapi-recorder-*`, MP4, or status artifact from the aborted take
  remains.

### PBO readback check

* Start a take and confirm the Geode log's `Recording requested`/`Recording started` lines end with `readback PBO async, format NV12`, the `PBO setup:` debug line shows `pboCount=5`, followed later by a `PBO readback: polls ..., ready ..., not-ready ..., issues ..., copies ..., copy failures 0, no free buffer ...` line. The final `Timing` line gains a `pbo copy` p50/p95.
* Confirm video is upright and matches the preview, including a shader level. Run this with **Single-Render Capture** off (legacy inverted projection + `ShaderLayer` flip) and on (normal projection + NV12 conversion v-flip + present pass); any visual regression is a blocker.
* Enable **Log Timing Stats** and compare `readback` and `pbo copy`: `readback` should be tens of microseconds (async issue), and the data movement should appear in `pbo copy`.

For performance evidence, enable **Log Timing Stats**, leave **Force TPS**
off, and record the same demanding level several times with two builds. Keep
resolution, FPS, audio, queue depth, and game settings fixed. Save the Geode log
after each take and compare `frame` p50/p95/p99, `render` p50/p95,
`readback`/`pbo copy` p50/p95, and frame handoff duplicate/drop counts. Also inspect
the resulting video for orientation and shader/visual regressions.
* Set **Frame Queue Depth** to 1 and record at 1080p/60. Gameplay must stay responsive, video `dropped` must stay 0 for the live attempt, and audio `dropped` must stay 0 even if video `duplicated` rises.
* Press stop while the log is still in `Recording`; confirm the last captured frame is not lost (`sent` covers `captured`) and the flush does not hang the game (the bounded wait is 100 ms).
* Automated coverage: `./scripts/playtest/run.sh --case pbo-readback` and `--case pbo-queue1-audio`.

### Single-render capture and preview-at-capture-rate (Phase 3b)

Both settings are under **Advanced** and default off. `preview-at-capture-rate`
is ignored when `single-render` is off. Record the display refresh rate and
output FPS for every run: the 94.2% Hide-Preview baseline corresponds to 60
scene renders/s, which is the default display-rate mode at 60 Hz, or
`preview-at-capture-rate` on displays above 60 Hz.

Baseline configuration: v0.10.1 + this change, same bot route, 4K60, **Force
High TPS** on, queue depth 8, audio on, timing logs on.

1. **Preflight:** `./container/build-all.sh`, `./scripts/install.sh`,
   `./container/preflight.sh`.
2. **4K DEGAUSS A/B, display-rate preview:** `single-render` OFF vs ON with the
   preview visible, same 2926-frame bot route. Compare captured, duplicated,
   not-ready, no-free, `pbo copy`, `render`, and GPU busy.
   * At 60 Hz: pass = captured ≥ 93.0% (target ~94%, within ~1 point of the
     94.2% Hide-Preview result), duplicated ≤ ~7%, no new GL errors.
   * At >60 Hz: report the result but do not expect 94%; the scene renders at
     display rate `R` rather than capture rate `F`.
3. **4K DEGAUSS `preview-at-capture-rate` A/B:** `single-render` ON,
   `preview-at-capture-rate` OFF vs ON. This is the mode expected to match
   94.2% on 120/240 Hz displays where the refresh is a multiple of 60. Pass =
   captured ≥ 93.0%, duplicated ≤ ~7%, no new GL errors.
4. **4K Power Point:** 100% captured, 0 duplicates, both preview modes.
5. **1080p regression:** DEGAUSS and a shader-heavy level, preview ON and OFF.
6. **Visual matrix:** `auto-shader` golden frame (orientation/color), shader
   levels, camera zoom/shake, pause menu, level-complete screen, UI overlays.
   The screen must be upright, the video must be upright, and color must be a
   passthrough (no visible sRGB shift vs the legacy path).
7. **Playtest matrix:** all 27 current cases, especially `auto-shader`,
   `pbo-readback`, `pbo-queue1-audio`, `queue-depth-1`, `death-discard`,
   `manual-restart`, `quit-abort`, `abort-mid-recording`, and `flat-audio`.
   The playtest harness accepts `record.singleRender` and
   `record.previewAtCaptureRate` for per-case A/B runs.
8. **Audio sync:** `flat-audio` plus a manual 4K A/V check. Single-render now
   captures after the simulation/update hook; verify no audible or measurable
   tick shift. Keep the audio gate tied to the first issued readback.
9. **Hide Preview on the new path:** still captures, screen hidden, captured
   rate matches or beats the old path. It no longer saves a scene render at
   60 Hz; only the present pass is skipped.
10. **High-refresh pacing:** if available, 120 Hz and 144 Hz at 60 fps capture.
    Confirm clean 2× repeats at 120 Hz and document judder at 144 Hz. Check
    normal play, force-TPS, and speedhack/timewarp tick alignment.
11. **Display-lag pacing:** induce a laggy section on the single-render path
    (e.g. a heavyweight level or lowered display refresh) and confirm the saved
    video does not speed up: extra capture ticks within one display frame must
    appear as duplicated frames so video/audio duration stays aligned with real
    elapsed time. Check both preview modes and hide-preview.
12. **Fallback:** if the present pass fails to initialize, the log shows the
    warning and the session still records on the legacy path (upright video,
    preview unaffected).

Stop rule: if the 4K DEGAUSS result is below ~92% captured in the mode matching
the display (display-rate at 60 Hz, or `preview-at-capture-rate` at >60 Hz), or
visual/audio regressions appear, leave `single-render` off (the legacy path
remains the default) and record the finding.

**Current evidence (2026-12-16/17):** the 4K DEGAUSS single-render runs
captured 93.6–94.0% with 6.0–6.4% duplicated (legacy hidden: 94.1%); Power
Point captured 100% with 0 duplicates. The full 27-case matrix passed with
`singleRender` + `previewAtCaptureRate`; a first `singleRender`-only pass had
one transient `queue-depth-8` duplicate (1/443) that did not reproduce. See
`docs/SINGLE-RENDER-PLAN.md` for the table and the remaining default-flip
checks.

### NV12 quality equivalence check (Step 2.5)

NV12 is now the only capture format. Plane-level equivalence with swscale
was verified during Step 2.5 — 60.37 dB average PSNR vs swscale (flipped
reference 20.49 dB) — and the one-off dump harness used for that check was
removed in the post-plan cleanup; see the Step 2.5 result in
`docs/archive/4K60-PERFORMANCE-PLAN.md` and the Step 2.5 section of
`docs/archive/BASELINE.md` for the historical A/B numbers (golden-frame
0.44 vs 0.43 mean RGB error, limit 18; deterministic playtest pair within
+0.81% on size/bitrate). Those A/B cases no longer exist.

* **End-to-end (automated):** `./scripts/playtest/run.sh --case auto-shader`
  must pass the NV12 golden frame, and `--case flat-video` must probe as
  AV1 with `color_range=tv` and the expected frame count.
* **Manual DEGAUSS scrub:** record DEGAUSS at 1080p60, confirm
  `color_range=tv`, and scrub the file for hue shift. The historical
  off/on A/B passed 2026-12-14; the plane-level gate passing did not
  replace the visual scrub then, and it does not now.

### State ownership checks

* Complete a level, return to the level info screen, and record a different
  level. The new take must start with a fresh post-end timer and no auto-stop
  state carried over from the first level.
* Die and respawn while recording: the same attempt is discarded as before, and
  the post-respawn take uses fresh frame timestamps.
* Start a take with **Hide Preview** on and a shader level, with **Single-Render
  Capture** both off and on. The preview must stay hidden normally, the FBO
  capture must still render, and the saved video must be upright. The capture
  flag is cleared on every FBO-render exit, and the single-render pending flag
  and last-FBO state are cleared on stop, cancel, discard, and teardown.
* Pause or minimize a take with **Single-Render Capture** on, then stop and
  start a new take. Confirm no stale pending capture renders or is carried into
  the next session.
* Automated coverage: `death-discard`, `multi-discard`, `manual-restart`,
  `start-stop-soak`, and the REC-button cases.

### Recording behavior

* Open a level's info screen and click **REC**; confirm it plays the level and `Recording started` appears in the Geode log without pressing the shortcut.
* In a level, press `Ctrl+Shift+R`; confirm the player restarts at the beginning and recording starts. Press it again and confirm a "Stopping recording; finalizing AV1 video..." notice followed by the saved-file notice.
* Die and respawn during a recording. Confirm the helper log shows a discard, the IPC worker continues without a new helper process, no partial MP4 appears in the output directory, and the final video contains only the attempt after the last respawn.
* Manually restart the level during a recording (pause → Restart, or the `R` shortcut). Confirm the helper log shows exactly one discard for the restart, the final video contains only the post-restart attempt, and no second empty discard (for example `discarding attempt after 0 frames`) follows it.
* Leave a level while recording (pause → exit). Confirm the "footage discarded" notice, the helper log shows `recording aborted`, and no new MP4 or `.status.json` appears in the output directory.
* Finish the level (or quit) to stop; verify output duration and frame rate. With **Force High TPS** on, the preview should run at normal speed (not a quarter-speed slow motion) and the final video/audio duration should match the attempt. Time warp can still intentionally change wall-clock duration.
* With **Wait for Music End** enabled, complete a level whose song is still playing on the results screen. Confirm the Geode log shows `Auto-stop waiting for background music to stop at ...` and later `Auto-stop at ...: background music stopped`; the recording must continue past `endscreen-seconds` until the song stops. Pressing the stop keybind or exiting the level while waiting must still finalize or discard normally.
* Repeat with a level whose song has already finished (or no song). Confirm recording stops at `endscreen-seconds`. The level-complete fanfare is a sound effect, not the music channel, so this mode does not wait for it in that case.
* Switch **Automatic Stop** to **Fixed delay** and confirm the old behavior: recording stops after `endscreen-seconds` even while music is still playing.
* Play music/effects while recording; confirm the final MP4 has audible stereo audio in sync after a reset. There must be no constant offset from helper startup: the first sound in the file belongs to the first captured frame, not to the menu/startup delay. Disable **Record Game Audio** and confirm the next file has no audio stream.
* Repeat with **Force High TPS** enabled. The on-screen preview must move at normal speed, the Geode final `Frame handoff` line must show `dropped 0` for audio under a normal load, and the final audio must not skip or run ahead of the video. Toggle the setting off and compare duration/sync.
* Verify aspect ratio at the game's native frame size.
* Record the same level twice and confirm `<level>_<id>_2.mp4` is created.
* If ffmpeg fails, confirm an in-game error notification includes a reason and the `.ffmpeg.log` path.
* Play a level with shader effects while recording; confirm the on-screen preview stays upright and playable, while the final video is also upright.
* Default `hide-preview` stays off; enable it only to hide the game preview entirely during capture, not to fix orientation. On the single-render path it skips only the present pass (and non-capture scene render), so do not treat it as a performance lever in A/B comparisons.

### Frame queue check

* With the default queue depth of 8, play normally and confirm the `Recording requested` line shows `frame queue 8` and the Geode log ends with `Frame handoff: sent ...` including `audio: 48000 Hz/2 ch, sent N samples, produced ..., consumed ..., ring peak ..., dropped 0`.
* To force backpressure, set `Frame Queue Depth` to 1 and record at 1080p/60. Gameplay should remain responsive; video `duplicated` should be greater than zero when the worker falls behind, but the audio `sent` count should still track `produced` and the final audio must not skip.
* Confirm audio `dropped 0` during normal play. The audio worker drains continuously, so a slow video pipe must not cause silence padding or lost samples.
* After a death/respawn, confirm video `dropped` increases only for stale frames, the audio generation resets, and the final video/audio still contains only the surviving attempt.
* Pacing check (the reverted Step 1.2 failure mode): at 4K with the queue full, distinct frames must stay spread over the whole take at the correct speed relative to audio — not compressed into the first part of the file with a frozen tail at EOF. Verify with `mpdecimate` (distinct frames ≈ `captured`) and, if playback timing looks wrong, `freezedetect` (freeze segments should not fill the tail; see the probe commands in `docs/archive/BASELINE.md`). Duplicate holds keep tick order in the queue FIFO; a real frame must never overtake a pending duplicate.

## 6. Regression / compatibility

* EclipseMenu remains installed and unaffected; this mod has no dependency on it.
* Mod loads with GD 2.2091 and Geode 6.x in the configured bottle.
* Settings changes take effect on the next recording without restarting GD.
* `h264_vaapi`/`hevc_vaapi` are no longer selectable; only AV1 appears in settings and helper validation.
* Quality/speed presets no longer appear; the direct encoder settings do.
* Force-TPS on/off cases (`force-tps-on`, `force-tps-off`) still pass. Compare
  frame count and duration against the previous release before accepting a
  hook-priority change.
* With EclipseMenu installed, enable Speedhack (for example 2x) and TPS Bypass,
  then record and stop normally. The video must track simulation time (its
  gameplay segment should match a no-speedhack run), finish cleanly, and leave
  no stuck accumulator. Audio is captured in real time, so at Speedhack ≠ 1 the
  audio track will be shorter than the video (about half at 2x) and the
  music-end wait tail is longer in simulation time; treat that as the known
  clock-model limitation, not a hook-ordering failure. FPS Bypass at the monitor
  refresh rate (for example 180) is a constant and does not change
  simulation-time capture. Do not run EclipseMenu's internal recorder at the
  same time: both recorders rewrite scheduler `dt`, and ordering can only make
  that deterministic, not compatible.
* Check the documented order in `docs/ARCHITECTURE.md`: scheduler first,
  `GJBaseGameLayer::update` last, `GJBaseGameLayer::visit` owning the
  single-render render/present, `ShaderLayer::visit` last, and PlayLayer/
  PlayerObject lifecycle hooks first. The EclipseMenu before/after anchors are
  optional; the named `Priority::First`/`Last` fallbacks must remain.
* The Geode log must not contain `Failed to set ... hook priority` from this
  mod. That warning means a hook-name string in `onModify` no longer matches
  Geode's generated `[GEODE_MODIFY_NAME]`; the priority silently stayed at
  `Normal`.

# Testing Checklist

Run these after each build, and again after changing protocol, capture, or encoder settings. Current coverage includes the protocol v15 encoder-options and session-hardening work (explicit FINAL counts, NV12-only transport, text-based ffmpeg encode options), the frame queue, `/dev/shm` and Storage-mode buffering, PBO readback, audio-first FMOD/FLAC capture, portable path conversion, bundled-helper/AMF ffmpeg packaging, and per-level/recorder state ownership.

For the automated version of the in-game checks using an embedded auto level, see `docs/PLAYTEST.md` and `scripts/playtest/run.sh`.

## 0. Build/test setup (host)

```sh
cd /path/to/ChromaRecorder
./container/build-image.sh
./container/build-all.sh
```

Expected:

* `mod/build-win/fonphone.chromarecorder.geode` exists.
* `helper/bin/chromarecorder-helper` is a native ELF with bundled C++ runtimes, owned by your user.

## 1. Preflight (host + Bottles sandbox)

```sh
./container/preflight.sh
```

Checks: Podman image, bundled ffmpeg `av1_amf` + AMF runtime, QVBR AMF encode (host and inside the Bottles sandbox), Bottles paths, Wine `start /unix`, and bundled staging state (`mod/resources/chromarecorder-helper`, `chromarecorder-ffmpeg`, `libamfrt64.so.1`, `libamdenc64.so`).

## 2. Helper protocol self-test

Launch the helper directly, then run the Python client:

```sh
source container/env.sh
OUT="$OUTPUT_DIR/protocol-test.mp4"
rm -f "$OUT"*
# The sandbox cannot see helper/bin, so stage a fresh copy into the bottle
# (the same staging run-helper-tests.sh does in Flatpak mode).
mkdir -p "$BOTTLE_PREFIX/drive_c/chromarecorder-helper-tests"
STAGED_HELPER="$BOTTLE_PREFIX/drive_c/chromarecorder-helper-tests/chromarecorder-helper"
install -m 0755 "$HELPER_BUILD" "$STAGED_HELPER"
STAGED_DIR="$(dirname "$STAGED_HELPER")"
install -m 0755 "$FFMPEG_BUILD" "$STAGED_DIR/chromarecorder-ffmpeg"
install -m 0644 "$AMF_RT_BUILD" "$STAGED_DIR/libamfrt64.so.1"
install -m 0644 "$AMF_ENC_BUILD" "$STAGED_DIR/libamdenc64.so"

flatpak run --command=sh "$BOTTLE_APP_ID" -c \
  "'$STAGED_HELPER' --port 27183 --audio-port 27184 --token 123456789 \
   --width 640 --height 360 --fps 60 --codec 2 \
   --output '$OUT' \
   --ffmpeg '$STAGED_DIR/chromarecorder-ffmpeg' --amf-dir '$STAGED_DIR'" \
   >/tmp/opencode/helper-test.log 2>&1 &

python3 scripts/helper-selftest.py --port 27183 --audio-port 27184 --token 123456789 \
  --width 640 --height 360 --fps 60 --codec 2 \
  --encode-options "-c:v av1_amf -usage transcoding -quality balanced -rc qvbr -qvbr_quality_level 30 -preanalysis true -g 120 -aq_mode caq -high_motion_quality_boost_enable 1" \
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
[ ! -e "$OUT.status.json" ]
[ ! -e "$OUT.ffmpeg.log" ]
ffprobe -v error -show_entries \
  stream=codec_name,codec_type,width,height,nb_frames,sample_rate,channels \
  -of default=nw=1 "$OUT"
```

`codec_name=av1`, `codec_type=video`, `640x360`, `nb_frames=120`, `duration=2.0`; also `codec_name=flac`, `codec_type=audio`, `sample_rate=48000`, `channels=2`, `duration=2.0`. The client generates a 440 Hz sine so audio is easy to identify. The client also verifies the ack path, the final status path over TCP, and that the final file exists on storage.

Additional protocol v15 cases, each with a fresh output path and helper process:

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
* `--temp-dir DIR` (Storage mode): the scripted matrix covers audio and video-only recordings, same-filesystem publishing, cleanup after success and abort, the 24-hour stale-file sweep (fresh files untouched), and rejection of an unusable temp directory. The default `/dev/shm` cases cover the cross-filesystem copy fallback.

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
./scripts/helper-throughput.py --pattern zero                # bundled AMF ffmpeg
```

Expected on the baseline machine: `ok=True`, 4K receive ~45–48 fps after the
Step 1.1 pipe enlargement (Step 1.4 median 46.45 fps, inside the expected
45–55 fps range; the pre-1.1 baseline was ~39–41 fps, see the project history),
1080p ~185–200 fps. (Historical Step 2.4 A/B, before NV12 became the only
transport: the same 4K sender measured a 173.11 fps NV12 median vs an RGBA
median of 49.22 fps the same session; do not compare future numbers against
the RGBA baselines.) The helper receive loop is no longer
the bottleneck at NV12 sizes. Run several times and compare medians; synthetic
content is a pipeline ceiling, not a DEGAUSS measurement. Artifacts are kept
under `<bottle>/drive_c/chromarecorder-throughput/`.

The baseline of record, including the measured in-game rows and the full
throughput table, is retained in the project history.

### Temporary buffering check (RAM and Storage)

```sh
ls /dev/shm/chromarecorder-* 2>/dev/null || echo 'no RAM temp files left'
ls "$OUTPUT_DIR/.chromarecorder-tmp"/chromarecorder-* 2>/dev/null || echo 'no storage temp files left'
```

Expected: no leftover `chromarecorder-*` files in the temp directory after the helper exits. With **Temporary Buffer Location** = RAM (default), while an audio recording is active `/dev/shm/chromarecorder-XXXXXX` (video), `.pcm`, and `.log` should exist, and nothing appears in the output directory until publishing. With Storage, the same four files appear in `<output-directory>/.chromarecorder-tmp` instead and `/dev/shm` stays empty; the helper log reports `buffering video and audio in <temp-dir>`. Temporary files are mode `0600`, and the published MP4 is `0644`. The PCM file grows continuously on the dedicated audio socket, and after video finalization a `.mux.mp4` appears briefly. The helper log must report `PCM buffered: N samples, stale 0, gap 0` for a normal run. No output MP4 should appear in `OUTPUT_DIR` until ffmpeg and the mux both succeed.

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
CHROMARECORDER_PLAYTEST=1 ./container/build-mod.sh
./scripts/playtest/run.sh --install --case async-start
```

## 3. Direct-setting and suffix checks

* Repeat the self-test with `-qvbr_quality_level 1 -g 30` in `--encode-options`.
* Repeat with `-qvbr_quality_level 51 -g 600` in `--encode-options`.
* Confirm the default handshake logs the default encode options string, and a custom `--encode-options` string with `-quality quality` and `-aq_mode none` is passed through unchanged.
* Create a dummy existing output file and re-run: both the ack and final status should print a `_2.mp4` path, the new video should be written there, and the original should remain untouched.
* Confirm successful recordings leave no `.status.json` or `.ffmpeg.log` beside the MP4.
* Confirm unknown option names, missing values, and a missing `-c:v av1_amf` are rejected by the helper; `--validate-options`, `--result-file`, `--ffmpeg` reports `ok` or `error` for the option-name check.

### Resolution regression check

* A 1920x1080 game window must log `Recording at game resolution 1920x1080`. Wine sometimes reports an odd framebuffer height; the mod rounds odd dimensions down instead of up to 1082.
* AMD AMF AV1 codes a requested 1920x1080 frame as 1920x1082. GStreamer/Nautilus report the coded AV1 height, so `1920 x 1082` in GNOME Files is expected.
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
  --width 640 --height 360 --fps 60 --codec 2 \
  --encode-options "-c:v av1_amf -usage transcoding -quality balanced -rc qvbr -qvbr_quality_level 30 -preanalysis true -g 120 -aq_mode caq -high_motion_quality_boost_enable 1" \
  --frames 120 --audio-rate 48000 --audio-channels 2 \
  --reset-after 30 --reset-after 60 --output "$OUT"
```

Expected client output includes `discarded 30 frames; continuing generation 1 at ...` then `discarded 60 frames; continuing generation 2 at ...`, with final `frames: 60` — only the surviving attempt. Confirm the final status returned over IPC is successful, no `.status.json` or `.ffmpeg.log` is left beside the MP4, the helper log contains two `discarding attempt` lines and `PCM buffered: 48000 samples, stale 0, gap 0`, the final MP4 has one video and one audio stream both one second long, no partial file from a discarded attempt remains in the output directory, and no stale `/dev/shm/chromarecorder-*` file remains. Omit the second `--reset-after` for a single discard, and repeat with `--no-audio` to check video-only discard.

## 4. Wine launch / IPC smoke test

With GD running in the bottle, start a recording and check:

* A `chromarecorder-helper` native process exists. The Geode log shows the generated
  `/tmp/chromarecorder-launch-<token>.sh` bootstrap path; that script removes
  itself before `exec`ing the helper, so no launch script is left behind.
* Geode log shows `Recording started ... av1_amf encode options: ..., audio 48000 Hz/2 ch` (or `audio disabled`) and `Audio tap attached: ... s lock-free ring` when audio is enabled.
* The level info screen shows a small red circular **REC** button attached to the bottom-left edge of the play button, without covering level stats or play controls.
* Stopping produces an in-game "Recording saved: <filename>" notice with the path from `FinalStatus` (not just the earlier ack).
* The IPC final status is successful, the MP4 probes as AV1 plus FLAC, and playback contains both picture and game audio; no success sidecars are created.
* **FFmpeg Encode Options** expands into a multi-line editor with **Edit** / **Collapse**, the editor scrolls/wraps the full option string, and saved values survive reopening the settings menu. Editing the setting or changing **Record Game Audio** in the Geode settings menu changes the next recording's Geode or helper log. **Test FFmpeg Options** reports `ok` for the default and an unknown-option error for `-c:v av1_amf -bogus 1`. Changing **Wait for Music End** or **Extra Seconds After Level End** changes when the Geode log reports the automatic stop.
* No orphan helper remains after GD exits.

## 5. In-game capture

### First-run and path checks

* Fresh bottle: install with `scripts/install.sh`, do not edit any path setting,
  and record. Confirm the bundled helper is used, `install-defaults.json` was
  written under `geode/config/fonphone.chromarecorder/` (only `winePrefix` and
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
  Step 1.4 take (20.92 ms at 1080p, same depth); see the Step 1.4 result in the
  project history.
* Press the stop keybind immediately after starting, before "Recording started."
  appears. Confirm "Recording cancelled; footage discarded.", no MP4/status/log
  artifact, no `chromarecorder-helper` process, and that Idle is reached without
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
  or **Preview at Capture Rate** between two takes. The mod settings UI is not
  reachable while a take is running, so confirm instead that the next take uses
  the new values. Mid-take
  immutability is guaranteed by the session snapshot and needs no separate
  in-game check.
* Set the output directory to a directory containing spaces and `&`. Record
  and confirm the helper receives the exact path, the file is written there,
  and no shell error appears in the helper log.
* Quit GD while Starting and again while Recording. Confirm the helper exits and
  no `/dev/shm/chromarecorder-*`, MP4, or status artifact from the aborted take
  remains.

### PBO readback check

* Start a take and confirm the Geode log's `Recording requested`/`Recording started` lines end with `readback PBO async, format NV12`, the `PBO setup:` debug line shows `pboCount=5`, followed later by a `PBO readback: polls ..., ready ..., not-ready ..., issues ..., copies ..., copy failures 0, no free buffer ...` line. The final `Timing` line gains a `pbo copy` p50/p95.
* Confirm video is upright and matches the preview, including a shader level. The scene uses normal projection, the NV12 conversion performs the vertical flip, and the present pass shows the same render; any visual regression is a blocker.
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

### Capture pipeline and preview policies

Recording always uses the update-owned single-render pipeline: each capture
tick renders the active level once into the FBO after the simulation update,
then converts/reads it back for video and presents the same frame on the next
visit. Multiple simulation ticks between display visits each capture a distinct
frame; they are not coalesced into duplicates. **Preview at Capture Rate** is
an optional preview policy under **Advanced**, default off; it repeats the last
rendered frame on non-capture display frames. Record display refresh rate and
output FPS for every run because the default display-rate preview renders the
scene on non-capture display frames, while capture-rate preview skips those
extra preview renders.

1. **Preflight:** `./container/build-all.sh`, `./scripts/install.sh`,
   `./container/preflight.sh`.
2. **4K DEGAUSS, default display-rate preview:** 2926-frame bot route. Confirm
   captured rate stays within about one point of the established ~94%
   single-render baseline at 60 Hz (duplicated ≤ ~7%, no new GL errors). At >60 Hz, report captured/duplicated/not-ready/no-free, `pbo copy`,
   `render`, and GPU busy without expecting the 60 Hz percentage.
3. **4K DEGAUSS, `preview-at-capture-rate`:** compare off vs on on 120/240 Hz
   displays where the refresh is a multiple of 60. Confirm the scene render
   drops to capture rate, captured ≥ 93%, duplicated ≤ ~7%, and no new GL
   errors.
4. **4K Power Point:** 100% captured, 0 duplicates, in both preview modes.
5. **1080p regression:** DEGAUSS and a shader-heavy level in both preview
   modes.
6. **Visual matrix:** `auto-shader` golden frame (orientation/color), shader
   levels, camera zoom/shake, pause menu, level-complete screen, and UI
   overlays. Screen and video must be upright and match, with passthrough color
   and no visible sRGB shift.
7. **Playtest matrix:** run the current cases, especially `auto-shader`,
   `pbo-readback`, `pbo-queue1-audio`, `queue-depth-1`, `death-discard`,
   `manual-restart`, `quit-abort`, `abort-mid-recording`, `flat-audio`, and
   `storage-buffer`.
   The harness accepts `record.previewAtCaptureRate` and rejects a job carrying
   `record.singleRender` or `record.hidePreview` instead of silently ignoring
   either request.
8. **Audio sync:** `flat-audio` plus a manual 4K A/V check. Capture follows the
   simulation/update hook; verify no audible or measurable tick shift. Audio
   alignment stays tied to the first issued readback.
9. **High-refresh pacing:** at 120 and 144 Hz with 60 fps capture, confirm
    clean 2× repeats at 120 Hz in capture-rate mode and document judder at
    144 Hz. Check normal play, Force TPS, and speedhack/timewarp alignment.
10. **Display-lag pacing:** induce a laggy section (heavyweight level, lowered
    display refresh, or Force TPS with multiple capture ticks per display
    frame) and confirm the saved video does not speed up or drop unique frames.
    Each capture tick must be rendered/read back as its own frame (`captured`
    tracks `sent`, and duplicates come only from PBO-not-ready or queue-full
    backpressure, not coalesced ticks). Verify `mpdecimate` distinct frames
    roughly matches `captured` and video/audio duration stays aligned with real
    elapsed time. Check both preview modes.
11. **Lifecycle:** pause, minimize, restore, manually restart, and stop or
    cancel mid-take. Confirm no stale capture render is replayed after resume
    and the next visit shows the current state once without a blank display.
12. **Required setup failure:** with an injected present-shader failure,
    confirm start fails with a clear error and tears down without launching the
    helper or leaving a session/handshake behind. There is no fallback capture
    path.

Stop rule: any orientation, preview/capture mismatch, pacing, or A/V regression
is a blocker; fix it in the sole pipeline rather than reintroducing a mode.

### NV12 quality equivalence check (Step 2.5)

NV12 is now the only capture format. Plane-level equivalence with swscale
was verified during Step 2.5 — 60.37 dB average PSNR vs swscale (flipped
reference 20.49 dB) — and the one-off dump harness used for that check was
removed in the post-plan cleanup; see the Step 2.5 result in the project
history for the historical A/B numbers (golden-frame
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
* Start a take on a shader level. The preview and saved video must both be
  upright. The FBO-render guard is cleared on every render exit, and
  capture-since-visit and last-FBO state are cleared on stop, cancel, discard,
  and teardown.
* Pause or minimize a take, then stop and start a new take. Confirm no stale
  capture render is carried into the next session, and restoring the window
  shows the current scene rather than an old deferred capture.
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
* Turn **Wait for Music End** off and confirm recording stops after `endscreen-seconds` even while music is still playing.
* Play music/effects while recording; confirm the final MP4 has audible stereo audio in sync after a reset. There must be no constant offset from helper startup: the first sound in the file belongs to the first captured frame, not to the menu/startup delay. Disable **Record Game Audio** and confirm the next file has no audio stream.
* Repeat with **Force High TPS** enabled. The on-screen preview must move at normal speed, the Geode final `Frame handoff` line must show `dropped 0` for audio under a normal load, and the final audio must not skip or run ahead of the video. Toggle the setting off and compare duration/sync.
* Verify aspect ratio at the game's native frame size.
* Record the same level twice and confirm `<level>_<id>_2.mp4` is created.
* If ffmpeg fails, confirm an in-game error notification includes a reason and the `.ffmpeg.log` path.
* Play a level with shader effects while recording; confirm the on-screen preview stays upright and playable, while the final video is also upright.

### Frame queue check

* With the default queue depth of 8, play normally and confirm the `Recording requested` line shows `frame queue 8` and the Geode log ends with `Frame handoff: sent ...` including `audio: 48000 Hz/2 ch, sent N samples, produced ..., consumed ..., ring peak ..., dropped 0`.
* To force backpressure, set `Frame Queue Depth` to 1 and record at 1080p/60. Gameplay should remain responsive; video `duplicated` should be greater than zero when the worker falls behind, but the audio `sent` count should still track `produced` and the final audio must not skip.
* Confirm audio `dropped 0` during normal play. The audio worker drains continuously, so a slow video pipe must not cause silence padding or lost samples.
* After a death/respawn, confirm video `dropped` increases only for stale frames, the audio generation resets, and the final video/audio still contains only the surviving attempt.
* Pacing check (the reverted Step 1.2 failure mode): at 4K with the queue full, distinct frames must stay spread over the whole take at the correct speed relative to audio — not compressed into the first part of the file with a frozen tail at EOF. Verify with `mpdecimate` (distinct frames ≈ `captured`) and, if playback timing looks wrong, `freezedetect` (freeze segments should not fill the tail; see the probe commands in the project history). Duplicate holds keep tick order in the queue FIFO; a real frame must never overtake a pending duplicate.

## 6. Regression / compatibility

* EclipseMenu remains installed and unaffected; this mod has no dependency on it.
* Path settings are Linux paths inside the Bottles sandbox and the mod only works under Wine. Native Windows is rejected with a clear notice instead of attempting to launch the bundled Linux helper.
* Mod loads with GD 2.2091 and Geode 6.x in the configured bottle.
* Settings changes take effect on the next recording without restarting GD.
* Only AV1 (`av1_amf`) is selectable; H.264/HEVC are not offered in settings or helper validation.
* **FFmpeg Encode Options** is the only encoder-tuning control, with a **Test FFmpeg Options** button that runs the bundled ffmpeg option-name check. The helper passes the option string through to `av1_amf`; there is no ffmpeg-path or VAAPI-device setting.
* Force-TPS on/off cases (`force-tps-on`, `force-tps-off`) still pass. Compare
  frame count and duration against the previous release before accepting a
  hook-priority change.
* With EclipseMenu installed, enable Speedhack and TPS Bypass, then record and
  stop normally. The video must track simulation time (its gameplay segment
  should match a no-speedhack run), finish cleanly, and leave no stuck
  accumulator. Normal and slow speedhacks (`<= 1x`) now use FMOD lockstep, so
  video and audio durations match and the song stays at normal speed and
  aligned; fast speedhacks (`> 1x`, for example 2x) remain deferred and still
  produce audio shorter than the video. FPS Bypass at the monitor refresh rate
  (for example 180) is a constant and does not change simulation-time capture.
  Do not run EclipseMenu's internal recorder at the same time: both recorders
  rewrite scheduler `dt`, and ordering can only make that deterministic, not
  compatible.
* Check the documented order in `docs/ARCHITECTURE.md`: scheduler first,
  `GJBaseGameLayer::update` last, `GJBaseGameLayer::visit` handing the active
  level to the recorder's render/present path, and PlayLayer/PlayerObject
  lifecycle hooks first. The EclipseMenu before/after anchors are
  optional; the named `Priority::First`/`Last` fallbacks must remain.
* The Geode log must not contain `Failed to set ... hook priority` from this
  mod. That warning means a hook-name string in `onModify` no longer matches
  Geode's generated `[GEODE_MODIFY_NAME]`; the priority silently stayed at
  `Normal`.

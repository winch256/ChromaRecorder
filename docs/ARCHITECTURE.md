# Runtime Architecture (v13)

Wire format, message layouts, and session flow: see `PROTOCOL.md`. This document
covers the runtime process/data-flow design.

## Process boundaries

```
┌──────────────────────── Flatpak sandbox: com.usebottles.bottles ──────────────────────────┐
│                                                                                           │
│  Wine process: GeometryDash.exe                 Native Linux process                      │
│  ┌───────────────────────────────────┐          ┌──────────────────────────────────────┐  │
│  │ Geode + fonphone.chromarecorder       │          │ chromarecorder-helper (native ELF)   │  │
│  │                                   │  spawn   │                                      │  │
│  │ button/keybind → start()          ├─────────►│ bind 127.0.0.1:27183 (video)         │  │
│  │   → v13 handshake                  │   TCP    │ bind 127.0.0.1:27184 (PCM)           │  │
│  │   ← Ack with planned path         │◄─────────┤ plan free output path                │  │
│  │ FMOD DSP → lock-free ring ────────┼─ TCP PCM►│ sample-indexed f32le → temp PCM file │  │
│  │ FBO capture + PBO readback        ├─────────►│ NV12 frames → ffmpeg stdin           │  │
│  │ death/manual restart → discard    ├─────────►│ kill ffmpeg, clear temp files        │  │
│  │   ← fresh Ack (new planned path)  │◄─────────┤ restart ffmpeg, keep session open    │  │
│  │ stop → final markers (both sockets)────────►│ drain PCM, wait ffmpeg, mux FLAC      │  │
│  │ ← FinalStatus / error notice      │◄─────────┤ publish MP4, send status            │  │
│  └───────────────────────────────────┘          │ -c:v av1_amf -rc qvbr (bundled ffmpeg) │  │
│                                                 │ -qvbr_quality_level Q -g GOP           │  │
│                                                 │ -quality P -caq (aq_mode)             │  │
│                                                 │ -preanalysis 1 -motion-boost           │  │
│                                                 │ -c:a flac (lossless)                 │  │
│                                                 └──────────────────────────────────────┘  │
│  /dev/dri/renderD128 (amdgpu, RDNA3)  ← both processes can access it                      │
└───────────────────────────────────────────────────────────────────────────────────────────┘
```

## Why this split

* Geode mods are Windows DLLs; they cannot `fork()`, `exec()`, or call libva directly. Wine's `start /unix` bridges to a native ELF. The mod writes a per-session bootstrap script under the sandbox `/tmp` (`Z:\\tmp` from Wine) so helper/output paths with spaces and shell metacharacters survive the launch; the `start /unix` command line itself stays space-free.
* The helper is bundled under `resources` in the `.geode` and is the only copy the mod uses. It is resolved as `Mod::getResourcesDir() / "chromarecorder-helper"`, converted to a sandbox path, verified to be a regular file before launch (a missing bundled helper fails the start with reinstall advice), and `chmod 0755` is applied in the launch script before exec; a chmod failure is reported as the launch error with no fallback attempt. Path settings are Linux sandbox paths; `Z:\\` and `C:\\` inputs are converted by `sandbox_path` before they reach the helper. The temporary buffer directory is argv-only (`--temp-dir`: `/dev/shm` by default, or `<output-dir>/.chromarecorder-tmp` in Storage mode), so it does not change the v13 wire protocol.
* The encoder stays native so it can use the bundled AMF ffmpeg (inside the `.geode`, with `libamfrt64.so.1`/`libamdenc64.so` beside it) and the sandbox's Vulkan-visible AMD GPU/`/dev/dri` without Wine interop. Bottles' own ffmpeg/VA-API stack is never used.
* Everything runs **inside** the same Flatpak sandbox, so no host process or extra permission is involved. The Windows mod never opens Unix paths itself; the ack carries the planned path and `FinalStatus` reports the path actually written to storage.

## Mod session lifecycle

`Recorder` is a single state machine: `Idle -> Starting -> Recording ->
Finalizing -> Idle`, plus `Aborting`. `start()` does only main-thread work
(validate the level, snapshot settings, convert and validate every sandbox path,
create the output folder, attach the audio DSP, allocate the frame ring, and
create the FBO, present pass, and capture resources) and then hands the session to one owned lifecycle worker (an Arc
task). That worker spawns the helper, connects both loopback sockets, and
completes the v13 handshake; only then does the state become `Recording` and
the started callback fire. `onLayerVisit()`, `renderCaptureFrame()`, and the
auto-stop hooks require `Recording`, so frames and stop timers cannot run
during `Starting`.

`stop()` moves `Recording -> Finalizing` and tears down capture immediately;
the lifecycle worker drains the frame/audio queues and waits for `FinalStatus`
before the state returns to `Idle`. `cancel()` moves `Starting` or `Recording`
to `Aborting`, sets the session abort flags (interrupting connect retries if the
helper is still starting), and discards the attempt. `isBusy()` covers every
non-idle state, so a second start is refused until the previous helper, sockets,
workers, and output path are released. The timer and visual settings used by the
per-frame hooks live in the session snapshot, so changes apply to the next
session only.

### Hook state ownership

State that is tied to a level lives in `GJBaseGameLayer` **Fields**: the
level-done flag, post-end timer, music-wait warning, and frame timestamps. A
new `PlayLayer` therefore starts with zeroed timing, while `resetLevel()` resets
the same fields explicitly for a respawn. The `PlayLayer` hooks use
`geode::cast::modify_cast` to reach the base layer's fields.

Cross-hook session state lives in `Recorder`: the deferred REC start, the
`isRenderingToFbo()` flag that the visit hook reads for the nested FBO draw, the
`m_captureRenderedSinceVisit` flag that lets `visit()` present a capture render
without rendering the scene a second time, and `m_fboRendered` for initial and
capture-rate preview presentation. The FBO-render flag is set with a scope
guard, so an early return cannot leave it set; capture-since-visit and last-FBO
state are cleared on start, discard, and teardown. The force-TPS accumulator is
also in `Recorder`
because `CCScheduler` is a `CCObject` rather than a `CCNode`, so Geode cannot
attach `Fields` to it.

### Hook ordering

Hook priorities are explicit in `onModify` so capture order does not depend on
registration order. The named `Priority::First`/`Last` values give a
deterministic order when no other mod is installed; optional before/after
relationships against `eclipse.eclipse-menu` keep that order explicit when
EclipseMenu (1.10.2) is loaded. EclipseMenu is a compatibility anchor only, not
a dependency: if it is absent, the before/after call returns `Err` and the named
fallback remains.

* `CCScheduler::update` runs first (`Priority::First`, before EclipseMenu).
  The EclipseMenu anchor is load-bearing here: its FrameStepper hooks the
  scheduler at `FIRST_HOOK_PRIORITY` (`-0x500000`), far earlier than the named
  `Priority::First` (`-3000`), and the before relationship moves this hook ahead
  of it. Force-TPS must wrap the whole scheduler pass: a `scheduleSelector`
  callback runs after all update targets and cannot replace `dt` for them. The
  hook is active only while `isRecording() && forceTps()`, and the accumulator
  resets whenever either condition is false or a level resets.
* `GJBaseGameLayer::update` runs last before the vanilla simulation body
  (`Priority::Last`, after EclipseMenu). It sees the final `dt` that reaches
  the simulation, including speedhack/TPS-bypass scaling. It computes whether
  a capture tick is due, calls the vanilla simulation update, and renders the
  capture into the FBO on that same tick. Capture cadence therefore always
  follows the simulation even when several update ticks occur between display
  visits. A scheduled selector would run after the current update target, so
  this stays a hook.
* `GJBaseGameLayer::visit` hands the active `PlayLayer` visit to
  `Recorder::onLayerVisit()`, which owns presentation. If a capture rendered
  since the previous visit it presents that FBO without rendering the scene
  again. On non-capture display frames it either renders/presents a
  preview-only frame or repeats the last FBO when `preview-at-capture-rate` is
  on. The FBO render's nested `node->visit()` is detected by
  `isRenderingToFbo()` and falls through to the vanilla `visit()`. Only the
  active `PlayLayer` is intercepted; other layers visit normally.
* `PlayLayer` lifecycle hooks and `PlayerObject::playerDestroyed` run first
  (`Priority::First`, before EclipseMenu). The death notification happens before
  another mod can trigger a respawn, and level-done/timing resets, the
  previous-attempt discard for a level reset, and recording stops happen after
  other completion/reset/quit handlers return.

Ordering can make concurrent hooks deterministic, not compatible: running a
second internal recorder that also rewrites scheduler `dt` at the same time is
still unsupported.

## Capture path (adapted from EclipseMenu)

1. `start()` allocates a bounded ring of `Frame Queue Depth` NV12 pixel buffers (default 8), an FBO with an RGBA8 scene texture, and a 5-buffer pixel-pack-buffer ring (slots hold separate Y and UV pack buffers). It also holds full-size Y (`GL_R8`) and half-size UV (`GL_RG8`) conversion targets plus `#version 120` fullscreen-triangle programs for Y, UV, and the passthrough present pass. The present pass, NV12 conversion, and PBO setup are all required: if any fails, `start()` tears the session down and returns an error before the queue is allocated or the handshake completes — there is no fallback capture path. It returns as soon as that main-thread preparation is done; the helper launch and socket handshake run on the lifecycle worker. Frames are not captured until the session reaches `Recording`.
2. If **Record Game Audio** is enabled, `AudioCapture` attaches a pass-through custom DSP to FMOD's master channel group. It copies audio unchanged to the speakers and publishes the final stereo mix into a 16-second lock-free `AudioQueue` ring without allocating or blocking on the audio thread. The audio worker stays gated until the first real video frame is published; at that point the ring is cleared at the producer's current head, so startup pre-roll is discarded and sample 0 matches video frame 0.
3. Orientation is fixed. The scene is rendered with the director's current (normal) projection and no shader-layer transform. The NV12 conversion shaders flip v so the vertical flip happens in the conversion pass (video row 0 is the scene top). The present pass samples the scene texture bottom-up, so the screen is upright. There is no protocol orientation flag: v11 removed `FlipVertical` and orientation is constant.
4. Capture scheduling and the per-tick pipeline:
   * On a capture tick, `GJBaseGameLayer::update` renders the layer into the FBO with the normal projection after the vanilla simulation update (the nested `node->visit()` falls through to the vanilla visit via the `isRenderingToFbo()` guard), harvests the previous PBO, and converts/issues the current readback. Each simulation capture tick therefore becomes its own rendered frame even when several update ticks occur between display visits (for example Force TPS runs 240 Hz substeps on a laggy display). `visit()` / `onLayerVisit()` only presents the latest FBO on the next display frame; it does not render a capture frame a second time. The capture-since-visit state is cleared on the visit, and all capture/preview state is cleared on stop, cancel, discard, and teardown.
   * **Preview policies:** in the default display-rate mode, non-capture display frames render the scene into the FBO and present it with no capture logic. With `preview-at-capture-rate`, non-capture frames skip the scene render, conversion, and readback, and present the last FBO instead (rendering it once before the first capture tick so the screen is not blank). Capture renders happen in the update path, so preview-at-capture-rate lowers preview GPU load without coalescing capture ticks. This repeats cleanly at 120/240 Hz (multiples of 60) but judders at 144 Hz since 144/60 is not an integer; there is no divisor mode.
   * **Per-tick capture logic:**
     * poll the oldest in-flight PBO with a zero-timeout `glClientWaitSync`; if it
       completed, copy it into a free ring slot with `glGetBufferSubData` and
       publish that slot (otherwise queue a duplicate marker),
     * two conversion passes (BT.601 limited-range Y at full resolution, UV at
       half resolution from the averaged 2x2 block) render the scene texture
       into the Y/UV targets, then `glReadPixels` issues per plane (`GL_RED`
       for Y, `GL_RG` for UV, whose byte pairs are NV12's interleaved Cb,Cr)
       into the slot's pack buffers. Insert one `glFenceSync` after the
       readbacks and `glFlush` so the GPU can work on it while the game
       continues. The conversion's v-flip keeps plane row 0 equal to the scene
       top and video row 0,
     * the frame is collected on a later tick, so the game thread never waits for
       `glReadPixels`.
     * A full PBO ring still renders a preview-only frame so the screen does
       not freeze and counts `pboNoFree`.
   This NV12+PBO path is the only capture path. If the present pass, NV12
   conversion, or PBO setup fails at `start()`, recording start fails with an
   error notification instead of falling back.
5. If every slot is still owned by the worker, the producer queues a tiny duplicate marker instead of capturing; the worker re-sends its latest frame from a dedicated swapped buffer with the next index. That buffer lets the worker release the ring slot immediately, so depth 1 still captures new frames whenever the worker catches up. A PBO frame that is not ready by the next tick also becomes a duplicate marker. Discards invalidate queued frames, the remembered frame, and any in-flight PBOs with a generation counter. Real frames and duplicate markers share one FIFO (`FrameQueue::m_ready`) in tick order, and `waitAsync()` pops only the front: a queued duplicate hold is never overtaken by a later real frame. This ordering is a correctness invariant, not an optimization target — the reverted Step 1.2 counter that prioritized real frames over pending duplicates compressed gameplay into the first ~39 s and left a frozen tail at EOF (see the Step 1.2 result in the project history).
6. The video and audio workers own separate sockets; no ffmpeg code runs in the game process. PCM is streamed continuously with a monotonic sample index instead of being paced by video frame index, so stalls cannot cause silence padding or dropped samples after capture begins. The helper writes each contiguous chunk to the selected temporary directory (`/dev/shm` in RAM mode) and muxes by sample timing without `-shortest`. Geode logs a final `Frame handoff: sent ...` line with frame and audio counters.
7. `LevelInfoLayer`'s small top-left **REC** button sets a pending flag then calls vanilla `onPlay()`. `PlayLayer::onEnterTransitionDidFinish()` consumes it and calls `startRecording()`, with a `GJBaseGameLayer::update()` fallback in case the scene hook runs before `PlayLayer::get()` is set. The keybind instead resets `PlayLayer` to the start then records; pressing it again stops and finalizes the session.
8. Any outermost level reset while recording discards the previous attempt: a death respawn (`resetLevel()` after `playerDestroyed`), a checkpoint respawn (`loadFromCheckpoint()`), and a manual restart alike. Manual restarts reach `resumeAndRestart()` (pause-menu Restart / the `R` shortcut) and forward to `resetLevelFromStart()`/`fullReset()` or `resetLevel()`, so all of those entry points are hooked and a main-thread depth counter (`LevelResetScope`) makes only the outermost exit discard -- nested resets on one stack would otherwise send a second, empty discard to the helper. The discard resets capture timers, requests a PCM ring clear, and asks both workers to discard the failed attempt. A shared generation is sent in the video reset payload and in the audio reset marker; the helper drops stale samples, clears its temporary buffers, restarts ffmpeg, and resumes frame/sample index 0. Resets that run while idle (the recording keybind resets to the beginning before starting) discard nothing.
9. On stop, the recorder flushes the last in-flight PBO (bounded 100 ms) while the session is still `Recording`, then the video worker drains published frames and sends the final-frame marker while the audio worker drains the DSP tail and sends the audio final marker. The helper waits for both, finishes video encoding, muxes FLAC in the temporary directory, removes the intermediate video/PCM, publishes the MP4 (a same-filesystem hard-link/unlink move when possible, otherwise an exclusive copy), then returns the actual final path for the in-game notice.
10. When `levelComplete()` fires, `endscreen-seconds` acts as a minimum delay. With **Wait for Music End** enabled (default), `GJBaseGameLayer::update()` polls `FMODAudioEngine::m_backgroundMusicChannel->isPlaying()` and only stops once that channel group is no longer playing. With it disabled, recording stops as soon as the delay expires. If the engine or channel group is unavailable, the mod logs one warning and falls back to the fixed delay. There is no timeout: an endless music channel keeps recording until the keybind stops it.

## Frame timing

When `force-tps` is enabled, `CCScheduler::update` consumes real elapsed time in fixed `1/240` s substeps. Simply replacing `dt` with `1/240` would advance game time four times too slowly at 60 fps while FMOD audio stayed in real time; substepping raises simulation precision without slowing the preview or making the PCM ring overflow. `m_gameState.m_timeWarp` plus an accumulator gate then emits frames at the configured output FPS. High TPS and the PBO copy still cost CPU; TCP backpressure no longer blocks the game thread because the frame queue absorbs bursts and falls back to duplicate frames when full. The PBO readback replaces a synchronous readback stall with a ~0.7 ms `glGetBufferSubData` copy on the next tick.

Frame emission uses simulation time, not wall time: `m_totalTime` accumulates the `dt` the layer receives (so speedhack scaling is already included) and the accumulator emits one frame per `1/fps * m_timeWarp`. PCM is captured from FMOD through a pass-through DSP. During active gameplay, `AudioCapture` uses FMOD pause-and-step lockstep: after each captured DSP buffer it pauses the master channel group, and `GameLayerHook::update` unpauses it once `m_totalTime` catches up with the attempt-relative captured audio time (`AudioQueue::attemptProducedFrames()`). Normal and slow recordings (`<= 1x`, including frame-pacing stalls) therefore follow the simulation clock and produce matching durations; every stop, reset, cancel, and failure path unpauses the master group. Fast speedhacks (`> 1x`) cannot be satisfied by pausing FMOD and remain deferred: video stays on simulation time while audio stays wall-time and shorter. This is a clock-model limitation, not a hook-ordering issue.

## Threading

* **Game/main thread:** hooks, FBO render, PBO issue/poll/copy, reserving/publishing ring slots, settings snapshot, and capture teardown. Never touches a socket and never waits for helper startup or the workers (the stop-time PBO flush is bounded to 100 ms).
* **FMOD audio thread:** calls the pass-through DSP, copies interleaved stereo PCM into the session's lock-free `AudioQueue`, and never allocates or waits on IPC.
* **Lifecycle worker:** one `async::TaskHolder` task per session. It owns spawn (on
  Arc's blocking thread pool), both coroutine connect loops, the v13 handshake,
  the video send loop, and finalization; it waits for the session's audio worker
  before returning to `Idle`.
* **Video worker:** the lifecycle worker itself sends real or duplicate video frames on the video socket, handles discard controls/acks, then waits for the final status.
* **Audio worker:** an `async::TaskHolder` task inside the session. It owns the dedicated PCM socket and scratch buffer. It waits for the first-frame gate, then drains the ring continuously, sends sample-indexed chunks, applies generation resets, and finally drains the DSP tail and sends the audio final marker with the final sample count. The `shared_ptr<Session>` keeps buffers alive until both workers finish; destruction cancels the Arc tasks, stops the queue, and closes the sockets. The FMOD DSP tap itself remains lock-free and never touches the async runtime.
* **Helper process:** one thread reads the video socket, another reads the PCM socket; ffmpeg video encoding runs as a child reading one pipe, then a short second ffmpeg process muxes the temporary video and PCM in the temporary directory (default `/dev/shm`, or a hidden `.chromarecorder-tmp` folder in the output directory in Storage mode). The intermediate video MP4 is written without `+faststart` (only the final mux adds it), and the mux timeout scales with the temporary video size so multi-gigabyte Storage recordings can finish copying/moving the moov atom. Temporary files are created `0600`; stale `chromarecorder-*` files older than 24 hours are swept at helper startup.

## Direct encoding settings

The settings menu passes these values to the helper in the v14 handshake and on the command line:

| Setting | ffmpeg/AMF option | Default | Range/values |
|---|---|---:|---|
| QVBR Quality Level | `-qvbr_quality_level` | 23 | 1-51; higher is higher quality |
| Encoder Preset | `-quality` | Balance | Speed (`speed`), Balance (`balanced`), Quality (`quality`), High Quality (`high_quality`) |
| Pre-Analysis | `-preanalysis 1` (always on; AMF requires it for QVBR) | On | fixed |
| CAQ | `-aq_mode` (`caq`/`none`) | On | Off, On |
| High Motion Quality Boost | `-high_motion_quality_boost_enable` | On | Off, On |
| Keyframe Interval | `-g` | 120 frames (2 s at 60 fps) | 0.5-10 seconds, converted by Output FPS |
| Record Game Audio | v14 handshake rate/channels + audio socket, `-c:a flac -sample_fmt s32` | On | stereo PCM from FMOD master mix |

Preset, CAQ, and High Motion Quality Boost are serialized as semantic
handshake fields and mapped by the helper to the AMF `-quality`, `-aq_mode`,
and `-high_motion_quality_boost_enable` options. The former v13 `preEncode`
byte is now a fixed-zero reserved byte; `-preencode` is not passed because the
AMF runtime reports it incompatible with QVBR. Rate control is always QVBR
(`-rc qvbr -qvbr_quality_level`) with `-preanalysis 1`: AMF refuses to
initialize QVBR with pre-analysis off. The UI restricts the preset to 0-3 and
the flags to booleans; the helper passes malformed values through without
range rejection. The helper prepends the AMF runtime directory to
`LD_LIBRARY_PATH` for the ffmpeg child
only, so FFmpeg's `dlopen("libamfrt64.so.1")` finds the bundled runtime.

Async depth, B-frame depth, and tile layout are not configurable and are not passed to ffmpeg; the helper leaves those options unset so ffmpeg chooses its defaults.

Rate control is fixed at QVBR. Other AMF AV1 options (usage, latency, alignment, the `pa_*` pre-analysis tunables) are intentionally not in the UI because they are low-level or need a different rate-control design. `av1_amf` accepts the NV12 system frames directly, so there is no `hwupload` filter, and AMF on Linux initializes through Vulkan, so the sandbox needs a visible AMD Vulkan ICD in addition to `/dev/dri`.

## Failure handling

| Failure | Behavior |
|---|---|
| Start requested while busy | `start()` returns false with a state-specific message; the active session's port/output are never reused. |
| Spawn/bootstrap failure | Lifecycle worker reports the error, tears down main-thread capture on the next frame, returns `Starting` to `Idle`, and never starts capture. |
| Connect/handshake failure | Same as spawn failure: error notification before any frame is captured, no helper session left behind. |
| Cancel while `Starting` | Session abort flags interrupt both connect retries; if the handshake already won the race the socket is aborted; no MP4, status, or log artifact is produced. |
| Helper cannot bind/port busy | Status JSON is written under the per-mod diagnostics directory; the mod shows an error notification with that directory. |
| Handshake rejected | Helper sends rejected ack; mod reports error. |
| Socket error mid-recording | Mod stops capture and reports an error; the helper discards the temporary video and leaves no MP4, status, or log artifact. |
| Temporary directory unusable | Helper rejects the handshake before Ack and writes a status file naming the directory error; mod reports the failed start. |
| Temporary storage full | PCM write or ffmpeg failure is reported as `temporary storage full in <dir>`; no partial MP4 is published and temporary files are removed. |
| Client goes quiet / watchdog expiry | Helper aborts within the quiet-period timeout; no MP4, status, or log artifact. |
| `FINAL` count mismatch | Helper rejects the commit, reports over the live socket, and leaves no artifact. |
| Audio socket error | Audio worker requests a full abort; both streams are discarded and no MP4 is published. |
| Abort before PCM handshake | Helper watches the video socket while waiting for audio and exits silently, leaving no MP4, status, or log artifacts. |
| Discard control fails | Helper sends a rejected ack or closes; mod stops capture and shows an error. |
| PBO setup fails | Recording start fails with an error notification (`Capture setup failed: PBO ring creation failed`); the session is torn down before the queue or handshake. |
| NV12 conversion setup fails | One warning with the reason (shader compile/link, incomplete FBO, odd dimensions, or GL error), then recording start fails with an error notification carrying that reason; the session is torn down as above. |
| Present pass setup fails | One warning with the shader/FBO reason, then recording start fails with an error notification carrying that reason; the session is torn down as above. |
| ffmpeg exits non-zero | Helper sends reason + ffmpeg exit code and writes diagnostic `.status.json`/`.ffmpeg.log` under the per-mod diagnostics directory; the mod shows an error popup with the log path. |
| Audio mux fails | Video encode result is discarded; helper reports the mux error and no partial MP4 is stored (diagnostic files may remain). |
| GD crashes/quits | Hooks stop the session; helper's idle timeout cleans up orphans. |
| File already exists | Helper plans `<name>_2.mp4`, `_3.mp4`, … in the ack and copies the finalized video+audio MP4 there, returning the actual path in `FinalStatus`. |

## Extension points

* **Performance:** the bounded frame queue (default depth 8), `/dev/shm` or Storage-backed video/audio buffering, and 5-buffer PBO readback are in place. The earlier single-render deferral was based on 1080p/60 numbers where the FBO render was 0.16–0.18 ms p50 and the PBO copy dominated. That was superseded by the 2026-12-16 4K60 DEGAUSS A/B: suppressing the preview dropped mean GPU busy 73.1 → 60.0 and duplicates 13.0% → 5.8%, showing the extra scene render is the largest recorder-side GPU cost at 4K. Capture renders once per simulation tick in the update path, so display lag cannot turn capture ticks into synthetic duplicates; the single-render design was validated at 93.6–94.0% captured / 6.0–6.4% duplicated on 4K DEGAUSS (the level itself saturates the GPU at its peak), matching the preview-suppressed run rather than the rejected 95–100% target. `preview-at-capture-rate` can lower preview load further on >60 Hz displays where the capture FPS is a divisor of the refresh rate; 144 Hz judders and remains a documented limitation.
* **Audio:** v9 makes PCM authoritative: a pass-through DSP feeds a lock-free ring, a dedicated socket carries monotonic sample-indexed chunks, and the helper muxes 32-bit FLAC by sample timing. Source-track separation is out of scope.
* **Session abort:** leaving a level sends `kAbortFrameIndex`; the helper kills ffmpeg, deletes the temporary buffers and exits without publishing a video or status file. This is distinct from the respawn discard, which restarts ffmpeg inside the same session.
* **Other codecs:** would require reintroducing codec selection and protocol validation; intentionally out of scope for this prototype.

# Single-render capture (Phase 3b) — implementation plan

Status: implemented and validated; remains opt-in (default off)
Date: 2026-12-16
Base: `87177f9` (v0.10.1, protocol v11)
Origin: Phase 3b in `docs/ROADMAP.md` at `4da0cd9`, deferred 2026-12-06

## Decision

**Go, with a capped target.** Reopen 3b as an opt-in single-render path and
validate it against the 4K DEGAUSS A/B. The target is the Hide-Preview result
(~94% captured, ~6% duplicated), **not** 95–100%. The residual gap on DEGAUSS is
the level's own GPU load, which no recorder-side render change can remove.

Do not start if the goal is to close the DEGAUSS 95% gate. Do start if the goal
is normal-play parity with the bot + Hide-Preview result, plus removal of the
`ProjectionDelegate` and `ShaderLayer` flip hacks.

The plan includes a second, independent setting, **`preview-at-capture-rate`**,
for displays above the capture FPS. It is the only way to keep the
Hide-Preview-equivalent GPU saving on a >60 Hz display; see the load model
below. It changes the preview to the capture rate and is therefore opt-in, not
the default.

## Evidence (2026-12-16 measurement)

Same 4K60 NV12 run, same 2926-frame bot route, only Hide Preview changed:

| Run | Captured | Duplicated | not-ready | no-free | pbo copy p50/p95 |
|---|---:|---:|---:|---:|---:|
| DEGAUSS, preview ON | 2547 (87.0%) | 379 (13.0%) | 380 | 375 | 1.279/2.559 ms |
| DEGAUSS, preview OFF | 2755 (94.2%) | 171 (5.8%) | 172 | 167 | 1.151/1.919 ms |
| Power Point, preview ON | 6173 (100%) | 0 | 1 | 0 | 1.023/1.151 ms |

GPU busy (`gpu_busy_percent`, 200 ms samples):

| Run | mean | p50 | p95 | heavy | light |
|---|---:|---:|---:|---:|---:|
| idle (no recording) | 72.2 | 100 | 100 | **99.9** (10–41 s) | 41.4 |
| DEGAUSS, preview ON | 73.1 | 100 | 100 | **100.0** (10–46 s) | 54.5 |
| DEGAUSS, preview OFF | 60.0 | 77 | 100 | **88.8** (10–46 s) | 31.3 |
| Power Point | 21.3 | 18 | 29 | 24.0 (10–46 s) | 16.2 |

Phase windows are approximate (the sampler start relative to the take start was
not logged). Peak 36–46 s is 100% with preview ON and 99.6% with preview OFF.

Interpretation:

- The level alone saturates the GPU for ~31 s. The recorder is not the sole
  cause of the GPU problem.
- The preview render is the largest recorder-side GPU cost: removing it drops
  mean busy 73.1 → 60.0 and halves duplicates 13.0% → 5.8%.
- A single scene render still saturates the peak (99.6%) and duplicates 5.8%;
  that residual is the level.
- `no-free ≈ not-ready − 5` in both DEGAUSS runs: the 5-buffer PBO ring is fully
  backed up, so the stalls are multi-frame GPU backlog, not short fence
  overruns. This is consistent with the neutral 3 ms bounded poll.
- Power Point at 4K uses 16–29% GPU and captures 100%. The pipeline is fine on a
  normal level.

The original 3b deferral used 1080p data where `render` p50 was 0.16–0.18 ms and
`pbo copy` 0.70 ms, concluding the copy was the larger cost. That comparison is
superseded: at 4K the extra scene render is the largest recorder-side GPU cost.

**Display refresh was not recorded in this run.** The 94.2% Hide-Preview result
corresponds to 60 scene renders/s (capture only, no preview). That matches 3b's
display-rate preview only when the display is 60 Hz, or in
`preview-at-capture-rate` mode. See the next section.

## Load model vs display refresh

Let `R` = display refresh, `F` = capture (output) FPS, normally 60.

| Mode | Scene renders / s | Present passes / s | 60 Hz | 120 Hz | 144 Hz |
|---|---|---:|---:|---:|
| Today (preview + capture) | `R + F` | `R` | 120 | 180 | 204 |
| 3b, render every display frame | `R` | `R` | 60 | 120 | 144 |
| 3b, `preview-at-capture-rate` | `F` | `R` | 60 | 60 | 60 |
| Hide-Preview (current) | `F` | 0 | 60 | 60 | 60 |

Consequences:

- At 60 Hz, display-rate preview and capture-rate preview are the same.
- At 120 Hz, rendering every display frame still does 120 scene renders/s —
  more than the 60 scene renders/s in the Hide-Preview run. 3b with default
  display-rate preview will land **between** 87% and 94%, not at 94%.
- `preview-at-capture-rate` is what makes 3b's load match Hide-Preview at
  >60 Hz, and what makes the ~94% target meaningful there.

## Scope

In scope:

- A single-render capture path: render the scene once into the FBO, present that
  FBO to the screen, and read back the same render for video.
- `preview-at-capture-rate`: on non-capture frames, present the last FBO without
  re-rendering the scene, converting, or reading back.
- Removal (or conditionalization) of the inverted capture projection and the
  `ShaderLayer` flip.
- Hidden settings `single-render` and `preview-at-capture-rate` for A/B,
  rollback, and user choice.
- Measurement and documentation.

Out of scope:

- Reducing the game's own GPU load (resolution scaling, level settings).
- Encoder/transport changes, protocol changes, helper changes.
- Changing the output format (NV12 stays the only path).
- Step 2.7 sparse tick-indexed CFR.
- Driving the capture tick from vsync; the capture tick stays simulation-time
  based.

## Design

### 1. Settings and rollback

- Add `single-render` to `mod/mod.json` as an advanced/hidden bool, default
  **off** during validation. Snapshot it in `RecorderSettings` via
  `buildRecorderSettings` (same pattern as `hide-preview`).
- Add `preview-at-capture-rate` as an advanced bool, default **off**. It is only
  meaningful when `single-render` is on; when `single-render` is off, it is
  ignored (the old path has its own preview).
- When `single-render` is off, the current double-render path is unchanged
  (including the `ProjectionDelegate` and `ShaderLayer` flip).
- When `single-render` is on, the new path runs. If the present resources fail
  to initialize, log a warning and fall back to the old path for that session
  (install the projection delegate as the old path does), or fail start with a
  clear error. Prefer fallback for the prototype.
- After the gates pass, decide separately whether to make `single-render` the
  default and remove the old path. Do not combine those in this step.

### 2. Capture scheduling and preview refresh policy

Today `captureFrame()` runs in `GJBaseGameLayer::update` before the simulation
and before render, and does poll/copy/reserve + FBO render + NV12 + readback.

New flow:

- `GJBaseGameLayer::update` keeps the frame accumulator. When a capture tick is
  due, call `Recorder::requestCapture()` instead of `captureFrame()`. The request
  is a main-thread flag (`m_capturePending`), not a render.
- `GJBaseGameLayer::visit` owns the render. If recording and `single-render` and
  this is the active `PlayLayer`:
  - **Capture tick (`m_capturePending`):** render the scene into the FBO, run
    the capture logic (poll/copy the oldest PBO, reserve/publish the queue slot,
    NV12 conversion, issue the readback, insert the fence, `glFlush`), then
    present the FBO unless `hide-preview`. Clear `m_capturePending`.
  - **Non-capture frame, display-rate preview (default):** render the scene into
    the FBO and present it. No capture logic.
  - **Non-capture frame, `preview-at-capture-rate`:** skip the scene render,
    conversion, and readback; present the last FBO unless `hide-preview`. If no
    FBO has been rendered yet (first frames before the first capture tick),
    render and present once to avoid a blank frame.
  - **`hide-preview`:** skip the present. On non-capture frames, also skip the
    scene render (both preview modes), since nothing is displayed.
- Otherwise, call the original `GJBaseGameLayer::visit()`.
- Recursion guard: the FBO render calls `node->visit()` while inside the visit
  hook. Use the existing `m_capturing` flag: the hook checks `isCapturing()`
  first and calls the original `visit()` for the nested draw. The current
  `ScopedCaptureFlag` can wrap the FBO render only.
- `m_capturePending` must be cleared on stop/cancel/teardown and when not
  recording, so a paused/minimized frame cannot leave a stale capture.
- If the PBO ring is full on a capture tick, still render (for presentation) but
  skip the readback and count `pboNoFree`. Do not skip the render when the
  preview is visible, or the screen would freeze. If `hide-preview` is on, the
  render may be skipped when no PBO is free, as today.
- No FBO is rendered on non-capture frames in `preview-at-capture-rate`, so the
  scene texture is stable between capture ticks; the previous conversion/readback
  has more time before the next scene render. This reduces FBO-overwrite
  contention relative to display-rate preview at >60 Hz.

### 3. Render / present flow

In `RenderTexture`:

- Split `renderAndIssuePbo()` into:
  - `renderToFbo(node, useCustomProjection)`: bind the capture FBO, set the
    viewport, optionally install the old custom projection, call `node->visit()`,
    record `render` timing, restore the FBO/viewport.
  - `issuePbo(slot)`: run NV12 conversion, bind the Y/UV pack buffers, issue the
    two `glReadPixels`, insert the fence, `glFlush`, mark `pbo.pending`, restore
    state.
  - `present()`: bind the default FBO, draw the scene texture with a dedicated
    fullscreen program, restore state.
- The new path calls `renderToFbo(node, false)` (use the director's current
  projection), then `issuePbo()` on capture ticks, then `present()`.
- The old path keeps `renderToFbo(node, true)` + `issuePbo()` and the existing
  projection delegate.
- `present()` uses NDC coordinates (no projection matrix), a fullscreen
  triangle/quad, and the existing fullscreen vertex shader if practical. Add a
  present fragment shader in `createNv12Resources()` or a sibling setup.
- Save/restore all state the rest of the scene depends on: current program, VAO,
  array buffer, active texture, texture binding, blend enable/function, depth
  test, scissor, cull face, color mask, viewport. Follow the existing
  `runNv12Conversion` state-save pattern.
- `present()` must draw to the FBO that was bound before the capture FBO (the
  default/screen FBO), not a hard-coded 0, because Wine may use a wrapper FBO.
- Present inside the layer's visit, so scene siblings (UI, pause button, etc.)
  draw on top afterwards. Do not present after the whole scene.

### 4. Orientation and color

- Render the FBO with the normal projection (no inversion). Shader layers draw
  normally; remove the capture-only `ShaderLayer` flip for this path.
- `glReadPixels` reads bottom-up. With a normal render, plane row 0 would be the
  bottom of the scene, i.e. upside down for the encoder. Flip `v` in the NV12
  conversion shader (`texture2D(scene, vec2(uv.x, 1.0 - uv.y))`, or equivalent
  vertex UVs). Do not add a protocol flag: v11 removed `FlipVertical`, and the
  orientation is now constant.
- `present()` uses the natural bottom-up mapping (quad bottom samples `v=0`), so
  the screen is upright.
- Color: the FBO is RGBA8. Verify the present is a passthrough (no sRGB or
  color-space shift) against the current preview and the existing golden frames.
  If a shift appears, handle it in the present shader or texture format, not by
  changing the encoder path.

### 5. Hooks

- `GameLayerHook::update`: replace the direct `captureFrame(PlayLayer::get())`
  call with `requestCapture()` when `single-render` is on; keep the old call
  when off.
- `GameLayerHook::visit`: add the single-render branch described above, including
  the display-rate vs `preview-at-capture-rate` non-capture branches. Keep the
  existing `hide-preview` behavior for the old path.
- `ShaderLayerHook::visit`: flip only when `!singleRender()` and
  `isCapturing()`; no flip on the new path.
- `start()`: install `ProjectionDelegate` only when `!singleRender()`.
- `teardownCapture()`: restore/delete the delegate only if it was installed;
  clear `m_capturePending` and any `lastFboValid` state.
- Compare `this` with `PlayLayer::get()` in the visit branch so editor/other
  `GJBaseGameLayer` instances are not captured.

### 6. Hide Preview

- On the single-render path, `hide-preview` skips `present()` but still renders
  into the FBO on capture ticks for video. The screen freezes/hides, as today.
- On non-capture frames with `hide-preview`, skip the FBO render entirely (both
  preview modes).
- It is **no longer a performance setting**: it skips only the fullscreen present
  pass at 60 Hz, not a scene render. The old description ("Avoids double-rendering
  during FBO capture") becomes false.
- Keep it during the 3b prototype because the old path still uses it and the
  Hide-Preview 94.2% run is the baseline proxy.
- After the old path is removed: either delete the setting (no playtest case uses
  `hidePreview`; only code/docs do), or repurpose/rename it as a plain visibility
  option ("Hide Game While Recording"). Do not use it as a performance lever in
  future comparisons.
- Update the setting description and `docs/PLAYTEST.md`/`docs/TESTING.md`
  references accordingly.

### 7. High-refresh, pacing, and FBO contention

- **120/240 Hz:** 60 fps preview repeats each captured frame 2×/4× cleanly, so
  `preview-at-capture-rate` has no judder from the refresh ratio.
- **144 Hz:** 60 does not divide 144 (`144 / 60 = 2.4`); frames would be held 2
  or 3 refreshes unevenly. Do not claim universal ">60 Hz" support. Options:
  document the limitation and/or warn when `R % F != 0`; a later "preview at a
  divisor of refresh" mode (e.g. 72 fps on 144 Hz) would be separate work.
- **Tick alignment:** the capture tick is simulation-time-driven, not vsync-driven.
  At 120 Hz the ticks should land every other frame under normal speed, but
  speedhack/timewarp or drift could make the repeat pattern uneven. Verify normal
  play and force-TPS; if needed, align the preview to display frames or restrict
  the mode.
- **Latency:** `preview-at-capture-rate` lowers the preview to the capture FPS and
  raises input-to-photon latency (up to ~16.7 ms at 60 fps vs ~8.3 ms at 120 Hz).
  This is a real playability change in a rhythm game; default off.
- **UI/scene siblings:** nodes outside `PlayLayer` still draw at `R`, so the
  screen may mix a 60 fps game layer with 120/144 Hz UI. Note in the setting
  description.
- **Present cost:** the fullscreen present still runs every display frame; only
  the game-layer scene render is skipped on non-capture frames.
- **FBO contention:** rendering every display frame at >60 Hz overwrites the
  scene texture more often while a conversion/readback may be in flight.
  `preview-at-capture-rate` avoids that on non-capture frames. If the default
  display-rate mode shows new stalls, add ping-pong scene FBOs or a capture-only
  copy pass only if measurement justifies it.

### 8. Audio / tick alignment

- Capture now happens after the simulation and after the update hook, not before
  it. The video frame now reflects the state the screen shows for that frame,
  instead of the previous tick's state. This may shift A/V alignment by one
  tick.
- Keep the audio gate in `alignAudio()` tied to the first issued readback.
- Verify with `flat-audio` and a manual 4K A/B. If the shift is audible or
  measurable, adjust the gate/tick mapping; do not silently accept it.
- `preview-at-capture-rate` does not change which ticks are captured or the
  output FPS; it only repeats the last FBO on non-capture display frames.
- **Measured (2026-12-16):** the post-update shift is real at sub-frame level,
  but it is one simulation tick, not a full mux shift. Cross-correlating
  background motion in `flat-audio` (legacy) vs a single-render A/B shows the
  single-render visual content ahead by about 0.2–0.35 output frames
  (~3–6 ms), consistent with one 240 Hz Force-TPS substep (~4.2 ms) or one
  ~180 Hz display update with Force TPS off. In repeated runs the completion
  sound onset stayed at the same audio sample (`6.415306 s`, frame 384.918)
  in both paths, so the audio gate did not systematically move by a matching
  tick. The isolated 512-sample audio-block variance seen once is async audio
  callback jitter, not repeatable path behavior. No gate change was made; the
  single-render path now captures the post-update state (removing the legacy
  pre-update tick lag), and 4K manual A/B sync remains clean.

## Implementation steps

1. `mod/mod.json`, `recorder.hpp`, `recorder.cpp`:
   - add `single-render` and `preview-at-capture-rate` settings and
     `RecorderSettings` fields.
   - add `requestCapture()` / `m_capturePending` / `singleRender()` /
     `previewAtCaptureRate()`.
2. `RenderTexture` (`recorder.cpp`):
   - split `renderAndIssuePbo` into `renderToFbo` + `issuePbo`.
   - add `present()` and present resources.
   - add the v-flip to the NV12 conversion shader.
   - keep the old custom-projection path behind a parameter.
   - track whether a valid FBO has been rendered for repeat presentation.
3. `main.cpp` hooks:
   - update: `requestCapture()` vs `captureFrame()`.
   - visit: single-render capture-tick / display-rate / capture-rate branches,
     recursion guard, `hide-preview` handling, `PlayLayer` check.
   - `ShaderLayer` flip conditional.
4. `Recorder::start` / `teardownCapture`:
   - conditional projection delegate.
   - clear pending flag and last-FBO state.
   - fallback/error handling for present setup.
5. Docs: `ARCHITECTURE.md` (capture path, hook order, orientation, preview
   modes), `TESTING.md` (A/B procedure and gates), `README.md`
   (settings/behavior), and replace the deferred note at `ARCHITECTURE.md:204`.
6. Build and install; run the gates below.

## Risks and mitigations

| Risk | Mitigation |
|---|---|
| A/V shift from post-update capture | `flat-audio` + manual 4K sync check; adjust gate if needed |
| One-frame display latency | Render/present in the same visit; no pre-update FBO presentation |
| Present state leaks into UI/scene | Full GL state save/restore; golden-frame and UI checks |
| Color/sRGB difference through FBO | Visual/golden-frame check; fix in present shader/format |
| Recursion in visit | `m_capturing` guard; nested call goes to original |
| Pending flag leaks on pause/stop | Clear in stop/cancel/teardown and when idle |
| FBO overwrite while readback in flight | Measure; add ping-pong or capture copy only if needed; capture-rate mode avoids non-tick overwrite |
| >60 Hz display regression / judder | Explicit `preview-at-capture-rate` opt-in; test 120 Hz (clean) and 144 Hz (judder); default off |
| Capture-tick vs display-frame misalignment | Test normal + force-TPS + speedhack/timewarp; restrict mode if uneven |
| Lower preview FPS / latency in rhythm game | Default off; document tradeoff; human feel check |
| Shader layers/camera transforms differ | Visual matrix: shader levels, zoom, shake, pause/complete |
| GPU peak still saturates | Accept ~94% on DEGAUSS; do not chase 100% with recorder changes |
| Present shader setup failure | Fall back to the old path (or fail start clearly) |

## Test plan and gates

Baseline: current v0.10.1, same bot route, 4K60, Force TPS on, queue depth 8,
audio on, timing logs on. **Record display refresh and output FPS for every
run.**

1. **Build/install/preflight:** `./container/build-all.sh`,
   `./scripts/install.sh`, `./container/preflight.sh`.
2. **4K DEGAUSS A/B, display-rate preview:** single-render OFF vs ON, same
   2926-frame bot route, preview visible. Record captured, duplicated, not-ready,
   no-free, pbo copy, render, and GPU busy.
   - At 60 Hz: pass = captured ≥ 93.0% (target ~94%, within ~1 point of the
     94.2% hide-preview result), duplicated ≤ ~7%, no new GL errors.
   - At >60 Hz: report the result but do not expect 94%; scene renders are `R`
     rather than `F`. This is the baseline for the next item.
3. **4K DEGAUSS `preview-at-capture-rate` A/B:** same route, single-render ON,
   `preview-at-capture-rate` OFF vs ON. This is the mode expected to match
   94.2% on 120/240 Hz. Pass = captured ≥ 93.0%, duplicated ≤ ~7%, no new GL
   errors.
4. **4K Power Point:** 100% captured, 0 duplicates, both preview modes.
5. **1080p regression:** DEGAUSS and a shader-heavy level, preview ON and OFF.
6. **Visual matrix:** `auto-shader` golden frame (orientation/color), shader
   levels, camera zoom/shake, pause menu, level-complete screen, UI overlays.
7. **Playtest matrix:** all 27 current cases, especially `auto-shader`,
   `pbo-readback`, `pbo-queue1-audio`, `queue-depth-1`, `death-discard`,
   `manual-restart`, `quit-abort`, `abort-mid-recording`, `flat-audio`.
8. **Audio sync:** `flat-audio` plus a manual 4K A/V check.
9. **Gameplay impact:** add a temporary game-frame-delta log (with/without
   recording, display-rate vs capture-rate preview) if the complaint is stutter;
   confirm no regression.
10. **Hide Preview on the new path:** still captures, screen hidden, captured
    rate matches or beats the old path; it no longer saves a scene render at
    60 Hz.
11. **High refresh pacing:** if available, 120 Hz and 144 Hz with 60 fps capture;
    check clean 2× repeats at 120 Hz and document judder at 144 Hz. Check
    speedhack/timewarp tick alignment.

Stop rule: if the 4K DEGAUSS result is below ~92% captured in the mode matching
the display (display-rate at 60 Hz, or `preview-at-capture-rate` at >60 Hz), or
visual/audio regressions appear, keep the old path, document the result, and
leave 3b deferred.

## Acceptance

- 4K DEGAUSS with preview visible: ~94% captured, ~6% duplicated, no visual or
  audio regression — using display-rate preview at 60 Hz or
  `preview-at-capture-rate` at >60 Hz.
- 4K Power Point: 100% captured, 0 duplicates.
- 1080p and shader-level output unchanged.
- All 27 playtest cases pass.
- No new GL errors, crashes, or Wine-specific failures.
- The old path remains available via `single-render` off.
- `preview-at-capture-rate` defaults off, is documented as a preview-FPS/latency
  tradeoff, and does not claim 144 Hz support without a divisor mode.

## Validation results (2026-12-16/17)

Validated against the v0.11.0 implementation (`f748d46`) with the playtest
harness. Display refresh was not captured in the 4K runs; treat the
display-rate numbers as 60 Hz only if that refresh is confirmed. The
`preview-at-capture-rate` numbers do not depend on display refresh above 60 Hz.

### 4K60 A/B

| Run | Captured | Duplicated | Gate |
|---|---:|---:|---|
| DEGAUSS, single-render, display-rate preview | 2747/2923 (94.0%) | 176 (6.0%) | Pass (≥93.0%, ≤~7%) |
| DEGAUSS, single-render, `preview-at-capture-rate` | 2743/2923 (93.8%) | 180 (6.2%) | Pass |
| DEGAUSS, single-render, hide-preview | 2735/2923 (93.6%) | 188 (6.4%) | Pass; within run noise of legacy hidden |
| Power Point, single-render, both preview modes | 6173/6173 (100%) | 0 | Pass |

The legacy comparison on the same route remains 87.0% visible / 94.1% hidden
for DEGAUSS. Single-render reaches the Hide-Preview result rather than the
95–100% target that the plan rejected as unrealistic for this level. The
hidden single-render result is 0.5 point below legacy hidden; that is within
run-to-run noise and still above the 93% gate.

### Playtest matrix

| Run | Cases | Result |
|---|---:|---|
| `singleRender: true` | 27 | 26/27 pass |
| `singleRender: true` + `previewAtCaptureRate: true` | 27 | 27/27 pass |

The only first-pass failure was `queue-depth-8`:

```text
duplicated=1 limit=0
PBO readback: polls 442, ready 441, not-ready 1, ...
```

That is one duplicate marker out of 443 frames (0.2%), emitted when a PBO was
not ready. It is the designed pacing behavior, not a lost or corrupt frame, and
is well inside the 4K duplicate gate. Three targeted `queue-depth-8` repeats
with `singleRender` passed with zero duplicates; the second full matrix also
passed. The case's `maxDuplicated: 0` is a legacy threshold and is stricter
than the single-render path's asynchronous readback can guarantee.

### Other checks

- Every matrix job carried the intended `singleRender` /
  `previewAtCaptureRate` flags.
- `auto-shader` golden-frame check passed; no orientation or color regression.
- 120 fps single-render passed (886/888 captured in the targeted run; matrix
  variants 886/889 and 887/888).
- No unexpected GL errors, present-shader fallback warnings, or recorder
  failures. The only `Recorder error:` lines were the expected `bad-device` and
  `busy-port` negative tests.
- No 144 Hz or manual pause/minimize run was part of this matrix. Those remain
  manual checks before changing the default.

**Decision:** keep both settings default-off. The implementation passes the
Phase 3b gates, but the default flip still waits on the objective A/V sync
check, 144 Hz judder, and manual pause/minimize coverage.

## Documentation

- `docs/ARCHITECTURE.md`: capture path, visit-time render/present, orientation
  flip in the conversion shader, hook ordering, preview refresh modes,
  `hide-preview` meaning.
- `docs/TESTING.md`: single-render and `preview-at-capture-rate` A/B procedures
  and gates, including display refresh recording.
- `README.md`: settings/behavior if they become user-visible.
- `docs/ARCHITECTURE.md:204`: replace the 1080p-only deferral note with the 4K
  evidence and the capped outcome.

## Open questions

- Is +7 points on DEGAUSS worth the implementation risk? (Current answer: yes
  for normal-play parity; no if 95%+ is required.)
- Does the game's frame pacing improve, or only the capture rate? Needs the
  frame-delta log.
- What display refresh was used for the 2026-12-16 measurement? If >60 Hz, the
  94.2% Hide-Preview proxy corresponds to `preview-at-capture-rate`, not
  display-rate preview, and the gate should use that mode.
- Make `single-render` default after the gates, or keep it opt-in for one
  release? Decide after the A/B.
- Should `preview-at-capture-rate` be restricted to `R % F == 0`, or warn and
  allow with judder? Decide after 120/144 Hz testing.
- After the old path is removed, remove `hide-preview` or repurpose it as a
  visibility-only setting. Do not keep it as a performance knob.

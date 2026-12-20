# Plan: FMOD audio lockstep for slow speedhacks

Status: **complete** (closed 2026-12-20); implemented and validated on Wine
Base: `0b0313e` (v0.13.0, protocol v11)

## Goal

Fix the simulation-time vs. wall-time duration mismatch described in
[`docs/FINDING-speedhack-timing.md`](FINDING-speedhack-timing.md) for normal
and slow recordings (`speed <= 1x`, plus frame-drop stalls) by adopting
EclipseMenu's `DSPRecorder` pause-and-step lockstep model
(`refs/EclipseMenu/src/modules/recorder/DSPRecorder.cpp`).

When recording active gameplay, FMOD's master channel group pauses itself after
each captured DSP buffer and is only unpaused once `m_totalTime` (simulation
time) reaches the amount of audio produced in the current attempt. Both streams
then stay locked to `m_totalTime` and produce matching durations at 1x normal
speed.

## Scope

### In scope
- Slow speedhacks (`< 1x`, e.g. `0.25x`, `0.5x`) and `1x` recordings where frame
  pacing stalls below real time.
- Endscreen auto-stop (`m_afterEndTimer`) staying aligned with the paused/stepped
  audio clock (already driven by `dt` alongside `m_totalTime`).
- Attempt resets / respawns (`discardFrames()` / `resetLayerCaptureTiming()`).
- Guaranteed unpause on every stop, cancel, abort, quit, or error exit path.
- Minimal doc updates (`docs/DESIGN.md` risk note and finding cross-reference).

### Out of scope
- Fast speedhacks (`> 1x`, e.g. `2x`, `5x`): `tryUnpause(m_totalTime)` can only
  pause FMOD; it cannot make FMOD run faster than 1x wall time. Fast speedhack
  sync (pitch-syncing FMOD or throttling simulation) is intentionally deferred.
- Offline audio rendering or post-hoc `atempo` / resampling in `helper`.
- Wire protocol changes (`shared/protocol.hpp`) or helper changes
  (`helper/src/main.cpp`).

## Design

### 1. Attempt-relative audio clock in `AudioQueue` (`mod/src/audio.hpp`, `mod/src/audio.cpp`)

`AudioQueue` already tracks monotonic produced frames with
`std::atomic<uint64_t> m_head` (`producedFrames()`). Unlike EclipseMenu (which
reads `m_data.size()` unlocked), we can compute attempt-relative captured audio
time atomically and race-free:

- Add `std::atomic<uint64_t> m_attemptStartFrame{0};` to `AudioQueue`.
- Reset it to `0` in `AudioQueue::reset()`.
- In `AudioQueue::clear()` (called on `Recorder::discardFrames()`), record the
  snapshot as the new attempt baseline:
  ```cpp
  const uint64_t snapshot = m_head.load(std::memory_order_relaxed);
  m_clearTarget.store(snapshot, std::memory_order_relaxed);
  m_attemptStartFrame.store(snapshot, std::memory_order_release);
  m_clearRequest.fetch_add(1, std::memory_order_release);
  ```
- Add helper:
  ```cpp
  uint64_t attemptProducedFrames() const {
      const uint64_t head = m_head.load(std::memory_order_acquire);
      const uint64_t start = m_attemptStartFrame.load(std::memory_order_acquire);
      return head >= start ? head - start : 0;
  }
  ```
  (Because `m_head` is written before `m_attemptStartFrame` can be observed via
  acquire/release, and guarding `head >= start` avoids underflow if a reset
  races with the audio thread.)

### 2. Lockstep pause/unpause in `AudioCapture` (`mod/src/audio.hpp`, `mod/src/audio.cpp`)

Mirror EclipseMenu's `DSPRecorder` pause-and-step behavior inside
`AudioCapture`, guarded so FMOD is never left paused outside active gameplay:

- Add state to `AudioCapture`:
  - `std::atomic<bool> m_lockstepActive{false};` — enabled only while actively
    advancing `m_totalTime` (`isRecording() && m_gameState.m_currentProgress > 0`).
  - `std::atomic<bool> m_pausedByLockstep{false};` — tracks whether we issued
    `setPaused(true)` so unpause calls stay minimal.
- Inside `AudioCapture::process()` (`mod/src/audio.cpp:165-205`), after writing
  the DSP chunk into `queue`:
  - If `get().m_lockstepActive.load(std::memory_order_acquire)` is true and
    `get().m_master` is non-null:
    - Call `master->setPaused(true)` and set `m_pausedByLockstep.store(true, ...)`.
  - Keep the pass-through copy untouched so live output remains normal audio
    (just paused between simulation steps).
  - Note: EclipseMenu calls `master->setPaused(true)` directly inside the FMOD
    DSP callback. On Wine/FMOD, this is a potential re-entrancy risk to verify
    early during testing (see Validation step 2).
- Add two small public methods on `AudioCapture`:
  - `void setLockstepActive(bool active);`
    - Stores `m_lockstepActive`.
    - When transitioning to `false`, immediately unpauses `m_master`
      (`unpauseIfNeeded()`).
  - `void syncToSimulationTime(float simTimeSeconds);`
    - Reads `queue = m_queue.load(std::memory_order_acquire)`. If null, or
      `queue->sampleRate() == 0`, returns.
    - Computes:
      ```cpp
      const double songTime =
          static_cast<double>(queue->attemptProducedFrames()) /
          static_cast<double>(queue->sampleRate());
      if (static_cast<double>(simTimeSeconds) >= songTime) {
          unpauseIfNeeded();
      }
      ```
    - Note: `attemptProducedFrames()` is already in audio **frames** (not
      samples × channels), so divide by `sampleRate` only.
  - `void unpauseIfNeeded();`
    - Calls `if (m_master) m_master->setPaused(false);` and clears
      `m_pausedByLockstep`. (Unconditionally unpausing on stop/reset is also
      fine and guarantees no stuck state even if `m_pausedByLockstep` drifted.)
- In `AudioCapture::stop()` (`mod/src/audio.cpp:286-293`):
  - Set `m_lockstepActive.store(false, std::memory_order_release)`.
  - Call `m_master->setPaused(false)` **before** removing/releasing the DSP and
    clearing `m_master`. This covers normal stop, cancel, abort, `onQuit()`, and
    startup failure.
- In `AudioCapture::start()` (`mod/src/audio.cpp:207-284`):
  - Ensure `m_lockstepActive` starts `false` and `m_pausedByLockstep` starts
    `false` (do not pause FMOD before `m_currentProgress > 0`).

### 3. Drive lockstep from gameplay hooks (`mod/src/main.cpp`, `mod/src/recorder.cpp`)

- **`GameLayerHook::update(float dt)`** (`mod/src/main.cpp:710-768`):
  - In the early return when `!Recorder::get().isRecording() || m_gameState.m_currentProgress <= 0`:
    - Call `AudioCapture::get().setLockstepActive(false);` (cheap atomic check
      when already false).
    - Return to `GJBaseGameLayer::update(dt)`.
  - Once active (`isRecording() && m_currentProgress > 0`):
    - Call `AudioCapture::get().setLockstepActive(true);`
    - After `fields->m_totalTime += dt;` (`mod/src/main.cpp:751`), call
      `AudioCapture::get().syncToSimulationTime(fields->m_totalTime);`
    - Note: call `syncToSimulationTime` **before** the endscreen auto-stop
      early return too (or keep advancing `m_totalTime` during `m_levelDone` as
      today), so audio continues stepping smoothly through the completion fanfare
      and `endscreen-seconds` tail.
- **`resetLayerCaptureTiming()`** (`mod/src/main.cpp:805-818`):
  - Call `AudioCapture::get().setLockstepActive(false);` so a respawn, manual
    restart, or new take never inherits a paused master channel group from the
    previous attempt.
- **`Recorder::discardFrames()`** (`mod/src/recorder.cpp:2081-2098`):
  - `session->audio.clear()` already resets the attempt baseline
    (`m_attemptStartFrame`). Also call `AudioCapture::get().unpauseIfNeeded()`
    (or let `resetLayerCaptureTiming()` do both — doing it in both is harmless
    and defensive).
- **Pause / menu exit (`PlayLayerHook::onQuit`)**:
  - `onQuit()` calls `stopRecording(true)` → `AudioCapture::stop()`, which
    unpauses `m_master`.
  - Optional defensive check: if the player pauses mid-level, FMOD stops
    advancing anyway because the game itself pauses the music/channels; on
    resume `GameLayerHook::update` resumes `syncToSimulationTime`. If we test
    pause/resume and hear stuck audio, explicitly disable lockstep on
    `PlayLayer::pauseGame` / re-enable on resume.

### 4. Documentation updates

- Update [`docs/DESIGN.md`](DESIGN.md) line 40 ("Speedhack clock mismatch") to
  note that slow speedhacks (`<= 1x`) and stalls now use FMOD lockstep, while
  fast speedhacks (`> 1x`) remain out of scope / deferred.
- Add a brief resolution note or link from
  [`docs/FINDING-speedhack-timing.md`](FINDING-speedhack-timing.md) to this plan
  once implemented.

## File change summary

| File | Change |
|---|---|
| `mod/src/audio.hpp` | Add `m_attemptStartFrame` and `attemptProducedFrames()` to `AudioQueue`; add `setLockstepActive`, `syncToSimulationTime`, `unpauseIfNeeded`, and lockstep atomics to `AudioCapture` |
| `mod/src/audio.cpp` | Maintain `m_attemptStartFrame` in `reset()`/`clear()`; pause master group in `process()` when lockstep is active; implement `setLockstepActive` / `syncToSimulationTime` / `unpauseIfNeeded`; always unpause in `stop()` |
| `mod/src/main.cpp` | Call `setLockstepActive(false)` on early return and `resetLayerCaptureTiming()`; call `setLockstepActive(true)` and `syncToSimulationTime(fields->m_totalTime)` in `GameLayerHook::update` |
| `mod/src/recorder.cpp` | Unpause lockstep defensively on `discardFrames()` |
| `docs/DESIGN.md` | Update the speedhack clock mismatch risk note |

## Edge cases & risks

1. **`setPaused(true)` from FMOD DSP thread (Wine/FMOD re-entrancy):**
   FMOD does not formally guarantee `ChannelGroup::setPaused` is safe inside a
   DSP callback, though EclipseMenu relies on it. Test first under Wine; if it
   deadlocks, crashes, or stalls the mixer, fall back to setting an atomic
   `m_pauseRequested` flag in `process()` and applying `setPaused(true)` on the
   main thread in `GameLayerHook::update` (at the cost of slightly coarser step
   granularity).
2. **Stuck muted audio on any error/cancel:**
   Always call `m_master->setPaused(false)` in `AudioCapture::stop()` before
   releasing `m_master` and `m_dsp`, regardless of recording outcome.
3. **One-buffer lead/lag & trailing silence:**
   Each DSP buffer is typically 512–1024 frames (~10–21 ms at 48 kHz), so final
   audio/video durations should match within ~1–2 frames (~20–40 ms) across
   speeds `<= 1x`.
4. **Live audio choppiness while recording:**
   Expected tradeoff of lockstep under slow speedhack or heavy frame drops; the
   saved MP4 itself is smooth 1x audio.
5. **Fast speedhacks (`> 1x`):**
   Out of scope per decision. FMOD will stay unpaused and produce wall-time
   audio shorter than the simulation-time video.

## Validation (complete)

Validation results (2026-12-20, `round_it_up_152650538`, 1080p60, endscreen
3.4 s, 44.1 kHz stereo):

- `1x`: video 52.650 s / 3159 frames, audio 52.640 s.
- `0.5x`: video 52.633 s / 3158 frames, audio 52.651 s (was ~105.3 s).
- `0.25x`: video 52.633 s / 3158 frames, audio 52.651 s (was ~210.5 s).
- Slow-take audio envelopes match the 1x timeline at zero lag (correlation
  ~0.98–1.00), with no silent gap and `dropped 0` in every handoff.
- Lifecycle checks passed: death/manual-restart discards keep only the final
  attempt; cancel unpauses and leaves no artifact; pause/resume does not stick;
  audio-disabled recording is video-only with no null/pause side effects; no
  `/dev/shm` leftovers or orphan helpers.

1. **Build** the mod and confirm no warnings/errors in `audio.cpp`, `main.cpp`,
   and `recorder.cpp`.
2. **Manual/playtest Wine run on the same level as the finding (`round_it_up_152650538`, `endscreen-seconds = 3.4`):**
   - `1x`: verify video ≈ 52.6 s and audio ≈ 52.6 s, no regressions, no stutter
     when game holds FPS.
   - `0.5x`: verify video ≈ 52.6 s and **audio ≈ 52.6 s** (down from 105.3 s),
     normal-speed song with no silent gap, level-complete fanfare aligned with
     level completion, and 3.4 s endscreen tail.
   - `0.25x`: verify video ≈ 52.6 s and **audio ≈ 52.6 s** (down from 210.5 s),
     same alignment check.
3. **Lifecycle checks:**
   - Death / manual restart (`R` / pause Restart) mid-level under `0.5x`: verify
     audio resumes cleanly for the new attempt and duration matches the final
     attempt only.
   - `onQuit()` / cancel mid-recording under `0.25x`: verify game audio is NOT
     left muted/paused after returning to the menu.
   - Pause and resume mid-recording under `0.5x`: verify audio does not stick.
   - Recording with `record-audio` disabled: verify no null-pointer or pause
     side effects.

# Tier 3 Simplification Plan — NV12/PBO-only capture, bundled-helper-only

**Status:** Step 1 implemented and verified 2026-12-15 (full playtest
matrix: 28/28 PASS); Steps 2–3 not yet implemented.
**Scope:** Remove the RGBA fallback, the synchronous-readback fallback, and the
installer-managed helper backup. Everything else — including the Tier 1
refactors and Tier 2 protocol-v11 cleanup discussed earlier — is explicitly
out of scope for this work (see "Out of scope" at the end).

This document is written so that someone picking up the work cold can execute
it without prior conversation context. Line numbers refer to the codebase at
planning time (v0.10.0 / protocol v10) and will drift — search by symbol name.

## Why

The recorder currently supports:

- Two pixel formats on the wire: NV12 (default, GPU-converted) and RGBA
  (fallback; the helper converts it to NV12 with CPU swscale).
- Two readback paths: async PBO (default) and synchronous `glReadPixels`.
- Two helper binaries at runtime: the one bundled in the `.geode` (primary)
  and an installer-managed copy in the bottle (fallback).

That is 2 × 2 capture combinations in `RenderTexture` plus a multi-layer
helper-resolution chain. The fallbacks were opt-outs for hypothetical driver
corruption, but this project effectively targets one verified stack
(AMD RDNA3 / Mesa / Wine / Bottles), where Tier 2 closed: GPU BT.601 NV12
conversion verified at 60.37 dB plane PSNR vs swscale, and the 4K60 gate
passed in the NV12+PBO configuration (see `docs/archive/4K60-PERFORMANCE-PLAN.md`).
The bundled helper is already the primary path on fresh installs; the
installer copy is a duplicate artifact that can go stale. Bundled-only also
makes protocol version skew nearly impossible, because the mod and helper now
ship as one `.geode`.

## Decisions (already made — do not relitigate)

1. **Delete the `helper-path` mod setting entirely.** The mod always uses the
   helper bundled in the `.geode`, resolved via `Mod::get()->getResourcesDir()`.
   Consequence: testing a helper change requires rebuilding the `.geode`
   (`container/build-all.sh`, or playtest `--build`) — both already stage a
   fresh helper into `mod/resources/` via `container/build-mod.sh`.
2. **`install-defaults.json` loses only its `helperPath` key.** The file keeps
   seeding `winePrefix` (C:\ path-conversion fallback in
   `mod/src/sandbox_path.cpp`) and `outputDirectory` (first-run output folder).
   Output location and path-conversion behavior for existing installs are
   unchanged.
3. **Protocol stays v10 layout; the helper requires `flags == Nv12`.**
   RGBA handshakes (flags `None`), `FlipVertical`, and unknown flag bits are
   rejected. The `flags` field and `FrameFlags` enum stay on the wire for now;
   stripping them is Tier 2 work, deferred on purpose.
4. **Test scripts stage their own helper copy.** Scripts that launch the
   helper inside the Bottles sandbox (`run-helper-tests.sh` flatpak mode,
   `helper-throughput.py --flatpak`) copy `helper/bin/vaapi-recorder-helper`
   into the bottle `drive_c` themselves, refreshed every run. The playtest
   harness drops its bottle-helper preflight check (the mod launches the
   bundled helper; nothing in the harness launches it directly).
5. **Setup failure is now a hard error, not a degradation.** If NV12 shader
   setup or PBO ring creation fails, recording start fails with a clear
   message instead of falling back to RGBA/sync. This is the main semantic
   change in Step 1 — see its teardown notes.

## Step 1 — NV12 + PBO as the only capture path

### Settings and plumbing removal

- [x] `mod/mod.json`: delete the `use-pbo` and `nv12-readback` settings.
- [x] `mod/src/recorder.hpp`: delete `RecorderSettings::usePbo` and
      `useNv12` (including their comments).
- [x] `mod/src/recording_session.hpp`: delete `SessionOverrides::usePbo` and
      `useNv12`.
- [x] `mod/src/main.cpp` (`buildRecorderSettings`, ~281-289): delete both
      setting reads; set `settings.flags = protocol::FrameFlags::Nv12`
      unconditionally.

### `RenderTexture` rework (`mod/src/recorder.cpp`, class at ~396-1146)

- [x] Constructor drops the `useNv12` parameter; delete members `m_useNv12`
      and `m_nv12Active`. NV12 setup is always attempted in `begin()`.
- [x] `begin(bool usePbo)` becomes `bool begin(std::string& error)`:
      `createNv12Resources()` and `createPboRing()` are both required.
      Return false with a human-readable reason on either failure
      (`createNv12Resources` already logs its specific reason — propagate it).
- [x] `createPboRing`: keep only the NV12 branch (each slot gets a Y buffer
      and a UV buffer). Delete the RGBA single-buffer branch.
- [x] Delete the synchronous `capture()` method (~473-515) entirely.
- [x] `renderAndIssuePbo()`: drop the `!m_pboActive` guard and the RGBA
      branch; NV12 conversion + two plane readbacks + fence is the only path.
- [x] `pollPbo()` / `copyPbo()` / `acquirePbo()`: drop `m_pboActive` guards;
      in `copyPbo()` keep only the two-sub-data NV12 copy.
- [x] `frameBytes()`: call `protocol::frameBytes(m_width, m_height, true)`
      (the bool overload stays until Tier 2 removes it).
- [x] `Recorder::start()` (~1855-1878):
  - Delete the PBO-failure warning and the NV12-downgrade block
    (the `if (useNv12 && !nv12Active())` downgrade to RGBA).
  - On `begin()` failure, tear down like the existing `AudioCapture` failure
    path directly above it: `AudioCapture::stop()`, reset `m_renderTexture`
    and `m_session`, store state `Idle` + `postStateChange(Starting, Idle)`,
    set `error` (e.g. `"NV12/PBO capture setup failed: <reason>"`), return
    false. This happens before queue reset and projection-delegate install,
    so no other teardown is needed.
  - Delete `Session::pboActive`; startup log lines (in `start()` and
    `runLifecycleAsync()`) hardcode `"PBO async"` / `"NV12"` instead of the
    ternaries.
- [x] `Recorder::captureFrame()`: the PBO branch (~2119-2188) becomes the
      only path — remove the `pboActive()` condition and the entire
      synchronous tail (~2190-2225). Note the FIFO duplicate-marker ordering
      in this branch is a correctness invariant (see
      `docs/ARCHITECTURE.md` "Capture path" step 5); do not reorder it.
- [x] `flushPendingFrames()`: drop the `!pboActive()` part of its early
      return (texture may still be null — keep that check).
- [x] `logFrameStats()`: print the PBO diagnostics line unconditionally
      (remove the `if (session.pboActive)` gate).

### Helper (`helper/src/main.cpp`)

- [x] Handshake validation (~1183-1185): require
      `handshake.flags == FrameFlags::Nv12`. The existing unknown-bit and
      FlipVertical+NV12 checks are subsumed by this equality.
- [x] `startEncoder()` (~786-797): filter is always `"hwupload"`, pixel
      format always `"nv12"`. Delete the `vflip` branch and the now-unused
      `flipVertical()` function (~309-319).
- [x] Startup log line (~1307): pixel format is constant `"nv12"`.

### Protocol (`shared/protocol.hpp`) — comments only, layout unchanged

- [x] Update comments: `Nv12` is required by the helper; `FlipVertical` is
      reserved and rejected in practice (any value other than exactly
      `Nv12` fails validation); the mod never sends RGBA.
      `frameBytes(w, h, false)` remains valid wire-format math but is no
      longer produced by the mod/helper pair.

### Python test clients

- [x] `scripts/helper-selftest.py`: remove `--pixel-format`
      (choices/default at ~162, flag at ~216, framing at ~70-77, 286).
      NV12 framing only. The script's docstring mentions RGBA/NV12 — update.
- [x] `scripts/helper-throughput.py`: same removal (~204, 230, 268, 281).
      Note: throughput numbers are no longer comparable to historical RGBA
      runs; the `--pixel-format` output line (~255) goes away with it.
- [x] `scripts/run-helper-tests.sh`: remove `--pixel-format nv12` from the
      `1080p60-nv12`, `4k60-nv12`, and `double-reset-nv12` cases (~182-186).
      Cases that relied on the selftest's RGBA default now run NV12, which
      is valid coverage of the only supported transport.

### Playtest harness

- [x] Delete cases `scripts/playtest/cases/flat-video-rgba.json`,
      `auto-shader-rgba.json`, and `pbo-disabled.json`. These exercised the
      deleted fallbacks; there is no replacement case.
- [x] Strip `"useNv12"` / `"usePbo"` keys from remaining cases
      (`pbo-readback.json`, `pbo-queue1-audio.json` carry `usePbo: true`).
- [x] `mod/src/playtest.cpp`: delete the `jsonBool(record, "usePbo", …)` and
      `("useNv12", …)` parse lines (~514-515) and the report entries
      (~214-215).
- [x] `scripts/playtest/run.py`: delete the `useNv12`/`usePbo` verification
      loop (~784-790).

### Docs for Step 1

- [x] `README.md`: settings sentence (~35) — remove NV12/PBO opt-outs,
      note NV12+PBO is the only readback path.
- [x] `docs/ARCHITECTURE.md`: capture-path steps 1/4/5 (~117-143) — single
      path now; failure table: PBO/NV12 setup failure rows become
      "start fails with an error notification"; remove the sync-path PSNR
      dump sentence (~140-142, already stale — that dump was removed in an
      earlier commit).
- [x] `docs/PROTOCOL.md`: constants/frame-size section (~34-39, 105-115) —
      NV12 required, RGBA handshakes rejected.
- [x] `docs/DESIGN.md`: risks mentioning the `glReadPixels` fallback.
- [x] `docs/TESTING.md`, `docs/PLAYTEST.md`: case matrix and record-field
      tables (~203-204 in PLAYTEST).

### Step 1 verification

- [x] `./container/build-all.sh` succeeds.
- [x] `./scripts/run-helper-tests.sh` (host) and `USE_FLATPAK=1 ./scripts/run-helper-tests.sh` pass.
- [x] `scripts/helper-selftest.py` NV12 run passes.
- [x] Playtest matrix passes minus the three deleted cases.
- [x] Grep gate: `useNv12|usePbo|pboActive` returns nothing outside
      `docs/archive/` (historical).
- [x] `grep -rn rgba` in `mod/src helper/src scripts` returns nothing
      load-bearing (archive docs and this plan excluded).

## Step 2 — Bundled helper only (mod side)

Depends on nothing in Step 1 technically, but do it after so each step stays
reviewable. The goal: exactly one helper source,
`Mod::get()->getResourcesDir() / "vaapi-recorder-helper"`.

- [ ] `mod/mod.json`: delete the `helper-path` setting (~178-183).
- [ ] `mod/src/recorder.hpp`: delete `RecorderSettings::helperFallbackPath`.
- [ ] `mod/src/recording_session.hpp`: delete `SessionOverrides::helperPath`.
- [ ] `mod/src/main.cpp` (`buildRecorderSettings`, ~322-355): collapse helper
      resolution to the single bundled path converted with `toSandboxPath()`;
      on conversion failure use the existing `recordPathError("Helper path",…)`
      plumbing. Delete the `settingIsDefault("helper-path")` sentinel branch,
      the `installDefault("helperPath")` seeding, and `helperRaw` handling.
      (`settingIsDefault` is still used for `output-directory` — keep it.)
- [ ] `mod/src/recorder.cpp` (`prepareRecorderPaths`, ~79-113): delete the
      entire fallback block. Primary helper missing/not-a-file is a hard
      error: e.g. *"Bundled helper not found at <path>; reinstall the mod"*
      (append no `install.sh` advice — the installer no longer carries a copy).
- [ ] `mod/src/wine_spawn.hpp`: delete `LaunchInfo::helperFallbackPath`.
- [ ] `mod/src/wine_spawn.cpp`: `spawnHelper` makes exactly one
      `launchWithHelper` attempt. The retry-on-`ChmodFailed` logic (~187-202)
      goes away; the chmod status-file mechanism inside `launchWithHelper`
      stays, since it is how a permission failure is diagnosed instead of a
      silent IPC timeout.
- [ ] `mod/src/recorder.cpp` (`runLifecycleAsync`, ~1642): delete the
      `launch.helperFallbackPath` copy line.
- [ ] `mod/src/playtest.cpp`: delete the `helperPath` job-parse lines
      (~526-527). Delete case `scripts/playtest/cases/bad-helper-path.json`
      (it tested the now-impossible custom-path override; the missing-file
      error path is covered by code review / the Step 2 verification below).
- [ ] The per-launch `chmod 0755` in the generated bootstrap script
      (`wine_spawn.cpp` ~92-97) **stays**. The bundled ELF arrives via Geode
      resource extraction and may lack the execute bit; chmod failure is now
      simply the reported error.

### Step 2 verification

- [ ] `build-all.sh`; confirm `unzip -l mod/build-win/*.geode` lists
      `resources/vaapi-recorder-helper`.
- [ ] Remove any bottle helper copy (`$BOTTLE_PREFIX/drive_c/geode-recorder/`)
      and any `helperPath` key in `install-defaults.json`, install the fresh
      `.geode`, record successfully — proves bundled-only end to end, and that
      a stale `helperPath` seed is ignored.
- [ ] Playtest matrix passes minus `bad-helper-path`.
- [ ] Grep gate: `helperFallback|helperPath|helper-path` returns nothing
      outside `docs/archive/` and `scripts/` test staging (Step 3).

## Step 3 — Installer and scripts cleanup

- [ ] `scripts/install.sh`: stop copying the helper into the bottle — remove
      the `HELPER_BUILD` existence check for the copy (~5-14) and the
      `HELPER_DIR` mkdir; the `.geode` install stays. `install-defaults.json`
      now writes only `winePrefix` and `outputDirectory` (keep the JSON
      escaping). Update the final echo block: helper line becomes just
      "bundled in the .geode".
- [ ] `container/env.sh`: remove `HELPER_DIR` and `HELPER_BIN` definitions
      and exports. Keep `HELPER_BUILD` (repo build output) — scripts below
      stage from it.
- [ ] `container/preflight.sh` (~37): replace the bottle-copy check with a
      check that the staged bundled resource exists and is executable
      (`$RECORDER_ROOT/mod/resources/vaapi-recorder-helper`, produced by
      `build-mod.sh`); warn to run `./container/build-all.sh` if missing.
- [ ] `scripts/run-helper-tests.sh`: in flatpak mode, stage a fresh copy:
      install `$HELPER_BUILD` to
      `$BOTTLE_PREFIX/drive_c/vaapi-recorder-helper-tests/vaapi-recorder-helper`
      at startup (always refreshed — this replaces the "installed helper is
      older" warning at ~35-36) and point `HELPER_CMD` at it. Update the
      header comments (~4-7, 28-30) and the missing-helper hint (~43-44).
      Host mode is unchanged (`HELPER_BUILD` directly).
- [ ] `scripts/helper-throughput.py`: with `--flatpak`, copy the built helper
      into the workdir (which already defaults to a `drive_c` path, ~67-72)
      and use that copy. Delete `default_helper`'s installed-copy preference
      (~76-81) and the staleness warning (~222-226). `--helper` override
      still wins.
- [ ] `scripts/playtest/run.py`: delete the `HELPER_BIN` env read (~47) and
      the "helper missing in bottle" check (~264-265);
      `helper_pids()` (~175-176) matches by process name only.
- [ ] Docs: `README.md` (~27, ~66) installer/help­er sentences;
      `docs/TESTING.md` install-defaults test (~211-214) — drop the
      helper-fallback steps, keep/replace with the Step 2 verification;
      `docs/ARCHITECTURE.md` "Why this split" (~36) helper-resolution text;
      `docs/PLAYTEST.md` if it references the bottle helper.

### Step 3 verification

- [ ] Clean bottle state (no `drive_c/geode-recorder/`), then
      `./scripts/install.sh` + `./container/preflight.sh`.
- [ ] One playtest case via `scripts/playtest/run.py` (with `--install`).
- [ ] `USE_FLATPAK=1 ./scripts/run-helper-tests.sh`.
- [ ] Short `helper-throughput.py --flatpak` run.
- [ ] Grep gate: `HELPER_BIN|HELPER_DIR|geode-recorder` returns nothing
      outside `docs/archive/`.

## Risks and rollback

- **Step 1 start-failure teardown is the only genuinely new code path.**
  Previously NV12/PBO setup failures degraded silently, so the hard-error
  return in `Recorder::start()` has no existing test coverage. It triggers
  before queue/delegate creation and mirrors the adjacent `AudioCapture`
  failure cleanup — review it carefully; there is no easy playtest case
  that forces a GL setup failure.
- **Losing the RGBA escape hatch:** a hypothetical driver that corrupts NV12
  will now fail to record instead of recording degraded video. Accepted —
  single verified stack, and failure will be explicit.
- **Existing user configs** lose `use-pbo`, `nv12-readback`, and
  `helper-path` values (Geode ignores orphaned settings harmlessly).
- **Throughput comparability:** python harnesses become NV12-only; do not
  compare future numbers against historical RGBA baselines.
- Each step is a separate, revertable change. Steps must land in order
  (1 → 2 → 3) only for reviewability; Step 2 does not depend on Step 1.

## Out of scope (deferred Tier 1 / Tier 2 — do not do here)

- **Tier 1 (behavior-preserving refactors):** merging
  `AsyncIpc`/`AsyncAudioIpc` duplicated connect/send logic; extracting shared
  `renderScene()`/readback helpers; single `transitionTo()` state helper;
  table-driving `buildRecorderSettings`; decomposing helper `run()` into
  phases with one exit path; dead-code items (`audioDiscardRequested`,
  `RecordingStateChangedEvent`, legacy `auto-stop-mode` fallback,
  `Message::duplicate`, helper outcome-branch duplication).
- **Tier 2 (protocol v11):** removing the `flags` field (and the
  `FlipVertical` enum value), `codec`, `tileGroups`, the handshake output
  path, `AudioHandshake` rate/channels, and `FrameHeader::type`; single-sourcing
  handshake validation. When Tier 2 happens, `shared/protocol.hpp`,
  `docs/PROTOCOL.md`, and `scripts/helper-selftest.py` must change together
  and `kVersion` bumps.
- Load-bearing complexity that stays in all tiers: two sockets / two helper
  threads (audio-first under ffmpeg backpressure), two ffmpeg processes with
  RAM buffering, FIFO duplicate markers (Step 1.2 revert lesson), generation
  counters on reset, explicit `FINAL` count commit rule, watchdog, and the
  `/tmp` bootstrap-script helper launch.

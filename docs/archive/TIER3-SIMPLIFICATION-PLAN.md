# Tier 3 Simplification Plan — NV12/PBO-only capture, bundled-helper-only

**Status:** Completed and archived 2026-12-15; all four steps implemented
and verified (Step 1 full
playtest matrix: 28/28 PASS; Step 2 full playtest matrix: 27/27 PASS minus
the deleted `bad-helper-path` case; Step 3 full playtest matrix: 27/27 PASS,
helper tests host + Flatpak: 19/19 each, async-IPC test: ok; Step 4:
clean-bottle install + preflight, `flat-video` playtest PASS, helper tests
host + Flatpak: 19/19 each, short `--flatpak` throughput run: ok).
**Scope:** Remove the RGBA fallback, the synchronous-readback fallback, and the
installer-managed helper backup; then bump the wire protocol to v11 and strip
the now-constant/redundant handshake fields (full Tier 2 field set, new
Step 3). The Tier 1 behavior-preserving refactors remain out of scope
(see "Out of scope" at the end). Decision 3 below was reconsidered on
2026-12-15: after Step 1, "flags must be exactly Nv12" was already a semantic
protocol change carried on v10, and once Step 2 makes the bundled helper the
only runtime helper, a version bump has no installed-base skew cost — so the
v11 strip was pulled forward instead of deferred.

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
3. **Bump the protocol to v11 and strip the constant/redundant fields —
   after Step 2, as Step 3 below.** Step 1 temporarily kept the v10 layout
   with the helper requiring `flags == Nv12`. Step 3 removes, in one bump:
   `Handshake.flags` (+ `FrameFlags` enum, `usesNv12()`), `Handshake.codec`
   (+ `Codec` enum, `codecName()`), `Handshake.tileGroups`, the output path
   sent after the handshake (argv `--output` is authoritative), the
   `sampleRate`/`channels` fields of `AudioHandshake` (already carried by the
   video handshake), and `FrameHeader.type` (+ `MessageType` enum).
   New sizes: `Handshake` 72→60 bytes, `AudioHandshake` 24→16,
   `FrameHeader` 12→8. `Ack`, `FinalStatus`, `AudioHeader`, and
   `FinishRequest` are unchanged. All in-repo clients (mod, helper, the two
   Python harnesses, the async-IPC test stub) change together; per
   `docs/PROTOCOL.md` the bump rule is already satisfied. Sequencing matters:
   Step 3 lands **after** Step 2 so no stale installer-managed helper copy
   can be presented with a v11 handshake during the transition.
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
      (the bool overload is removed in Step 3).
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

> Superseded by Step 3 below (protocol v11): the layout is no longer
> unchanged — `flags`, `codec`, `tileGroups`, the handshake output path, the
> audio handshake's rate/channels, and `FrameHeader::type` are removed there.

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

- [x] `mod/mod.json`: delete the `helper-path` setting (~178-183).
- [x] `mod/src/recorder.hpp`: delete `RecorderSettings::helperFallbackPath`.
- [x] `mod/src/recording_session.hpp`: delete `SessionOverrides::helperPath`.
- [x] `mod/src/main.cpp` (`buildRecorderSettings`, ~322-355): collapse helper
      resolution to the single bundled path converted with `toSandboxPath()`;
      on conversion failure use the existing `recordPathError("Helper path",…)`
      plumbing. Delete the `settingIsDefault("helper-path")` sentinel branch,
      the `installDefault("helperPath")` seeding, and `helperRaw` handling.
      (`settingIsDefault` is still used for `output-directory` — keep it.)
- [x] `mod/src/recorder.cpp` (`prepareRecorderPaths`, ~79-113): delete the
      entire fallback block. Primary helper missing/not-a-file is a hard
      error: e.g. *"Bundled helper not found at <path>; reinstall the mod"*
      (append no `install.sh` advice — the installer no longer carries a copy).
- [x] `mod/src/wine_spawn.hpp`: delete `LaunchInfo::helperFallbackPath`.
- [x] `mod/src/wine_spawn.cpp`: `spawnHelper` makes exactly one
      `launchWithHelper` attempt. The retry-on-`ChmodFailed` logic (~187-202)
      goes away; the chmod status-file mechanism inside `launchWithHelper`
      stays, since it is how a permission failure is diagnosed instead of a
      silent IPC timeout.
- [x] `mod/src/recorder.cpp` (`runLifecycleAsync`, ~1642): delete the
      `launch.helperFallbackPath` copy line.
- [x] `mod/src/playtest.cpp`: delete the `helperPath` job-parse lines
      (~526-527). Delete case `scripts/playtest/cases/bad-helper-path.json`
      (it tested the now-impossible custom-path override; the missing-file
      error path is covered by code review / the Step 2 verification below).
- [x] The per-launch `chmod 0755` in the generated bootstrap script
      (`wine_spawn.cpp` ~92-97) **stays**. The bundled ELF arrives via Geode
      resource extraction and may lack the execute bit; chmod failure is now
      simply the reported error.

### Step 2 verification

- [x] `build-all.sh`; confirm `unzip -l mod/build-win/*.geode` lists
      `resources/vaapi-recorder-helper`.
- [x] Bundled-only end to end: with the bottle helper copy
      (`$BOTTLE_PREFIX/drive_c/geode-recorder/`) replaced by garbage and a
      bogus `helperPath` seed (`/nonexistent/vaapi-recorder-helper`) in
      `install-defaults.json`, `flat-video` still records successfully
      (444 frames) — the mod ignores both and uses the bundled helper.
      (Literal removal of the bottle copy is blocked by the playtest
      harness's bottle-helper preflight check until Step 4; the
      garbage-copy test is stronger.)
- [x] Playtest matrix passes minus `bad-helper-path`.
- [x] Grep gate: `helperFallback|helper-path` (and the
      `installDefault("helperPath")` seeding / `overrides.helperPath`
      plumbing) returns nothing outside `docs/archive/`, this plan, and
      `scripts/` test staging (Step 4). The primary bundled-path field
      `helperPath` (`RecorderSettings`/`LaunchInfo`) intentionally remains.

## Step 3 — Protocol v11: strip constant/redundant wire fields

Depends on Step 2 (bundled-helper-only) so version skew against a stale
installer copy is impossible. One breaking bump, `kVersion` 10→11 in
`shared/protocol.hpp` and `VERSION = 11` in both Python harnesses. The
commit rule, `FINAL` counts, generations, and all other semantics are
unchanged. `Ack.pathLength`/`FinalStatus.pathLength` stay — only the
handshake-time output path (item 3 below) is removed. Argv-side plumbing
for codec/tile-groups (helper `--codec`, `--tile-groups`, `LaunchInfo`
fields) is **not** touched here; deleting that dead argv duplication is
Tier 1 work, still deferred.

1. **`flags` field (format is no longer negotiable)**
   - [x] `shared/protocol.hpp`: delete the `FrameFlags` enum,
         `Handshake::flags`, `usesNv12()`, and the `frameBytes(w, h, bool)`
         overload. Keep a two-argument `frameBytes(width, height)` returning
         NV12 size (`w*h*3/2`); `frameBytes(const Handshake&)` calls it.
   - [x] `mod/src/recorder.cpp`: `RenderTexture::frameBytes()` drops the
         `true` argument. `mod/src/main.cpp`: delete the unconditional
         `settings.flags = …Nv12` assignment. `mod/src/ipc.hpp`: delete
         `StreamSettings::flags`. `mod/src/ipc.cpp`: delete the
         `handshake.flags` copy.
   - [x] `helper/src/main.cpp`: delete the `handshake.flags != Nv12`
         validation clause; any other `usesNv12(handshake)` use becomes
         unconditional NV12.
   - [x] Python: delete `FLAG_NV12`/`FLAG_FLIP_VERTICAL`, remove the flags
         value from both handshake packs.
2. **`codec` field (always AV1)**
   - [x] `shared/protocol.hpp`: delete the `Codec` enum, `Handshake::codec`,
         and `codecName()`.
   - [x] `helper/src/main.cpp`: delete the handshake codec validation
         clause; `startEncoder` passes the literal `"av1_vaapi"` for `-c:v`
         instead of `codecName(handshake.codec)`.
   - [x] `mod/src/ipc.cpp`: delete the `handshake.codec` copy. (`StreamSettings`
         /`LaunchInfo` codec fields stay for argv — Tier 1.)
3. **`tileGroups` wire field (always 1; argv already carries it)**
   - [x] `shared/protocol.hpp`: delete `Handshake::tileGroups`.
   - [x] `helper/src/main.cpp`: delete the handshake validation clause;
         `startEncoder` emits `-tile_groups` from `opt.tileGroups` (argv)
         instead of `handshake.tileGroups`.
   - [x] `mod/src/ipc.cpp`: delete the `handshake.tileGroups` copy.
4. **Output path after the handshake (argv `--output` already wins)**
   - [x] `mod/src/ipc.cpp` (`connect`): delete the `pathLength` + path sends.
   - [x] `helper/src/main.cpp` (`run`): delete the path-length/client-path
         read and the differs-from-argv warning; `plannedOutput` already
         comes from `opt.output`.
   - [x] Python: delete the post-handshake path sends
         (`helper-selftest.py` ~226, `helper-throughput.py` ~256).
   - [x] `tests/async-ipc/main.cpp`: delete the path-length read block in
         `videoServer` (~174-185) and the `requestedPath` result field +
         its `CHECK(... == settings.output)` (~427).
5. **`AudioHandshake` rate/channels (duplicated from video handshake)**
   - [x] `shared/protocol.hpp`: struct becomes `magic, version, token`
         (16 bytes).
   - [x] `mod/src/ipc.hpp/.cpp`: `AsyncAudioIpc::connect` drops the
         `sampleRate`/`channels` parameters and their handshake copies;
         `mod/src/recorder.cpp` lifecycle call site drops the arguments.
   - [x] `helper/src/main.cpp` (`audioReader`): validation is magic/version/
         token only — `sampleBytes` already derives from the video handshake.
   - [x] Python: `AUDIO_HANDSHAKE_FMT = "<IIQ"`; pack drops rate/channels.
   - [x] `tests/async-ipc/main.cpp`: delete the `sampleRate`/`channels`
         captures from the audio handshake and their `CHECK`s (~305-306,
         ~476-477).
6. **`FrameHeader::type` (only `Video = 0` ever existed)**
   - [x] `shared/protocol.hpp`: delete `MessageType`; header is
         `{size, index}` (8 bytes).
   - [x] `mod/src/ipc.cpp`: `sendPayload` drops its `type` parameter;
         delete `.type` initializers in `sendFrame`, `discardAttempt`,
         `abort`, `finish`.
   - [x] `helper/src/main.cpp` video loop: remove the `videoType` variable
         and every `header.type` comparison. Preserve the exact branch
         order/conditions on `index`+`size`: reset (size 4), abort
         (zero-size), final (`size == sizeof(FinishRequest)`), zero-size
         final rejection, then `size == 0` unexpected-control rejection.
   - [x] Python: `FRAME_FMT = "<II"`, delete the `VIDEO` constant, update
         all packs and the size assert (`helper-selftest.py` ~220:
         `calcsize == 8`).
   - [x] Adjust the three `static_assert`s in `protocol.hpp`
         (60 / 16 / 8) and the field-table in `docs/PROTOCOL.md`.
7. **Docs**
   - [x] `docs/PROTOCOL.md`: v11 entry in the versioning section (commit
         rule unchanged), new layout tables/sizes, validation list loses
         the codec/flags/tile-groups clauses, connection flow loses the
         handshake-path step.
   - [x] Grep `protocol v10|kVersion = 10|VERSION = 10` across
         `README.md`, `docs/ARCHITECTURE.md`, `docs/DESIGN.md`,
         `docs/TESTING.md`, `docs/PLAYTEST.md` and update version mentions
         to v11. Update this plan's Step 1 protocol subsection note
         ("comments only, layout unchanged") to point here.

### Step 3 verification

- [x] `./container/build-all.sh`.
- [x] `./scripts/run-helper-tests.sh` host + `USE_FLATPAK=1`; the async-IPC
      test (`scripts/run-async-ipc-test.sh`); `helper-selftest.py` run to
      completion.
- [x] Full playtest matrix.
- [x] Grep gates: `FrameFlags|usesNv12|codecName|MessageType|FLAG_NV12`
      returns nothing outside `docs/archive/`; `handshake\.(codec|flags|tileGroups)`
      returns nothing in `mod/src helper/src`.

Verification notes (2026-12-15): host and Flatpak helper matrices pass 19/19
each; the Flatpak run first needed `./scripts/install.sh` to refresh the
stale v10 bottle helper copy (the pre-Step-4 script uses the installed copy,
which rejected the v11 handshake until refreshed). Full playtest matrix:
27/27 PASS.

## Step 4 — Installer and scripts cleanup

- [x] `scripts/install.sh`: stop copying the helper into the bottle — remove
      the `HELPER_BUILD` existence check for the copy (~5-14) and the
      `HELPER_DIR` mkdir; the `.geode` install stays. `install-defaults.json`
      now writes only `winePrefix` and `outputDirectory` (keep the JSON
      escaping). Update the final echo block: helper line becomes just
      "bundled in the .geode".
- [x] `container/env.sh`: remove `HELPER_DIR` and `HELPER_BIN` definitions
      and exports. Keep `HELPER_BUILD` (repo build output) — scripts below
      stage from it.
- [x] `container/preflight.sh` (~37): replace the bottle-copy check with a
      check that the staged bundled resource exists and is executable
      (`$RECORDER_ROOT/mod/resources/vaapi-recorder-helper`, produced by
      `build-mod.sh`); warn to run `./container/build-all.sh` if missing.
- [x] `scripts/run-helper-tests.sh`: in flatpak mode, stage a fresh copy:
      install `$HELPER_BUILD` to
      `$BOTTLE_PREFIX/drive_c/vaapi-recorder-helper-tests/vaapi-recorder-helper`
      at startup (always refreshed — this replaces the "installed helper is
      older" warning at ~35-36) and point `HELPER_CMD` at it. Update the
      header comments (~4-7, 28-30) and the missing-helper hint (~43-44).
      Host mode is unchanged (`HELPER_BUILD` directly).
- [x] `scripts/helper-throughput.py`: with `--flatpak`, copy the built helper
      into the workdir (which already defaults to a `drive_c` path, ~67-72)
      and use that copy. Delete `default_helper`'s installed-copy preference
      (~76-81) and the staleness warning (~222-226). `--helper` override
      still wins.
- [x] `scripts/playtest/run.py`: delete the `HELPER_BIN` env read (~47) and
      the "helper missing in bottle" check (~264-265);
      `helper_pids()` (~175-176) matches by process name only.
- [x] Docs: `README.md` (~27, ~66) installer/help­er sentences;
      `docs/TESTING.md` install-defaults test (~211-214) — drop the
      helper-fallback steps, keep/replace with the Step 2 verification;
      `docs/ARCHITECTURE.md` "Why this split" (~36) helper-resolution text
      and `docs/PLAYTEST.md` `record.helperPath` / `bad-helper-path` rows
      (both already updated in Step 2; revisit only for bottle-helper
      references).

### Step 4 verification

- [x] Clean bottle state (no `drive_c/geode-recorder/`), then
      `./scripts/install.sh` + `./container/preflight.sh`.
- [x] One playtest case via `scripts/playtest/run.py` (with `--install`).
- [x] `USE_FLATPAK=1 ./scripts/run-helper-tests.sh`.
- [x] Short `helper-throughput.py --flatpak` run.
- [x] Grep gate: `HELPER_BIN|HELPER_DIR|geode-recorder` returns nothing
      outside `docs/archive/`.

Verification notes (2026-12-15): clean bottle state in both bottles (the
old `drive_c/geode-recorder/` copies moved aside; neither install nor the
playtest recreated them), then `install.sh` + `preflight.sh` pass (preflight
now checks the staged bundled resource); `flat-video` playtest with
`--install`: PASS (44 checks, 444 frames); helper tests host + Flatpak:
19/19 each (Flatpak mode stages a fresh copy under
`drive_c/vaapi-recorder-helper-tests/`); short `helper-throughput.py
--flatpak` run (640x360, 60 frames): ok, using the copy staged in the
workdir. `install-defaults.json` now contains only `winePrefix` and
`outputDirectory` in both bottles. Grep gate: no matches outside
`docs/archive/` and this plan.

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
- **Step 3 (v11) skew window:** Step 3 must land after Step 2. If it were
  done earlier, a v11 mod could meet a stale v10 installer-managed helper
  copy in the bottle and be rejected until `install.sh` is rerun. After
  Step 2 the pair ships in one `.geode`, so skew is impossible in normal
  installs. During development, always update `shared/protocol.hpp`,
  `docs/PROTOCOL.md`, and both Python clients in the same commit — the
  Python `HANDSHAKE_FMT` (`"<IIQ" + "I"*11` = 60 bytes) is an independent
  reimplementation and will silently desync if missed.
- Each step is a separate, revertable change. Steps must land in order
  (1 → 2 → 3 → 4); Step 2 does not depend on Step 1, but Step 3 depends on
  Step 2, and Step 4's script staging edits touch the same Python files as
  Step 3, so do not reorder 3 and 4.

## Out of scope (deferred Tier 1 — do not do here)

- **Tier 1 (behavior-preserving refactors):** merging
  `AsyncIpc`/`AsyncAudioIpc` duplicated connect/send logic; extracting shared
  `renderScene()`/readback helpers; single `transitionTo()` state helper;
  table-driving `buildRecorderSettings`; decomposing helper `run()` into
  phases with one exit path; dead-code items (`audioDiscardRequested`,
  `RecordingStateChangedEvent`, legacy `auto-stop-mode` fallback,
  `Message::duplicate`, helper outcome-branch duplication).
- **Tier 2 remainder:** the v11 wire-field strip itself is now Step 3, not
  deferred. What stays deferred from the original Tier 2 list is
  single-sourcing handshake validation (helper argv ranges vs handshake
  ranges) — that collapses naturally if/when the Tier 1 dead-argv-parameter
  removal happens, since fewer values arrive twice.
- Load-bearing complexity that stays in all tiers: two sockets / two helper
  threads (audio-first under ffmpeg backpressure), two ffmpeg processes with
  RAM buffering, FIFO duplicate markers (Step 1.2 revert lesson), generation
  counters on reset, explicit `FINAL` count commit rule, watchdog, and the
  `/tmp` bootstrap-script helper launch.

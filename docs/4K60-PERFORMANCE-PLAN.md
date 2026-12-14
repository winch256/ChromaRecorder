# 4K60 Recording Performance Plan (Tier 1 + Tier 2)

Status: Step 1.0 baseline complete (see `docs/BASELINE.md`); Step 1.1
helper pipe enlargement complete 2026-12-13 (see the Step 1.1 result);
Step 1.2 duplicate coalescing code complete 2026-12-13 (see the Step 1.2
result; manual Step 1.4 DEGAUSS gates still pending). Step 1.3+ and Tier 2
not started. Written 2026-12-13 from the 1080p-vs-4K
DEGAUSS log investigation (Geode logs `Geode 2026-12-13 12.31.37.log` =
1080p, `Geode 2026-12-13 12.33.34.log` = 4K). Simplified: helper
reader/writer threading (the former Step 1.1) has been removed from this
plan; it is deferred unless post-Tier-2 measurements show the helper remains
the bottleneck at NV12 frame sizes.

This document is written so a reader with no prior context can implement,
test, and validate both tiers. Read sections 1–3 first; each tier then has
ordered steps, exact files/functions to touch, and acceptance gates.

---

## 1. Goal and quality constraint

**Goal:** sustain real-time 60 fps capture at 4K (3840×2160) *and* 1080p on
the test machine (AMD Radeon RX 7700 XT, Mesa/RADV via Wine), so a 4K
recording contains ~60 unique frames per second instead of ~1.5.

**Quality constraint (hard):** the encoded output must not change for the
sake of speed. Concretely, for a given recording:

- same capture resolution (the game's framebuffer size),
- same encoder settings (AV1 VAAPI, CQP from `-global_quality`, same
  `async_depth`, `b_depth`, GOP, tiles),
- same pixels/colors fed to the encoder (same RGB→YUV conversion
  semantics as today).

Only *where* copies and the existing conversion happen may move. Anything
that changes resolution, quantizer, codec, or color conversion is out of
scope (see "Rejected alternatives" in section 3).

**Non-goals:** Tier 3 ideas (in-process `libavcodec` helper, shared-memory
ring mod↔helper, DMA-BUF zero-copy) are deliberately not planned here;
they are only needed if Tiers 1+2 fall short. Audio pacing is not touched:
audio remains the clock on its own socket (see `docs/DESIGN.md`).

## 2. Current pipeline and the evidence

### 2.1 Data flow today

```
GD main thread (mod, under Wine)
  GJBaseGameLayer::visit hook -> Recorder::captureFrame()
    -> render scene into offscreen FBO (RenderTexture::renderAndIssuePbo)
    -> async PBO readback (ring of 3, fences)
    -> copy PBO into FrameQueue slot            (queueDepth=3 slots)
    -> AsyncIpc::sendFrame() over TCP loopback  (worker thread)
helper (native Linux, helper/src/main.cpp)
  -> readExact() 33.2 MB frame from socket      (single thread)
  -> writeAll() to ffmpeg stdin pipe
ffmpeg subprocess (av1_vaapi)
  rawvideo RGBA -> format=nv12 (CPU swscale) -> hwupload -> AV1 encode -> MP4 in /dev/shm
helper then muxes video + FLAC audio, copies result to storage
```

Relevant code: `mod/src/recorder.cpp` (`Recorder::captureFrame`,
`FrameQueue`, `RenderTexture`, `runVideoWorkerAsync`),
`mod/src/ipc.cpp` (`AsyncIpc::sendFrame`/`sendPayload`),
`helper/src/main.cpp` (`startEncoder`, the receive loop at the end of
`runSession`).

### 2.2 What the two DEGAUSS logs show

Both recordings: DEGAUSS, 2923 frames sent, 48.7 s, AV1 CQP 20,
`async_depth 4`, `b_depth 1`, GOP 120, queue depth 3, PBO on, debug timing on.

| Metric (from end-of-recording log lines) | 1080p | 4K |
|---|---:|---:|
| Real frames captured | 2922 | **72** |
| Duplicated frames | 1 | 3180 |
| PBO ready / copies | 2920 / 2922 | 2506 / **131** |
| PBO "no free buffer" | 0 | 799 |
| `video send` p50/p95 | 1.41 / 2.30 ms | **20.48 / 28.67 ms** |
| `pbo copy` p50/p95 | 0.70 / 0.83 ms | 2.30 / 4.61 ms |
| `render` p50/p95 | 0.21 / 0.64 ms | 0.42 / 1.15 ms |
| Output bitrate / size | 36.5 Mbps / 230 MB | **5.19 Mbps / 40 MB** |
| Distinct frames in file (`mpdecimate`) | ~2906 | **~70** |

(The 4K log's "Discarded attempt; continuing in …_2.mp4" is the normal
death/respawn auto-discard restarting the take, not a failure; the file
finalized `ok=true`. The duplicate counter spans both attempts because
only `captured` is reset by `discardFrames()`.)

### 2.3 Root causes, ranked

1. **Helper serialization (mitigated, not eliminated).** The helper's
   receive loop is one thread: read a full frame from the socket, *then*
   write it to ffmpeg's pipe. While it writes (~13 ms/frame at 4K RGBA),
   the socket buffer drains and the mod's send blocks; while it reads
   (~8 ms/frame), ffmpeg starves at the end of its pipe buffer. Cycle
   time ≈ read + write instead of max(read, write). Benchmarks
   (section 3): helper→real ffmpeg = 41 fps; the same ffmpeg fed directly
   by a pipe = 73–74 fps. This simplified plan deliberately does **not**
   add helper reader/writer threading; Tier 2 reduces the cost of each
   serialized read/write by shrinking frames 33.2 MB → 12.4 MB. Revisit
   threading only if NV12 measurements still show the helper as the
   bottleneck.
2. **Duplicate-marker FIFO starvation (mod side).** `FrameQueue::reserve()`
   and `publishDuplicate()` enqueue one duplicate *message* per game tick
   into the same FIFO as real frames. The worker must send those 33 MB
   duplicates (identical pixels, resent from the retained last frame)
   before it reaches real frames queued behind them. Meanwhile all 3 ring
   slots stay occupied by unsent real frames, so `captureFrame()` drops
   freshly-ready PBOs (`2506 ready → 131 copies`). This converts a modest
   throughput shortfall (~50 fps worker) into near-total starvation
   (~1.5 unique fps).
3. **Small pipe.** ffmpeg's stdin pipe defaults to 64 KiB; a 33 MB frame
   is ~500 reader/writer wakeups. Measured +40% pipe throughput at the
   1 MiB maximum.
4. **Byte volume.** Every stage moves 4 bytes/pixel (RGBA) end-to-end:
   PBO copy, queue slot, socket send/recv, helper buffer, pipe write/read,
   hwupload. 60 fps × 33.2 MB ≈ 2 GB/s per hop. This is why 4K degrades
   superlinearly vs 1080p (`video send` 1.41 → 20.48 ms ≈ 14.6× for 4×
   pixels: it is backpressure, not raw bandwidth).

## 3. Benchmarks (RX 7700 XT, this machine) and rejected alternatives

All numbers below are frames/sec for 3840×2160@60, CQP 20,
`async_depth 4`, `b_depth 1`, GOP 120, unless noted. Reproduce with
`ffmpeg`/`ffprobe` on the host; use a *prebuilt-frame* sender for helper
tests (note the caveat in 3.2).

| Experiment | Result | Reading |
|---|---:|---|
| Helper receive loop → sink (`cat`) ffmpeg | 128 fps | Socket + helper memory path alone is fine |
| Helper receive loop → real ffmpeg | **41 fps** | Serialization + pipe is the wall |
| ffmpeg fed by pipe directly (`head /dev/zero`, RGBA) | 74 fps | Direct-pipe RGBA ceiling (helper threading not pursued) |
| ffmpeg via `testsrc2` pipe, RGBA→NV12 CPU | 73 fps | Content-independent-ish |
| Same with `hwupload,scale_vaapi=format=nv12` | 92 fps | Faster, but see rejection below |
| Same pipe shape, **NV12 input** (no conversion) | **186–210 fps** | Tier 2 headroom proof |
| Direct lavfi encode, RGBA→NV12 CPU (no pipe) | 140 fps | Conversion alone is cheap in-process |
| Pipe size 64 KiB → 1 MiB (discard sink) | 108 → 153 fps | Tier 1 step is worthwhile |

### 3.1 Rejected alternatives (measured — do not retry)

- **`hwupload,scale_vaapi=format=nv12` in ffmpeg.** Faster (41→48 fps via
  helper), but on this Mesa/ffmpeg the VAAPI scaler **rejects BT.601**
  (`Invalid colour_matrix`) and its default conversion differs from the
  current swscale conversion by ~26 dB PSNR on a real GD frame — a visible
  hue shift. Today's conversion (verified by experiment) is swscale
  default = **BT.601 limited range**, output tagged `color_range=tv`,
  matrix unspecified. Changing the matrix changes colors; rejected.
- **Tiles (`-tiles 2x2`/`4x2`) and `async_depth` 16.** Zero measured
  effect (~3.3 s per 600 lavfi frames either way).
- **`b_depth 0`.** Invalid for `av1_vaapi` (range starts at 1); ffmpeg
  exits with an error.
- **Downscale capture, raise CQP, or switch codec.** Violates section 1.

### 3.2 Benchmarking caveats

- `scripts/helper-selftest.py` generates each frame in Python (row fill +
  `bytes(frame)` copy + header concatenation). At 4K it tops out ~38 fps
  *even into a `cat` sink*, so it cannot measure pipeline throughput.
  For throughput work, send one prebuilt frame repeatedly with separate
  header/payload `sendall` calls (mirroring the mod's `AsyncIpc`), e.g.
  the throwaway sender used for the table above.
- Synthetic zero/`testsrc2` content is not DEGAUSS; treat fps ceilings as
  upper bounds and always confirm with the manual DEGAUSS protocol in
  `docs/TESTING.md` (enable **Log Timing Stats**, record, compare the
  end-of-recording timing lines).

---

## 4. Tier 1 — low-risk RGBA mitigations

No pixel-format, protocol, encoder, or helper receive-loop threading
changes. Tier 1 intentionally does not add helper reader/writer threads;
the main 4K60 fix is Tier 2's smaller NV12 frames. This tier consists of
a best-effort ffmpeg pipe enlargement in the helper and duplicate
coalescing in the mod. These changes reduce starvation and smooth the
handoff, but by themselves are not expected to guarantee 4K60.

### Step 1.0 — Baseline first (do not skip)

1. Build current code (`./container/build-all.sh`, see `README.md`).
2. Run `./scripts/run-helper-tests.sh` and record the pass set.
3. Manual baseline: 4K60 DEGAUSS recording with timing on; save the
   `Timing ms:`, `PBO readback:`, and `Frame handoff:` log lines plus
   `ffprobe` bitrate. Expected to reproduce section 2.2's right column.
4. Throughput baseline with a prebuilt-frame sender against the real
   helper: expect ~41 fps receive (helper logs `timing: … receive=`).
   Use `scripts/helper-throughput.py` (added for this step); it sends one
   prebuilt frame repeatedly with the mod's separate header/payload writes.

Result: captured 2026-12-13 at commit `8291522` and recorded in
`docs/BASELINE.md` (build/test pass set, 1080p/4K DEGAUSS lines and probes,
and 4K throughput medians). A fresh 4K confirmation take reproduced the
pre-change signature (71 captured, 3217 duplicated, `video send` p50
20.48 ms, 5.10 Mbps, 70 distinct frames). Re-run these steps on the comparison
build before claiming a Tier 1 improvement.

### Step 1.1 — Helper: enlarge the ffmpeg pipe (best effort)

In `startEncoder` (`helper/src/main.cpp`), after `pipe(pipeFd)` on the
parent side call:

```cpp
fcntl(pipeFd[1], F_SETPIPE_SZ, 1048576);  // ignore failure (EPERM/ENOSPC cap)
```

Include `<fcntl.h>` if not already present. This is a pure optimization:
log at debug level on success/failure, never fail the session over it.
Also consider `SO_RCVBUF` on the accepted video client socket (native
`setsockopt`, cap by `net.core.rmem_max`, currently 4 MiB here) — cheap,
optional, same best-effort treatment. (The mod side would need a raw
handle through `arc::TcpStream::inner()`/qsox for `SO_SNDBUF`; treat as
optional follow-up, not a Tier 1 blocker — loopback autotuning already
buffers megabytes.)

**Result (2026-12-13): complete.** `startEncoder` now requests a 1 MiB
ffmpeg stdin pipe and logs the applied size at debug level under
`--debug-timing`; failure is ignored. The optional `SO_RCVBUF` change was
evaluated and omitted: A/B runs showed no gain (47.92 vs 46.53 fps median)
and setting it explicitly disables loopback TCP receive autotuning, which
already grows well beyond the 4 MiB request. Verification: helper builds
clean; `./scripts/run-helper-tests.sh` **16 pass / 0 fail** (same pass
set); 4K prebuilt-frame receive (240 frames, 3840x2160 RGBA) **48.58 /
47.67 / 47.45 fps, median 47.67 fps** against the Step 1.0 baseline median
of 39.75 fps (+20%), inside this tier's expected 45–55 fps range. The
manual DEGAUSS check remains part of the Step 1.4 gates after Step 1.2.

### Step 1.2 — Mod: stop duplicate markers starving real frames

Files: `mod/src/recorder.hpp` (`FrameQueue`), `mod/src/recorder.cpp`
(`FrameQueue::*`, `Recorder::runVideoWorkerAsync`, `captureFrame`).

Current behavior to change: `reserve()` on a full queue and
`publishDuplicate()` push a `kDuplicate` message into the ready FIFO;
the worker (`runVideoWorkerAsync`) pops FIFO and resends the retained
last frame for each.

New behavior:

- Replace queued duplicate *messages* with a **pending-duplicate
  counter** guarded by the existing queue mutex, e.g.
  `uint64_t m_pendingDuplicates = 0;`.
- `reserve()` when full: increment the counter, `notifyWaiters()`, return
  `kDuplicate` (caller-visible contract unchanged).
- `publishDuplicate()`: increment the counter instead of enqueueing.
- Worker loop priority, evaluated under the lock each iteration:
  1. discard handling (unchanged),
  2. a real frame if `m_ready` is non-empty,
  3. else one pending duplicate if counter > 0 (decrement, send retained
     last frame with the next index — same wire behavior as today),
  4. else(stop) / wait on `m_notify` (unchanged).
- `stop()`: worker must drain ready frames **and** the pending counter
  before exiting, so the final frame count sent over the wire matches
  the count announced in FINAL (helper validates it,
  `docs/PROTOCOL.md`).
- `requestDiscard()`: reset counter to 0 together with the existing
  `clearLocked()`/`m_hasLastFrame=false` reset; generation handling
  unchanged (a duplicate is only ever sent when a last frame exists for
  the current generation — keep today's
  `message.duplicate && !queue.hasLastFrame()` guard equivalent).
- Keep the `duplicated` stat incrementing where it does today (producer
  side) so log lines stay comparable.

Also in `captureFrame`'s PBO branch: when a PBO is ready but `reserve()`
returns `kDuplicate`, the ready frame is dropped and counted as
duplicated. With coalescing that drops less often (worker cycles fast on
cheap counter duplicates), but the fundamental "all slots busy" case
remains — that is expected; Step 1.3 covers absorbing it.

*Optional, only if the Step 1.4 gates still fail:* drop-oldest slot
recycling in `reserve()` — when full, evict the oldest *queued* (not yet
sent) real frame back to the free list and hand its slot to the new
capture, counting it in `dropped`. The helper only sees sent indices, so
an unsent eviction is protocol-safe; but it changes the meaning of the
`dropped 0` invariant the test docs assert, so treat as a separate
decision with doc updates (`docs/TESTING.md`, `docs/PLAYTEST.md`).

**Result (2026-12-13): code complete; manual performance gates pending.**
`FrameQueue` now keeps a mutex-guarded `m_pendingDuplicates` counter instead of
pushing `kDuplicate` messages into the ready FIFO. `reserve()` on a full queue
and `publishDuplicate()` increment it; `waitAsync()` still checks discard
first, then returns any ready real frame, then one coalesced duplicate, then
`Stop`. `stop()` therefore drains real frames and the counter before the
worker exits (so `sent`/FINAL counts stay consistent), and `requestDiscard()`
clears the counter with the queued frames and remembered last frame. The
producer-side `duplicated` stat is unchanged. `docs/ARCHITECTURE.md` step 5
documents the new queue semantics; no TESTING.md invariant changed (`dropped 0`
still expected). Verification so far: `./container/build-mod.sh` builds clean;
`./scripts/run-helper-tests.sh` **16 pass / 0 fail** (helper untouched). The
4K60 DEGAUSS comparison for Step 1.4 gates 3–4 has not been run yet.

### Step 1.3 — Depth knobs (measure, don't guess)

- `FrameQueue` depth comes from the `frame-queue-depth` setting
  (default 3, max 8; `mod/mod.json`, clamped in `buildRecorderSettings`).
  At 4K RGBA each slot is 33.2 MB of host RAM (266 MB at depth 8) — fine,
  but raise the *default* only if DEGAUSS 4K logs show queue-full drops
  still dominating after duplicate coalescing (Step 1.2). Note the
  setting text says "when full, the recorder sends duplicate frames" —
  still true after Step 1.2.
- PBO ring size is `RenderTexture::kPboCount = 3` (`recorder.cpp`) ×
  33.2 MB VRAM at 4K. Try 4–5 only with evidence of `pboNoFree`
  (`no free buffer`) dominating after the other steps; each extra PBO is
  one more frame of GPU→CPU latency hiding.

### Step 1.4 — Tier 1 mitigation gates

Tier 1 is a mitigation tier, not the final 4K60 gate: without helper
threading or NV12 transport, the ~41 fps RGBA helper baseline may improve
only modestly. Do not block Tier 1 on reaching 60 fps; Tier 2 is the tier
expected to sustain 60 unique fps.

1. `./scripts/run-helper-tests.sh` fully passing (includes reset,
   abort, drop-without-final, hung-client, and count-mismatch cases).
2. Prebuilt-frame sender vs real helper at 4K: record the receive rate
   against the Step 1.0 baseline (~41 fps), with pipe-size improvement
   reported separately. A result in roughly the 45–55 fps range is
   acceptable for this intermediate tier; if it remains ~41 fps, Tier 1
   is still complete as a mitigation provided gate 3 passes, but Tier 2
   is then required for 60 fps.
3. Manual DEGAUSS 4K60 with timing on:
   - `captured` rises from the baseline tens of frames to the same
     order as the measured worker throughput (thousands of frames over
     a full take) — i.e. duplicate markers no longer starve real frames;
   - `mpdecimate` distinct frames ≈ `captured` (within a few percent);
   - `dropped 0` for the live attempt;
   - `ffprobe` bitrate returns to the tens-of-Mbps range on a full,
     mostly-unique take (compare 1080p's 36.5 Mbps).
   `video send` p50 may remain in the teens of ms at RGBA sizes; that is
   acceptable here and is measured again after Tier 2.
4. Regression: DEGAUSS 1080p60 unchanged quality/timings; one
   death-discard recording (attempt reset mid-take produces a valid
   `_2.mp4`); one manual cancel and one quit-to-menu (abort path).
5. Update `docs/ARCHITECTURE.md` (queue semantics) and
   `docs/TESTING.md` if any asserted invariant changed.

Expected outcome: unique-frame rate tracks whatever the helper can
sustain in RGBA mode, instead of collapsing to ~1.5 fps. Proceed to
Tier 2 for the remaining headroom needed for reliable 4K60.

---

## 5. Tier 2 — GPU RGBA→NV12 conversion in the mod, NV12 transport

Tier 2 is the main 4K60 fix and is independent of the Tier 1 mitigations
(it can land first), but doing Tier 1 first isolates measurements. With
Tier 2, frames on the wire shrink 33.2 MB → 12.4 MB at 4K
(2 GB/s → 0.74 GB/s per hop), which alone moves the pipe ceiling to
~200 fps. The helper's serialized read-then-write loop remains, but each
serialized unit is 2.7× smaller; helper threading is intentionally not
planned unless post-Tier-2 logs still show the helper as the bottleneck.
Duplicate coalescing (Step 1.2) remains worthwhile in either order as a
safety net for transient stalls.

### Step 2.1 — Protocol: add an NV12 pixel-format flag

Files: `shared/protocol.hpp`, `helper/src/main.cpp` (validation),
`scripts/helper-selftest.py`, `docs/PROTOCOL.md`.

- Add `Nv12 = 1u << 1` to `FrameFlags` (bit 0 is `FlipVertical`).
  Semantics: handshake `flags & Nv12` ⇒ every video payload is
  `width*height*3/2` bytes, NV12 planes, row order as produced by the
  mod's GPU conversion (must match today's RGBA readback row order —
  see Step 2.3 orientation check). `FlipVertical` combined with `Nv12`
  is unsupported: helper rejects the handshake if both are set (the mod
  never sets `FlipVertical` today; `settings.flags` is `None` in
  `buildRecorderSettings`).
- Bump `kVersion` 9 → 10 so a mismatched old helper rejects cleanly
  instead of misreading frame sizes. Update the helper's expected-size
  computation: `expected = nv12 ? w*h*3/2 : w*h*4` (helper currently
  hardcodes `* 4u`), and its handshake validation of flag bits.
- Update `scripts/helper-selftest.py`: add `--pixel-format {rgba,nv12}`
  (frame size + handshake flag byte; it already packs flags as 0), so
  the helper test matrix covers both. `scripts/run-helper-tests.sh`
  gains at least one NV12 case at 1080p and one at 4K.
- Note the mod and helper ship together (helper is a bundled resource in
  the `.geode`, see `scripts/install.sh`), so a version bump has no
  mixed-pairing window in normal installs.

### Step 2.2 — Mod setting and plumbing

Files: `mod/mod.json`, `mod/src/main.cpp` (`buildRecorderSettings`),
`mod/src/recorder.hpp` (`RecorderSettings`).

- Add a bool setting, e.g. `nv12-readback` ("NV12 GPU Readback"),
  **default on**, described as converting to NV12 on the GPU before
  transfer (fallback: disable if colors corrupt on a driver). This gives
  users/developers an A/B switch and a rollback that doesn't need a
  rebuild. Wire it like `use-pbo` (`boolSetting`) into
  `RecorderSettings` (add `bool useNv12 = true;`).
- In `buildRecorderSettings`, set `settings.flags |= Nv12` when the
  setting is on. Frame size derivation must follow the flag everywhere:
  `Recorder::start` computes `frameSize = width*height*4` for
  `queue.reset(...)` — parameterize by pixel format and pass the same
  format into `RenderTexture` (Step 2.3).
- `FrameQueue`, IPC worker, and statistics are format-agnostic (opaque
  byte slots) — no changes expected there beyond the size. This is the
  main reason Tier 2 is contained.

### Step 2.3 — Mod: GPU conversion pass in `RenderTexture`

File: `mod/src/recorder.cpp`, class `Recorder::RenderTexture`
(currently: scene FBO texture RGBA8 + PBO ring; `capture()` sync path and
`renderAndIssuePbo()`/`pollPbo()`/`copyPbo()` async path).

Design (fallback-safe: any failure → RGBA path as today, with a warning
log like the existing PBO-setup-failure warning):

1. **Targets.** Keep the existing scene FBO/texture. Add:
   - Y texture: `width×height`, single-channel (`GL_R8` if the context
     supports it — Mesa GD context is GL 4.6 compatibility, so yes;
     otherwise `GL_RED`/`GL_LUMINANCE` fallback decision during
     implementation), with its own FBO.
   - UV texture: `width/2×height/2`, two-channel (`GL_RG8`), own FBO.
     Width/height are already forced even (`evenDimension` in
     `buildRecorderSettings`), which NV12 requires.
2. **Conversion shaders.** Compile two tiny programs at `begin()` time
   (keep GLSL `#version 120` compatible with cocos2d's shader style;
   GD-under-Wine exposes 4.6 compat). Each draws one fullscreen triangle
   sampling the scene texture:
   - Y pass (full res): BT.601 limited-range luma per texel:
     `Y = 16/255 + 0.25679·R + 0.50413·G + 0.09790·B` (inputs normalized
     0..1; coefficients are the standard 65.481/128.553/24.966 scaled).
   - UV pass (half res): average the 2×2 block of source texels first,
     then BT.601 limited chroma:
     `Cb = 128/255 − 0.14822·R − 0.29099·G + 0.43921·B`,
     `Cr = 128/255 + 0.43921·R − 0.36779·G − 0.07137·B`.
   Store Cb in G, Cr in B. This matches what swscale produces for the
   current pipeline (BT.601 limited, verified in section 3) to within
   rounding/averaging differences of a few LSB — far below CQP-20
   quantization noise; Step 2.5 verifies empirically.
3. **Orientation (critical check).** Today's RGBA path reads the scene
   FBO with `glReadPixels` (bottom-up) and ffmpeg treats the buffer
   top-down with no flip — the composition is self-consistent. The
   conversion pass renders a quad *into* new FBOs, so texture-coordinate
   choices can silently mirror the image. During implementation, verify
   with an asymmetric test (e.g. record the level-info screen text or a
   gradient test level): NV12 output must be pixel-identical in layout
   to the RGBA path. Fix by flipping quad UVs or `texture()` v once,
   based on that test — do not guess.
4. **Readback.** Extend the PBO ring to NV12 slots: per slot, one Y PBO
   (`w*h` bytes) and one UV PBO (`w*h/2` bytes) sharing the slot's fence
   (issue both `glReadPixels` into their PBOs after the two conversion
   passes, one fence after the second). `pollPbo` is unchanged in
   spirit. `copyPbo` copies Y into `buffer[0..w*h)` and UV into
   `buffer[w*h..w*h*3/2)` via two `glGetBufferSubData` calls (timed
   together into `pboCopy`). Synchronous fallback path (`capture()`):
   same two passes + two `glReadPixels` into the queue slot directly.
   Frame size used by `captureFrame`/`RenderTexture::frameBytes()` must
   come from the format, not hardcode `*4`.
5. **Failure handling.** Shader compile/link errors, incomplete FBOs, or
   PBO setup failure ⇒ log once (`geode::log::warn`, mirroring the PBO
   warning), set a flag, and run the existing RGBA paths for that
   session (handshake flag must then be RGBA — so decide the format
   *before* the handshake: attempt NV12 setup in `Recorder::start`
   where `RenderTexture::begin` already runs pre-handshake, and clear
   the flag/settings if setup failed).

### Step 2.4 — Helper: accept NV12, drop the CPU conversion

File: `helper/src/main.cpp` (`startEncoder`, receive loop).

- `expected` frame size from the handshake flag (Step 2.1).
- ffmpeg args: `-pixel_format nv12` instead of `rgba`; filter stays
  `format=nv12,hwupload` (now a pure upload, no swscale conversion).
  The `FlipVertical` filter branch (`vflip,format=nv12,hwupload`) is
  unreachable for NV12 since the combination is rejected at handshake.
- Include pixel format in the existing "streaming …" info log line so
  field logs show which path produced a file.
- Selftest + run-helper-tests NV12 cases from Step 2.1 must pass,
  including discard-restart in NV12 mode (encoder restart reuses the
  same args; the restart path calls `startEncoder` again).

### Step 2.5 — Quality equivalence verification (gate before default-on)

1. **Plane-level check (best).** During development, add a temporary
   debug dump (setting/env-gated, removed or left harmless before ship):
   write the first captured NV12 frame raw next to the output. Compare
   against swscale's conversion of the same RGBA frame:
   `ffmpeg -i frame.png -vf format=nv12 -f rawvideo ref.nv12` vs the
   dump, scored with the `psnr` filter. Target: >50 dB average (rounding
   differences only). Investigate anything below ~45 dB as a bug
   (matrix, range, averaging, or orientation).
2. **End-to-end check.** Record DEGAUSS at 1080p with the setting off,
   then on (same level run; frames won't align perfectly between runs,
   so compare *statistics*, not pixels): file size/bitrate within ~2%,
   no visible hue shift when scrubbing both files, `color_range=tv`
   unchanged in `ffprobe`.
3. Only then keep the default-on; the setting remains as the escape
   hatch.

### Step 2.6 — Tier 2 acceptance gates

1. `./scripts/run-helper-tests.sh` including new NV12 cases passes;
   RGBA cases unchanged.
2. Manual DEGAUSS 4K60, NV12 on: `captured` ≥95% of sent, `duplicated`
   <1–5%, `video send` p50 single-digit ms (expect ~3–6 ms: 12.4 MB at
   loopback rates), `pbo copy` p50 <1 ms, bitrate back to tens of Mbps,
   `mpdecimate` distinct frames ≈ captured.
3. 1080p60 regression in both modes (setting on/off).
4. Discard/cancel/abort flows in NV12 mode (reuse the Step 1.4 regression list).
5. Docs: `docs/PROTOCOL.md` (flag + v10), `docs/ARCHITECTURE.md`
   (conversion location), `docs/TESTING.md` (NV12 A/B procedure),
   `mod.json` setting description.

Rollback at any point: set `nv12-readback` off (both peers revert to the
v9-compatible RGBA behavior within the same build), or revert the commit.

---

## 6. Sequencing, dependencies, and open decisions

Recommended order: **Step 1.0 baseline (complete) → Step 1.1 (complete) →
Step 1.2 → measure the Tier 1 mitigation → Tier 2 (2.1–2.6) → final 4K60
gates**.
Step 1.3 depth knobs are only for evidence-backed tuning. Tier 2 can
land before the Tier 1 mitigations if preferred; duplicate coalescing
(Step 1.2) remains worthwhile in either order as a safety net for
transient stalls (e.g. keyframe bursts, other machine load). Helper
reader/writer threading is excluded from this simplified plan and should
only be reconsidered if post-Tier-2 measurements still finger the helper
receive loop at NV12 sizes.

Open decisions for the implementer (defaults chosen above; revisit only
with log evidence):

| Decision | Default in this plan | Revisit if |
|---|---|---|
| Helper reader/writer threading | Out (deferred) | Post-Tier-2 logs show helper receive bottleneck at 12.4 MB frames |
| Drop-oldest slot recycling (1.2 optional) | Out | Coalescing still starves |
| Default queue depth / PBO count (1.3) | 3 / 3 | Queue-full or `pboNoFree` dominates after Step 1.2 |
| Mod `SO_SNDBUF` (1.1 optional) | Skip | qsox exposes a clean handle |
| NV12 setting default (2.2) | On, after 2.5 gate | Plane-level PSNR <45 dB |
| GLSL version / texture formats (2.3) | `#version 120`, `GL_R8`/`GL_RG8` | Driver through Wine rejects |

## 7. Risks

- **Helper serialization remains.** Without helper threading, the helper
  still reads each frame fully before writing it to ffmpeg. This is an
  accepted tradeoff of the simplified plan: Tier 2 shrinks each unit
  2.7×, and the larger pipe (Step 1.1) absorbs bursts. Only reopen
  threading if Tier 2 logs still show receive-bound throughput.
- **Silent color/orientation bug (2.3).** Mitigated by the Step 2.3
  orientation test and the Step 2.5 PSNR gate; keep the A/B setting
  until both pass.
- **Protocol pairing (2.1).** Version bump + bundled helper means
  mod/helper mismatch surfaces as a handshake rejection — annoying but
  safe; verify `scripts/install.sh` path updates both together.
- **Memory.** At 4K RGBA the mod queue slots (3×33 MB), retained last
  frame (33 MB), PBO ring (3×33 MB VRAM), and helper frame buffer
  (33 MB) total roughly 165 MB host / 100 MB VRAM in the worst case —
  acceptable on the test machine; Tier 2 cuts all of these by 2.7×.

## 8. Quick reference — files touched

| File | Tier | Change |
|---|---|---|
| `helper/src/main.cpp` | 1, 2 | Pipe size; NV12 size/args/validation (no receive-loop threading) |
| `mod/src/recorder.hpp` | 1, 2 | `FrameQueue` counter; `RecorderSettings.useNv12` |
| `mod/src/recorder.cpp` | 1, 2 | Duplicate coalescing; NV12 conversion + readback in `RenderTexture` |
| `shared/protocol.hpp` | 2 | `FrameFlags::Nv12`, `kVersion` 10 |
| `mod/src/main.cpp` | 2 | `nv12-readback` setting → handshake flag + frame size |
| `mod/mod.json` | 2 | New setting definition |
| `scripts/helper-selftest.py`, `scripts/run-helper-tests.sh` | 1, 2 | NV12 cases; (throughput tests need a prebuilt-frame sender, 3.2) |
| `scripts/helper-throughput.py` | 1 | Prebuilt-frame sender used for the Step 1.0 and Step 1.4 throughput gates |
| `docs/PROTOCOL.md`, `docs/ARCHITECTURE.md`, `docs/TESTING.md` | 1, 2 | Keep in sync per gate lists |

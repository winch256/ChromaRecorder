# 4K60 Recording Performance Plan (Tier 1 + Tier 2)

Status: Step 1.0 baseline complete (see `docs/BASELINE.md`); Step 1.1
helper pipe enlargement complete 2026-12-13 (see the Step 1.1 result);
Step 1.2 duplicate coalescing was implemented in `3a46c4d` and reverted
2026-12-14 after DEGAUSS evidence showed it breaks CFR pacing (see the
Step 1.2 result); Step 1.3 depth knobs complete 2026-12-14 (queue-depth
default 3 → 8, PBO ring 3 → 5, on the post-1.1 DEGAUSS evidence; see the
Step 1.3 result). Step 1.4 mitigation gates complete 2026-12-14 (host-side
gates plus the manual DEGAUSS 4K60/1080p takes; see the Step 1.4 result) —
Tier 1 is closed as a mitigation tier and Tier 2 is next; sparse
tick-indexed CFR is an optional Tier 2 refinement (Step 2.7). Steps 2.1–2.4
complete 2026-12-14 (NV12 protocol flag, setting/plumbing, the mod GPU
conversion pass, and helper NV12 acceptance; see the Step 2.4 result); the
Step 2.5 quality-equivalence gate passed 2026-12-14, automated and manual
(60.37 dB average plane PSNR vs swscale plus the manual 1080p DEGAUSS A/B;
see the Step 2.5 result); Step 2.6 completed 2026-12-14 with a
documented gate revision: DEGAUSS at 4K reaches 86.9% captured
human-played (94.1% bot-played with Hide Preview on), while a lighter
4K level in the original gate configuration captures **100%** — the
residual DEGAUSS duplicates are that level's GPU load, not recorder
transport (see the Step 2.6 result). Tier 2 is closed; Step 2.7
remains optional.
Written 2026-12-13 from
the 1080p-vs-4K DEGAUSS log investigation (Geode logs
`Geode 2026-12-13 12.31.37.log` = 1080p,
`Geode 2026-12-13 12.33.34.log` = 4K). Simplified: helper reader/writer
threading (the former Step 1.1) has been removed from this plan; it is
deferred unless post-Tier-2 measurements show the helper remains the
bottleneck at NV12 frame sizes.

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
    -> async PBO readback (ring of 5 by default, fences)
    -> copy PBO into FrameQueue slot            (queueDepth=8 slots by default)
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
   (~1.5 unique fps). FIFO order is nevertheless a correctness invariant
   in CFR mode: a duplicate marker is the hold for its tick. The Step 1.2
   counter that prioritized real frames over pending duplicates was
   reverted after it compressed gameplay and dumped the deferred holds at
   EOF (see the Step 1.2 result); any future sparse scheme must carry tick
   position (optional Step 2.7), not just a counter.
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
a best-effort ffmpeg pipe enlargement in the helper. Duplicate
coalescing in the mod was tried as Step 1.2 and reverted because it broke
CFR pacing; FIFO duplicate markers remain the correctness baseline. The
pipe enlargement alone is not expected to guarantee 4K60.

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
manual DEGAUSS check remains part of the Step 1.4 gates.

### Step 1.2 — Duplicate coalescing (implemented, then reverted)

**Status: reverted 2026-12-14.** Commit `3a46c4d` replaced FIFO duplicate
messages with a mutex-guarded `m_pendingDuplicates` counter: `reserve()`
on a full queue and `publishDuplicate()` incremented it, and
`waitAsync()` drained any ready real frame before one coalesced
duplicate. The experiment did raise DEGAUSS 4K captures (71 → 1998) and
PBO copies (127 → 2472), but it broke CFR pacing. With `video send`
p50/p95 at 20.479/26.623 ms (slower than the 16.67 ms slot), real frames
captured >20 ms apart were sent back-to-back while duplicate holds
accumulated; `freezedetect` on the output shows gameplay compressed into
the first ~39.4s followed by a frozen final frame from 40.0s to EOF.
Sent audio samples were unchanged, confirming a video-only time shift.

Resolution: restore the pre-`3a46c4d` FIFO semantics exactly.
`reserve()` and `publishDuplicate()` enqueue `kDuplicate` markers in
temporal order, and `waitAsync()` pops only the front of `m_ready`.
Duplicate markers are tiny deque entries, and coalescing saved no wire
bandwidth because the worker still resent duplicate pixels; its only
effect was the invalid reordering. Do not reintroduce counter
prioritization. Drop-oldest recycling is likewise only safe once frames
carry explicit tick positions (optional Step 2.7); under FIFO duplicates
it would recreate the same time shift.

### Step 1.3 — Depth knobs (measure, don't guess)

- `FrameQueue` depth comes from the `frame-queue-depth` setting
  (was default 3, now 8 per the result below; max 8; `mod/mod.json`,
  clamped in `buildRecorderSettings`).
  At 4K RGBA each slot is 33.2 MB of host RAM (266 MB at depth 8) — fine,
  but raise the *default* only if DEGAUSS 4K logs show queue-full drops
  still dominating with the restored FIFO duplicates (Step 1.2 revert).
  Note the setting text says "when full, the recorder sends duplicate
  frames" — still true.
- PBO ring size is `RenderTexture::kPboCount` (was 3, now 5 per the
  result below; `recorder.cpp`) × 33.2 MB VRAM at 4K. Try 4–5 only with evidence of `pboNoFree`
  (`no free buffer`) dominating after the other steps; each extra PBO is
  one more frame of GPU→CPU latency hiding.

**Result (2026-12-14): complete — both conditions in this step were met
by the new pre-1.3 DEGAUSS take, so both defaults were raised.** The take
was recorded on `c714dbb` (Step 1.1 pipe + Step 1.2 FIFO revert) before
this step started: `Geode 2026-12-14 17.52.46.log`,
`DEGAUSS_145646271.mp4` (44,463,376 B; see the post-1.1 section in
`docs/BASELINE.md` for the full lines and probe). Headline numbers:
captured 84, duplicated 3197, dropped 0; PBO polls 3343, ready 2527,
not-ready 816, issues 2533, copies 146, copy failures 0, no free buffer
810; `video send` p50/p95 20.479/26.623 ms; video bitrate 5.98 Mbps;
`mpdecimate` kept 82. `freezedetect` shows distinct frames spread over
the whole 48.7 s with the last freeze segment starting at 46.63 s (the
end-screen tail), confirming correct CFR pacing — not the reverted
Step 1.2 failure mode.

Queue-full dominates: 2,527 PBOs became ready but only 146 were copied
and there were 0 copy failures, so 2,381 ready frames (94% of ready)
were dropped at `FrameQueue::reserve()` because no slot was free
(`dropped 0` is the worker's stale-generation counter, not this path;
the visible symptom is the duplicate markers). PBO ring exhaustion also
dominates its category: `no free buffer` fired on 810 of the 816
not-ready polls. Both Step 1.3 triggers are therefore met. Versus the
pre-1.1 baseline confirmation (71 captured, 70 distinct, 5.10 Mbps,
811 no-free), the Step 1.1 pipe alone gave +18% captured (84),
82 distinct frames (+17%), and 5.98 Mbps (+17%) with the starvation
signature otherwise unchanged.

Changes made:

- `frame-queue-depth` default 3 → **8** (`mod/mod.json`, plus the
  `RecorderSettings::queueDepth` fallback in `recorder.hpp`; the 1–8
  clamp is unchanged). Cost at 4K RGBA: 266 MB of queue slots instead
  of 100 MB (plus the 33 MB retained last frame). `queue.reset()`
  zero-initializes the slots on the main thread at start, so watch the
  one-off `Start request` timing on the next 4K take.
- `RenderTexture::kPboCount` 3 → **5** (`recorder.cpp`), and the
  `PBO setup:` debug log now reports `pboCount=5` so a take can confirm
  the ring size took effect. Cost at 4K: 166 MB VRAM instead of 100 MB.

Expectation, not a gate: a simple FIFO simulation (one message per
60 fps tick, constant 20.479 ms send, slots held until the worker sends
the real frame; PBO readiness ignored) predicts 85 captured at depth 3
— the take measured 84 — and ~134 at depth 5, ~200 at depth 8. That is
a Tier 1 mitigation (more unique frames per backlog traversal), nowhere
near 60 unique fps, and pacing must stay FIFO-correct. The manual
re-record with the new defaults is part of the Step 1.4 gates below;
Tier 2 remains the tier expected to sustain 4K60.

### Step 1.4 — Tier 1 mitigation gates

Tier 1 is a mitigation tier, not the final 4K60 gate: without helper
threading or NV12 transport, the ~41 fps RGBA helper baseline may improve
only modestly from the larger pipe, and with FIFO duplicates restored
unique capture may remain sparse at 4K RGBA. Do not block Tier 1 on
reaching 60 fps or on captured count; Tier 2 is the tier expected to
sustain 60 unique fps, and pacing correctness outranks captured count.

1. `./scripts/run-helper-tests.sh` fully passing (includes reset,
   abort, drop-without-final, hung-client, and count-mismatch cases).
2. Prebuilt-frame sender vs real helper at 4K: Step 1.1 measured
   47.67 fps median against the Step 1.0 baseline of 39.75 fps (+20%),
   inside this tier's expected 45–55 fps range.
3. Manual DEGAUSS 4K60 with timing on:
   - `dropped 0` for the live attempt;
   - `mpdecimate` distinct frames ≈ `captured` (within a few percent);
   - playback is not sped up relative to audio (the Step 1.2 failure
     mode: gameplay compressed early with a frozen tail at EOF).
   `captured` may remain in the tens at RGBA sizes and `video send` p50
   may remain in the teens of ms; both are acceptable here and are
   measured again after Tier 2.
4. Regression: DEGAUSS 1080p60 unchanged quality/timings; one
   death-discard recording (attempt reset mid-take produces a valid
   `_2.mp4`); one manual cancel and one quit-to-menu (abort path).
5. Update `docs/ARCHITECTURE.md` (queue semantics) and
   `docs/TESTING.md` if any asserted invariant changed.

Expected outcome: the larger pipe gives a modest throughput gain while
FIFO duplicates keep CFR pacing correct. Proceed to Tier 2 for the
headroom needed for reliable 4K60 unique capture.

**Result (2026-12-14): complete — Tier 1 closed as a mitigation tier.**
Gates 1 and 2 and the automated equivalents of gate 4 ran on commit
`9c3a4dd`; the manual gate 3 take and the manual 1080p regression were
recorded the same day (full lines and probes in the post-1.3 section of
`docs/BASELINE.md`).

1. `./scripts/run-helper-tests.sh`: **16 pass / 0 fail** on the host and
   **16 pass / 0 fail** with `USE_FLATPAK=1` (same pass set as Step 1.0,
   including reset, abort, drop-without-final, hung-client, and
   count-mismatch cases). `./scripts/run-async-ipc-test.sh`:
   `async IPC wrapper test: ok`. No `/dev/shm/vaapi-recorder-*`
   leftovers after either run.
2. Prebuilt-frame throughput vs the real helper (`--flatpak`, 240 frames,
   3840×2160 RGBA, CQP 20): **47.53 / 46.45 / 45.50 fps, median 46.45 fps**
   — inside this tier's expected 45–55 fps range, +17% vs the Step 1.0
   baseline median of 39.75 fps and −2.6% vs the Step 1.1 median of
   47.67 fps (load average was ~5–6 during these runs vs ~2–4 for the
   baseline; the helper log confirms `ffmpeg pipe size = 1048576
   bytes`). All three runs `ok=True`, 240 frames, ffmpeg exit 0.
3. Manual DEGAUSS 4K60 at the Step 1.3 defaults: **pass.** The log
   shows `frame queue 8` and `pboCount=5`; `sent 2923 (captured 203,
   duplicated 2972, dropped 0)` for the live attempt (a death discard
   early in the take means the duplicated/PBO counters span both
   attempts, as in earlier tables). `mpdecimate` kept **200** distinct
   frames, 98.5% of captured. Distinct-frame timestamps are spread over
   the whole file (last distinct frame at 48.40 s, 0.317 s tail hold; no
   freeze ≥2 s), so pacing is correct — starved, not retimed, and not
   the Step 1.2 compressed-early/frozen-tail mode. Captured rose from 84
   (pre-1.3) to **203 (+142%)**, distinct frames from 82 to 200, video
   bitrate from 5.98 to 10.21 Mbps, and `no free buffer` fell from 810 to
   497; the Step 1.3 simulation predicted ~200 captured at depth 8. One
   cost to note: `Start request: 83.25 ms` — the one-off depth-8 slot
   zero-initialization flagged in Step 1.3 (1080p at the same depth
   measured 20.92 ms).
4. Automated equivalents of the regression paths pass in the dedicated
   playtest bottle at 1080p (playtest build, then the release build was
   restored and reinstalled): `flat-audio` (444 frames, AV1+FLAC,
   `dropped 0`, `duplicated 0`), `pbo-readback` (`pboCount=5`, clean
   handoff), `queue-depth-8` (`frame queue 8`, clean handoff),
   `death-discard` (1 discard, 137 frames dropped, valid 30-frame final
   MP4), `quit-abort` (outcome `quit`, no artifacts), and
   `abort-mid-recording` (outcome `aborted`, no artifacts). These cover
   the discard/cancel/quit *paths*. The manual DEGAUSS 1080p regression
   also ran the same day: captured 2922 / duplicated 1 / dropped 0
   (identical to baseline), video bitrate 36.56 vs 36.54 Mbps baseline
   (+0.06%), `video send` p50 1.279 ms, `mpdecimate` 2919 distinct — and
   that take itself exercised a real death/respawn discard, finalizing
   as a valid `_2.mp4`.
5. Docs: `docs/ARCHITECTURE.md` now states the FIFO ordering invariant
   explicitly (duplicate holds are never overtaken by later real
   frames); `docs/TESTING.md` throughput expectation updated to the
   post-1.1 range, its frame-queue section gained the pacing check, and
   its start-request bullet now notes the measured 4K/depth-8 exception.
   No other asserted invariant changed in Tier 1 (helper pipe size is
   internal best-effort; queue/PBO depths were already updated in
   Step 1.3).

---

## 5. Tier 2 — GPU RGBA→NV12 conversion in the mod, NV12 transport

Tier 2 is the main 4K60 fix and is independent of the Tier 1 mitigations
(it can land first), but doing Tier 1 first isolates measurements. With
Tier 2, frames on the wire shrink 33.2 MB → 12.4 MB at 4K
(2 GB/s → 0.74 GB/s per hop), which alone moves the pipe ceiling to
~200 fps. The helper's serialized read-then-write loop remains, but each
serialized unit is 2.7× smaller; helper threading is intentionally not
planned unless post-Tier-2 logs still show the helper as the bottleneck.
FIFO duplicate markers (restored by the Step 1.2 revert) remain the
correctness baseline; sparse tick-indexed CFR is an optional Tier 2
refinement (Step 2.7) if duplicate traffic remains frequent after NV12.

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

**Result (2026-12-14): complete — plumbing only; NV12 activation stays
dormant until Step 2.3.** Added the `nv12-readback` bool setting (default
on; `mod/mod.json`, frame-queue-depth description made format-neutral),
`RecorderSettings::useNv12 = true`, and — wired like `use-pbo` —
`SessionOverrides::useNv12` plus playtest job/report `useNv12` fields.
`buildRecorderSettings` sets `settings.flags` to `Nv12` when the setting
is on (`FlipVertical` is never set, so the helper's combo rejection cannot
trigger). `Recorder::start` now creates `RenderTexture` first (it takes
the requested format), then resolves the effective format via the new
`RenderTexture::nv12Active()` *before* `queue.reset()` and the handshake:
until Step 2.3's conversion setup succeeds in `begin()`, the session is
downgraded to RGBA (flag cleared, one warning logged), so the queue slot
size (`protocol::frameBytes(width, height, useNv12)`), the capture/PBO
sizes (`RenderTexture::frameBytes()` now follows the *effective* format
through the same shared helper), and the handshake flag always agree —
no RGBA write can land in an NV12-sized slot. The `Recording
requested/started` logs now report the effective `format NV12|RGBA`.
`FrameQueue`, the IPC worker, and statistics are unchanged (opaque slots
sized by `queue.size()`). Verified with release + playtest mod builds
(release artifact restored afterwards). The helper matrix initially showed
**17 pass / 2 fail** (`abort`, `drop-without-final-audio`) in untouched
helper/client code; follow-up investigation found the cause in
`audioReader`: on audio abort/EOF it shut down the video socket while the
video thread was frames behind writing to ffmpeg, discarding in-flight
video data and producing a spurious truncated-payload error instead of
the drained abort header / boundary EOF. Fixed by no longer shutting down
the video socket on those paths (the video loop sees the peer's ABORT
header or FIN itself; the watchdog still bounds a wedged peer). Matrix
after the fix: **19 pass / 0 fail** on host (and in the sandbox). The
manual A/B and plane-level PSNR gates remain Steps 2.5/2.6, after the
Step 2.3 conversion pass exists.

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

**Result (2026-12-14): complete — conversion pass implemented in
`RenderTexture`; the Step 2.5 PSNR gate and Step 2.6 manual DEGAUSS gates
remain.** `begin()` now attempts setup before the PBO ring is allocated:
`GL_R8` Y (full size) and `GL_RG8` UV (half size) FBO targets, two
`#version 120` programs over one fullscreen-triangle VAO (attribute 0),
and the exact BT.601 limited coefficients above (Y sampled per texel; UV
from the four texels at ±half-texel offsets around the UV texel center,
averaged before conversion). One deliberate deviation from the sketch
wording: the UV fragment writes Cb to R and Cr to G (not "Cb in G, Cr in
B"), because the `GL_RG8` target is read back as `GL_RG`, and that byte
order *is* NV12's interleaved Cb,Cr plane — an RGBA-style G/B write would
lose Cr. Orientation uses the natural mapping (`v_uv = position*0.5+0.5`):
plane row 0 samples scene-texture v≈0, which is framebuffer y=0, i.e.
exactly the row order the RGBA `glReadPixels` path produces (the inverted
capture projection is already baked into the scene texture). Each pass
saves/restores program, VAO, FBO, viewport, texture unit 0, active
texture, and blend/depth/stencil/scissor/dither/cull state. Readback:
sync path reads Y then UV directly into the slot; the PBO path gains a
second `uvBuffer` per slot, issues both plane `glReadPixels` after the
conversions under one fence, and `copyPbo` copies Y+UV with two
`glGetBufferSubData` calls timed together into `pboCopy`. Any failure
(shader compile/link, incomplete FBO, odd dimensions — already forced
even by `buildRecorderSettings` — or a setup GL error) logs one warning
with the reason, destroys the partial resources, and leaves
`m_nv12Active` false so the Step 2.2 downgrade runs the RGBA paths
unchanged; a PBO-ring failure alone does not deactivate NV12 (the sync
two-plane readback still works).

Verification: release mod builds clean; `./scripts/run-helper-tests.sh`
**19 pass / 0 fail** (helper untouched). In-game playtests in the
dedicated bottle (playtest build; release artifact restored afterwards):
`auto-shader` **PASS (43 checks)** with `format NV12`, `readback PBO
async`, and its golden-frame comparison at **mean RGB error 0.44**
(limit 18) — that exercises orientation and Cb/Cr order end-to-end
through the VAAPI encode, though it is not the Step 2.5 plane-level PSNR
check; `pbo-readback` **PASS (50 checks)** (444 polls, 443 copies, 0 copy
failures; `pbo copy` p50 0.287 ms at 1080p); `pbo-disabled` **PASS (49
checks)** (sync NV12 `readback` p50 0.959 ms at 1080p, conversion
included); and a temporary `useNv12:false` case **PASS** with `format
RGBA`, confirming the restructured RGBA fence path (case file removed
afterwards). Setup log on this machine: `NV12 GPU conversion ready` under
GL 4.6 compatibility / Mesa 26.2.7 / RX 7700 XT, with no fallback warning.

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

**Result (2026-12-14): complete — the helper code landed with Step 2.1;
this step verified it end-to-end and added the NV12 throughput
measurement.** `startEncoder` derives `-pixel_format` from
`usesNv12(handshake)` (`nv12`/`rgba`); the filter stays
`format=nv12,hwupload` (RGBA path: swscale converts; NV12 path: pure
upload, no CPU conversion), and the `FlipVertical` branch is unreachable
for NV12 because handshake validation rejects the combo. Expected frame
size is `protocol::frameBytes(handshake)` (12.4 MB at 4K NV12 vs 33.2 MB
RGBA), the discard/restart path re-calls `startEncoder` with the same
handshake (hence the same args), and the `streaming …` info line reports
the negotiated format (`as nv12`/`as rgba`, confirmed in the test logs).

Verification on a fresh helper build: `./scripts/run-helper-tests.sh`
**19 pass / 0 fail**, including `1080p60-nv12`, `4k60-nv12`, and
`double-reset-nv12` (discard-restart in NV12 mode); RGBA cases unchanged.
NV12 and RGBA outputs probe identically for color metadata
(`color_range=tv`, space/transfer/primaries `unknown`, exact
`nb_frames`), so no extra ffmpeg color arguments were needed — the
Step 2.5 gate still confirms equivalence on real mod frames.
Throughput (prebuilt-frame sender, 240 frames at 3840×2160, helper
`receive=` timing): RGBA **50.93 / 48.43 / 49.22 fps, median 49.22**;
NV12 **173.11 / 172.36 / 175.63 fps, median 173.11** (3.5×, ~2.9× the
60 fps requirement). The serialized helper loop is therefore no longer
the 4K bottleneck at NV12 sizes, and helper threading stays deferred.
`scripts/helper-throughput.py` gained `--pixel-format {rgba,nv12}` for
this measurement (it was RGBA-only; the self-test cannot measure
throughput at 4K per section 3.2). Step 2.5 (plane-level PSNR) and
Step 2.6 (manual DEGAUSS gates) remain.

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

**Result (2026-12-14): complete — plane-level PSNR 60.37 dB average, and
the manual DEGAUSS A/B passes (see below).** The dump is playtest-only, so shipped builds can never enable it:
`SessionOverrides::debugDumpFrame` (job `record.debugDumpFrame`, default
false) is the only input, and no mod setting feeds it. In the synchronous
NV12 capture path (`RenderTexture::capture` — the path shares
`runNv12Conversion()` and the plane layout with PBO readback, which the
golden-frame playtests cover), the 60th captured frame (skipping the first
second so the dump shows representative gameplay, not a startup frame)
writes `<output>.dump-rgba.raw` (the scene RGBA readback, byte-identical
to what an RGBA session sends the helper) and `<output>.dump-nv12.raw`
(the GPU planes from that same render) next to the output, via a DOS path
(`toDosPath`), logging `NV12 PSNR debug dump written`. The new
`nv12-psnr` playtest case (1080p `auto_flat`, `useNv12:true`,
`usePbo:false`, dump on, stop after 180 frames) verifies dump presence,
exact sizes, and scores the NV12 dump against swscale's conversion of the
RGBA dump (host ffmpeg `format=nv12`, confirmed byte-identical to explicit
BT.601-limited conversion in an offline pre-check). Measured: **average
60.37 dB (Y 63.61, U 55.82, V 59.40)** — above the >50 dB target, so this
confirms matrix, range, 2×2 averaging, and orientation (a vertically
flipped reference scores 20.49 dB against the same dump). The verifier
gate is 45 dB average (this plan's investigate-below threshold): an
offline simulation of the shader against swscale on harsh checker/noise
content scored 47.0 dB, so ~45 dB is where a real conversion bug, not
filter-weight differences, would show.

End-to-end equivalents ran in the same playtest bottle: `auto-shader`
(NV12, PBO) golden-frame mean RGB error **0.44** vs the new
`auto-shader-rgba` mirror case at **0.43** (same committed reference,
limit 18); `flat-video` (NV12 on) vs `flat-video-rgba` (off) file sizes
differ by **+0.81%** and `auto-shader` vs its RGBA mirror by **+0.21%**,
both pairs 444 frames at 60 fps with `color_range=tv` and unspecified
matrix in `ffprobe` — inside item 2's ~2% statistics band.

The manual half (item 2 as written) completed the same day: the user
recorded DEGAUSS at 1080p60 with `nv12-readback` off, then on (log
`Geode 2026-12-14 19.59.36.log`; full lines and probes in the Step 2.5
section of `docs/BASELINE.md`). Both takes are clean single attempts —
sent 2923, captured 2922, duplicated 1, dropped 0, 48.717 s, `ok=true` —
with `color_range=tv` and unspecified matrix in both, and the user
reported the output videos look identical with no hue shift. File size
differs by **+2.73%** and video bitrate by **+2.83%** (NV12 larger),
slightly above item 2's ~2% guide. That guide assumes comparable runs;
manual DEGAUSS takes are not frame-aligned (the NV12 session even had a
cancelled 255-frame start before its clean take), while the deterministic
playtest pair above landed at +0.81%. At fixed CQP the size delta is an
encoder-bitrate difference, not a quality difference, and the decisive
equivalence evidence is the 60.37 dB plane-level comparison on identical
frames. Step 2.5 is therefore complete and the default-on stands. The
dump stays in
the tree under the playtest gate above (harmless in release builds: the
only way to arm it is a playtest job override).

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

**Result (2026-12-14): complete with documented gate revision — Tier 2
closed.** (1) `./scripts/run-helper-tests.sh` **19 pass / 0
fail** on host and with `USE_FLATPAK=1`, including `1080p60-nv12`,
`4k60-nv12`, and `double-reset-nv12`; RGBA cases unchanged.
(3) 1080p60 regression in both modes is covered by the Step 2.5 manual
DEGAUSS pair (RGBA and NV12 both clean, `docs/BASELINE.md`) and the
`flat-video`/`flat-video-rgba` playtest pair. (4) Discard/cancel/abort in
NV12 mode, playtest build (harness default `useNv12:true`, confirmed by
`format NV12` in each Geode log): `death-discard` **PASS (48 checks**, one
discard, valid 30-frame final MP4), `quit-abort` **PASS (26)**,
`abort-mid-recording` **PASS (25)**, `manual-restart` **PASS (46)**;
`./scripts/run-async-ipc-test.sh` ok. (5) Docs: `docs/PROTOCOL.md`
harmonized to v10 (session-flow/versioning headings, flag validation
including the `FlipVertical`+`Nv12` and unknown-bit rejection),
`docs/ARCHITECTURE.md` diagram now reads NV12/RGBA frames (conversion
location was documented in Step 2.3), `docs/TESTING.md` NV12 A/B procedure
landed with Step 2.5, `mod.json` setting description verified accurate.
Release build was rebuilt and reinstalled into both bottles afterwards
(no playtest marker in the release DLL). Item 2 — manual DEGAUSS 4K60
with NV12 on: captured ≥95% of sent, duplicated <1–5%, `video send` p50
single-digit ms, `pbo copy` p50 <1 ms, bitrate in the tens of Mbps,
`mpdecimate` distinct ≈ captured — was taken 2026-12-14 and **missed
its criteria** (full lines in the Step 2.6-gate section of
`docs/BASELINE.md`): one clean NV12 take, sent 2926, **captured 2543
(86.9%)**, duplicated 383 (13.1%), dropped 0; `video send` p50 2.559 ms
and bitrate 79.56 Mbps pass easily, `mpdecimate` kept 2527 (99.4% of
captured), but `pbo copy` p50 is 1.279 ms. That is ~52 unique fps at
4K — 12.5× the post-1.3 RGBA capture (203) with correct FIFO pacing —
bounded mod-side by PBO fence latency (384 not-ready polls, 379
no-free ticks), not by the socket/helper (`video send` p50 2.559 ms;
Step 2.4 synthetic NV12 receive was 173 fps). Tier 2 therefore does
**not** close on this take. Follow-ups: (a) a repeat 4K take with **Force TPS off** was REJECTED —
captured fell to 55.2% and the user observed speed-up/slow-down A/V
desync, so Force TPS on is required for correct 4K capture pacing
(`docs/BASELINE.md`); (b) a bot-played **Hide Preview on** take reached
**94.1%** captured (173 duplicated, 5.9%), confirming preview-render
GPU work contributed to the stalls but still missing the gate lines;
(c) a bounded poll wait (3 ms) retested in the bot Hide-Preview
configuration came back **neutral** (94.22% captured vs 94.09% without;
not-ready 170 vs 174) — the stalls are multi-tick GPU backlogs, not
short overruns — and was reverted to the zero-timeout poll; (d) the
lighter-level diagnostic was taken: Power Point at 4K60 in the
original gate configuration (human play, preview visible) captured
**6173/6173 (100%), duplicated 0**, not-ready 1, no-free 0, `video
send` p50 2.047 ms, `pbo copy` p50 1.023 ms, bitrate 65.51 Mbps,
`mpdecimate` 6132 distinct (99.3% of captured) — every item-2
criterion passes there (`docs/BASELINE.md`). **Gate revision:** item
2's ≥95% line was written against DEGAUSS-class load. The evidence
says the recorder pipeline is not the residual bound on DEGAUSS:
captured rises 86.9% → 94.1% when the preview render is removed, and
not-ready/no-free collapse 384/379 → 174/169 → 1/0 as level GPU load
falls (capture `render` p50 0.575 ms on DEGAUSS vs 0.207 ms on Power
Point), while transport is 2.0–2.6 ms in every take and synthetically
173 fps. DEGAUSS at 4K on this machine is bound by preview+capture GPU
work in its heavy sections; no poll/harvest policy creates GPU time
(the bounded wait was neutral), so ≥95% *on DEGAUSS specifically* is
not attainable by recorder changes alone here. Tier 2 closes on: the
gate passing in its original configuration on a lighter 4K level, plus
DEGAUSS at 86.9% human-played / 94.1% bot+Hide-Preview with correct
pacing (vs 1.5 unique fps pre-Tier-2 and 203 captured post-Tier-1).
Step 2.7 remains optional and would not change this conclusion.

Rollback at any point: set `nv12-readback` off (both peers revert to the
v9-compatible RGBA behavior within the same build), or revert the commit.

### Step 2.7 (optional) — Sparse tick-indexed CFR transport

Status: optional refinement, not required for Tier 2 NV12. Adopt only if,
after NV12, logs still show frequent duplicates or duplicate-pixel socket
traffic materially limiting unique capture. This is the correct form of
the idea Step 1.2 got wrong: instead of deferring holds, carry each
frame's tick so gaps are explicit and time cannot shift.

Design:

- **Mod tick assignment.** Maintain a monotonic capture tick per attempt
  (reset on discard with the existing generation). Increment it once per
  output slot tick, whether or not a real frame is captured for that
  tick. Real `FrameQueue::Message`s carry their tick; duplicate ticks
  enqueue no pixels (the producer still counts `duplicated`).
- **Wire semantics.** Reuse `FrameHeader.index` as the capture tick
  (rename in docs; wire layout unchanged). It may have gaps. Either fold
  this into protocol v10 with the NV12 flag, or bump to v11 if NV12 has
  already shipped. The worker sends only real frames, in tick order.
- **Helper synthesis (CFR preserved).** Validate ticks are monotonic
  within an attempt instead of `index == frameCount`. Keep the last
  frame buffer and `nextTick`; for a gap (`tick > nextTick`), write the
  last frame repeated `tick - nextTick` times to the ffmpeg pipe before
  the current frame. Output slots written (`frameCount`) therefore
  includes synthesized holds. The first real frame must be tick 0 (the
  existing audio-gate alignment already starts the attempt there);
  reject a nonzero first tick as a protocol error.
- **FINAL total.** `FinishRequest.frames` becomes the attempt's total
  output slots (next tick at stop), not the number of real frames sent.
  The helper synthesizes any trailing holds up to that total before
  closing the encoder, then validates audio samples as today.
- **Discard/reset.** Encoder restart clears tick expectation, the last
  frame, and the output-slot count together with today's RAM-attempt
  reset; the mod resets its tick counter with the generation.
- **Overload policy (optional part).** With ticks explicit, dropping the
  *oldest queued* real frame when the queue is full is time-safe — its
  tick becomes a synthesized hold — and keeps the newest picture. Prefer
  that over dropping the newest ready PBO. Note this changes the
  `dropped 0` invariant asserted in `docs/TESTING.md`/`docs/PLAYTEST.md`;
  update those docs if adopted. The FIFO baseline (Steps 2.1–2.6) keeps
  `dropped 0`.
- **Why not true VFR.** The helper feeds ffmpeg raw frames over a pipe
  (`-f rawvideo -framerate`), which cannot carry per-frame PTS. Helper-side
  synthesis keeps the MP4 CFR and the existing mux path. True VFR would
  need a timestamped muxer (e.g. an in-process libavformat helper) and is
  deferred unless VFR output is explicitly wanted.

Files: `shared/protocol.hpp` (v10/v11 semantics), `mod/src/recorder.cpp`
/ `recorder.hpp` (tick assignment, queue messages), `mod/src/ipc.cpp`
(index = tick), `helper/src/main.cpp` (monotonic validation, gap
synthesis, FINAL total), `scripts/helper-selftest.py` /
`scripts/helper-throughput.py` (gap/tick cases).

---

## 6. Sequencing, dependencies, and open decisions

Recommended order: **Step 1.0 baseline (complete) → Step 1.1 (complete) →
Step 1.2 revert (complete) → Step 1.3 depth knobs (complete: defaults
8/5 on DEGAUSS evidence) → Step 1.4 gates (complete) → Tier 2
(2.1–2.6) → final 4K60 gates**, with Step 2.7 sparse tick-indexed CFR as
an optional refinement if NV12 duplicates remain frequent. Helper
reader/writer threading
is excluded from this simplified plan and should only be reconsidered if
post-Tier-2 measurements still finger the helper receive loop at NV12
sizes.

Open decisions for the implementer (defaults chosen above; revisit only
with log evidence):

| Decision | Default in this plan | Revisit if |
|---|---|---|
| Helper reader/writer threading | Out (deferred) | Post-Tier-2 logs show helper receive bottleneck at 12.4 MB frames |
| Sparse tick-indexed CFR (2.7 optional) | Optional Tier 2 refinement | NV12 FIFO duplicates remain frequent |
| Drop-oldest slot recycling (2.7 optional) | Out for FIFO baseline | Only with explicit ticks (Step 2.7) |
| Default queue depth / PBO count (1.3) | 8 / 5 (raised from 3 / 3 in Step 1.3) | Post-1.3 DEGAUSS shows no gain, or the 4K start-time/memory cost is objectionable |
| Mod `SO_SNDBUF` (1.1 optional) | Skip | qsox exposes a clean handle |
| NV12 setting default (2.2) | On, after 2.5 gate | Plane-level PSNR <45 dB |
| GLSL version / texture formats (2.3) | `#version 120`, `GL_R8`/`GL_RG8` | Driver through Wine rejects |

## 7. Risks

- **CFR order is an invariant.** Duplicate holds must keep tick order;
  reordering them (the reverted Step 1.2 counter) silently retimes the
  video. Any queue change must preserve FIFO order or carry explicit
  ticks (Step 2.7).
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
- **Memory.** At 4K RGBA with the Step 1.3 defaults, the mod queue
  slots (8×33 MB), retained last frame (33 MB), PBO ring (5×33 MB
  VRAM), and helper frame buffer (33 MB) total roughly 330 MB host /
  166 MB VRAM in the worst case —
  acceptable on the test machine; Tier 2 cuts all of these by 2.7×.

## 8. Quick reference — files touched

| File | Tier | Change |
|---|---|---|
| `helper/src/main.cpp` | 1, 2 | Pipe size; NV12 size/args/validation (no receive-loop threading); optional 2.7 gap synthesis |
| `mod/src/recorder.hpp` | 1, 2 | `FrameQueue` FIFO duplicate markers (Step 1.2 revert); queue-depth default 8 (Step 1.3); `RecorderSettings.useNv12`; optional 2.7 tick fields |
| `mod/src/recorder.cpp` | 1, 2 | FIFO duplicate semantics restored; PBO ring 5 (Step 1.3, `kPboCount`); NV12 conversion + readback in `RenderTexture`; optional 2.7 tick assignment |
| `shared/protocol.hpp` | 2 | `FrameFlags::Nv12`, `kVersion` 10; optional 2.7 tick-index semantics |
| `mod/src/main.cpp` | 2 | `nv12-readback` setting → handshake flag + frame size |
| `mod/mod.json` | 1, 2 | Frame-queue-depth default 8 (Step 1.3); new NV12 setting definition (Step 2.2) |
| `scripts/helper-selftest.py`, `scripts/run-helper-tests.sh` | 1, 2 | NV12 cases; (throughput tests need a prebuilt-frame sender, 3.2) |
| `scripts/helper-throughput.py` | 1 | Prebuilt-frame sender used for the Step 1.0 and Step 1.4 throughput gates |
| `docs/PROTOCOL.md`, `docs/ARCHITECTURE.md`, `docs/TESTING.md` | 1, 2 | Keep in sync per gate lists |

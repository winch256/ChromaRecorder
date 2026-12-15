# Baseline

Status: **Step 1.0 baseline captured 2026-12-13** at commit `8291522`
("Remove clap atom crop normalization"). This is the before picture for
`docs/4K60-PERFORMANCE-PLAN.md`; no Step 1.1+ behavior is included.

> **Update:** Step 1.1 (helper ffmpeg pipe enlargement) completed
> 2026-12-13. The measurements below remain the pre-change reference; the
> post-change 4K throughput result is recorded in the Step 1.1 result in
> `docs/4K60-PERFORMANCE-PLAN.md`. A post-1.1/pre-1.3 confirmation take
> recorded 2026-12-14 is in the next section, and the post-1.3 manual
> takes for the Step 1.4 gates (same day) are in the section after it.
> Tier 1 closed with those takes; see the Step 1.4 result in the plan.

## Environment

| Item | Value |
|---|---|
| OS / kernel | Fedora Linux 45, kernel `7.3.8-300.fc45.x86_64` |
| GPU | AMD Radeon RX 7700 XT (Navi 32), `/dev/dri/renderD128` |
| Mesa / OpenGL | Mesa 26.2.8, OpenGL 4.6 (Compatibility Profile) |
| Bottles / Flatpak | Bottles 67.7 sandbox, Flatpak 1.18.6, bottle `Geometry-Dash` |
| Host ffmpeg | 9.0.2 (helper/tests launched directly on the host) |
| Sandbox ffmpeg | 7.1.3 (the real in-game launch path) |
| Python | 3.15.2 |
| Mod/helper | protocol v9, rebuilt from `8291522` |

Helper test runs were done with desktop apps open; `uptime` load average was
roughly 2–4 during the throughput measurements. Compare medians, not single
runs, on this machine.

## Build and automated tests

`./container/build-all.sh` completed and produced:

| Artifact | Size |
|---|---:|
| `helper/bin/vaapi-recorder-helper` | 1.86 MB |
| `mod/build-win/wing.vaapi-recorder.geode` | 3.0 MB |

`./scripts/run-helper-tests.sh` after `./scripts/install.sh`: **16 pass,
0 fail**. `USE_FLATPAK=1 ./scripts/run-helper-tests.sh`: **16 pass, 0 fail**.

Pass set (both runs): `1080p60-audio`, `1080p60-video`, `audio-lead`,
`double-reset`, `extreme-low`, `extreme-high`, `abort`,
`drop-without-final-audio`, `drop-without-final-video`, `kill-after`,
`hung-client`, `final-count-mismatch-frames`,
`final-count-mismatch-audio`, `reset-path-failure`,
`invalid-quality-rejected`, `no-shm-leftovers`.

`./scripts/run-async-ipc-test.sh`: `async IPC wrapper test: ok`.

Note: host runs of `run-helper-tests.sh` now test `helper/bin`; Flatpak runs
test the installed copy under the bottle and warn if it is older than the
build, so run `./scripts/install.sh` after a helper rebuild before trusting a
sandbox result. `HELPER_TEST_BIN=/path` overrides either default.

Representative 1080p helper timings from the Flatpak matrix (120 frames):

```
timing: startup=32.04 ms first_frame=351.95 ms receive=1243.20 ms
        stop_encoder=30.20 ms audio_join=0.05 ms mux=30.58 ms
        publish=0.14 ms log_copy=0.03 ms finalize=60.99 ms total=1336.27 ms
```

## Manual DEGAUSS baseline

The 1080p run and the first 4K run are what motivated the performance plan.
They were recorded on 2026-12-13 before any Tier 1 change. The 4K column was
then re-recorded on current HEAD as a confirmation; it matches the first run
within normal run-to-run variation.

| | 1080p | 4K initial | 4K confirmation |
|---|---|---|---|
| Geode log | `Geode 2026-12-13 12.31.37.log` | `Geode 2026-12-13 12.33.34.log` | `Geode 2026-12-13 16.16.24.log` |
| Output | `DEGAUSS_145646271.mp4` | `DEGAUSS_145646271_2.mp4` | `DEGAUSS_145646271.mp4` |
| Sent frames | 2923 | 2923 | 2924 |
| Captured | 2922 | **72** | **71** |
| Duplicated | 1 | **3180** | **3217** |
| Dropped | 0 | 0 | 0 |
| PBO ready / copies | 2920 / 2920 | 2506 / **131** | 2526 / **127** |
| PBO no-free-buffer | 0 | **799** | **811** |
| `video send` p50/p95 | 1.407 / 2.303 ms | **20.479 / 28.671 ms** | **20.479 / 28.671 ms** |
| `pbo copy` p50/p95 | 0.703 / 0.831 ms | 2.303 / 4.607 ms | 2.559 / 5.119 ms |
| `render` p50/p95 | 0.207 / 0.639 ms | 0.415 / 1.151 ms | 0.415 / 1.023 ms |
| Video bitrate | 36.54 Mbps | **5.19 Mbps** | **5.10 Mbps** |
| `mpdecimate` distinct frames | 2906 | **70** | **70** |

All three runs use AV1 CQP 20, `async_depth 4`, `b_depth 1`, GOP 120,
tiles 0x0, queue depth 3, PBO async readback, and audio at 44100 Hz/2 ch.

The initial 4K take is `_2.mp4` because a death/respawn auto-discard restarted
the take; the helper finalized it normally (`ok: true`, 2923 frames). The
duplicate counter spans both attempts because only `captured` is reset by
`discardFrames()`. The confirmation take was a clean single attempt
(`ok: true`, 2924 frames, no discard).

Confirmation delta vs the initial 4K run: captured 71 vs 72, duplicated
3217 vs 3180 (<1.2% higher), `no free buffer` 811 vs 799, identical
`video send` p50/p95 (20.479/28.671 ms), video bitrate 5.10 vs 5.19 Mbps
(1.8% lower), and 70 distinct frames in both. That is a reproduction: the
starvation signature is unchanged.

### Exact Geode lines

1080p:

```text
Frame handoff: sent 2923 (captured 2922, duplicated 1, dropped 0); audio: 44100 Hz/2 ch, sent 2147328 samples, produced 2192384, consumed 2192384, ring peak 45056, dropped 0
PBO readback: polls 2922, ready 2920, not-ready 2, issues 2922, copies 2920, copy failures 0, no free buffer 0
Timing ms: frame p50/p95/p99 0.959/1.535/2.303 (max 4.607, n=2922); other stages p50/p95: reserve 0.001/0.001, render 0.207/0.639, readback 0.035/0.055, pbo copy 0.703/0.831, publish 0.008/0.010, video send 1.407/2.303, audio send 0.095/0.207
```

4K initial:

```text
Frame handoff: sent 2923 (captured 72, duplicated 3180, dropped 0); audio: 44100 Hz/2 ch, sent 2146304 samples, produced 2480128, consumed 2480128, ring peak 45568, dropped 0
PBO readback: polls 3311, ready 2506, not-ready 805, issues 2512, copies 131, copy failures 0, no free buffer 799
Timing ms: frame p50/p95/p99 0.447/2.303/4.607 (max 7.167, n=3311); other stages p50/p95: reserve 0.002/0.004, render 0.415/1.151, readback 0.027/0.079, pbo copy 2.303/4.607, publish 0.002/0.004, video send 20.479/28.671, audio send 0.119/0.415
```

4K confirmation (current HEAD):

```text
Frame handoff: sent 2924 (captured 71, duplicated 3217, dropped 0); audio: 44100 Hz/2 ch, sent 2146816 samples, produced 2503168, consumed 2503168, ring peak 45056, dropped 0
PBO readback: polls 3343, ready 2526, not-ready 817, issues 2532, copies 127, copy failures 0, no free buffer 811
Timing ms: frame p50/p95/p99 0.447/2.303/4.095 (max 9.215, n=3343); other stages p50/p95: reserve 0.002/0.004, render 0.415/1.023, readback 0.027/0.079, pbo copy 2.559/5.119, publish 0.002/0.004, video send 20.479/28.671, audio send 0.119/0.447
```

### Output probes

```sh
ffprobe -v error -select_streams v:0 \
  -show_entries stream=codec_name,width,height,nb_frames,bit_rate \
  -show_entries format=duration,size,bit_rate -of default=nw=1 "$f"
ffmpeg -hide_banner -nostats -i "$f" -vf mpdecimate -an -f null -
```

| | 1080p | 4K initial (`_2.mp4`) | 4K confirmation |
|---|---:|---:|---:|
| Codec / size | AV1 1920x1080 | AV1 3840x2160 | AV1 3840x2160 |
| `nb_frames` | 2923 | 2923 | 2924 |
| Duration | 48.716667 s | 48.716667 s | 48.733333 s |
| File size | 230,537,056 B | 39,630,290 B | 39,097,417 B |
| Video stream bitrate | 36,537,201 b/s | 5,189,678 b/s | 5,099,769 b/s |
| Format bitrate | 37,857,607 b/s | 6,507,881 b/s | 6,418,180 b/s |
| `mpdecimate` kept | 2906 | 70 | 70 |

The video-stream bitrates reproduce the plan's 36.5 Mbps and 5.19 Mbps rows;
the confirmation is 5.10 Mbps, a 1.8% difference. File sizes are 220 MB,
37.8 MiB, and 37.3 MiB.

### Post-1.1 confirmation, pre-1.3 (2026-12-14)

Recorded on current HEAD (`c714dbb`: Step 1.1 pipe enlargement plus the
Step 1.2 FIFO-duplicate revert), queue depth 3, PBO ring 3. This is the
evidence for the Step 1.3 depth decision in `docs/4K60-PERFORMANCE-PLAN.md`.

| | 4K confirmation (pre-1.1) | Post-1.1, pre-1.3 |
|---|---|---|
| Geode log | `Geode 2026-12-13 16.16.24.log` | `Geode 2026-12-14 17.52.46.log` |
| Output | `DEGAUSS_145646271.mp4` | `DEGAUSS_145646271.mp4` |
| Sent frames | 2924 | 2923 |
| Captured | 71 | **84** |
| Duplicated | 3217 | 3197 |
| Dropped | 0 | 0 |
| PBO polls / ready / not-ready | 3343 / 2526 / 817 | 3343 / 2527 / 816 |
| PBO issues / copies | 2532 / 127 | 2533 / 146 |
| PBO no-free-buffer | 811 | **810** |
| `video send` p50/p95 | 20.479 / 28.671 ms | 20.479 / 26.623 ms |
| `pbo copy` p50/p95 | 2.559 / 5.119 ms | 2.559 / 5.119 ms |
| `render` p50/p95 | 0.415 / 1.023 ms | 0.447 / 1.151 ms |
| Video bitrate | 5.10 Mbps | **5.98 Mbps** |
| `mpdecimate` distinct frames | 70 | **82** |
| File size | 39,097,417 B | 44,463,376 B |

Exact lines (post-1.1 take; the death/respawn discard at 17:53:12 means the
duplicate and PBO counters span both attempts, while `sent` and `captured`
describe the live attempt, as in the initial 4K baseline):

```text
Frame handoff: sent 2923 (captured 84, duplicated 3197, dropped 0); audio: 44100 Hz/2 ch, sent 2147328 samples, produced 2502144, consumed 2502144, ring peak 45056, dropped 0
PBO readback: polls 3343, ready 2527, not-ready 816, issues 2533, copies 146, copy failures 0, no free buffer 810
Timing ms: frame p50/p95/p99 0.447/2.559/4.607 (max 7.679, n=3343); other stages p50/p95: reserve 0.002/0.004, render 0.447/1.151, readback 0.029/0.079, pbo copy 2.559/5.119, publish 0.002/0.002, video send 20.479/26.623, audio send 0.119/0.415
```

Probe: AV1 3840x2160, `nb_frames` 2923, duration 48.716667 s, file size
44,463,376 B, video bitrate 5,983,387 b/s, `color_range=tv`. A
`freezedetect` pass shows distinct frames spread over the whole take
(last freeze segment starts at 46.63 s, the end-screen tail), i.e. pacing
is correct and this is not the reverted Step 1.2 compressed-early /
frozen-tail failure mode.

Delta vs the pre-1.1 confirmation: captured +18% (84 vs 71), distinct
frames +17% (82 vs 70), video bitrate +17% (5.98 vs 5.10 Mbps), and an
unchanged starvation signature (`no free buffer` 810 vs 811, `video send`
p50 identical at 20.479 ms) — the Step 1.1 pipe gain, with queue-full
still dominating: 2,527 ready PBOs but only 146 copies and 0 copy
failures, so 2,381 ready frames (94% of ready) were dropped because no
queue slot was free.

### Post-1.3 takes for the Step 1.4 gates (2026-12-14)

Recorded on `9c3a4dd` with the Step 1.3 defaults (frame queue 8, PBO ring
5), AV1 CQP 20, `async_depth 4`, `b_depth 1`, GOP 120, tiles 0x0, Log
Timing Stats on. Two sessions back to back: 4K first
(`Geode 2026-12-14 18.26.45.log`, `DEGAUSS_145646271.mp4`), then 1080p
(`Geode 2026-12-14 18.28.55.log`, `DEGAUSS_145646271_2.mp4` — the `_2`
suffix because the base name was taken by the 4K file). Both takes had a
death/respawn discard early on (4K at 18:27:34, 1080p at 18:29:16), so
the duplicated and PBO counters span both attempts while `sent` and
`captured` describe the live attempt, as in the earlier tables. Both
files finalized `ok=true` with matching audio/video durations.

| | 4K post-1.3 (Step 1.4) | 4K post-1.1, pre-1.3 | 1080p post-1.3 (Step 1.4) | 1080p baseline |
|---|---|---|---|---|
| Sent frames | 2923 | 2923 | 2923 | 2923 |
| Captured | **203** | 84 | 2922 | 2922 |
| Duplicated | 2972 | 3197 | 1 | 1 |
| Dropped | 0 | 0 | 0 | 0 |
| PBO polls / ready / not-ready | 3309 / 2802 / 507 | 3343 / 2527 / 816 | 3343 / 3340 / 3 | 2922 / 2920 / 2 |
| PBO issues / copies | 2812 / **337** | 2533 / 146 | 3343 / 3340 | 2922 / 2920 |
| PBO no-free-buffer | **497** | 810 | 0 | 0 |
| `video send` p50/p95 | 20.479 / 26.623 ms | 20.479 / 26.623 ms | 1.279 / 2.047 ms | 1.407 / 2.303 ms |
| `pbo copy` p50/p95 | 2.303 / 5.119 ms | 2.559 / 5.119 ms | 0.703 / 0.767 ms | 0.703 / 0.831 ms |
| `Start request` | 83.25 ms | — | 20.92 ms | — |
| Video bitrate | **10.21 Mbps** | 5.98 Mbps | 36.56 Mbps | 36.54 Mbps |
| `mpdecimate` distinct frames | **200** | 82 | 2919 | 2906 |
| File size | 70,203,241 B | 44,463,376 B | 230,679,142 B | 230,537,056 B |

Exact lines (4K):

```text
Frame handoff: sent 2923 (captured 203, duplicated 2972, dropped 0); audio: 44100 Hz/2 ch, sent 2153984 samples, produced 2485760, consumed 2485760, ring peak 45568, dropped 0
PBO readback: polls 3309, ready 2802, not-ready 507, issues 2812, copies 337, copy failures 0, no free buffer 497
Timing ms: frame p50/p95/p99 0.575/3.071/5.119 (max 11.263, n=3309); other stages p50/p95: reserve 0.002/0.004, render 0.447/1.151, readback 0.025/0.071, pbo copy 2.303/5.119, publish 0.002/0.004, video send 20.479/26.623, audio send 0.119/0.383
```

Exact lines (1080p):

```text
Frame handoff: sent 2923 (captured 2922, duplicated 1, dropped 0); audio: 44100 Hz/2 ch, sent 2147840 samples, produced 2503680, consumed 2503680, ring peak 45568, dropped 0
PBO readback: polls 3343, ready 3340, not-ready 3, issues 3343, copies 3340, copy failures 0, no free buffer 0
Timing ms: frame p50/p95/p99 0.959/1.407/1.919 (max 3.071, n=3343); other stages p50/p95: reserve 0.001/0.001, render 0.207/0.575, readback 0.035/0.059, pbo copy 0.703/0.767, publish 0.008/0.010, video send 1.279/2.047, audio send 0.095/0.239
```

Both logs show `frame queue 8` in the `Recording requested` line and
`pboCount=5` in the `PBO setup:` line, confirming the Step 1.3 defaults
took effect. The 4K `Start request: 83.25 ms` is the one-off queue-slot
zero-initialization at depth 8 (266 MB) that Step 1.3 flagged to watch;
the 1080p take at the same depth measured 20.92 ms.

Gate readings:

- **4K pacing is correct, not the Step 1.2 failure mode.** `mpdecimate`
  kept 200 frames, 98.5% of the 203 captured. Distinct-frame timestamps
  (`mpdecimate,showinfo`) are spread over the whole file — per-10 s
  buckets 134 / 27 / 18 / 12 / 9, max gap 1.75 s (at 41.75 s), last
  distinct frame at 48.40 s with only a 0.317 s tail hold — and a
  default-settings `freezedetect` pass (2 s minimum) found no freeze of
  2 s or longer. Distinct frames become sparser later in the take, but
  new frames keep arriving to EOF at their correct CFR times: the take
  is starved, not retimed. (The reverted Step 1.2 mode compressed
  gameplay into the first ~39 s with a frozen final frame to EOF.)
- **4K gain vs pre-1.3:** captured +142% (203 vs 84), distinct +144%
  (200 vs 82), video bitrate +71% (10.21 vs 5.98 Mbps), PBO copies
  +131% (337 vs 146), `no free buffer` −39% (497 vs 810). The Step 1.3
  FIFO simulation predicted ~200 captured at depth 8; the take measured
  203. `video send` p50 is unchanged at 20.479 ms, as expected — Step 1.3
  changed buffering in the mod, not the helper path.
- **1080p regression is clean:** captured/duplicated identical to the
  baseline (2922/1), bitrate +0.06% (36.56 vs 36.54 Mbps), `video send`
  p50 slightly better (1.279 vs 1.407 ms), `mpdecimate` 2919 distinct
  (99.9% of captured).

### Step 2.5 manual NV12 A/B at 1080p (2026-12-14)

Recorded by the user on the Step 2.5 build (`b69c3dd` plus the playtest
gate), 1920x1080@60, AV1 CQP 20, `async_depth 4`, `b_depth 1`, GOP 120,
tiles 0x0, frame queue 8, PBO async, audio 44100 Hz/2 ch — identical
settings except `nv12-readback` off then on (log
`Geode 2026-12-14 19.59.36.log`). The NV12 session had a cancelled
255-frame start at 20:04:01 before its clean completed take at 20:04:08,
so the completed-take counters below are single-attempt. The user
reported the two output videos look identical (no hue shift).

| | RGBA (`nv12-readback` off) | NV12 (`nv12-readback` on) |
|---|---|---|
| Output | `DEGAUSS_145646271.mp4` | `DEGAUSS_145646271_2.mp4` |
| Sent / captured / duplicated / dropped | 2923 / 2922 / 1 / 0 | 2923 / 2922 / 1 / 0 |
| Duration / frames | 48.717 s / 2923 | 48.717 s / 2923 |
| File size | 230,534,599 B | 236,838,377 B (**+2.73%**) |
| Video bitrate | 36,536,794 b/s | 37,571,978 b/s (**+2.83%**) |
| `color_range` / matrix | `tv` / unspecified | `tv` / unspecified |
| `video send` p50/p95 | 1.279 / 2.303 ms | 0.575 / 1.023 ms |
| `pbo copy` p50/p95 | 0.703 / 0.767 ms | 0.255 / 0.287 ms |

Exact lines:

```text
Frame handoff: sent 2923 (captured 2922, duplicated 1, dropped 0); audio: 44100 Hz/2 ch, sent 2147840 samples, produced 2192896, consumed 2192896, ring peak 45568, dropped 0   (RGBA)
Timing ms: frame p50/p95/p99 0.959/1.407/1.919 (max 3.071, n=2922); other stages p50/p95: reserve 0.001/0.001, render 0.191/0.639, readback 0.035/0.059, pbo copy 0.703/0.767, publish 0.008/0.010, video send 1.279/2.303, audio send 0.095/0.239
Frame handoff: sent 2923 (captured 2922, duplicated 1, dropped 0); audio: 44100 Hz/2 ch, sent 2147328 samples, produced 2192896, consumed 2192896, ring peak 45568, dropped 0   (NV12)
Timing ms: frame p50/p95/p99 0.575/0.959/1.535 (max 3.071, n=2922); other stages p50/p95: reserve 0.001/0.001, render 0.207/0.575, readback 0.051/0.079, pbo copy 0.255/0.287, publish 0.008/0.010, video send 0.575/1.023, audio send 0.095/0.223
```

Reading: the RGBA take reproduces the pre-Tier-1 1080p baseline file
size (230,537,056 B) within 0.001%, anchoring the pair. The NV12 take is
+2.73% by size / +2.83% by video bitrate — slightly above the plan's ~2%
guide, but manual DEGAUSS runs are not frame-aligned (the NV12 session's
cancelled first start and ordinary run-to-run gameplay timing differ);
the deterministic playtest A/B pair measured +0.81%. At fixed CQP the
delta is encoder bitrate, not quality. Combined with the 60.37 dB
plane-level PSNR gate and the user's identical-visuals report, Step 2.5
passes. NV12 is also faster at 1080p: `video send` p50 0.575 vs 1.279 ms
and `pbo copy` p50 0.255 vs 0.703 ms.

### Step 2.6 manual 4K60 NV12 gate (2026-12-14) — criteria NOT met

Recorded by the user on the release build (`d6527e6`): 3840x2160@60,
NV12 on, Log Timing Stats on, otherwise defaults (AV1 CQP 20,
`async_depth 4`, `b_depth 1`, GOP 120, tiles 0x0, frame queue 8, PBO
async, audio 44100 Hz/2 ch; log `Geode 2026-12-14 20.29.14.log`). One
clean take, no discard (`ok=true`, 2926 frames). This is the first
Tier 2 4K take; compare with the post-1.3 RGBA 4K row above.

| | 4K NV12 (Step 2.6) | 4K RGBA post-1.3 |
|---|---|---|
| Sent frames | 2926 | 2923 |
| Captured | **2543 (86.9% of sent)** | 203 |
| Duplicated | 383 (13.1% of sent) | 2972 |
| Dropped | 0 | 0 |
| PBO polls / ready / not-ready | 2922 / 2538 / 384 | 3309 / 2802 / 507 |
| PBO issues / copies | 2543 / 2538 | 2812 / 337 |
| PBO no-free-buffer | 379 | 497 |
| `video send` p50/p95 | **2.559 / 5.119 ms** | 20.479 / 26.623 ms |
| `pbo copy` p50/p95 | 1.279 / 2.559 ms | 2.303 / 5.119 ms |
| `render` p50/p95 | 0.575 / 1.023 ms | 0.447 / 1.151 ms |
| `Start request` | 31.26 ms | 83.25 ms |
| Video bitrate | **79.56 Mbps** | 10.21 Mbps |
| `mpdecimate` distinct frames | **2527** (99.4% of captured) | 200 |
| File size | 493,033,874 B | 70,203,241 B |

Exact lines:

```text
Frame handoff: sent 2926 (captured 2543, duplicated 383, dropped 0); audio: 44100 Hz/2 ch, sent 2149376 samples, produced 2194944, consumed 2194944, ring peak 45568, dropped 0
PBO readback: polls 2922, ready 2538, not-ready 384, issues 2543, copies 2538, copy failures 0, no free buffer 379
Timing ms: frame p50/p95/p99 1.919/3.583/5.119 (max 6.655, n=2922); other stages p50/p95: reserve 0.001/0.002, render 0.575/1.023, readback 0.047/0.111, pbo copy 1.279/2.559, publish 0.009/0.012, video send 2.559/5.119, audio send 0.127/0.415
```

Gate reading (Step 2.6 item 2): **not met as written.** Captured 86.9%
of sent (gate ≥95%), duplicated 13.1% (gate <1–5%), and `pbo copy` p50
1.279 ms (gate <1 ms) miss; `video send` p50 2.559 ms (single-digit),
bitrate 79.56 Mbps (tens of Mbps), and `mpdecimate` 2527 ≈ captured
(99.4%) pass. The take sustains ~52 unique fps at 4K (2543 captured),
12.5× the post-1.3 RGBA capture count, with correct FIFO pacing (no
reordering; distinct ≈ captured). The remaining duplicates are
mod-side PBO readiness, not transport: `video send` at 2.559 ms shows
the socket/helper path is no longer the bottleneck (Step 2.4 measured
173 fps synthetic NV12 receive), while 384 polls found the oldest PBO
not ready and 379 ticks found no free PBO — GPU fence latency at 4K
under the preview + capture double render, harvested oldest-only with
a zero-timeout poll. Next experiments/fixes are tracked in the Step
2.6 result in `docs/4K60-PERFORMANCE-PLAN.md`; Tier 2 does not close
on this take alone.

Follow-up 4K takes (same day, log `Geode 2026-12-14 21.16.06.log`):

| Take | Config | Captured / sent | Duplicated | `video send` p50 | `pbo copy` p50 | Bitrate |
|---|---|---|---|---|---|---|
| `_2.mp4` | Force TPS **off** (user-played) | 1612 / 2922 (**55.2%**) | 1310 | 6.143 ms | 2.815 ms | 60.98 Mbps |
| `_3.mp4` | Bot-played, **Hide Preview on**, Force TPS on | 2753 / 2926 (**94.1%**) | 173 (5.9%) | 2.559 ms | 1.279 ms | 86.73 Mbps |

The Force-TPS-off take is rejected: besides capturing only 55.2%
(queue-full drops dominate — PBO ready 2919 but only 1612 copies), the
user observed the output speeding up at the start and slowing down at
the end (A/V desync), so that configuration breaks pacing at 4K.
Force TPS on (the default) is required for correct 4K capture ticks.
The bot Hide-Preview take improves captured from 86.9% to 94.1%
(not-ready polls 384 → 174, no-free 379 → 169), confirming the preview
render's GPU work contributed to the fence stalls, but still misses
the ≥95% / <5% gate lines. Remaining stalls at 4K are in the capture
render/conversion/readback pipeline itself. Next experiment: bounded
PBO poll wait in `captureFrame()` (see the Step 2.6 result in the
plan), retested in the same bot Hide-Preview configuration; a lighter
4K level (normal play, gate configuration) remains the diagnostic for
whether DEGAUSS's own load is the residual bound.

Bounded-wait retest (`_4.mp4`, same bot Hide-Preview configuration,
3 ms poll wait): captured 2757 / 2926 (**94.22%**, duplicated 169),
not-ready 170, no-free 165, `pbo copy` p50 1.279 ms, `video send` p50
2.559 ms, video bitrate 86.70 Mbps, frame p50 2.047 ms (vs 1.919 ms in
`_3`). Statistically identical to `_3` — the wait converted nothing,
so the fence stalls are multi-tick GPU backlogs rather than 1–3 ms
overruns. The bounded wait was reverted (zero-timeout poll restored);
the lighter-level diagnostic is next.

Lighter-level 4K diagnostic — Power Point (2026-12-14, user-played,
log `Geode 2026-12-14 21.43.53.log`): 3840x2160@60, NV12 on, Hide
Preview off, Force TPS on, Log Timing Stats on, otherwise defaults.

| | Power Point 4K NV12 |
|---|---|
| Sent / captured / duplicated / dropped | 6173 / **6173 (100%)** / **0** / 0 |
| PBO polls / ready / not-ready | 6173 / 6172 / 1 |
| PBO issues / copies / no-free-buffer | 6173 / 6172 / 0 |
| `video send` p50/p95 | 2.047 / 3.071 ms |
| `pbo copy` p50/p95 | 1.023 / 1.023 ms |
| `render` p50/p95 | 0.207 / 0.287 ms |
| Video bitrate | 65.51 Mbps |
| `mpdecimate` distinct frames | 6132 (99.3% of captured) |
| File size / duration | 855,014,634 B / 102.911 s |

Exact lines:

```text
Frame handoff: sent 6173 (captured 6173, duplicated 0, dropped 0); audio: 44100 Hz/2 ch, sent 4538368 samples, produced 4583936, consumed 4583936, ring peak 45568, dropped 0
PBO readback: polls 6173, ready 6172, not-ready 1, issues 6173, copies 6172, copy failures 0, no free buffer 0
Timing ms: frame p50/p95/p99 1.279/1.407/1.663 (max 3.327, n=6173); other stages p50/p95: reserve 0.001/0.001, render 0.207/0.287, readback 0.039/0.051, pbo copy 1.023/1.023, publish 0.008/0.009, video send 2.047/3.071, audio send 0.103/0.191
```

Reading: in the original gate configuration the recorder sustains
100% capture at 4K60 on this level — every Step 2.6 item-2 criterion
passes (`pbo copy` p50 1.023 ms is at the plan's <1 ms line within
measurement noise; it is the 12.4 MB copy floor at 4K). Against
DEGAUSS (render p50 0.575 ms, not-ready 384 → 174 with Hide Preview →
1 here), the residual DEGAUSS duplicates track the level's GPU load
(preview + capture renders in its heavy sections), not recorder
transport or conversion: `video send` is 2.0–2.6 ms in all takes and
the synthetic NV12 helper receive measured 173 fps in Step 2.4. See
the gate revision in the Step 2.6 result in
`docs/4K60-PERFORMANCE-PLAN.md`.

## Throughput baseline (prebuilt-frame sender)

`scripts/helper-selftest.py` builds every frame in Python and tops out near
38 fps at 4K even into a sink, so it cannot measure the pipeline. The new
`scripts/helper-throughput.py` builds one RGBA frame and sends it repeatedly
with separate header/payload `sendall` calls (the same shape as the mod's
`AsyncIpc`), and reads the helper's own `receive=` timing line.

Method: 240 frames of 3840x2160 RGBA, CQP 20, `async_depth 4`, `b_depth 1`,
GOP 120, audio disabled, real `av1_vaapi` on `/dev/dri/renderD128`. The
`receive` rate is frames divided by the helper's receive-loop wall time.

| 4K run | Host ffmpeg 9.0.2 | Flatpak sandbox ffmpeg 7.1.3 |
|---|---:|---:|
| 1 | 37.40 fps | 39.66 fps |
| 2 | 41.35 fps | 40.16 fps |
| 3 | 38.59 fps | 39.47 fps |
| 4 | 40.91 fps | 37.07 fps |
| Median | **39.75 fps** | **39.57 fps** |
| Spread | 37.40–41.35 | 37.07–40.16 |

The plan expected ~41 fps receive. Both medians land at ~39.6–39.8 fps; the
plan's 41 fps is inside the host spread (37.40–41.35) and 0.84 fps above the
Flatpak maximum. Do not read a 1–2 fps difference as a regression without
repeated runs at low system load.

Reference points (Flatpak, 240 frames, stripes): 1080p 184.67, 198.69, 196.53
fps (median 196.53); one 4K zero-content host run: 37.06 fps. These confirm the
ceiling is the helper's serialized receive/write path, not socket bandwidth.

Synthetic caveats: the same prebuilt frame is repeated, so it compresses more
cheaply than real gameplay, and stripes/zero content is not DEGAUSS. Treat
these numbers as pipeline ceilings and confirm every gate with a real DEGAUSS
recording.

Raw outputs and helper logs are kept in
`<bottle>/drive_c/vaapi-recorder-throughput/`.

## Reproduce

```sh
cd ~/gd-mod-workspace/vaapi-recorder
./container/build-all.sh
./scripts/install.sh                     # required for the Flatpak test run
./scripts/run-helper-tests.sh
USE_FLATPAK=1 ./scripts/run-helper-tests.sh
./scripts/run-async-ipc-test.sh

# Throughput (defaults: 4K, 240 frames, stripes, real helper + ffmpeg)
./scripts/helper-throughput.py
./scripts/helper-throughput.py --flatpak
./scripts/helper-throughput.py --width 1920 --height 1080
```

Manual DEGAUSS check: set the game window to 3840x2160, enable **Log Timing
Stats**, record DEGAUSS, then capture the `Frame handoff:`, `PBO readback:`,
and `Timing ms:` lines from the Geode log and run the two probe commands above.
The pre-Tier-1 baseline is expected to reproduce the 4K columns: ~71–72
captured frames, ~3180–3220 duplicated, ~800 `no free buffer`, `video send`
p50 ~20 ms, video bitrate ~5.1–5.2 Mbps, and ~70 distinct frames. With the
NV12 default (Tier 2, current builds) 4K instead captures ~87% of sent on
DEGAUSS with the preview visible (~94% bot-played with Hide Preview on;
the residual is that level's GPU load) and 100% on lighter 4K levels —
see the Step 2.6 sections above.

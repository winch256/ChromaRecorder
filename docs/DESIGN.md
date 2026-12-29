# ChromaRecorder — Design Notes

Concise design notes: goals, key decisions, status, and risks. For the wire protocol, see `PROTOCOL.md`; for runtime internals, see `ARCHITECTURE.md`; for verification, see `TESTING.md`.

## Status

**v1.0.0 / protocol v13 (first public release; built from the v0.16.0 feature set; protocol since redefined as v14 for AMF QVBR).** Encoder Preset, CAQ, and High Motion Quality Boost are mapped by the helper to AMF `-quality`/`-aq_mode`/`-high_motion_quality_boost_enable` (defaults Balance/on/on); Pre-Encode is omitted because AMF reports it incompatible with QVBR; rate control is QVBR-only with Pre-Analysis always on (AMF requires it for QVBR); encoding uses a bundled AMF ffmpeg (`av1_amf`), not Bottles' ffmpeg/VA-API; Async Depth, B-frame Depth, and Tile Layout settings and helper flags were removed in v0.15.0 so ffmpeg uses its defaults. FMOD audio lockstep for normal/slow speedhacks (`<= 1x`) was added in v0.14.0. Storage-backed temporary buffers were added in v0.13.0. The 4K60 Tier 1 + Tier 2 work is closed; the single-render plan closed 2026-12-17 and the single-render design became the only capture pipeline in v0.12.0. Native Windows launches are rejected at recording start with a Wine/Bottles requirement notice. Recording renders the active level once per capture tick into the FBO in the update path and presents that render on the next visit; preview-at-capture-rate remains an optional preview policy, off by default. v0.10.1 discards the previous attempt on a manual level restart (pause-menu Restart / the `R` shortcut), like a death respawn. Helper commit semantics/watchdog, async session start, PBO async readback, Phase 1 portable paths/packaging, and Phase 2 capture-state ownership are complete. Audio-first capture, RAM or Storage buffering, discard/abort controls, AV1 AMF encoding, and auto-stop modes are in place.

## Goal

Record Geometry Dash 2.2091 inside a Bottles/Wine prefix with a standalone Geode mod. The mod captures frames/audio and launches a native Linux helper through Wine `start /unix`; the helper encodes AV1 with AMF (bundled ffmpeg) and muxes optional lossless FLAC.

## Key decisions

| Area | Decision | Why |
|---|---|---|
| Helper boundary | Native ELF in the same Bottles sandbox, launched by `start /unix` | Mod is a Windows DLL; helper needs a native ffmpeg and the GPU |
| Paths | Linux sandbox paths; `Z:`/`C:` inputs are converted and the helper, bundled AMF ffmpeg, and AMF runtime libraries are bundled in the `.geode` | Fresh installs record without editing settings and without depending on Bottles' ffmpeg |
| Codec | AV1 AMF only (`av1_amf`), QVBR + always-on Pre-Analysis | Keeps settings small; QVBR is the quality-driven AMF rate control and requires Pre-Analysis (`-preencode` is deliberately not passed). Bundled ffmpeg + AMF runtime make encoding independent of the sandbox ffmpeg — the GPU driver/Vulkan ICD is still the sandbox's |
| Resolution | Always game framebuffer, even-dimension rounded | Faithful capture; manual resize caused crop/UI complexity |
| Audio | Pass-through FMOD master DSP, dedicated PCM socket, sample-index clock | Audio cannot be dropped/padded/resampled; video may duplicate |
| Files | Buffer in `/dev/shm` by default, or an opt-in Storage temp folder (automatically `<output-dir>/.chromarecorder-tmp`); never overwrite, no artifacts on abort | Avoid partial outputs and storage churn while allowing recordings that exceed the RAM/tmpfs buffer limit |
| Auto-stop | **Wait for Music End** on by default; off = fixed delay only | Captures post-complete tail while keeping a manual escape hatch |
| Capture | Update-owned single render per capture tick into the FBO; the same frame is presented and converted to NV12 for readback | One distinct frame per capture tick without a second scene render; present, conversion, and readback setup are all required |
| State ownership | Per-level timing in `GJBaseGameLayer` Fields; capture/preview/death flags and force-TPS accumulator in `Recorder` | State resets with the level/session instead of leaking through file-scope globals |

## Protocol

See `PROTOCOL.md` for the v13 wire layout, connection/session flow, commit rule,
and validation rules. `scripts/helper-selftest.py` is the protocol
regression harness.

## Current risks / follow-ups

- **AMD AMF coded-size padding:** AMF codes heights with padding (e.g. 1080p as `1920x1082`); display may include the padded rows. AMF also needs a visible AMD Vulkan ICD in the sandbox — if the bundled ffmpeg reports `libamfrt64.so.1 failed to open` or AMF/Vulkan init errors, the AMF runtime or ICD/driver visibility is the problem, not the recording settings.
- **Music-end signal:** uses background music channel `isPlaying()`. It captures the tail while the song plays, but does not wait for the completion fanfare if music already ended.
- **Force TPS cost:** real-time-correct, but the PBO copy and extra simulation can still hurt performance. NV12+PBO setup is required with no fallback: if it fails, recording start fails explicitly instead of recording degraded video.
- **Old Wine helper-start crash:** one pre-probe session ended after `Launching helper` with no diagnostic lines; not reproduced since probe removal. Investigate only if it recurs.
- **A/V drift from missing render frames:** understood and intentionally deferred; do not implement duplicate-frame audio-clock compensation unless requested.
- **Speedhack clock mismatch:** video is emitted on simulation time while PCM is captured in real time. Slow speedhacks (`<= 1x`) and frame-pacing stalls now use FMOD pause-and-step lockstep (`AudioCapture`) to keep audio locked to `m_totalTime`, so both streams produce matching durations. Fast speedhacks (`> 1x`, e.g. 2x/5x) remain out of scope / deferred: FMOD cannot be paused into running faster than wall time, so the audio track stays shorter than the video there.
- **Preview-at-capture-rate judder:** still opt-in and still judders at refresh rates that are not multiples of the capture FPS (144 Hz at 60 fps). This is a preview-policy limitation, not a capture-path choice.
- **Temporary storage:** Storage mode needs about 2× the final video size at peak during audio mux; same-filesystem publishing uses a hard-link/unlink move, other filesystems copy. The intermediate video is a plain MP4 (no faststart rewrite), and the final mux timeout scales with video size so long recordings complete on slower disks. `--temp-dir` travels on the helper argv, not the v13 wire protocol.
- **Single-render design checks:** the single-render pipeline is now the only one. Objective A/V sync, pause/minimize lifecycle, display-lag pacing, and shader-level/orientation checks remain required regression coverage rather than prerequisites for a toggle.

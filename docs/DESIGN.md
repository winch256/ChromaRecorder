# VAAPI Recorder — Design Notes

Concise design notes: goals, key decisions, status, and risks. For the wire protocol, see `PROTOCOL.md`; for runtime internals, see `ARCHITECTURE.md`; for verification, see `TESTING.md`.

## Status

**v0.11.0 / protocol v11 (4K60 Tier 1 + Tier 2 closed 2026-12-14; Step 2.5 quality gate passed at 60.37 dB, Step 2.6 closed with documented gate revision; single-render plan closed 2026-12-17).** v0.11.0 adds opt-in single-render capture and preview-at-capture-rate, validated but default off; the legacy double-render path remains the default. v0.10.1 discards the previous attempt on a manual level restart (pause-menu Restart / the `R` shortcut), like a death respawn. Helper commit semantics/watchdog, async session start, PBO async readback, Phase 1 portable paths/packaging, and Phase 2 capture-state ownership are complete. Audio-first capture, RAM buffering, discard/abort controls, AV1 VAAPI encoding, and auto-stop modes are in place. A deterministic in-game playtest harness covers the main matrix; manual visual/audio feel checks still matter.

## Goal

Record Geometry Dash 2.2091 inside a Bottles/Wine prefix with a standalone Geode mod. The mod captures frames/audio and launches a native Linux helper through Wine `start /unix`; the helper encodes AV1 with VAAPI and muxes optional lossless FLAC.

## Key decisions

| Area | Decision | Why |
|---|---|---|
| Helper boundary | Native ELF in the same Bottles sandbox, launched by `start /unix` | Mod is a Windows DLL; helper needs native libva/ffmpeg and `/dev/dri` |
| Paths | Linux sandbox paths; `Z:`/`C:` inputs are converted and the helper is bundled in the `.geode` | Fresh installs record without editing settings |
| Codec | AV1 VAAPI only, CQP | Keeps settings small; this stack has usable `av1_vaapi` CQP |
| Resolution | Always game framebuffer, even-dimension rounded | Faithful capture; manual resize caused crop/UI complexity |
| Audio | Pass-through FMOD master DSP, dedicated PCM socket, sample-index clock | Audio cannot be dropped/padded/resampled; video may duplicate |
| Files | Buffer in `/dev/shm`, never overwrite, no artifacts on abort | Avoid partial outputs and storage churn |
| Auto-stop | **Wait for Music End** on by default; off = fixed delay only | Captures post-complete tail while keeping a manual escape hatch |
| State ownership | Per-level timing in `GJBaseGameLayer` Fields; pending/death/capture flags and force-TPS accumulator in `Recorder` | State resets with the level/session instead of leaking through file-scope globals |

## Protocol

See `PROTOCOL.md` for the v11 wire layout, connection/session flow, commit rule,
and validation rules. `scripts/helper-selftest.py` is the protocol
regression harness.

## Current risks / follow-ups

- **AMD 1080p AV1 padding:** coded `1920x1082`; display may include the two padded rows.
- **Music-end signal:** uses background music channel `isPlaying()`. It captures the tail while the song plays, but does not wait for the completion fanfare if music already ended.
- **Force TPS cost:** real-time-correct, but the PBO copy and extra simulation can still hurt performance. NV12+PBO setup is required with no fallback: if it fails, recording start fails explicitly instead of recording degraded video.
- **Old Wine helper-start crash:** one pre-probe session ended after `Launching helper` with no diagnostic lines; not reproduced since probe removal. Investigate only if it recurs.
- **A/V drift from missing render frames:** understood and intentionally deferred; do not implement duplicate-frame audio-clock compensation unless requested.
- **Speedhack clock mismatch:** video is emitted on simulation time while PCM is captured in real time. At Speedhack ≠ 1 the audio track is shorter than the video (about half at 2x), and the music-end wait tail grows in simulation time. Known and deferred; time-stretch or re-clock the PCM to the effective game speed if this becomes a requirement.
- **Single-render default flip:** the single-render plan is closed with both settings default off. Making single-render the default and removing the legacy double-render path is separate work; do the objective A/V sync, 144 Hz judder, and pause/minimize checks first.

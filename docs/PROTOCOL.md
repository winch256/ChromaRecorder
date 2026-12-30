# ChromaRecorder — Wire Protocol

Canonical narrative spec for the mod ↔ helper protocol. The executable source of
truth is `shared/protocol.hpp`; update both together. `scripts/helper-selftest.py`
contains an independent client implementation and must stay in sync.

Current version: **v15**. v9 added explicit FINAL counts; v10 added an NV12
pixel-format handshake flag; v11 removed that flag and other
constant/redundant fields (codec, tile groups on the wire, the post-handshake
output path, the audio handshake's rate/channels, and the frame header type);
v12 removed the encoder-tuning fields (`asyncDepth`, `bDepth`, `tileColumns`,
`tileRows`); v13 added encoder `preset`/`preEncode`/`vbaq`; v14 adapted those
bytes for AMF QVBR (`quality`, `caq`, `motionQualityBoost`); v15 replaces all
structured encoder fields with a length-prefixed 1024-byte
`ffmpeg-encode-options` string that is tokenized and validated by option name
in the helper.
The commit rule is unchanged.

## Transport

- Two loopback TCP connections inside the Bottles sandbox:
  - **video/control** on `ipc-port` (default `27183`),
  - **PCM** on the adjacent port (`ipc-port + 1`, default `27184`).
- The helper currently listens; the mod connects.
- Both sides are little-endian x86/Wine. Packed structs are sent in host byte order;
  no network byte-order conversion is performed.
- `TCP_NODELAY` is set on both connections. Packets are framed by the structs below;
  payloads follow immediately.

## Constants

| Name | Value | Meaning |
|---|---:|---|
| `kMagic` | `0x57415231` (`"WAR1"`) | handshake magic |
| `kVersion` | `15` | current protocol version |
| `kStatusMagic` | `0x57415354` (`"WAST"`) | final-status magic |
| `kAckAccepted` | `1` | ack accepted |
| `kAckRejected` | `0` | ack rejected |
| `kFinalFrameIndex` | `0xFFFFFFFF` | stop/final video control |
| `kResetFrameIndex` | `0xFFFFFFFE` | discard attempt, keep session |
| `kAbortFrameIndex` | `0xFFFFFFFD` | discard everything, end session |

Pixel format and codec are not negotiated in v15: every video payload is NV12
(`width * height * 3/2` bytes: Y plane then interleaved UV plane) and AV1
(`av1_amf`, bundled ffmpeg) is the only encoder. The mod sends the user's
`ffmpeg-encode-options` string verbatim in the handshake; the helper tokenizes
it without a shell and validates option names against the bundled ffmpeg's
`av1_amf` help. The default string contains the full encoder configuration
(`-c:v av1_amf -usage transcoding -quality balanced -rc qvbr
-qvbr_quality_level 30 -preanalysis true -g 120 -aq_mode caq
-high_motion_quality_boost_enable 1`); users may edit or remove flags, but
`-c:v av1_amf` is required. The temporary buffer directory (`--temp-dir`,
default `/dev/shm`) travels on the helper's argv, not the wire.

## Message layouts

All structs are `#pragma pack(1)` and sized by `static_assert`.

### Handshake — 1064 bytes (video connection)

| Field | Type | Notes |
|---|---|---|
| `magic` | `u32` | `kMagic` |
| `version` | `u32` | `kVersion` |
| `token` | `u64` | random per session, non-zero |
| `width`, `height` | `u32` | even, game framebuffer size |
| `fps` | `u32` | output frame rate, 1–120 |
| `audioSampleRate` | `u32` | `0` disables audio; else 8000–192000 |
| `audioChannels` | `u32` | `0` when disabled; else 1–8 (mod sends 2) |
| `encodeOptionsLength` | `u32` | bytes used in `encodeOptions`, 1–1024 |
| `encodeOptions` | `char[1024]` | ffmpeg encoder option tokens (`-option value` pairs) |

The helper tokenizes `encodeOptions` (quotes and backslash escapes supported,
no shell) and checks that each token is a known option name from
`ffmpeg -h encoder=av1_amf` (plus generic `-g` and `-c:v av1_amf`). Missing
values, unknown option names, and a missing or non-AV1 `-c:v` reject the
handshake. This is an option-name/structure check only; value ranges and
encoder compatibility are left to ffmpeg when the encoder starts. Helper
encoder arguments are the rawvideo input arguments, then the user tokens, then
the helper-owned `-an -f mp4 -y <temp output>`.

On rejection, `Ack.path` carries a human-readable reason (the mod surfaces it
in its startup error).

The helper replies with an `Ack`. The output path is not sent on the wire: the
helper's argv `--output` value is authoritative. The helper plans a
non-colliding name (`_2`, `_3`, …) from it and returns that planned path.

### Ack — 1032 bytes

| Field | Type | Notes |
|---|---|---|
| `accepted` | `u8` | `kAckAccepted` / `kAckRejected` |
| `reserved` | `u8[3]` | zero |
| `pathLength` | `u32` | length of `path` |
| `path` | `char[1024]` | planned output path, null-terminated |

Used for the video handshake, each discard/restart, and the audio handshake.
On a rejected video handshake, `path` carries the rejection reason instead of
an output path.

### Audio handshake — 16 bytes (PCM connection)

| Field | Type | Notes |
|---|---|---|
| `magic` | `u32` | `kMagic` |
| `version` | `u32` | `kVersion` |
| `token` | `u64` | must equal the video handshake token |

The sample rate and channel count already arrived in the video handshake, so
they are not repeated here. The helper replies with an `Ack`; the mod checks
only `accepted`.

### Video frame/control header — 8 bytes

| Field | Type | Notes |
|---|---|---|
| `size` | `u32` | payload bytes; `0` for control |
| `index` | `u32` | frame index or control value |

For a normal frame, `size` is the NV12 byte size, `width * height * 3/2`: a
full-size Y plane followed by a half-size interleaved UV plane, in the same
row order the mod produced. The mod compensates row order with its
projection. The helper requires `index`
to equal its current frame count (starting at 0 for each attempt). There is no
explicit duplicate flag: a resent/duplicate frame is simply the next index with
a previously captured payload.

Control messages are zero-size unless noted:

- `kResetFrameIndex`: followed by `u32 generation` (`size == 4`). Discards the
  current attempt, restarts ffmpeg, clears temporary buffers, and returns a fresh
  `Ack` with the next planned path. Video index and audio sample index restart at 0.
- `kAbortFrameIndex`: zero-size. Discards the whole session; the helper kills
  ffmpeg, removes temporary artifacts (from `/dev/shm` or the storage temp directory), and exits without publishing or writing a status file.
- `kFinalFrameIndex`: followed by a `FinishRequest` payload (`size == 12`). This is
  the only message that may commit a recording. The helper drains, validates the
  expected counts, finalizes, muxes, publishes, writes status, and sends
  `FinalStatus`. A zero-size `FINAL` is rejected.

### FinishRequest — 12 bytes (FINAL payload)

| Field | Type | Notes |
|---|---|---|
| `frames` | `u32` | expected video frame count for this attempt |
| `audioSamples` | `u64` | expected audio sample frames for this attempt; `0` when audio is disabled |

Sent as the payload of the `kFinalFrameIndex` video control. The helper publishes
only when `frames` matches the frames it actually wrote to the encoder and
`audioSamples` matches both the audio `Final` index and its buffered sample count.

### Audio header — 20 bytes

| Field | Type | Notes |
|---|---|---|
| `size` | `u32` | payload bytes; `0` for control |
| `type` | `u32` | `AudioMessageType` |
| `generation` | `u32` | attempt generation; must match |
| `sampleIndex` | `u64` | first sample frame in this payload, per attempt |

`AudioMessageType`:

| Value | Name | Semantics |
|---:|---|---|
| `0` | `Pcm` | interleaved `f32le`, `channels` per frame |
| `1` | `Reset` | truncate buffered PCM, set generation, restart sample clock |
| `2` | `Final` | audio fully drained; `sampleIndex` is the final sample count |
| `3` | `Abort` | discard the whole session |

`sampleIndex` is a frame count (not bytes) from the start of the current attempt.
The helper writes received PCM to a file in the selected temporary directory
(`/dev/shm` by default), drops stale generation or already-written samples,
records forward gaps without padding silence, and never resamples. In v9 the audio `Final` carries the final sample count in `sampleIndex`;
`size` must be `0`.

### FinalStatus — 1304 bytes (video connection, after final)

| Field | Type | Notes |
|---|---|---|
| `magic` | `u32` | `kStatusMagic` |
| `ok` | `u8` | 1 = published |
| `reserved` | `u8[3]` | zero |
| `frames` | `u32` | encoded frame count |
| `ffmpegExit` | `i32` | ffmpeg exit code |
| `reasonLength` | `u32` | length of `reason` |
| `reason` | `char[256]` | failure reason (often includes log path) |
| `pathLength` | `u32` | length of `path` |
| `path` | `char[1024]` | actual published path, null-terminated |

The path in `FinalStatus` is authoritative: the helper may have picked a different
`_N` name while the recording was buffered in temporary storage.

## Connection and session flow (v15)

1. Helper validates argv, queries the bundled ffmpeg encoder option names, creates the output and temporary directories, sweeps
   stale `chromarecorder-*` temp files older than 24 hours, plans the first output
   path, binds the video listener on `127.0.0.1:ipc-port`, and waits up to 20 s
   for a client.
2. Mod connects the video socket, sends `Handshake`, and reads `Ack`.
3. Helper creates the video/PCM buffers in the selected temporary directory
   (`/dev/shm` by default, or `<output-dir>/.chromarecorder-tmp` from `--temp-dir`) and sends the
   accepted `Ack`.
4. Helper opens the PCM listener only after the video handshake. It waits up to 20 s
   for the audio client while also watching the video socket for an early abort
   (any early video payload is treated as canceled).
5. Mod connects the PCM socket, sends `AudioHandshake`, and reads `Ack`.
6. Helper starts the bundled ffmpeg (NV12 rawvideo on stdin → AMF AV1 in the temporary
   directory: a pure `hwupload`, no CPU pixel-format conversion).
7. Mod streams video frames and sample-indexed PCM continuously. The mod gates the
   PCM worker until the first real video frame and clears the ring at the producer's
   current head, so audio sample 0 matches video frame 0. Audio is the clock; video
   may duplicate frames but PCM is never padded, dropped, or resampled after the
   gate opens.
8. On death/respawn the mod sends `kResetFrameIndex` + generation on video and a
   `Reset` on audio. The helper pauses audio, kills ffmpeg, clears the temporary
   files, resets the PCM buffer, restarts ffmpeg, and acks a new planned path.
9. On stop the mod sends `FinishRequest` under `kFinalFrameIndex` on video and
   `Final` with the final sample index on audio. The helper closes ffmpeg stdin,
   waits for it with a bounded timeout, joins the audio reader, validates both
   counts, muxes FLAC
   by sample timing (no `-shortest`), removes the intermediate video/PCM, publishes
   the MP4 to storage (same-filesystem move when possible, otherwise exclusive
   copy), writes status, and sends `FinalStatus`. A missing `FINAL`, EOF, timeout, signal, or count mismatch
   is an abort: nothing is published.
10. On abort the mod sends `kAbortFrameIndex` (and `Abort` on audio). The helper
    kills ffmpeg, removes artifacts, and exits without publishing.

The mod passes `--diagnostics-dir` pointing at its persistent per-mod diagnostics
folder. Early failures before any client connects and encoder/publish failures after
the ack write `.status.json` there; encoder failures also copy `.ffmpeg.log` there.
Names include the planned output stem and session token. Successful recordings write
no sidecars; their final status is returned over IPC. Explicit aborts, EOF/watchdog
cancellations, signals, and count mismatches write no diagnostics artifacts. If no
diagnostics directory is configured (for standalone helper use), status/log files
are omitted rather than placed beside the recording.

## Validation rules

The helper rejects a handshake unless: magic/version/token match; dimensions are
non-zero and even; fps is non-zero; audio is either fully disabled or has a rate
in 8000–192000 with 1–8 channels; and `encodeOptionsLength` is 1–1024 with a
valid option string. The audio handshake must also match the video handshake's
token.

## Versioning and commit rule (v15)

Bump `kVersion` for any layout or semantic change; both sides must reject a mismatch.

v9 made the commit rule explicit; v10 kept it unchanged and added the `Nv12`
pixel-format handshake flag; v11 removed that flag and stripped fields that were
constant or redundant (`Handshake.flags`, `Handshake.codec`,
`Handshake.tileGroups`, the output path sent after the handshake,
`AudioHandshake.sampleRate`/`channels`, and `FrameHeader.type`); v12 removed
`Handshake.asyncDepth`, `Handshake.bDepth`, `Handshake.tileColumns`, and
`Handshake.tileRows`; v13 added `Handshake.preset`, `Handshake.preEncode`, and
`Handshake.vbaq`; v14 adapted those bytes for AMF QVBR; v15 removes the
structured encoder fields and adds `encodeOptionsLength` + `encodeOptions[1024]`:

- `kVersion = 15` (v14: `14`, v13: `13`, v12: `12`, v11: `11`, v10: `10`, v9: `9`).
  `Handshake` is 1064 bytes; `AudioHandshake` (16 bytes), `FrameHeader` (8
  bytes), `Ack`, `FinalStatus`, `AudioHeader`, and `FinishRequest` are unchanged.
- The helper passes the tokenized user options directly to the encoder stage.
- `FINAL` carries the expected video frame count and audio sample count; the helper
  validates them against the frames it wrote and the PCM it buffered.
- Audio `Final` carries the final sample index.
- Publish only on explicit `FINAL` with matching counts and a successful encoder
  exit. EOF, partial reads, watchdog expiry, signals, and count mismatch are aborts.
- A count/version mismatch is an error, never a silent publish. It leaves no MP4,
  status, or log artifact.
- Post-connection reads use `SO_RCVTIMEO` and a quiet-period watchdog; process
  waits (`ffmpeg`, mux) are bounded and escalate to `SIGKILL`.

See the connection/session flow section above for the implementation plan.

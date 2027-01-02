# Changelog

## v1.1.0

### Fixes

* **Playtest verifier:** the REC-button overlap probe now excludes the play button the REC control intentionally attaches to. The helper test matrix also passes `--` to `grep` for encode-option markers so `-c:v ...` strings are matched correctly.

### Improvements

* **Text-based ffmpeg encoder options (protocol v15):** the QVBR quality level, encoder preset, CAQ, High Motion Quality Boost, and keyframe-interval controls were replaced by one **FFmpeg Encode Options** string setting (`ffmpeg-encode-options`). The default is `-c:v av1_amf -usage transcoding -quality balanced -rc qvbr -qvbr_quality_level 30 -preanalysis true -g 120 -aq_mode caq -high_motion_quality_boost_enable 1`; users can edit or remove flags to override it. The helper tokenizes the string without a shell and validates option names against the bundled ffmpeg's `av1_amf` help, requiring `-c:v av1_amf`. The setting is a custom Geode setting whose row expands into a multi-line editor, so the full flag list is readable instead of squeezed into a single-line input. A **Test FFmpeg Options** button checks the saved string via the helper and reports the result as a notification. `Handshake` is now 1064 bytes (`kVersion` 14 → 15) with a length-prefixed 1024-byte option string replacing the structured encoder fields.
* **Geode 6.2:** the mod now targets Geode 6.2.0 (`"geode"` in `mod/mod.json`, with the build image pinned to `ghcr.io/geode-sdk/geode:windows-6.2.0`). A Geode 6.1 loader will refuse to load this build; update the loader first.
* **QVBR-only encoding with always-on Pre-Analysis (protocol v14):** rate control is now AMF QVBR (`-rc qvbr -qvbr_quality_level`, 1-51, default 23) instead of CQP (`-qp_i`/`-qp_p`/`-qp_b`); `-preanalysis 1` is always passed because AMF refuses to initialize QVBR without it. The incompatible Pre-Encode setting was removed. Helper `--quality` now takes 1-51. The VBAQ setting became **CAQ** (same `-aq_mode caq`/`none` mapping), and **High Motion Quality Boost** (`-high_motion_quality_boost_enable`) toggles were added. `kVersion` bumped 13 → 14 (handshake stays 52 bytes; the former Pre-Encode byte is now reserved/fixed-zero, and a former reserved byte carries `motionQualityBoost`).
* **REC button restyle:** the level-info **REC** control is now a small red circular button attached to the play button instead of a standalone rectangle below the back button. This requires the `geode.node-ids` dependency (`>=v1.25.1`) declared in the mod manifest.
* **Mod logo:** added a logo for the Geode mod list and mod page.
* **Bundled AMF ffmpeg instead of Bottles VA-API:** encoding now uses an `av1_amf` ffmpeg bundled inside the `.geode` together with the AMD AMF runtime libraries (`libamfrt64.so.1`, `libamdenc64.so`), built by `container/build-ffmpeg.sh`. Bottles' own ffmpeg and VA-API (`av1_vaapi`, `-vaapi_device`, `-global_quality`, `-compression_level`, and the `ffmpeg-path`/`vaapi-device` settings) are no longer used. Encoder controls map to AMF options (see the QVBR entry above). AMF on Linux initializes through Vulkan, so the Bottles sandbox still needs a visible AMD GPU/Vulkan ICD. The helper now passes `--quality`/`--amf-dir` (no `--device`/`--global-quality`).

## v1.0.2

### Fixes

* **Helper socket descriptors:** session sockets are marked close-on-exec so ffmpeg and other helper child processes cannot inherit them.
* **Helper argument validation:** unknown options now fail with an error, numeric values must be plain decimals within their valid ranges, and NV12 dimensions must be even. Encoder preset overrides are clamped to the supported range.
* **Video IPC payload size:** payloads larger than the 32-bit frame header limit are rejected instead of truncating the length field.
* **Path handling:** `\\?\UNC\` path detection is now case-insensitive.
* **Recording stop/abort:** audio finish errors during a manual stop or abort are suppressed instead of shown as failures.
* **Playtest verifier:** malformed optional boolean overrides are ignored, and discarded frame counts are derived from the helper log rather than the removed status sidecar.

### Improvements

* **AV1 CQP quality range:** expanded `-global_quality` from 1–51 to the full AV1 range 1–255, with 110 as the new default.

## v1.0.1

### Fixes

* **Capture cadence on laggy displays / high-TPS simulations:** capture frames are now rendered once per simulation tick in the update path, after the simulation update, instead of being coalesced in the level visit hook. `visit()` presents the latest capture without re-rendering, so a scenario with several Force-TPS/TPS-bypass substeps per display frame produces one unique video frame per capture tick instead of filling the video with synthetic duplicates. Duplicate markers are now reserved for genuine PBO/queue backpressure.

### Improvements

* Recording diagnostics are stored in the mod's diagnostics directory rather than alongside finished videos. Successful recordings no longer leave status or ffmpeg log sidecars in the output folder.

## v1.0.0

First public release (protocol v13). Records Geometry Dash 2.2091 under Wine/Bottles on Linux with AV1 VAAPI video and optional lossless FLAC game audio.

### Highlights

* **Single-render capture:** the active level renders once into an FBO; the same render feeds the preview and the GPU NV12 conversion / async PBO readback for video.
* **AV1 VAAPI encoding:** CQP quality (`-global_quality`, 1-51), keyframe interval, encoder preset, pre-encode, and VBAQ packed into ffmpeg `-compression_level` (default Balance / on / on, equivalent to `27`).
* **Audio capture:** optional FMOD master-mix capture through a pass-through DSP into lossless 32-bit stereo FLAC. Audio uses its own sample clock and IPC socket so video stalls never drop, pad, or resample sound. Normal and slow speedhacks (`<= 1x`) use FMOD pause-and-step lockstep to keep audio and simulation-time video aligned.
* **Temporary buffers:** RAM (`/dev/shm`) by default, or opt-in **Storage** using a hidden `.chromarecorder-tmp` folder beside the output for recordings that exceed `/dev/shm`.
* **Recording controls:** level-menu **REC** button, **Ctrl+Shift+R** restart-and-record/stop keybind, discard on death/respawn/manual restart, abort on leaving the level, `_2`/`_3` suffixing, and level-end auto-stop with optional **Wait for Music End**.
* **Path handling:** Windows-style `Z:\...` and `C:\...` paths are converted automatically; spaces and shell metacharacters are supported. The native helper is bundled in the `.geode`.
* **Platform check:** native Windows is explicitly rejected at recording start with a notice; this mod requires Wine/Bottles on Linux.

### Removed settings

* Async Depth, B-frame Depth, and Tile Layout are no longer passed to ffmpeg, so ffmpeg uses its defaults.
* The single-render and hide-preview toggles were removed; single-render is the only pipeline. Preview at Capture Rate remains an optional preview policy.

### Known limitations

* Fast speedhacks (`> 1x`) remain unsupported for audio sync; FMOD cannot run faster than wall time.
* AMD VAAPI may pad 1080p to a coded `1920x1082`.
* FLAC is stored inside the MP4 container; ffmpeg and VLC handle it, but some older players may not.
* Preview at Capture Rate adds up to about one capture frame of latency and judders when the display refresh rate is not a multiple of the capture FPS (for example 144 Hz at 60 fps).
* Force High TPS runs extra 240 Hz simulation substeps and can cost performance on GPU-bound setups.

### License

Eclipse Public License 2.0. See `LICENSE.md`.

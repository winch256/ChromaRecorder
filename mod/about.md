# VAAPI Recorder

Records Geometry Dash 2.2091 running under Wine inside a Linux Bottles prefix. A small native Linux helper is launched through Wine and encodes **AV1** with VAAPI on AMD hardware; the final FMOD mix can also be captured as lossless stereo FLAC through a pass-through DSP.

This is a standalone mod. It does not depend on EclipseMenu or `eclipse.ffmpeg-api`; the EclipseMenu internal recorder was used as a reference for frame capture and timing. **Native Windows is not supported**: the bundled helper is a Linux ELF and the launch path uses Wine's `start /unix`.

## Usage

Use the small **REC** button at the top-left of a level's info screen to launch the level and start recording. In a level, **Ctrl+Shift+R** resets to the start and begins recording; pressing it again stops and finalizes the video. When you die and respawn, or manually restart the level, footage and audio from the previous attempt are discarded and recording continues with the new attempt. Exiting the level discards the recording instead of saving a partial file.

A buffered frame queue keeps capture from stalling gameplay; when it fills, duplicate frames preserve video timing. Video and audio are buffered in RAM (`/dev/shm`) by default, or in a hidden `.vaapi-recorder-tmp` folder beside the output in Storage mode, and are published to the output folder only when the MP4 is finalized. Failed or discarded attempts leave no partial output. A notice shows the final saved filename, including any `_2` suffix. Helper or ffmpeg failures are reported as error notifications.

## Settings highlights

* **Output resolution**: always matches the game's real framebuffer size; there is no manual override.
* **Record Game Audio** (on by default): captures the final FMOD mix as stereo float PCM and muxes it into lossless 32-bit FLAC.
* **Wait for Music End** (on by default) and **Extra Seconds After Level End**: wait for the end-screen delay and then for the background music channel to stop; turn **Wait for Music End** off to stop as soon as the delay expires.
* **Force High TPS While Recording** (on by default): uses fixed 240 Hz simulation substeps while keeping real-time game speed.
* **Preview at Capture Rate** (off by default): repeats the last rendered frame on non-capture display frames to reduce preview GPU load on high-refresh displays.
* **CQP Quality (-global_quality)**: constant quality from 1-51; lower means higher quality.
* **Encoder Preset / Pre-Encode / VBAQ**: packed into ffmpeg `-compression_level`; defaults to Balance with Pre-Encode and VBAQ on (the AMD-recommended value).
* **Keyframe Interval (seconds)**: converted to ffmpeg `-g` using Output FPS.
* **Temporary Buffer Location**: **RAM** uses `/dev/shm`; **Storage** uses `<output directory>/.vaapi-recorder-tmp` so long recordings are limited by disk space rather than `/dev/shm`.
* **Advanced**: frame queue depth (default 8) and opt-in timing logs. Async depth, B-frame depth, and tile layout are not passed to ffmpeg, so ffmpeg uses its defaults.

## Requirements

* Geometry Dash 2.2091 (Windows) under Wine in a Bottles prefix on Linux.
* A Linux VAAPI-capable AMD GPU with `/dev/dri/renderD128` accessible to Bottles.
* `ffmpeg` inside the Bottles sandbox with `av1_vaapi`.
* Native Windows GD is not supported.

## Known limitations

* **Laggy levels can extend the audio tail ([issue #4](https://github.com/winch256/vaapi-recorder/issues/4)):** because the game preview can fall behind the simulation on a heavily loaded level, the level-end auto-stop can let audio run longer than the intended video length. Use the stop keybind as the manual escape hatch.
* **Fast speedhacks (`> 1x`):** FMOD pause-and-step lockstep keeps audio aligned for normal and slow recordings (`<= 1x`, including frame-pacing stalls). Making FMOD run faster than wall time is not possible, so fast speedhack audio will be shorter than the video.
* **Force High TPS cost:** the extra 240 Hz simulation substeps and PBO copy can reduce performance on a GPU-bound setup.
* **Preview at Capture Rate:** lowers preview smoothness and adds up to about one capture frame of latency; displays whose refresh rate is not a multiple of the capture FPS (for example 144 Hz at 60 fps) will judder.
* **AMD VAAPI coded size:** 1080p can be padded to a coded `1920x1082`, which some players display with the two extra rows.
* **Music-end mode tracks music, not effects:** it waits for the background music channel, not the level-complete fanfare.
* **FLAC in MP4:** ffmpeg and VLC handle it, but some older players may not.
* **Audio source:** captures the final FMOD master mix (music and game effects), not external voice chat or system audio.
* **Temporary buffer space:** Storage mode needs roughly 2× the final video size at peak while audio is muxed, plus about 23 MB/min for PCM.
* Output resolution always follows the game window. Repeated recordings of the same level are saved with `_2`, `_3`, … suffixes.

## Credits and license

Thanks to the EclipseMenu project, whose internal recorder served as a reference for frame capture and timing. This mod is standalone and does not include or depend on EclipseMenu.

Licensed under the Eclipse Public License 2.0. See `LICENSE.md` in the source repository.

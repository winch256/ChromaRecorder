# Finding: speedhack causes video/audio duration mismatch

## Summary

When recording with an active speedhack, the output MP4 has a video track
paced on simulation time and an audio track paced on wall time. The two streams
diverge by the speed factor. The audio is **not** time-stretched: the song and
effects play at normal speed, but level events occur later in wall time under a
slow speedhack, and the endscreen auto-stop delay is also stretched.

## Evidence

Recordings of the same level, where the level is shorter than its song,
auto-stop is fixed-delay mode (`endscreen-seconds = 3.4`), and audio is captured
from FMOD in real time:

| File | Speedhack | Video duration | Audio duration | Ratio |
|---|---:|---:|---:|---:|
| `round_it_up_152650538.mp4` | 1x | 52.650 s | 52.628 s | 1.00 |
| `round_it_up_152650538_2.mp4` | 0.25x | 52.633 s | 210.547 s | 4.00 |
| `round_it_up_152650538_3.mp4` | 0.5x | 52.633 s | 105.279 s | 2.00 |
| `round_it_up_152650538_4.mp4` | 2x | 52.650 s | 26.331 s | 0.50 |
| `round_it_up_152650538_5.mp4` | 5x | 52.667 s | 13.177 s | ~0.25 |

The "5x" take is effectively ~4x (`52.667 / 13.177 = 3.996`), not 5x.

Video content progresses identically in every file at 60 fps (3158-3160 frames
at ~52.6 s). Audio waveform comparison shows the opening song is the same
normal-speed waveform in every take, with only small start-alignment offsets.

Audio content timeline for the slowed takes:

- **0.25x (210.547 s):** normal-speed song 0-82.5 s, silence 82.5-196.9 s,
  normal-length level-complete fanfare 196.9-200.5 s, trailing silence to
  210.5 s.
- **0.5x (105.279 s):** normal-speed song 0-82.5 s, silence 82.5-98.4 s,
  fanfare 98.4-102.0 s, trailing silence to 105.3 s.
- **1x / 2x:** level completes before the song ends; no silent gap.

The fanfare is an event trigger at level completion. It is not stretched; it
just fires later in wall time because level completion occurs later:
`wall_time = simulation_time / speed`.

The trailing silence is `endscreen-seconds` counted in speedhacked `dt`. At
0.25x, 3.4 simulation seconds becomes 13.6 wall seconds; at 0.5x it becomes
6.8 wall seconds.

## Code path

- **Video emission uses simulation time** (`mod/src/main.cpp`,
  `GameLayerHook::update`):
  ```cpp
  fields->m_totalTime += dt;
  float frameDt = 1.f / fps * timewarp;
  ```
  `dt` includes speedhack scaling, so every take produces the same ~52.6 s of
  simulation-time video at 60 fps regardless of speedhack.
- **Audio PCM is captured in real time** from FMOD. It is not resampled or
  time-stretched, so the captured audio length is the wall-clock recording
  length.
- **Auto-stop delay uses speedhacked `dt`** (`mod/src/main.cpp`):
  ```cpp
  fields->m_afterEndTimer += dt;
  if (fields->m_afterEndTimer > endscreen && ...) stopRecording();
  ```
  The Geode log for each take shows `Auto-stop at 3.40s after level end: fixed
  delay`, and the recording wall time matches `52.6 / speed`.
- **Muxing keeps both stream lengths as-is** (`helper/src/main.cpp`,
  `muxAudio`): `-map 0:v:0 -map 1:a:0 -c:v copy -c:a flac` with no `-shortest`
  and no duration trimming.

## Conclusion

The slowed game takes longer in wall time to reach level completion, and the
auto-stop delay is stretched by the same factor. The real-time audio therefore
contains the full wall-clock timeline (normal-speed song, silence after the
song ends, normal-speed fanfare at the delayed completion, then the stretched
endscreen wait). This long audio is muxed unchanged alongside the constant
~52.6 s simulation-time video.

Because the streams use different clocks, the tracks are not actually synced
in the container: for example, at 0.25x the video finishes at ~52.6 s while the
level-complete fanfare occurs at ~196.9 s in the audio. Fixing this requires
using one clock for both streams — e.g. wall-time video pacing/PTS under
speedhack and wall-clock auto-stop timing — or conforming one stream to the
other by trimming/time-stretching.

## Resolution

Normal and slow recordings (`<= 1x`, including 1x frame-pacing stalls) now use
the FMOD pause-and-step lockstep model from
[`PLAN-speedhack-audio-lockstep.md`](PLAN-speedhack-audio-lockstep.md):
`AudioCapture` pauses the master channel group after each captured DSP buffer
and unpauses once `m_totalTime` catches up with the attempt-relative captured
audio time. Both streams then follow the simulation clock and match durations
at `1x`, `0.5x`, and `0.25x`. Fast speedhacks (`> 1x`) remain deferred because
FMOD cannot be made to run faster than wall time by pausing.

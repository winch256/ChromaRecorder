// Copyright (c) 2026 FonPhone
// This program and the accompanying materials are made available under
// the terms of the Eclipse Public License 2.0 which is available at
// https://www.eclipse.org/legal/epl-2.0/
// SPDX-License-Identifier: EPL-2.0

#pragma once

#include <cstddef>
#include <cstdint>

namespace chroma_recorder::protocol {

constexpr uint32_t kMagic = 0x57415231;        // "WAR1"
constexpr uint32_t kVersion = 14;              // v14: QVBR quality level, caq, motion-quality boost (see docs/PROTOCOL.md)
constexpr uint8_t kAckAccepted = 1;
constexpr uint8_t kAckRejected = 0;
constexpr uint32_t kFinalFrameIndex = 0xFFFFFFFFu;
constexpr uint32_t kResetFrameIndex = 0xFFFFFFFEu; // discard attempt, keep session
constexpr uint32_t kAbortFrameIndex = 0xFFFFFFFDu; // discard everything, end session
constexpr uint32_t kStatusMagic = 0x57415354;  // "WAST"

// Video and audio use separate TCP streams so a slow ffmpeg pipe can never
// starve PCM delivery. Zero-size video messages with the special indices below
// remain the discard/final controls. NV12 is the only pixel format on the wire
// and AV1 (av1_amf, bundled ffmpeg) is the only encoder, so neither is
// negotiated here.
enum class AudioMessageType : uint32_t {
    Pcm = 0,    // interleaved IEEE float32 little-endian PCM
    Reset = 1,  // discard buffered PCM and start a new attempt generation
    Final = 2,  // audio stream drained; helper may mux once video is done
    Abort = 3,  // discard the whole session
};

enum class EncoderPreset : uint32_t {
    Speed = 0,
    Balance = 1,
    Quality = 2,
    HighQuality = 3,
};

#pragma pack(push, 1)
struct Handshake {
    uint32_t magic = kMagic;
    uint32_t version = kVersion;
    uint64_t token = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    uint32_t quality = 23;        // AMF QVBR quality level (-qvbr_quality_level), 1-51
    uint32_t gop = 120;           // -g, derived from output FPS + keyframe seconds
    uint32_t audioSampleRate = 0; // 0 disables audio; otherwise PCM sample rate
    uint32_t audioChannels = 0;   // 2 when audio is enabled
    uint32_t preset = static_cast<uint32_t>(EncoderPreset::Balance);
    uint8_t reservedPreEncode = 0; // reserved, fixed zero for wire-layout compatibility
    uint8_t caq = 1;              // 0/1; content adaptive quantization (-aq_mode caq/none)
    uint8_t motionQualityBoost = 1; // 0/1; -high_motion_quality_boost_enable
    uint8_t reserved[1] = {};
};
static_assert(sizeof(Handshake) == 52, "Handshake must be exactly 52 bytes");

struct FrameHeader {
    uint32_t size = 0;
    uint32_t index = 0;
};
static_assert(sizeof(FrameHeader) == 8, "FrameHeader must be exactly 8 bytes");

// v9: the FINAL video control carries the expected video frame count and the
// expected audio sample count. The helper publishes only when both match what
// it actually received/buffered; socket EOF or a mismatch is never a commit.
struct FinishRequest {
    uint32_t frames = 0;
    uint64_t audioSamples = 0;
};
static_assert(sizeof(FinishRequest) == 12, "FinishRequest must be exactly 12 bytes");

// Sent on the dedicated audio connection after the video handshake. The helper
// validates its token against the video handshake before accepting PCM; the
// sample rate and channel count already arrived in the video handshake.
struct AudioHandshake {
    uint32_t magic = kMagic;
    uint32_t version = kVersion;
    uint64_t token = 0;
};
static_assert(sizeof(AudioHandshake) == 16, "AudioHandshake must be exactly 16 bytes");

// Audio samples are numbered from the start of the current attempt; the number
// is the sample clock, so video never paces or edits PCM.
struct AudioHeader {
    uint32_t size = 0;
    uint32_t type = static_cast<uint32_t>(AudioMessageType::Pcm);
    uint32_t generation = 0;
    uint64_t sampleIndex = 0;
};
static_assert(sizeof(AudioHeader) == 20, "AudioHeader must be exactly 20 bytes");

// Sent after the handshake (and after each discard). The helper may have
// renamed the file (e.g. _2 suffix), so the mod needs the planned path back.
struct Ack {
    uint8_t accepted = kAckRejected;
    uint8_t reserved[3] = {};
    uint32_t pathLength = 0;
    char path[1024] = {};
};
static_assert(sizeof(Ack) == 1032, "Ack layout changed");

// Sent after a zero-size frame with kFinalFrameIndex, once ffmpeg has exited.
// The path is the file actually written to storage; it may differ from the
// handshake ack if a conflicting file appeared while recording was in RAM.
struct FinalStatus {
    uint32_t magic = kStatusMagic;
    uint8_t ok = 0;
    uint8_t reserved[3] = {};
    uint32_t frames = 0;
    int32_t ffmpegExit = 0;
    uint32_t reasonLength = 0;
    char reason[256] = {};
    uint32_t pathLength = 0;
    char path[1024] = {};
};
static_assert(sizeof(FinalStatus) == 1304, "FinalStatus layout changed");
#pragma pack(pop)

// NV12 (Y plane then interleaved UV plane) is the only pixel format on the
// wire, so a frame is always width*height*3/2 bytes.
inline std::size_t frameBytes(uint32_t width, uint32_t height) {
    const std::size_t pixels =
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    return (pixels * 3u) / 2u;
}

inline std::size_t frameBytes(const Handshake& handshake) {
    return frameBytes(handshake.width, handshake.height);
}

} // namespace chroma_recorder::protocol

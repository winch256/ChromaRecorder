// Copyright (c) 2026 FonPhone
// This program and the accompanying materials are made available under
// the terms of the Eclipse Public License 2.0 which is available at
// https://www.eclipse.org/legal/epl-2.0/
// SPDX-License-Identifier: EPL-2.0

#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "recorder.hpp"

class GJGameLevel;

namespace chroma_recorder {

/// Optional per-session overrides. Any unset field falls back to the user's
/// saved mod setting so the normal keybind/REC paths behave exactly as before.
struct SessionOverrides {
    std::optional<uint32_t> fps;
    std::optional<uint32_t> quality;
    std::optional<uint32_t> preset;
    std::optional<bool> caq;
    std::optional<bool> motionQualityBoost;
    std::optional<double> keyframeSeconds;
    std::optional<uint32_t> gop;
    std::optional<uint32_t> queueDepth;
    std::optional<bool> audioEnabled;
    std::optional<bool> debugTiming;
    std::optional<double> endscreenSeconds;
    std::optional<bool> autoStopOnMusic;
    std::optional<bool> forceTps;
    std::optional<bool> previewAtCaptureRate;
    std::optional<uint16_t> port;
    std::optional<std::string> ffmpegPath;
    std::optional<std::string> amfDir;
    std::optional<std::string> bufferLocation;
    std::optional<std::string> sessionLog;
    /// Full Unix path. When set it wins over outputDirectory.
    std::optional<std::string> output;
    std::optional<std::string> outputDirectory;
};

/// Build an immutable recorder snapshot for the given level. Must be called on
/// the main thread (Mod settings / framebuffer size are read here).
RecorderSettings buildRecorderSettings(
    GJGameLevel* level, SessionOverrides const& overrides = {}
);

/// Start the recorder from an already-built snapshot. Resets per-session
/// capture timing first. `error` is filled when the start is rejected.
bool startRecordingWithSettings(RecorderSettings const& settings, std::string& error);

/// Convenience wrapper used by the normal REC button / keybind path.
bool startRecordingWithOverrides(SessionOverrides const& overrides, std::string& error);

/// Reset the frame/timing counters without touching the recorder state.
void resetCaptureState();

/// Stop or abort the active recording. Mirrors the in-game keybind behaviour.
void stopRecordingForPlaytest(bool discard);

} // namespace chroma_recorder

// Copyright (c) 2026 FonPhone
// This program and the accompanying materials are made available under
// the terms of the Eclipse Public License 2.0 which is available at
// https://www.eclipse.org/legal/epl-2.0/
// SPDX-License-Identifier: EPL-2.0

#pragma once

#include <cstdint>
#include <string>

#include "../../shared/protocol.hpp"

namespace chroma_recorder {

struct LaunchInfo {
    std::string helperPath;
    std::string ffmpegPath;
    std::string amfDir;
    std::string output;
    std::string tempDir;
    std::string sessionLog;
    std::string diagnosticsDir;
    uint16_t port = 0;
    uint16_t audioPort = 0;
    uint64_t token = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 60;
    uint32_t codec = 2; // AV1; argv-only (not a wire field)
    uint32_t quality = 23;
    uint32_t gop = 120;
    uint32_t preset = static_cast<uint32_t>(protocol::EncoderPreset::Balance);
    bool caq = true;
    bool motionQualityBoost = true;
    bool debugTiming = false;
};

/// True when the mod is running under Wine (for example inside Bottles) rather
/// than native Windows. The bundled helper and its `start /unix` launch path
/// only exist in a Wine prefix.
bool isWineRuntime();

/// Launches the native Linux helper from the Windows mod through Wine's
/// `start /unix`. A generated /tmp bootstrap script carries all arguments so
/// paths with spaces and shell metacharacters work; the command line itself
/// stays space-free.
bool spawnHelper(LaunchInfo const& info, std::string& error);

} // namespace chroma_recorder

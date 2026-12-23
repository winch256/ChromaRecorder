// Copyright (c) 2026 FonPhone
// This program and the accompanying materials are made available under
// the terms of the Eclipse Public License 2.0 which is available at
// https://www.eclipse.org/legal/epl-2.0/
// SPDX-License-Identifier: EPL-2.0

#pragma once

#include <string>

#ifndef CHROMARECORDER_PLAYTEST
// The harness is compiled out of normal installs. Keep the header harmless so
// accidental includes cannot introduce a runtime path.
namespace chroma_recorder::playtest {
inline void onModLoaded() {}
inline void onGameLoaded() {}
inline void onPlayLayerEntered() {}
inline void onCapturedFrame() {}
inline void onGameUpdate(float) {}
inline void onLevelComplete() {}
inline void onPlayerDeath() {}
inline void onRespawn(bool) {}
inline void onQuit() {}
inline void onRecordingStarted() {}
inline void onRecordingComplete(bool, std::string const&, std::string const&) {}
inline void onRecorderError(std::string const&) {}
inline void onRecordButtonProbe(float, float, float, float, float, float) {}
inline void onLevelInfoControlProbe(int, float, float, float, float) {}
inline void onNotification(std::string const&, std::string const&) {}
inline bool consumeAutoRecordButtonRequest() { return false; }
inline bool ownsRecordButtonStart() { return false; }
} // namespace chroma_recorder::playtest
#else

namespace chroma_recorder::playtest {

void onModLoaded();
void onGameLoaded();
void onPlayLayerEntered();
void onCapturedFrame();
void onGameUpdate(float dt);
void onLevelComplete();
void onPlayerDeath();
void onRespawn(bool discarded);
void onQuit();
void onRecordingStarted();
void onRecordingComplete(bool ok, std::string const& message, std::string const& path);
void onRecorderError(std::string const& error);
void onRecordButtonProbe(float x, float y, float width, float height, float screenWidth, float screenHeight);
void onLevelInfoControlProbe(int tag, float left, float bottom, float right, float top);
void onNotification(std::string const& text, std::string const& icon);
bool consumeAutoRecordButtonRequest();
bool ownsRecordButtonStart();

} // namespace chroma_recorder::playtest

#endif

// Copyright (c) 2026 FonPhone
// This program and the accompanying materials are made available under
// the terms of the Eclipse Public License 2.0 which is available at
// https://www.eclipse.org/legal/epl-2.0/
// SPDX-License-Identifier: EPL-2.0

#include <Geode/Geode.hpp>

#include <Geode/loader/GameEvent.hpp>
#include <Geode/loader/Mod.hpp>
#include <Geode/loader/SettingV3.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/ui/BasedButtonSprite.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/LevelInfoLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/ui/Notification.hpp>
#include <Geode/utils/casts.hpp>
#include <Geode/utils/cocos.hpp>
#include <Geode/utils/general.hpp>

#include <Geode/cocos/platform/CCEGLView.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <random>
#include <thread>
#include <string>
#include <string_view>
#include <utility>

#include "audio.hpp"
#include "ffmpeg_options_setting.hpp"
#include "recorder.hpp"
#include "recording_session.hpp"
#include "sandbox_path.hpp"
#include "wine_spawn.hpp"
#ifdef CHROMARECORDER_PLAYTEST
#include "playtest.hpp"
#endif
#include "../../shared/protocol.hpp"
#include "../../shared/ffmpeg_options.hpp"
#include <windows.h>

using namespace geode::prelude;
using namespace chroma_recorder;

namespace {

void notify(std::string const& text, geode::NotificationIcon icon) {
#ifdef CHROMARECORDER_PLAYTEST
    auto iconName = icon == geode::NotificationIcon::Success ? "success" :
        icon == geode::NotificationIcon::Error ? "error" :
        icon == geode::NotificationIcon::Warning ? "warning" : "info";
    chroma_recorder::playtest::onNotification(text, iconName);
#endif
    geode::queueInMainThread([text, icon] {
        geode::Notification::create(text, icon, 3.f)->show();
    });
}

int64_t intSetting(char const* key) {
    return Mod::get()->getSettingValue<int64_t>(key);
}

std::string stringSetting(char const* key) {
    return Mod::get()->getSettingValue<std::string>(key);
}

/// The ffmpeg options setting is a custom setting type, so the generic
/// getSettingValue<std::string> path (which expects StringSettingV3) would
/// return an empty string. Read it through its concrete type instead.
std::string encodeOptionsSetting() {
    auto setting = Mod::get()->getSetting("ffmpeg-encode-options");
    if (auto options = geode::cast::typeinfo_pointer_cast<FfmpegOptionsSettingV3>(setting)) {
        return options->getValue();
    }
    geode::log::error("ffmpeg-encode-options setting is missing or has the wrong type");
    return std::string(ffmpeg_options::kDefaultEncodeOptions);
}

/// File and folder settings are stored as `asp::fs::Path` in Geode 6.
std::string pathSetting(char const* key) {
    return Mod::get()->getSettingValue<asp::fs::Path>(key).string();
}

bool settingIsDefault(char const* key) {
    auto setting = Mod::get()->getSetting(key);
    return setting && setting->isDefaultValue();
}

double doubleSetting(char const* key) {
    return Mod::get()->getSettingValue<double>(key);
}

bool boolSetting(char const* key) {
    return Mod::get()->getSettingValue<bool>(key);
}

std::string baseName(std::string const& path) {
    auto slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string sanitizeLevelName(std::string value) {
    std::string result;
    result.reserve(value.size());
    // Walk UTF-8 code units but only keep ASCII alphanumerics. This avoids
    // splitting multi-byte sequences (a raw byte test could emit invalid UTF-8)
    // while still producing a safe filename on both the sandbox and Windows.
    for (unsigned char c : value) {
        if (c < 0x80 && std::isalnum(c)) {
            result.push_back(static_cast<char>(c));
            continue;
        }
        // Skip UTF-8 continuation bytes so a single non-ASCII code point becomes
        // one underscore, not 2-4 underscores.
        if (c >= 0x80 && (c & 0b1100'0000) == 0b1000'0000) continue;
        if (!result.empty() && result.back() == '_') continue;
        result.push_back('_');
    }
    while (!result.empty() && result.back() == '_') result.pop_back();
    if (result.empty()) result = "level";
    return result;
}

uint64_t makeRandomToken() {
    // std::random_device may throw on some implementations; keep callers
    // non-throwing by falling back to a mixed time/address seed.
    try {
        std::random_device random;
        std::uniform_int_distribution<uint32_t> dist;
        auto token = (static_cast<uint64_t>(dist(random)) << 32) | dist(random);
        if (token != 0) return token;
    } catch (...) {
    }
    auto now = static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count()
    );
    auto t = static_cast<uint64_t>(std::time(nullptr));
    auto mix = now ^ (t << 32) ^ (t >> 3) ^ reinterpret_cast<uintptr_t>(&now);
    mix ^= mix >> 12;
    mix ^= mix << 25;
    mix ^= mix >> 27;
    return mix * 2685821657736338717ULL;
}

uint32_t evenDimension(float value) {
    auto rounded = std::clamp<int64_t>(std::lround(value), 2, 4096);
    // NV12 needs even dimensions. Wine can report 1081 for a 1080-pixel
    // window; rounding that up produced a 1920x1082 recording. Round down so
    // the captured region matches the window the player actually sees.
    if (rounded % 2 != 0) --rounded;
    return static_cast<uint32_t>(rounded);
}

constexpr float kForcedTick = 1.f / 240.f;
constexpr int kMaxForcedTicksPerFrame = 32;

/// Defined with the GJBaseGameLayer hook below; timing that survives a respawn
/// but must not leak into the next level lives in per-layer Fields.
void resetLayerCaptureTiming(GJBaseGameLayer* layer);

bool isBackgroundMusicPlaying(bool& warned) {
    auto* engine = FMODAudioEngine::sharedEngine();
    if (!engine || !engine->m_backgroundMusicChannel) {
        if (!warned) {
            warned = true;
            log::warn("Music-end stop: background music channel unavailable; using the fixed delay");
        }
        return false;
    }

    bool playing = false;
    auto result = engine->m_backgroundMusicChannel->isPlaying(&playing);
    if (result != FMOD_OK) {
        if (!warned) {
            warned = true;
            log::warn("Music-end stop: isPlaying failed ({}); using the fixed delay",
                      static_cast<int>(result));
        }
        return false;
    }
    return playing;
}

void notifyWineRequired() {
    notify("ChromaRecorder requires Wine/Bottles on Linux; native Windows is not supported",
           geode::NotificationIcon::Warning);
}

std::atomic<bool> s_optionsValidationRunning{false};

void testFfmpegOptions() {
    if (!isWineRuntime()) {
        notifyWineRequired();
        return;
    }
    if (s_optionsValidationRunning.exchange(true)) {
        notify("FFmpeg option test is already running", geode::NotificationIcon::Info);
        return;
    }

    auto fail = [](std::string const& message) {
        s_optionsValidationRunning.store(false);
        notify(message, geode::NotificationIcon::Error);
    };

    auto helperResult = toSandboxPath(
        (Mod::get()->getResourcesDir() / "chromarecorder-helper").string()
    );
    if (helperResult.isErr()) {
        fail("FFmpeg option test failed: helper path: " + helperResult.unwrapErr());
        return;
    }
    auto ffmpegResult = toSandboxPath(
        (Mod::get()->getResourcesDir() / "chromarecorder-ffmpeg").string()
    );
    if (ffmpegResult.isErr()) {
        fail("FFmpeg option test failed: ffmpeg path: " + ffmpegResult.unwrapErr());
        return;
    }
    auto amfResult = toSandboxPath(Mod::get()->getResourcesDir().string());
    if (amfResult.isErr()) {
        fail("FFmpeg option test failed: AMF runtime path: " + amfResult.unwrapErr());
        return;
    }

    const uint64_t token = makeRandomToken();
    const std::string fileName =
        "chromarecorder-options-" + std::to_string(token) + ".result";
    const std::string unixPath = "/tmp/" + fileName;
    const std::string windowsPath = "Z:\\tmp\\" + fileName;
    DeleteFileA(windowsPath.c_str());

    LaunchInfo info;
    info.helperPath = helperResult.unwrap();
    info.ffmpegPath = ffmpegResult.unwrap();
    info.amfDir = amfResult.unwrap();
    info.token = token;
    info.validateOnly = true;
    info.encodeOptionsForValidation = encodeOptionsSetting();
    info.resultUnix = unixPath;
    info.resultWindows = windowsPath;

    std::string error;
    if (!spawnHelper(info, error)) {
        fail("FFmpeg option test could not launch helper: " + error);
        return;
    }

    std::thread([windowsPath, token] {
        std::string content;
        bool found = false;
        for (int attempt = 0; attempt < 240; ++attempt) {
            std::ifstream file(windowsPath, std::ios::binary);
            if (file) {
                std::string line;
                if (std::getline(file, line)) {
                    if (line == "ok" || line == "error") {
                        std::string rest((std::istreambuf_iterator<char>(file)),
                                         std::istreambuf_iterator<char>());
                        content = line;
                        while (!rest.empty() &&
                               (rest.back() == '\n' || rest.back() == '\r')) {
                            rest.pop_back();
                        }
                        if (!rest.empty()) content += "\n" + rest;
                        found = true;
                        break;
                    }
                }
            }
            Sleep(50);
        }
        DeleteFileA(windowsPath.c_str());
        s_optionsValidationRunning.store(false);
        if (!found) {
            notify("FFmpeg option test timed out; check that the bundled helper can run",
                   geode::NotificationIcon::Error);
            return;
        }
        auto newline = content.find('\n');
        std::string status = content.substr(0, newline);
        std::string reason = newline == std::string::npos
            ? std::string() : content.substr(newline + 1);
        if (status == "ok") {
            notify("FFmpeg options valid (option names checked)", geode::NotificationIcon::Success);
        } else {
            notify("FFmpeg options invalid: " + reason, geode::NotificationIcon::Error);
        }
        (void)token;
    }).detach();
}

void startRecording() {
    auto& recorder = Recorder::get();
    if (recorder.isBusy()) return;

    if (!isWineRuntime()) {
        notifyWineRequired();
        return;
    }

    auto* playLayer = PlayLayer::get();
    if (!playLayer || !playLayer->m_level) {
        notify("Start a level before recording", geode::NotificationIcon::Warning);
        return;
    }

    std::string error;
    if (!startRecordingWithOverrides({}, error)) {
        notify("Recorder failed: " + error, geode::NotificationIcon::Error);
        return;
    }
}

void stopRecording(bool discard = false) {
    auto& recorder = Recorder::get();
    switch (recorder.state()) {
        case RecorderState::Idle:
            return;
        case RecorderState::Finalizing:
            notify("Recording is still finalizing the previous take",
                   geode::NotificationIcon::Info);
            return;
        case RecorderState::Aborting:
            return;
        case RecorderState::Starting:
            // Nothing has been captured yet; treat stop as a clean cancel.
            if (recorder.cancel()) {
                notify("Recording cancelled; footage discarded",
                       geode::NotificationIcon::Info);
            }
            return;
        case RecorderState::Recording:
            break;
    }

    if (discard) {
        if (recorder.cancel()) {
            notify("Recording cancelled; footage discarded",
                   geode::NotificationIcon::Info);
        }
    } else if (recorder.stop()) {
        notify("Stopping recording; finalizing video",
               geode::NotificationIcon::Info);
    }
}

void consumePendingRecord() {
    auto& recorder = Recorder::get();
    if (!recorder.hasPendingRecording()) return;
    auto* playLayer = PlayLayer::get();
    if (!playLayer || !playLayer->m_level) return;

    recorder.clearPendingRecording();
#ifdef CHROMARECORDER_PLAYTEST
    if (chroma_recorder::playtest::ownsRecordButtonStart()) {
        geode::log::debug("Playtest REC activation will use the harness settings snapshot");
        return;
    }
#endif
    geode::log::debug("Starting deferred recording from the level menu button");
    startRecording();
}

} // namespace

namespace chroma_recorder {

RecorderSettings buildRecorderSettings(GJGameLevel* level, SessionOverrides const& overrides) {
    RecorderSettings settings;

    // Always capture the game's real framebuffer so the video matches what the
    // player sees. Resizing the design resolution for a manual output size
    // cropped or letterboxed the preview and complicated UI placement.
    auto frame = cocos2d::CCEGLView::sharedOpenGLView()->getFrameSize();
    settings.width = evenDimension(frame.width);
    settings.height = evenDimension(frame.height);
    geode::log::info("Recording at game resolution {}x{}", settings.width, settings.height);

    auto fps = static_cast<uint32_t>(std::clamp<int64_t>(intSetting("fps"), 1, 120));
    settings.fps = overrides.fps
        ? std::clamp<uint32_t>(*overrides.fps, 1, 120)
        : fps;
    settings.codec = 2; // AV1; argv-only (not a wire field)
    settings.encodeOptions = overrides.encodeOptions.value_or(
        encodeOptionsSetting()
    );

    auto queueDepth = static_cast<uint32_t>(
        std::clamp<int64_t>(intSetting("frame-queue-depth"), 1, 8)
    );
    settings.queueDepth = overrides.queueDepth
        ? std::clamp<uint32_t>(*overrides.queueDepth, 1, 8)
        : queueDepth;
    settings.audioEnabled = overrides.audioEnabled.value_or(boolSetting("record-audio"));
    settings.debugTiming = overrides.debugTiming.value_or(boolSetting("debug-timing"));
    // Snapshot the per-frame auto-stop/visual settings with the session. The
    // game hooks then read these without touching Mod storage every frame.
    settings.endscreenSeconds = std::clamp(
        overrides.endscreenSeconds.value_or(doubleSetting("endscreen-seconds")), 0.0, 30.0
    );
    // Prefer the new boolean setting. Keep the legacy string setting as a
    // fallback so existing configs keep their behavior after upgrades.
    bool waitForMusicEnd = true;
    if (auto setting = Mod::get()->getSetting("wait-for-music-end")) {
        (void)setting;
        waitForMusicEnd = boolSetting("wait-for-music-end");
    } else {
        auto autoStopMode = stringSetting("auto-stop-mode");
        waitForMusicEnd = autoStopMode != "Fixed delay";
    }
    settings.autoStopOnMusic = overrides.autoStopOnMusic.value_or(waitForMusicEnd);
    settings.forceTps = overrides.forceTps.value_or(boolSetting("force-tps"));
    settings.previewAtCaptureRate =
        overrides.previewAtCaptureRate.value_or(boolSetting("preview-at-capture-rate"));
    auto port = static_cast<uint16_t>(std::clamp<int64_t>(intSetting("ipc-port"), 1024, 65535));
    settings.port = overrides.port
        ? static_cast<uint16_t>(std::clamp<int32_t>(*overrides.port, 1024, 65535))
        : port;
    // PCM uses the adjacent port on the same loopback interface. Keep the
    // pair adjacent so users only need to configure one port.
    settings.audioPort = settings.port == 65535
        ? static_cast<uint16_t>(settings.port - 1)
        : static_cast<uint16_t>(settings.port + 1);
    auto recordPathError = [&settings](std::string_view label, std::string const& message) {
        if (!settings.pathError.empty()) settings.pathError += "; ";
        settings.pathError += std::string(label) + ": " + message;
    };
    if (settings.encodeOptions.empty()) {
        recordPathError("FFmpeg options", "encode options are empty");
    } else if (settings.encodeOptions.size() > protocol::kEncodeOptionsCapacity) {
        recordPathError("FFmpeg options",
            "encode options exceed " + std::to_string(protocol::kEncodeOptionsCapacity) + " bytes");
    }

    // Helper: the only supported copy is the one bundled in the .geode and
    // extracted to Mod::getResourcesDir(). There is no custom-path setting
    // or alternate copy to fall back to, so any stale seed for it in
    // install-defaults.json is simply ignored.
    auto helperResource = Mod::get()->getResourcesDir() / "chromarecorder-helper";
    if (auto converted = toSandboxPath(helperResource.string()); converted.isOk()) {
        settings.helperPath = converted.unwrap();
    } else {
        recordPathError("Helper path", converted.unwrapErr());
    }

    // Bundled AMF ffmpeg: the only supported copy is the one bundled in the
    // .geode next to the helper (av1_amf build). A playtest override may
    // point at another av1_amf-capable build for testing.
    auto ffmpegResource = overrides.ffmpegPath.has_value()
        ? *overrides.ffmpegPath
        : (Mod::get()->getResourcesDir() / "chromarecorder-ffmpeg").string();
    if (auto converted = toSandboxPath(ffmpegResource); converted.isOk()) {
        settings.ffmpegPath = converted.unwrap();
    } else {
        recordPathError("ffmpeg path", converted.unwrapErr());
    }
    auto amfDirRaw = overrides.amfDir.value_or(
        Mod::get()->getResourcesDir().string()
    );
    if (auto converted = toSandboxPath(amfDirRaw); converted.isOk()) {
        settings.amfDir = converted.unwrap();
    } else {
        recordPathError("AMF runtime directory", converted.unwrapErr());
    }
    settings.sessionLog = overrides.sessionLog.value_or("");
    auto diagnosticsDir = Mod::get()->getSaveDir() / "diagnostics";
    if (auto converted = toSandboxPath(diagnosticsDir.string()); converted.isOk()) {
        settings.diagnosticsDir = converted.unwrap();
    } else {
        geode::log::warn("Could not resolve diagnostics directory: {}", converted.unwrapErr());
    }

    settings.token = makeRandomToken();
    if (settings.token == 0) settings.token = 1;

    if (overrides.output) {
        if (auto converted = toSandboxPath(*overrides.output); converted.isOk()) {
            settings.output = converted.unwrap();
        } else {
            recordPathError("Output path", converted.unwrapErr());
        }
    } else {
        std::string outputDirectory;
        if (overrides.outputDirectory) {
            outputDirectory = *overrides.outputDirectory;
        } else if (settingIsDefault("output-directory")) {
            // install.sh seeds the folder it created so a fresh bottle does not
            // depend on the game's save directory being writable.
            if (auto seeded = installDefault("outputDirectory")) {
                outputDirectory = *seeded;
            } else {
                outputDirectory = pathSetting("output-directory");
            }
        } else {
            outputDirectory = pathSetting("output-directory");
        }

        if (auto converted = toSandboxPath(outputDirectory); converted.isOk()) {
            auto name = sanitizeLevelName(level ? level->m_levelName : std::string("level"));
            auto id = level ? level->m_levelID.value() : 0;
            auto directory = converted.unwrap();
            while (!directory.empty() && directory.back() == '/') directory.pop_back();
            settings.output = directory + "/" + name + "_" + std::to_string(id) + ".mp4";
        } else {
            recordPathError("Output directory", converted.unwrapErr());
        }
    }

    // Temporary buffers default to RAM (/dev/shm). Storage mode writes them to
    // a hidden folder beside the resolved output file, so publishing is a
    // same-filesystem move and the temp folder follows Output Directory.
    settings.tempDir = "/dev/shm";
    auto bufferLocation = overrides.bufferLocation.value_or(stringSetting("buffer-location"));
    if (bufferLocation == "Storage" && !settings.output.empty()) {
        auto slash = settings.output.find_last_of('/');
        if (slash == std::string::npos) {
            recordPathError("Temporary directory", "cannot derive it from the output path");
        } else {
            auto parent = slash == 0 ? std::string() : settings.output.substr(0, slash);
            settings.tempDir = parent + "/.chromarecorder-tmp";
        }
    }
    return settings;
}

bool startRecordingWithSettings(RecorderSettings const& settings, std::string& error) {
    auto& recorder = Recorder::get();
    if (recorder.isBusy()) {
        error = "recorder is busy";
        return false;
    }

    auto* playLayer = PlayLayer::get();
    if (!playLayer || !playLayer->m_level) {
        error = "start a level before recording";
        return false;
    }

    resetLayerCaptureTiming(playLayer);
    return recorder.start(settings, error);
}

bool startRecordingWithOverrides(SessionOverrides const& overrides, std::string& error) {
    auto* playLayer = PlayLayer::get();
    auto settings = buildRecorderSettings(playLayer ? playLayer->m_level : nullptr, overrides);
    return startRecordingWithSettings(settings, error);
}

void resetCaptureState() {
    resetLayerCaptureTiming(PlayLayer::get());
}

void stopRecordingForPlaytest(bool discard) {
    stopRecording(discard);
}

} // namespace chroma_recorder

class $modify(RecordLevelInfoLayer, LevelInfoLayer) {
    bool init(GJGameLevel* level, bool challenge) {
        if (!LevelInfoLayer::init(level, challenge)) return false;
        if (getChildByIDRecursive("chroma-record-button"_spr)) return true;

        auto* label = cocos2d::CCLabelBMFont::create("REC", "bigFont.fnt");
        if (!label) return true;
        auto* sprite = geode::CircleButtonSprite::create(
            label,
            geode::CircleBaseColor::Red,
            geode::CircleBaseSize::Small
        );
        if (!sprite) return true;
        auto* item = CCMenuItemExt::createSpriteExtra(sprite, [this](CCMenuItemSpriteExtra* sender) {
            this->activateRecord(sender);
        });
        if (!item) return true;
        item->setID("chroma-record-button"_spr);

        auto* playMenu = geode::cast::typeinfo_cast<cocos2d::CCMenu*>(getChildByID("play-menu"));
        auto* playButton = playMenu ? playMenu->getChildByID("play-button") : nullptr;
        if (!playMenu || !playButton) {
            geode::log::warn("play-menu or play-button not found; cannot attach ChromaRecorder REC button");
            return true;
        }

        auto const playBox = playButton->boundingBox();
        auto const itemSize = item->getScaledContentSize();
        item->setPosition({
            playBox.getMinX() - itemSize.width * 0.5f,
            playBox.getMinY() + itemSize.height * 0.5f,
        });
        playMenu->addChild(item, 1);

        auto const winSize = cocos2d::CCDirector::sharedDirector()->getWinSize();
        auto const worldCenter = playMenu->convertToWorldSpace(item->getPosition());

#ifdef CHROMARECORDER_PLAYTEST
        chroma_recorder::playtest::onRecordButtonProbe(
            worldCenter.x, worldCenter.y,
            itemSize.width, itemSize.height, winSize.width, winSize.height);
        auto* layerChildren = getChildren();
        for (unsigned int i = 0; layerChildren && i < layerChildren->count(); ++i) {
            auto* otherMenu = geode::cast::typeinfo_cast<cocos2d::CCMenu*>(
                layerChildren->objectAtIndex(i));
            if (!otherMenu || !otherMenu->isVisible()) continue;

            auto* menuItems = otherMenu->getChildren();
            for (unsigned int j = 0; menuItems && j < menuItems->count(); ++j) {
                auto* control = geode::cast::typeinfo_cast<cocos2d::CCMenuItem*>(
                    menuItems->objectAtIndex(j));
                if (!control || control == item || control == playButton ||
                    !control->isVisible()) continue;

                auto const controlSize = control->getContentSize();
                auto const anchor = control->getAnchorPoint();
                auto const left = -anchor.x * controlSize.width;
                auto const right = (1.f - anchor.x) * controlSize.width;
                auto const bottom = -anchor.y * controlSize.height;
                auto const top = (1.f - anchor.y) * controlSize.height;
                std::array<cocos2d::CCPoint, 4> corners{
                    control->convertToWorldSpace({left, bottom}),
                    control->convertToWorldSpace({left, top}),
                    control->convertToWorldSpace({right, bottom}),
                    control->convertToWorldSpace({right, top}),
                };
                float minX = corners[0].x, maxX = corners[0].x;
                float minY = corners[0].y, maxY = corners[0].y;
                for (auto const& point : corners) {
                    minX = std::min(minX, point.x);
                    maxX = std::max(maxX, point.x);
                    minY = std::min(minY, point.y);
                    maxY = std::max(maxY, point.y);
                }
                chroma_recorder::playtest::onLevelInfoControlProbe(
                    control->getTag(), minX, minY, maxX, maxY);
            }
        }
        if (chroma_recorder::playtest::consumeAutoRecordButtonRequest()) {
            geode::queueInMainThread([this] {
                this->activateRecord(this->getChildByIDRecursive("chroma-record-button"_spr));
            });
        }
#endif

        geode::log::debug("Added ChromaRecorder record button to play-menu at ({}, {})",
                          worldCenter.x, worldCenter.y);
        return true;
    }

    void activateRecord(cocos2d::CCObject* sender) {
        if (!isWineRuntime()) {
            notifyWineRequired();
            return;
        }
        Recorder::get().requestPendingRecording();
        geode::log::debug("Record button pressed; deferring start until PlayLayer is ready");
        LevelInfoLayer::onPlay(sender);
    }

    void keyBackClicked() {
        Recorder::get().clearPendingRecording();
        LevelInfoLayer::keyBackClicked();
    }
};

$on_mod(Loaded) {
    if (auto result = Mod::get()->registerCustomSettingType(
            "ffmpeg-options", &chroma_recorder::FfmpegOptionsSettingV3::parse
        ); !result) {
        geode::log::error("Failed to register ffmpeg-options setting: {}", result.unwrapErr());
    }

    static std::vector<geode::ListenerHandle> s_recorderListeners;

    s_recorderListeners.push_back(
        RecordingStartedEvent().listen([] {
            notify("Recording started", geode::NotificationIcon::Success);
#ifdef CHROMARECORDER_PLAYTEST
            chroma_recorder::playtest::onRecordingStarted();
#endif
            return geode::ListenerResult::Propagate;
        })
    );

    s_recorderListeners.push_back(
        RecordingStoppedEvent().listen([](bool ok, std::string message, std::string path) {
            if (ok) {
                geode::log::info("Recording available at {}", path);
                notify("Recording saved: " + baseName(path), geode::NotificationIcon::Success);
            } else {
                notify("Recording failed: " + message, geode::NotificationIcon::Error);
            }
#ifdef CHROMARECORDER_PLAYTEST
            chroma_recorder::playtest::onRecordingComplete(ok, message, path);
#endif
            return geode::ListenerResult::Propagate;
        })
    );

    s_recorderListeners.push_back(
        RecordingFailedEvent().listen([](std::string error) {
            notify("Recorder error: " + error, geode::NotificationIcon::Error);
#ifdef CHROMARECORDER_PLAYTEST
            chroma_recorder::playtest::onRecorderError(error);
#endif
            return geode::ListenerResult::Propagate;
        })
    );

    s_recorderListeners.push_back(
        RecordingOverloadedEvent().listen([](uint32_t, uint32_t) {
            notify(
                "Encoder can't keep up; try reducing encoding quality",
                geode::NotificationIcon::Warning
            );
            return geode::ListenerResult::Propagate;
        })
    );

    s_recorderListeners.push_back(
        ButtonSettingPressedEventV3(Mod::get(), "ffmpeg-encode-options-test")
            .listen([](std::string_view buttonKey) {
                if (buttonKey == "test") {
                    geode::queueInMainThread([] { testFfmpegOptions(); });
                }
            })
    );

#ifdef CHROMARECORDER_PLAYTEST
    chroma_recorder::playtest::onModLoaded();
#endif
}

$on_game(Loaded) {
#ifdef CHROMARECORDER_PLAYTEST
    chroma_recorder::playtest::onGameLoaded();
#endif
    listenForKeybindSettingPresses("record-keybind",
        [](Keybind const&, bool down, bool repeat, double) {
            if (!down || repeat) return;

            auto* playLayer = PlayLayer::get();
            if (!playLayer) {
                notify("Select a level before recording", geode::NotificationIcon::Warning);
                return;
            }

            if (Recorder::get().isBusy()) {
                stopRecording();
                return;
            }

            if (!isWineRuntime()) {
                notifyWineRequired();
                return;
            }

            playLayer->resetLevelFromStart();
            resetLayerCaptureTiming(playLayer);
            startRecording();
        });
}

// Hook ordering policy
//
// The named First/Last priorities provide a deterministic order when no other
// mod is installed. The before/after relationships against the optional
// EclipseMenu are soft anchors: they keep that order explicit when EclipseMenu
// is loaded and its priorities change. EclipseMenu 1.10.2 hooks every path
// below (speedhack, TPS bypass, internal recorder, and visit/transform fixes),
// but this mod must keep working without it, so the anchors never become a
// dependency. Do not replace either layer with raw priority numbers or
// Priority arithmetic.
class $modify(SchedulerHook, cocos2d::CCScheduler) {
    static void onModify(auto& self) {
        auto const name = "cocos2d::CCScheduler::update";

        // Force-TPS owns the outer scheduler loop: every fixed 1/240 s substep
        // below calls the original, so speedhacks, frame limiters, and other
        // scheduler hooks all see the same substeps as vanilla update targets.
        // First is the generic guarantee; the anchor is what actually gets us
        // ahead of EclipseMenu's FrameStepper, which hooks the scheduler at
        // FIRST_HOOK_PRIORITY (-0x500000), earlier than the named First value.
        if (!self.setHookPriorityPre(name, Priority::First)) {
            log::warn("Failed to set {} hook priority", name);
        }
        // EclipseMenu is an optional compatibility anchor, not a dependency.
        // setHookPriorityBeforePre returns Err when it is absent, which is
        // normal and leaves the Priority::First fallback in place.
        (void)self.setHookPriorityBeforePre(name, "eclipse.eclipse-menu");

        // This hook cannot be replaced by scheduleSelector. Selectors are
        // processed after all update targets, and a selector can only run its
        // own callback; it cannot replace dt for the other update targets. A
        // selector that calls the scheduler again would also recurse. Force-TPS
        // must wrap the whole scheduler pass.
    }

    void update(float dt) {
        auto& recorder = Recorder::get();
        if (!recorder.isRecording() || !recorder.forceTps()) {
            recorder.setForceTpsAccumulator(0.0);
            cocos2d::CCScheduler::update(dt);
            return;
        }

        // Forcing TPS must not change how much game time passes per real
        // second. Replacing dt with 1/240 slowed the whole game (and its
        // recorded video) to a quarter speed while FMOD audio stayed in real
        // time. Instead, consume the real elapsed time in fixed 240 Hz
        // substeps, which raises simulation precision without slowing play.
        //
        // CCScheduler is a CCObject, not a CCNode, so Geode Fields cannot be
        // attached to it. The recorder owns the singleton scheduler's
        // accumulator alongside the rest of the per-session state.
        double accumulator = recorder.forceTpsAccumulator();
        if (dt > 0.f) accumulator += static_cast<double>(dt);

        int ticks = 0;
        while (accumulator >= kForcedTick && ticks < kMaxForcedTicksPerFrame) {
            cocos2d::CCScheduler::update(kForcedTick);
            accumulator -= kForcedTick;
            ++ticks;
        }
        if (ticks == kMaxForcedTicksPerFrame) {
            // Never accumulate an unbounded debt after a long stall; dropping
            // the excess keeps the preview responsive.
            accumulator = std::fmod(accumulator, static_cast<double>(kForcedTick));
        }
        recorder.setForceTpsAccumulator(accumulator);
    }
};

class $modify(GameLayerHook, GJBaseGameLayer) {
    struct Fields {
        // Initialized per GJBaseGameLayer instance, so a second level starts
        // clean even if the previous PlayLayer is still alive.
        bool m_levelDone = false;
        bool m_popupShown = false;
        bool m_waitingForMusic = false;
        bool m_musicQueryWarned = false;
        float m_totalTime = 0.f;
        float m_afterEndTimer = 0.f;
        float m_extraTime = 0.f;
        float m_lastFrameTime = 0.f;
    };

    static void onModify(auto& self) {
        auto const name = "GJBaseGameLayer::update";

        // Run after other update hooks, immediately before the vanilla
        // simulation body. This keeps frame pacing on the dt that actually
        // reaches the simulation even when a speedhack/physics mod scales dt or
        // calls the original more than once. On a due tick the capture renders
        // after the vanilla update, before the next scene visit.
        //
        // Do not move this tick to scheduleSelector. Cocos processes update
        // targets before selector timers, so a selector would run after the
        // current simulation tick and capture the next tick's state instead of
        // the state the current frame renders.
        if (!self.setHookPriorityPre(name, Priority::Last)) {
            log::warn("Failed to set {} hook priority", name);
        }
        // Optional EclipseMenu anchor; absent is normal. The absolute
        // Priority::Last fallback already runs after ordinary gameplay hooks;
        // the anchor also puts us after EclipseMenu's SAFE-priority TPS and
        // recorder update hooks, so capture sees their final dt.
        (void)self.setHookPriorityAfterPre(name, "eclipse.eclipse-menu");
    }

    void update(float dt) {
        // Fallback in case the scene-transition hook runs before PlayLayer::get()
        // is populated. Guarded by the pending flag, so it starts only once.
        consumePendingRecord();
#ifdef CHROMARECORDER_PLAYTEST
        chroma_recorder::playtest::onGameUpdate(dt);
#endif
        if (!Recorder::get().isRecording() || m_gameState.m_currentProgress <= 0) {
            AudioCapture::get().setLockstepActive(false);
            GJBaseGameLayer::update(dt);
            return;
        }

        AudioCapture::get().setLockstepActive(true);
        auto* fields = m_fields.self();
        float endscreen = static_cast<float>(Recorder::get().endscreenSeconds());
        bool autoStopOnMusic = Recorder::get().autoStopOnMusic();
        if (fields->m_levelDone) {
            if (fields->m_afterEndTimer > endscreen && !fields->m_popupShown) {
                if (!autoStopOnMusic || !isBackgroundMusicPlaying(fields->m_musicQueryWarned)) {
                    fields->m_popupShown = true;
                    if (autoStopOnMusic) {
                        log::info("Auto-stop at {:.2f}s after level end: background music stopped",
                                  fields->m_afterEndTimer);
                    } else {
                        log::info("Auto-stop at {:.2f}s after level end: fixed delay",
                                  fields->m_afterEndTimer);
                    }
                    stopRecording();
                    GJBaseGameLayer::update(dt);
                    return;
                }
                if (!fields->m_waitingForMusic) {
                    fields->m_waitingForMusic = true;
                    log::info("Auto-stop waiting for background music to stop at {:.2f}s",
                              fields->m_afterEndTimer);
                }
            }
            fields->m_afterEndTimer += dt;
        }

        float fps = static_cast<float>(std::max<uint32_t>(1, Recorder::get().fps()));
        float timewarp = std::max(0.0001f, m_gameState.m_timeWarp);
        fields->m_totalTime += dt;
        AudioCapture::get().syncToSimulationTime(fields->m_totalTime);

        float frameDt = 1.f / fps * timewarp;
        float time = fields->m_totalTime + fields->m_extraTime - fields->m_lastFrameTime;
        bool captureDue = false;
        if (time >= frameDt) {
            fields->m_extraTime = time - frameDt;
            fields->m_lastFrameTime = fields->m_totalTime;
            captureDue = true;
        }

        GJBaseGameLayer::update(dt);

        if (captureDue) {
            // Capture after the simulation has updated the scene for this tick.
            // Rendering here (instead of in visit()) keeps one distinct frame
            // per simulation capture tick even when several ticks occur between
            // display visits; visit() only presents the latest FBO.
            auto& recorder = Recorder::get();
            if (recorder.isRecording()) {
                recorder.renderCaptureFrame(PlayLayer::get());
            }
#ifdef CHROMARECORDER_PLAYTEST
            chroma_recorder::playtest::onCapturedFrame();
#endif
        }
    }

    void visit() {
        auto& recorder = Recorder::get();

        // The recorder's FBO render calls node->visit() re-entrantly. Let the
        // nested draw reach the vanilla visit instead of handling it again.
        if (recorder.isRenderingToFbo()) {
            GJBaseGameLayer::visit();
            return;
        }

        // An active level visit belongs to the recorder while recording: it
        // presents the latest capture FBO or renders a preview frame on
        // non-capture display frames. Other layers keep their ordinary visit.
        if (recorder.isRecording() &&
            static_cast<GJBaseGameLayer*>(this) ==
                static_cast<GJBaseGameLayer*>(PlayLayer::get()) &&
            recorder.onLayerVisit(this)) {
            return;
        }

        GJBaseGameLayer::visit();
    }
};

namespace {

/// Access the GJBaseGameLayer fields from PlayLayer hooks. PlayLayer derives
/// from GJBaseGameLayer, so the same per-instance Fields storage is reachable
/// through Geode's documented modify cast.
GameLayerHook::Fields* layerFields(GJBaseGameLayer* layer) {
    if (!layer) return nullptr;
    return geode::cast::modify_cast<GameLayerHook*>(layer)->m_fields.self();
}

void resetLayerCaptureTiming(GJBaseGameLayer* layer) {
    AudioCapture::get().setLockstepActive(false);
    if (auto* fields = layerFields(layer)) {
        fields->m_levelDone = false;
        fields->m_popupShown = false;
        fields->m_waitingForMusic = false;
        fields->m_musicQueryWarned = false;
        fields->m_totalTime = 0.f;
        fields->m_afterEndTimer = 0.f;
        fields->m_extraTime = 0.f;
        fields->m_lastFrameTime = 0.f;
    }
    // The scheduler accumulator is session state, not per-layer state.
    Recorder::get().setForceTpsAccumulator(0.0);
}

/// Every outermost PlayLayer level reset begins a new attempt, whether it
/// follows a death, a checkpoint respawn, or a manual restart. Manual
/// restarts (pause-menu Restart, the `R` shortcut) reach `resumeAndRestart`,
/// which forwards to `resetLevelFromStart`/`fullReset` or `resetLevel`; those
/// entry points nest on one stack and some call each other, so only the
/// outermost exit discards -- inner exits would send a second, empty discard
/// to the helper. Resets that run while idle (starting a take resets to the
/// beginning first) discard nothing. Main thread only, like the hooks.
struct LevelResetScope {
    explicit LevelResetScope(Recorder& recorder)
        : m_recorder(recorder),
          m_outermost(++depth() == 1),
          m_wasRecording(m_outermost && recorder.isRecording()) {}
    ~LevelResetScope() { --depth(); }
    LevelResetScope(LevelResetScope const&) = delete;
    LevelResetScope& operator=(LevelResetScope const&) = delete;

    /// Discards the pre-reset attempt when this is the outermost reset of an
    /// active recording. Returns true exactly when discardFrames() ran.
    bool finish() {
        if (m_finished) return false;
        m_finished = true;
        if (!m_outermost || !m_wasRecording || !m_recorder.isRecording()) return false;
        m_recorder.discardFrames();
        return true;
    }

private:
    static int& depth() {
        static int value = 0;
        return value;
    }

    Recorder& m_recorder;
    bool m_outermost;
    bool m_wasRecording;
    bool m_finished = false;
};

} // namespace

class $modify(PlayLayerHook, PlayLayer) {
    static void onModify(auto& self) {
        // These lifecycle hooks are outermost (lowest priority): First makes
        // our pre-code run before, and our post-code run after, every other
        // mod's handler. Level-done flags and capture timing resets must
        // happen after their completion/reset handlers return, and a level
        // reset must discard the previous attempt only once the outermost
        // reset finishes (see LevelResetScope).
        // onEnterTransitionDidFinish() therefore starts a pending REC
        // session only once level setup is complete, and onQuit() stops
        // recording before other teardown runs.
        for (auto const name : {
                 "PlayLayer::onEnterTransitionDidFinish",
                 "PlayLayer::onQuit",
                 "PlayLayer::levelComplete",
                 "PlayLayer::loadFromCheckpoint",
                 "PlayLayer::resetLevel",
                 "PlayLayer::resetLevelFromStart",
                 "PlayLayer::fullReset",
                 "PlayLayer::resumeAndRestart",
             }) {
            if (!self.setHookPriorityPre(name, Priority::First)) {
                log::warn("Failed to set {} hook priority", name);
            }
            // Optional EclipseMenu anchor; absent is normal and leaves the
            // absolute Priority::First fallback in place. The anchor keeps us
            // ahead of its SAFE/very-early lifecycle hooks when it is loaded.
            (void)self.setHookPriorityBeforePre(name, "eclipse.eclipse-menu");
        }
    }

    void onEnterTransitionDidFinish() {
        PlayLayer::onEnterTransitionDidFinish();
        consumePendingRecord();
#ifdef CHROMARECORDER_PLAYTEST
        chroma_recorder::playtest::onPlayLayerEntered();
#endif
    }

    void onQuit() {
        auto& recorder = Recorder::get();
        recorder.clearPendingRecording();
        // Leaving the level throws away the attempt: no MP4, no status file.
        ::stopRecording(true);
#ifdef CHROMARECORDER_PLAYTEST
        chroma_recorder::playtest::onQuit();
#endif
        PlayLayer::onQuit();
    }

    void levelComplete() {
        PlayLayer::levelComplete();
        if (auto* fields = layerFields(this)) fields->m_levelDone = true;
#ifdef CHROMARECORDER_PLAYTEST
        chroma_recorder::playtest::onLevelComplete();
#endif
    }

    void loadFromCheckpoint(CheckpointObject* object) {
        LevelResetScope resetScope(Recorder::get());
        PlayLayer::loadFromCheckpoint(object);
        resetLayerCaptureTiming(this);
        bool const discarded = resetScope.finish();
#ifdef CHROMARECORDER_PLAYTEST
        chroma_recorder::playtest::onRespawn(discarded);
#endif
        (void)discarded;
    }

    void resetLevel() {
        LevelResetScope resetScope(Recorder::get());
        PlayLayer::resetLevel();
        resetLayerCaptureTiming(this);
        bool const discarded = resetScope.finish();
#ifdef CHROMARECORDER_PLAYTEST
        chroma_recorder::playtest::onRespawn(discarded);
#endif
        (void)discarded;
    }

    void resetLevelFromStart() {
        LevelResetScope resetScope(Recorder::get());
        PlayLayer::resetLevelFromStart();
        resetLayerCaptureTiming(this);
        bool const discarded = resetScope.finish();
#ifdef CHROMARECORDER_PLAYTEST
        chroma_recorder::playtest::onRespawn(discarded);
#endif
        (void)discarded;
    }

    void fullReset() {
        LevelResetScope resetScope(Recorder::get());
        PlayLayer::fullReset();
        resetLayerCaptureTiming(this);
        bool const discarded = resetScope.finish();
#ifdef CHROMARECORDER_PLAYTEST
        chroma_recorder::playtest::onRespawn(discarded);
#endif
        (void)discarded;
    }

    void resumeAndRestart(bool fromStart) {
        LevelResetScope resetScope(Recorder::get());
        PlayLayer::resumeAndRestart(fromStart);
        resetLayerCaptureTiming(this);
        bool const discarded = resetScope.finish();
#ifdef CHROMARECORDER_PLAYTEST
        chroma_recorder::playtest::onRespawn(discarded);
#endif
        (void)discarded;
    }
};

class $modify(PlayerDeathHook, PlayerObject) {
    static void onModify(auto& self) {
        auto const name = "PlayerObject::playerDestroyed";

        // Report the death before other death hooks run so a respawn another
        // mod triggers in the same tick cannot beat the notification (the
        // reset hooks discard the failed attempt when the respawn runs).
        // Optional EclipseMenu anchor; absent is normal and leaves
        // Priority::First in place.
        if (!self.setHookPriorityPre(name, Priority::First)) {
            log::warn("Failed to set {} hook priority", name);
        }
        (void)self.setHookPriorityBeforePre(name, "eclipse.eclipse-menu");
    }

    void playerDestroyed(bool noEffects) {
#ifdef CHROMARECORDER_PLAYTEST
        if (Recorder::get().isRecording()) {
            chroma_recorder::playtest::onPlayerDeath();
        }
#endif
        PlayerObject::playerDestroyed(noEffects);
    }
};

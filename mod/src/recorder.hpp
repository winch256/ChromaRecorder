// Copyright (c) 2026 wing
// This program and the accompanying materials are made available under
// the terms of the Eclipse Public License 2.0 which is available at
// https://www.eclipse.org/legal/epl-2.0/
// SPDX-License-Identifier: EPL-2.0

#pragma once

#include <Geode/Geode.hpp>
#include <Geode/loader/Event.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <Geode/utils/async.hpp>
#include <arc/sync/Notify.hpp>
#include <arc/runtime/Runtime.hpp>

#include "audio.hpp"
#include "ipc.hpp"
#include "wine_spawn.hpp"

namespace chroma_recorder {

enum class RecorderState {
    Idle,
    Starting,
    Recording,
    Finalizing,
    Aborting,
};

struct RecordingStartedEvent : geode::Event<RecordingStartedEvent, bool()> {};

struct RecordingStoppedEvent
    : geode::Event<RecordingStoppedEvent, bool(bool ok, std::string message, std::string path)> {};

struct RecordingFailedEvent : geode::Event<RecordingFailedEvent, bool(std::string message)> {};

struct RecordingOverloadedEvent
    : geode::Event<RecordingOverloadedEvent, bool(uint32_t queueFullCount, uint32_t windowTicks)> {};

struct RecordingStateChangedEvent
    : geode::Event<RecordingStateChangedEvent, bool(RecorderState oldState, RecorderState newState)> {};

struct RecorderSettings : StreamSettings {
    std::string helperPath;
    std::string ffmpegPath;
    std::string device;
    /// Directory for the helper's temporary video/PCM/mux files. "/dev/shm"
    /// for RAM mode, or a storage folder when Storage buffering is selected.
    std::string tempDir;
    /// Optional helper-side session log. Empty leaves the normal installs
    /// untouched; the playtest harness points this at the result directory.
    std::string sessionLog;
    /// Populated by buildRecorderSettings when a path setting cannot be
    /// converted. Recorder::start turns it into a user-facing notification.
    std::string pathError;
    uint32_t queueDepth = 8;
    bool audioEnabled = true;
    bool debugTiming = false;
    // Cached with the session so per-frame hooks never query Mod settings.
    double endscreenSeconds = 4.33653;
    bool autoStopOnMusic = false;
    bool forceTps = false;
    /// On non-capture display frames, repeat the last FBO render instead of
    /// re-rendering the scene. Display-rate preview is the default.
    bool previewAtCaptureRate = false;
};

/// Bounded single-producer/single-consumer frame handoff.
///
/// The game thread reserves a writable slot, fills it with glReadPixels, then
/// publishes it. The IPC worker owns every published slot until it has been
/// sent. If no slot is free, the producer enqueues a cheap duplicate marker
/// instead of blocking, so a slow socket cannot stall the game thread.
class FrameQueue {
public:
    static constexpr size_t kDuplicate = std::numeric_limits<size_t>::max();

    enum class WaitResult { Frame, Discard, Stop };

    struct Message {
        size_t slot = kDuplicate;
        bool duplicate = false;
        uint64_t generation = 0;
    };

    FrameQueue() = default;

    void reset(size_t depth, size_t frameSize);
    void stop();

    /// Reserves a writable slot. Returns false after stop(). When full,
    /// sets slot to kDuplicate after queueing a duplicate marker.
    bool reserve(size_t& slot, uint64_t& generation);
    void publish(size_t slot, uint64_t generation);
    /// Queues a duplicate marker directly. Used by the PBO path when the oldest
    /// readback has not completed and the last published frame should be resent.
    void publishDuplicate();
    void release(size_t slot);

    /// Async waiter for the Arc runtime. Parks on a Notify so publish/discard/stop
    /// wake the lifecycle task immediately, with no polling sleep.
    arc::Future<WaitResult> waitAsync(Message& out);
    bool consumeDiscard();
    /// Invalidates queued frames and frees their slots for the next attempt.
    void requestDiscard();

    uint8_t* data(size_t slot);
    /// Keeps the just-sent frame in a dedicated buffer, freeing its ring slot.
    void rememberFrame(size_t slot);
    bool hasLastFrame();
    uint8_t* lastFrameData();
    size_t size() const { return m_frameSize; }
    uint64_t generation() const { return m_generation.load(std::memory_order_acquire); }

private:
    void clearLocked();
    void notifyWaiters();

    std::vector<std::vector<uint8_t>> m_slots;
    std::vector<size_t> m_free;
    std::deque<Message> m_ready;
    std::vector<uint8_t> m_lastFrame;
    bool m_hasLastFrame = false;
    std::mutex m_mutex;
    // Wakes waitAsync() without holding m_mutex. The coroutine rechecks the
    // queue under the lock after every wake.
    arc::Notify m_notify;
    std::atomic<bool> m_discardRequested{false};
    std::atomic<uint64_t> m_generation{0};
    size_t m_frameSize = 0;
    bool m_stopping = false;
};

class Recorder {
public:
    class RenderTexture;

    static Recorder& get();

    Recorder();
    ~Recorder();

    /// Requests a recording. Returns immediately; the helper is spawned and the
    /// sockets are connected on the owned lifecycle thread. Lifecycle events are
    /// posted on the main thread when the session starts, fails, or completes.
    bool start(RecorderSettings settings, std::string& error);
    /// Finalizes and publishes the video. Returns false unless Recording.
    bool stop();
    /// Ends the session and makes the helper discard all footage. Returns false
    /// once finalization has begun. Works during Starting as well as Recording.
    bool cancel();
    bool isRecording() const { return state() == RecorderState::Recording; }
    bool isBusy() const { return state() != RecorderState::Idle; }
    RecorderState state() const;

    /// True only while the recorder is inside its re-entrant FBO scene render.
    /// Lets the level visit hook pass the nested draw through without handling
    /// it again. Main thread only.
    bool isRenderingToFbo() const;

    /// Deferred start requested from the level info screen. The flag is cleared
    /// by the first hook that can resolve PlayLayer::get() (or by the level
    /// info back button). Main thread only.
    bool hasPendingRecording() const;
    void requestPendingRecording();
    void clearPendingRecording();

    /// Remaining real time to burn when force-tps is active. `CCScheduler` is a
    /// CCObject rather than a CCNode, so Geode `Fields` cannot be attached to
    /// it; the singleton scheduler's accumulator lives with the session state.
    /// Main thread only.
    double forceTpsAccumulator() const;
    void setForceTpsAccumulator(double value);

    /// Discards frames already queued but keeps recording for the next attempt.
    void discardFrames();

    /// Records that one capture tick is due on the next visit. Called by the
    /// update hook; the actual render happens in the visit hook after the
    /// simulation and before the scene would normally be drawn. Main thread
    /// only.
    void requestCapture();

    /// Handles an active level visit while recording. Consumes capture
    /// requests, renders into the capture FBO, issues the readback and its
    /// duplicate markers, and applies the preview policy (present the capture
    /// render, repeat the last render, render a preview-only frame, or draw
    /// nothing when preview is hidden). Returns false without drawing when no
    /// session or render target is available, so the caller can fall through to
    /// the normal visit. Main thread only.
    bool onLayerVisit(cocos2d::CCNode* node);

    // Immutable per-session snapshot read by the frame hooks. Return safe
    // defaults when no session exists.
    uint32_t fps() const;
    double endscreenSeconds() const;
    bool autoStopOnMusic() const;
    bool forceTps() const;

private:
    struct Session;

    arc::Future<> runLifecycleAsync(std::shared_ptr<Session> session);
    arc::Future<> runVideoWorkerAsync(std::shared_ptr<Session> session);
    arc::Future<> runAudioWorkerAsync(std::shared_ptr<Session> session);
    /// Waits for the audio task to publish its final sample count. The bound
    /// keeps a wedged audio socket from holding the session open forever.
    arc::Future<bool> waitForAudioDoneAsync(std::shared_ptr<Session> session);
    arc::Future<> finalizeAndReportAsync(std::shared_ptr<Session> session, uint32_t sentFrames);
    void finishSessionState(std::shared_ptr<Session> const& session);
    void renderCaptureFrame(Session& session, cocos2d::CCNode* node, uint32_t captureTicks);
    void renderPreviewFrame(Session& session, cocos2d::CCNode* node);
    void presentFrame();
    void teardownCapture(bool flushPending);
    bool harvestCompletedFrame(Session& session);
    void publishDuplicateFrames(Session& session, uint32_t count);
    void flushDeferredDuplicates(Session& session);
    void flushPendingFrames();
    void reportError(std::string const& error);
    void reportCompletion(bool ok, std::string message, std::string path);
    void reportStarted();
    void reportOverload(uint32_t queueFullCount, uint32_t windowTicks);
    void recordQueueOutcome(Session& session, bool queueFull);
    void logFrameStats(Session const& session, uint32_t sent) const;

    std::unique_ptr<RenderTexture> m_renderTexture;
    std::shared_ptr<Session> m_session;
    // One task per session, spawned by start(). shutdown uses TaskHolder's
    // abort; stop()/cancel() use the session flags so the task can still send
    // the FINAL/ABORT markers and finish session state before exiting.
    geode::async::TaskHolder<void> m_lifecycleTask;
    std::atomic<RecorderState> m_state{RecorderState::Idle};
    // Main-thread hook state. None of these are touched by the workers.
    bool m_renderingToFbo = false;
    bool m_pendingRecord = false;
    // Capture ticks requested by update() and consumed by visit(), plus whether
    // the FBO holds a frame that can be repeated by capture-rate preview.
    // Coalescing several ticks into one visit emits synthetic duplicates so
    // output frame count still tracks simulation/audio time during display lag.
    uint32_t m_capturePending = 0;
    uint32_t m_deferredDuplicateFrames = 0;
    bool m_fboRendered = false;
    double m_forceTpsAccumulator = 0.0;
};

} // namespace chroma_recorder

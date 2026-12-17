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

namespace vaapi_recorder {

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

struct RecordingStateChangedEvent
    : geode::Event<RecordingStateChangedEvent, bool(RecorderState oldState, RecorderState newState)> {};

struct RecorderSettings : StreamSettings {
    std::string helperPath;
    std::string ffmpegPath;
    std::string device;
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
    double endscreenSeconds = 3.4;
    bool autoStopOnMusic = false;
    bool forceTps = false;
    bool hidePreview = false;
    /// Experimental single-render capture path. When true the visit hook owns
    /// the FBO render, presents the same render to the screen, and reads that
    /// render back for video instead of rendering the scene twice.
    bool singleRender = false;
    /// Only meaningful with `singleRender`: on non-capture display frames,
    /// repeat the last FBO render instead of re-rendering the scene.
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

    /// True only while `captureFrame` is inside its FBO render. Used by the
    /// visit hooks to let shader layers flip for the capture render without
    /// affecting the on-screen preview. Main thread only.
    bool isCapturing() const;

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
    /// Captures one frame into the session and sets `isCapturing()` for the
    /// duration of the FBO render, including all early-return paths.
    void captureFrame(cocos2d::CCNode* node);

    /// Single-render path: records that one capture tick is due on the next
    /// visit. The update hook calls this instead of captureFrame(); the actual
    /// render happens in the visit hook. Main thread only.
    void requestCapture();
    /// Returns and clears the number of capture ticks requested since the
    /// previous visit.
    uint32_t consumeCaptureRequests();

    /// Single-render path: renders `node` into the capture FBO. When
    /// `captureTicks` is non-zero, also harvests the previous readback, issues
    /// one new readback, and emits duplicate markers for any additional ticks
    /// so a laggy display frame does not shorten the output video. A value of
    /// zero renders a non-capture preview frame. Present the result with
    /// presentSingleFrame(). Main thread only.
    void renderSingleFrame(cocos2d::CCNode* node, uint32_t captureTicks);
    /// Single-render path: presents the last FBO render to the screen.
    /// No-op until the first FBO render of the session. Main thread only.
    void presentSingleFrame();
    /// True once a single-render FBO render has succeeded this session.
    bool hasRenderedFrame() const;

    // Immutable per-session snapshot read by the frame hooks. Return safe
    // defaults when no session exists.
    uint32_t fps() const;
    double endscreenSeconds() const;
    bool autoStopOnMusic() const;
    bool forceTps() const;
    bool hidePreview() const;
    bool singleRender() const;
    bool previewAtCaptureRate() const;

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
    void teardownCapture(bool flushPending);
    bool harvestCompletedFrame(Session& session);
    void publishDuplicateFrames(Session& session, uint32_t count);
    void flushDeferredDuplicates(Session& session);
    void flushPendingFrames();
    void reportError(std::string const& error);
    void reportCompletion(bool ok, std::string message, std::string path);
    void reportStarted();
    void logFrameStats(Session const& session, uint32_t sent) const;

    std::unique_ptr<RenderTexture> m_renderTexture;
    std::shared_ptr<Session> m_session;
    // One task per session, spawned by start(). shutdown uses TaskHolder's
    // abort; stop()/cancel() use the session flags so the task can still send
    // the FINAL/ABORT markers and finish session state before exiting.
    geode::async::TaskHolder<void> m_lifecycleTask;
    std::atomic<RecorderState> m_state{RecorderState::Idle};
    // Main-thread hook state. None of these are touched by the workers.
    bool m_capturing = false;
    bool m_pendingRecord = false;
    // Single-render state: capture ticks requested by update() and consumed
    // by visit(), plus whether the FBO holds a frame that can be repeated.
    // Coalescing several ticks into one visit emits synthetic duplicates so
    // output frame count still tracks simulation/audio time during display lag.
    uint32_t m_capturePending = 0;
    uint32_t m_deferredDuplicateFrames = 0;
    bool m_fboRendered = false;
    double m_forceTpsAccumulator = 0.0;
    cocos2d::CCDirectorDelegate* m_oldProjectionDelegate = nullptr;
    cocos2d::CCDirectorDelegate* m_newProjectionDelegate = nullptr;
};

} // namespace vaapi_recorder

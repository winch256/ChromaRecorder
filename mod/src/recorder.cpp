#include "recorder.hpp"

#include "audio.hpp"
#include "sandbox_path.hpp"
#include "timing.hpp"

#include <Geode/cocos/include/CCProtocols.h>
#include <Geode/cocos/platform/win32/CCGL.h>
#include <Geode/loader/Log.hpp>
#include <Geode/utils/general.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <string_view>
#include <vector>

#include <arc/time/Timeout.hpp>

namespace {

void postStateChange(vaapi_recorder::RecorderState oldState,
                     vaapi_recorder::RecorderState newState) {
    if (oldState == newState) return;
    geode::queueInMainThread([oldState, newState] {
        vaapi_recorder::RecordingStateChangedEvent().send(oldState, newState);
    });
}

} // namespace

namespace vaapi_recorder {

namespace {

using Clock = std::chrono::steady_clock;

// Cap queued capture ticks so a long stall where visit() does not run cannot
// grow an unbounded backlog of duplicate frames. 1024 ticks is ~17 s at 60 fps.
constexpr uint32_t kMaxPendingCaptureTicks = 1024;

double elapsedMs(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

/// Sets a boolean for exactly the lifetime of a capture call. The visit hooks
/// read this to distinguish the offscreen FBO render from the normal on-screen
/// render; a scope guard guarantees it is cleared even on an early return.
class ScopedCaptureFlag {
public:
    explicit ScopedCaptureFlag(bool& flag) : m_flag(flag) { m_flag = true; }
    ~ScopedCaptureFlag() { m_flag = false; }

    ScopedCaptureFlag(ScopedCaptureFlag const&) = delete;
    ScopedCaptureFlag& operator=(ScopedCaptureFlag const&) = delete;

private:
    bool& m_flag;
};

/// Converts every sandbox path and verifies the files the helper needs. This
/// runs synchronously on the game thread right before a start, so missing
/// helpers or an unusable output folder become a normal notification instead of
/// a delayed spawn/IPC timeout on the background worker.
bool prepareRecorderPaths(RecorderSettings& settings, std::string& error) {
    if (!settings.pathError.empty()) {
        error = settings.pathError;
        return false;
    }

    auto convert = [&](std::string& value, std::string_view label) {
        auto result = toSandboxPath(value);
        if (result.isErr()) {
            error = std::string(label) + ": " + result.unwrapErr();
            return false;
        }
        value = result.unwrap();
        return true;
    };

    if (!convert(settings.helperPath, "Helper path")) return false;

    auto helper = requireSandboxFile(settings.helperPath, "Bundled helper");
    if (helper.isErr()) {
        // requireSandboxFile already names the path ("Bundled helper not
        // found at <path>: ..." / "... is not a regular file: ..."). The
        // bundled helper is the only copy the mod uses, so a missing or
        // invalid file is a hard error with no fallback to try.
        error = helper.unwrapErr() + "; reinstall the mod";
        return false;
    }

    if (!convert(settings.ffmpegPath, "ffmpeg path")) return false;
    auto ffmpeg = requireSandboxFile(settings.ffmpegPath, "ffmpeg");
    if (ffmpeg.isErr()) {
        error = ffmpeg.unwrapErr() + ". Set ffmpeg Path in the mod settings.";
        return false;
    }

    if (!convert(settings.device, "VAAPI device")) return false;

    if (settings.output.empty()) {
        error = "Output path is empty.";
        return false;
    }
    if (!convert(settings.output, "Output path")) return false;

    const auto slash = settings.output.find_last_of('/');
    if (slash == std::string::npos || slash == 0) {
        error = "Output path must be inside a folder: " + settings.output;
        return false;
    }
    auto directory = requireSandboxDirectory(
        settings.output.substr(0, slash), "Output directory"
    );
    if (directory.isErr()) {
        error = directory.unwrapErr();
        return false;
    }

    if (!settings.sessionLog.empty()) {
        if (!convert(settings.sessionLog, "Session log")) return false;
    }
    return true;
}

class ProjectionDelegate : public cocos2d::CCDirectorDelegate {
public:
    void updateProjection() override {
        kmGLMatrixMode(KM_GL_PROJECTION);
        kmGLLoadIdentity();

        kmMat4 orthoMatrix;
        auto size = cocos2d::CCDirector::sharedDirector()->m_obWinSizeInPoints;
        kmMat4OrthographicProjection(&orthoMatrix, 0, size.width, size.height, 0, -1024, 1024);
        kmGLMultMatrix(&orthoMatrix);

        kmGLMatrixMode(KM_GL_MODELVIEW);
        kmGLLoadIdentity();
    }
};

} // namespace

struct Recorder::Session {
    RecorderSettings settings;
    FrameQueue queue;
    AudioQueue audio;
    AsyncIpc ipc;
    AsyncAudioIpc audioIpc;
    geode::async::TaskHolder<void> audioTask;
    // Wakes the video finalizer and lifecycle teardown as soon as the audio
    // task publishes the final sample count, instead of polling audioDone.
    arc::Notify audioDoneNotify;
    std::atomic<uint32_t> captured{0};
    std::atomic<uint32_t> duplicated{0};
    std::atomic<uint32_t> dropped{0};
    // Audio has its own sample clock and IPC worker. These atomics coordinate
    // attempt resets, errors, and finalization with the video worker.
    std::atomic<uint64_t> audioSamplesSent{0};
    std::atomic<uint32_t> audioGeneration{0};
    std::atomic<uint32_t> resetGeneration{0};
    std::atomic<bool> audioDiscardRequested{false};
    std::atomic<bool> audioAbortRequested{false};
    std::atomic<bool> audioDone{false};
    // Set by the lifecycle worker on failure/cancel, and by the main thread on
    // stop/cancel. Either path makes the other side discard instead of commit.
    std::atomic<bool> abortRequested{false};
    std::atomic<bool> cancelRequested{false};
    // Set on the main thread once the DSP, FBO, and projection delegate are
    // torn down. The audio worker drains until this is true so it cannot miss
    // the final DSP block.
    std::atomic<bool> captureStopped{false};
    std::atomic<bool> cleanupDone{false};
    // PCM before the first video frame is helper startup pre-roll, not part
    // of the take. The audio worker waits for this gate, then clears the ring
    // at the producer's current head so sample 0 matches video frame 0.
    std::atomic<bool> audioGateOpen{false};
    std::vector<float> audioScratch; // audio worker-owned

    // Timing. Disabled unless the debug timing setting is on, so the
    // production path only pays a relaxed atomic load per recorded stage.
    bool timingEnabled = false;
    DurationHistogram reserve;
    DurationHistogram render;
    DurationHistogram readback;
    DurationHistogram pboCopy;
    DurationHistogram publish;
    DurationHistogram socketSend;
    DurationHistogram audioSocketSend;
    DurationHistogram frameTotal;
    DurationHistogram finalize;
    Clock::time_point startBegin;
    double startupRequestMs = -1.0;
    double startupAudioMs = -1.0;
    double startupSpawnMs = -1.0;
    double startupVideoConnectMs = -1.0;
    double startupAudioConnectMs = -1.0;
    double startupSetupMs = -1.0;
    double startupTotalMs = -1.0;
    std::atomic<double> firstFrameMs{-1.0};

    // PBO path diagnostics, main-thread only.
    uint64_t pboPolls = 0;
    uint64_t pboReady = 0;
    uint64_t pboNotReady = 0;
    uint64_t pboIssues = 0;
    uint64_t pboCopies = 0;
    uint64_t pboCopyFailures = 0;
    uint64_t pboNoFree = 0;
};

void FrameQueue::notifyWaiters() {
    // Must not be called while holding m_mutex: Arc wake paths may run
    // continuations synchronously, and waitAsync() takes the lock.
    m_notify.notifyOne();
}

void FrameQueue::reset(size_t depth, size_t frameSize) {
    depth = std::max<size_t>(1, depth);

    std::vector<std::vector<uint8_t>> slots(depth, std::vector<uint8_t>(frameSize, 0));
    std::vector<size_t> freeSlots(depth);
    for (size_t i = 0; i < depth; ++i) freeSlots[i] = i;
    std::vector<uint8_t> lastFrame(frameSize, 0);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_slots.swap(slots);
        m_free.swap(freeSlots);
        m_ready.clear();
        m_lastFrame.swap(lastFrame);
        m_hasLastFrame = false;
        m_frameSize = frameSize;
        m_stopping = false;
    }
    m_discardRequested.store(false, std::memory_order_release);
    m_generation.store(0, std::memory_order_release);
    notifyWaiters();
}

void FrameQueue::stop() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stopping = true;
    }
    notifyWaiters();
}

bool FrameQueue::reserve(size_t& slot, uint64_t& generation) {
    bool wake = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping) return false;

        generation = m_generation.load(std::memory_order_acquire);
        if (m_free.empty()) {
            m_ready.push_back({kDuplicate, true, generation});
            slot = kDuplicate;
            wake = true;
        } else {
            slot = m_free.back();
            m_free.pop_back();
        }
    }
    if (wake) notifyWaiters();
    return true;
}

void FrameQueue::publish(size_t slot, uint64_t generation) {
    if (slot == kDuplicate) return;
    bool wake = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping) {
            m_free.push_back(slot);
            return;
        }
        m_ready.push_back({slot, false, generation});
        wake = true;
    }
    if (wake) notifyWaiters();
}

void FrameQueue::publishDuplicate() {
    bool wake = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stopping) return;
        m_ready.push_back({kDuplicate, true, m_generation.load(std::memory_order_acquire)});
        wake = true;
    }
    if (wake) notifyWaiters();
}

void FrameQueue::release(size_t slot) {
    if (slot == kDuplicate) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    m_free.push_back(slot);
}

arc::Future<FrameQueue::WaitResult> FrameQueue::waitAsync(Message& out) {
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_discardRequested.load(std::memory_order_acquire)) {
                co_return WaitResult::Discard;
            }
            if (!m_ready.empty()) {
                out = m_ready.front();
                m_ready.pop_front();
                co_return WaitResult::Frame;
            }
            if (m_stopping) {
                co_return WaitResult::Stop;
            }
        }
        co_await m_notify.notified();
    }
}

bool FrameQueue::consumeDiscard() {
    return m_discardRequested.exchange(false, std::memory_order_acq_rel);
}

void FrameQueue::clearLocked() {
    while (!m_ready.empty()) {
        auto message = m_ready.front();
        m_ready.pop_front();
        if (!message.duplicate && message.slot != kDuplicate) m_free.push_back(message.slot);
    }
}

void FrameQueue::requestDiscard() {
    // Bump first so in-flight messages are recognized as stale even if the
    // worker wakes before clearLocked() finishes.
    m_generation.fetch_add(1, std::memory_order_acq_rel);
    m_discardRequested.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        clearLocked();
        m_hasLastFrame = false;
    }
    notifyWaiters();
}

uint8_t* FrameQueue::data(size_t slot) {
    if (slot == kDuplicate || slot >= m_slots.size()) return nullptr;
    return m_slots[slot].data();
}

void FrameQueue::rememberFrame(size_t slot) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (slot >= m_slots.size()) return;
    // Swapping pointers keeps the dedicated last-frame buffer at constant
    // cost and immediately frees the ring slot for the producer.
    m_lastFrame.swap(m_slots[slot]);
    m_hasLastFrame = true;
}

bool FrameQueue::hasLastFrame() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_hasLastFrame;
}

uint8_t* FrameQueue::lastFrameData() {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_hasLastFrame ? m_lastFrame.data() : nullptr;
}

class Recorder::RenderTexture {
public:
    // NV12 is the only capture format: begin() sets up the GPU RGBA->NV12
    // conversion and the PBO ring, and fails the session if either cannot
    // be created. There is no fallback path.
    RenderTexture(uint32_t width, uint32_t height)
        : m_width(width), m_height(height) {}

    bool begin(std::string& error) {
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &m_oldFBO);

        constexpr int bitsPerPixel = 32;
        auto bytesPerRow = m_width * bitsPerPixel / 8;
        if (bytesPerRow % 8 == 0) glPixelStorei(GL_UNPACK_ALIGNMENT, 8);
        else if (bytesPerRow % 4 == 0) glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        else if (bytesPerRow % 2 == 0) glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
        else glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

        glGenTextures(1, &m_texture);
        glBindTexture(GL_TEXTURE_2D, m_texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, m_width, m_height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

        glGetIntegerv(GL_RENDERBUFFER_BINDING, &m_oldRBO);
        glGenFramebuffers(1, &m_fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, m_texture, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

        glBindRenderbuffer(GL_RENDERBUFFER, m_oldRBO);
        glBindFramebuffer(GL_FRAMEBUFFER, m_oldFBO);

        // Both the NV12 conversion targets/programs and the PBO ring are
        // required. createNv12Resources() logs its specific reason and
        // propagates it through `error`; the caller fails the start.
        if (!createNv12Resources(error)) {
            if (error.empty()) error = "NV12 GPU conversion setup failed";
            return false;
        }

        if (!createPboRing()) {
            error = "PBO ring creation failed";
            return false;
        }
        return true;
    }

    void end() {
        destroyPboRing();
        destroyNv12Resources();
        if (m_texture) glDeleteTextures(1, &m_texture);
        if (m_fbo) glDeleteFramebuffers(1, &m_fbo);
        m_texture = 0;
        m_fbo = 0;
    }

    int acquirePbo() {
        for (size_t i = 0; i < kPboCount; ++i) {
            if (!m_pbo[i].pending) return static_cast<int>(i);
        }
        return -1;
    }

    bool presentReady() const {
        return m_presentProgram != 0 && m_quadVao != 0 && m_texture != 0;
    }

    /// Selects the scene orientation the NV12 conversion expects. The legacy
    /// double-render path uses the inverted capture projection and must not
    /// flip; the single-render path renders normally and flips the readback.
    void setFlipV(bool flip) { m_flipV = flip; }

    /// Renders `node` into the capture FBO and restores the previous FBO and
    /// viewport. `useCustomProjection` installs the inverted-Y projection used
    /// by the legacy double-render path; the single-render path passes false
    /// and relies on the conversion shader's v-flip instead.
    void renderToFbo(cocos2d::CCNode* node, bool useCustomProjection,
                     DurationHistogram* renderTiming = nullptr) {
        if (!node) return;

        glViewport(0, 0, m_width, m_height);
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &m_oldFBO);
        glBindFramebuffer(GL_FRAMEBUFFER, m_fbo);

        auto renderBegin = renderTiming ? Clock::now() : Clock::time_point{};
        auto director = cocos2d::CCDirector::sharedDirector();
        if (useCustomProjection) {
            director->setProjection(cocos2d::kCCDirectorProjectionCustom);
        }
        node->visit();
        if (useCustomProjection) {
            director->setProjection(cocos2d::kCCDirectorProjection2D);
        }
        if (renderTiming) renderTiming->record(Clock::now() - renderBegin);

        glBindFramebuffer(GL_FRAMEBUFFER, m_oldFBO);
        director->setViewport();
    }

    /// NV12-converts the scene texture and starts an asynchronous readback into
    /// `slot`. The fence is polled with zero timeout on a later tick so the game
    /// thread never waits for the GPU. Restores every piece of GL state it
    /// touches.
    void issuePbo(int slot, uint64_t generation,
                  DurationHistogram* readbackTiming = nullptr) {
        if (slot < 0 || slot >= static_cast<int>(kPboCount)) return;

        auto& pbo = m_pbo[static_cast<size_t>(slot)];
        GLint oldPbo = 0;
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &oldPbo);
        GLint oldFbo = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &oldFbo);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        auto readbackBegin = readbackTiming ? Clock::now() : Clock::time_point{};
        // Convert first, then issue both plane readbacks into the slot's
        // two pack buffers. The single fence below is inserted after the
        // second glReadPixels, so it covers the conversion passes too.
        runNv12Conversion();
        glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo.buffer);
        glBindFramebuffer(GL_FRAMEBUFFER, m_yFbo);
        glViewport(0, 0, m_width, m_height);
        glReadPixels(0, 0, m_width, m_height, GL_RED, GL_UNSIGNED_BYTE, nullptr);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo.uvBuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, m_uvFbo);
        glViewport(0, 0, static_cast<GLsizei>(m_width / 2), static_cast<GLsizei>(m_height / 2));
        glReadPixels(0, 0, static_cast<GLsizei>(m_width / 2), static_cast<GLsizei>(m_height / 2),
                     GL_RG, GL_UNSIGNED_BYTE, nullptr);
        pbo.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (!pbo.fence) {
            // Fence creation can fail under an out-of-memory/GL error. Finish
            // once so the mapped data is valid and the ring keeps working.
            glFinish();
        } else {
            // Submit the readback now. Wine's command stream is not guaranteed
            // to flush the pack operation before the next game tick otherwise.
            glFlush();
        }
        if (readbackTiming) readbackTiming->record(Clock::now() - readbackBegin);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, oldPbo);
        glBindFramebuffer(GL_FRAMEBUFFER, oldFbo);
        cocos2d::CCDirector::sharedDirector()->setViewport();

        pbo.pending = true;
        pbo.generation = generation;
        pbo.sequence = ++m_pboSequence;
    }

    /// Presents the last rendered scene texture to the framebuffer that is
    /// currently bound. In the visit hook that is the screen/default FBO that
    /// was bound before the capture FBO; using the live binding instead of a
    /// hard-coded 0 keeps Wine wrapper FBOs working. A passthrough fullscreen
    /// triangle maps the texture bottom-up, so the screen is upright. Saves and
    /// restores every piece of state the rest of the scene depends on.
    void present() {
        if (!presentReady()) return;

        GLint oldProgram = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &oldProgram);
        GLint oldVao = 0;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &oldVao);
        GLint oldArrayBuffer = 0;
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &oldArrayBuffer);
        GLint oldActiveTexture = 0;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &oldActiveTexture);
        glActiveTexture(GL_TEXTURE0);
        GLint oldTexture0 = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &oldTexture0);
        std::array<GLint, 4> oldViewport{};
        glGetIntegerv(GL_VIEWPORT, oldViewport.data());
        std::array<GLboolean, 4> oldColorMask{};
        glGetBooleanv(GL_COLOR_WRITEMASK, oldColorMask.data());
        GLboolean oldDepthMask = GL_TRUE;
        glGetBooleanv(GL_DEPTH_WRITEMASK, &oldDepthMask);

        const bool blendEnabled = glIsEnabled(GL_BLEND) != 0;
        const bool depthEnabled = glIsEnabled(GL_DEPTH_TEST) != 0;
        const bool stencilEnabled = glIsEnabled(GL_STENCIL_TEST) != 0;
        const bool scissorEnabled = glIsEnabled(GL_SCISSOR_TEST) != 0;
        const bool ditherEnabled = glIsEnabled(GL_DITHER) != 0;
        const bool cullEnabled = glIsEnabled(GL_CULL_FACE) != 0;
        GLint oldCullMode = GL_BACK;
        glGetIntegerv(GL_CULL_FACE_MODE, &oldCullMode);
        GLint oldBlendSrcRGB = GL_ONE;
        GLint oldBlendDstRGB = GL_ZERO;
        GLint oldBlendSrcAlpha = GL_ONE;
        GLint oldBlendDstAlpha = GL_ZERO;
        GLint oldBlendEquationRGB = GL_FUNC_ADD;
        GLint oldBlendEquationAlpha = GL_FUNC_ADD;
        if (blendEnabled) {
            glGetIntegerv(GL_BLEND_SRC_RGB, &oldBlendSrcRGB);
            glGetIntegerv(GL_BLEND_DST_RGB, &oldBlendDstRGB);
            glGetIntegerv(GL_BLEND_SRC_ALPHA, &oldBlendSrcAlpha);
            glGetIntegerv(GL_BLEND_DST_ALPHA, &oldBlendDstAlpha);
            glGetIntegerv(GL_BLEND_EQUATION_RGB, &oldBlendEquationRGB);
            glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &oldBlendEquationAlpha);
        }

        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DITHER);
        glDisable(GL_CULL_FACE);
        glDepthMask(GL_FALSE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

        glBindTexture(GL_TEXTURE_2D, m_texture);
        glUseProgram(m_presentProgram);
        if (m_presentSceneLocation >= 0) glUniform1i(m_presentSceneLocation, 0);
        glBindVertexArray(m_quadVao);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        glBindVertexArray(oldVao);
        glBindBuffer(GL_ARRAY_BUFFER, oldArrayBuffer);
        glUseProgram(oldProgram);
        glBindTexture(GL_TEXTURE_2D, oldTexture0);
        glActiveTexture(oldActiveTexture);
        glViewport(oldViewport[0], oldViewport[1], oldViewport[2], oldViewport[3]);
        glColorMask(oldColorMask[0], oldColorMask[1], oldColorMask[2], oldColorMask[3]);
        glDepthMask(oldDepthMask);
        glCullFace(oldCullMode);
        if (blendEnabled) {
            glEnable(GL_BLEND);
            glBlendFuncSeparate(oldBlendSrcRGB, oldBlendDstRGB,
                                oldBlendSrcAlpha, oldBlendDstAlpha);
            glBlendEquationSeparate(oldBlendEquationRGB, oldBlendEquationAlpha);
        }
        if (depthEnabled) glEnable(GL_DEPTH_TEST);
        if (stencilEnabled) glEnable(GL_STENCIL_TEST);
        if (scissorEnabled) glEnable(GL_SCISSOR_TEST);
        if (ditherEnabled) glEnable(GL_DITHER);
        if (cullEnabled) glEnable(GL_CULL_FACE);
    }

    /// Returns the index of the oldest completed frame for `generation`, or -1.
    /// `maxWait` is normally zero, which polls without blocking. Stale frames
    /// from a discarded attempt are recycled as soon as their fence completes.
    int pollPbo(uint64_t generation, std::chrono::nanoseconds maxWait) {
        const auto deadline = Clock::now() + maxWait;
        for (;;) {
            int oldest = -1;
            uint64_t oldestSequence = 0;
            for (size_t i = 0; i < kPboCount; ++i) {
                if (!m_pbo[i].pending) continue;
                if (oldest < 0 || m_pbo[i].sequence < oldestSequence) {
                    oldest = static_cast<int>(i);
                    oldestSequence = m_pbo[i].sequence;
                }
            }
            if (oldest < 0) return -1;

            auto& pbo = m_pbo[static_cast<size_t>(oldest)];
            GLenum status = GL_ALREADY_SIGNALED;
            if (pbo.fence) {
                auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    deadline - Clock::now()).count();
                if (maxWait.count() <= 0 || remaining < 0) remaining = 0;
                // Flush the command stream even when polling with a zero
                // timeout. Under Wine the fence is not guaranteed to have been
                // submitted by the time the next game tick polls it otherwise.
                const GLbitfield flags = GL_SYNC_FLUSH_COMMANDS_BIT;
                status = glClientWaitSync(pbo.fence, flags,
                                          static_cast<GLuint64>(remaining));
            }
            if (status == GL_TIMEOUT_EXPIRED) return -1;
            if (status == GL_WAIT_FAILED) {
                recyclePbo(pbo);
                return -1;
            }

            if (pbo.generation != generation) {
                recyclePbo(pbo);
                continue;
            }
            return oldest;
        }
    }

    /// Copies a completed PBO into the queue slot and recycles it.
    /// glGetBufferSubData is used instead of map+memcpy: on Mesa/Wine it copies
    /// straight out of the pack buffer and measured materially faster in the
    /// 1080p playtest (p50 copy ~0.7 ms instead of ~1.0 ms).
    bool copyPbo(int slot, uint8_t* buffer, size_t bufferSize,
                 DurationHistogram* copyTiming = nullptr) {
        if (slot < 0 || slot >= static_cast<int>(kPboCount)) return false;
        auto& pbo = m_pbo[static_cast<size_t>(slot)];
        if (!pbo.pending) return false;

        const size_t bytes = frameBytes();
        bool ok = false;
        if (buffer && bufferSize >= bytes) {
            GLint oldPbo = 0;
            glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &oldPbo);
            auto copyBegin = copyTiming ? Clock::now() : Clock::time_point{};
            GLenum error = GL_NO_ERROR;
            // Two sub-data copies (Y, then UV) timed together into pboCopy,
            // matching the NV12 plane layout in the queue slot.
            const size_t yBytes = static_cast<size_t>(m_width) * m_height;
            glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo.buffer);
            glGetBufferSubData(GL_PIXEL_PACK_BUFFER, 0,
                               static_cast<GLsizeiptr>(yBytes), buffer);
            error = glGetError();
            glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo.uvBuffer);
            glGetBufferSubData(GL_PIXEL_PACK_BUFFER, 0,
                               static_cast<GLsizeiptr>(bytes - yBytes), buffer + yBytes);
            if (error == GL_NO_ERROR) error = glGetError();
            ok = error == GL_NO_ERROR;
            if (!ok && m_copyFailureLogs < 3) {
                geode::log::warn("PBO copy failed (GL error {:#x})",
                                 static_cast<unsigned>(error));
                ++m_copyFailureLogs;
            }
            if (copyTiming) copyTiming->record(Clock::now() - copyBegin);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, oldPbo);
        }
        recyclePbo(pbo);
        return ok;
    }

    void dropPbo(int slot) {
        if (slot < 0 || slot >= static_cast<int>(kPboCount)) return;
        recyclePbo(m_pbo[static_cast<size_t>(slot)]);
    }

private:
    // Five in-flight readbacks hide multi-tick GPU latency at 4K (~62 MB
    // VRAM there); poll/copy still harvest only the oldest ready frame.
    static constexpr size_t kPboCount = 5;

    struct PboSlot {
        // NV12 splits the slot: `buffer` holds Y, `uvBuffer` holds the
        // interleaved UV plane.
        GLuint buffer = 0;
        GLuint uvBuffer = 0;
        GLsync fence = nullptr;
        uint64_t generation = 0;
        uint64_t sequence = 0;
        bool pending = false;
    };

    size_t frameBytes() const {
        // Single source of truth for the frame byte size: the shared
        // protocol derivation for the NV12 pixel format.
        return protocol::frameBytes(m_width, m_height);
    }

    bool createPboRing() {
        // Clear stale errors so setup only reports failures caused here.
        while (glGetError() != GL_NO_ERROR) {}
        auto version = reinterpret_cast<char const*>(glGetString(GL_VERSION));
        auto renderer = reinterpret_cast<char const*>(glGetString(GL_RENDERER));
        geode::log::debug("PBO setup: GL_VERSION={} GL_RENDERER={} pboExtension={} pboCount={}",
                         version ? version : "?",
                         renderer ? renderer : "?",
                         static_cast<bool>(GLEW_ARB_pixel_buffer_object ||
                                           GLEW_EXT_pixel_buffer_object),
                         m_pbo.size());
        GLint oldPbo = 0;
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &oldPbo);
        for (auto& pbo : m_pbo) {
            glGenBuffers(1, &pbo.buffer);
            if (!pbo.buffer) {
                glBindBuffer(GL_PIXEL_PACK_BUFFER, oldPbo);
                destroyPboRing();
                return false;
            }
            glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo.buffer);
            const size_t yBytes = static_cast<size_t>(m_width) * m_height;
            glBufferData(GL_PIXEL_PACK_BUFFER,
                         static_cast<GLsizeiptr>(yBytes), nullptr, GL_STREAM_READ);
            glGenBuffers(1, &pbo.uvBuffer);
            if (!pbo.uvBuffer) {
                glBindBuffer(GL_PIXEL_PACK_BUFFER, oldPbo);
                destroyPboRing();
                return false;
            }
            glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo.uvBuffer);
            glBufferData(GL_PIXEL_PACK_BUFFER,
                         static_cast<GLsizeiptr>(yBytes / 2), nullptr, GL_STREAM_READ);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, oldPbo);
        if (glGetError() != GL_NO_ERROR) {
            destroyPboRing();
            return false;
        }
        return true;
    }

    void destroyPboRing() {
        for (auto& pbo : m_pbo) {
            if (pbo.fence) glDeleteSync(pbo.fence);
            if (pbo.buffer) glDeleteBuffers(1, &pbo.buffer);
            if (pbo.uvBuffer) glDeleteBuffers(1, &pbo.uvBuffer);
            pbo = {};
        }
    }

    void recyclePbo(PboSlot& pbo) {
        // Keep the GL buffer handle; only clear the per-capture state so the
        // slot can be reused. destroyPboRing() is the one that deletes buffers.
        if (pbo.fence) glDeleteSync(pbo.fence);
        pbo.fence = nullptr;
        pbo.generation = 0;
        pbo.sequence = 0;
        pbo.pending = false;
    }

    // --- NV12 GPU conversion ---
    //
    // Two fullscreen-triangle passes sample the finished scene texture into
    // separate FBOs: Y at full resolution and UV at half resolution from the
    // averaged 2x2 block ahead of it. Both use BT.601 limited-range
    // coefficients (Y 16..235, chroma 16..240), matching the swscale
    // RGBA->NV12 conversion the helper used to perform (Plan section 3.1).
    // The natural quad mapping (uv = position*0.5+0.5) keeps plane row 0
    // equal to a full-frame readback row 0, because scene-texture v=0 is
    // framebuffer y=0; the inverted capture projection therefore makes the
    // NV12 planes come out upright. Orientation and color were verified
    // empirically in Step 2.5 (60.37 dB plane PSNR vs swscale).
    bool createNv12Resources(std::string& error) {
        if (m_width % 2 != 0 || m_height % 2 != 0) {
            error = "odd dimensions " + std::to_string(m_width) + "x" +
                    std::to_string(m_height);
            geode::log::warn("NV12 GPU conversion setup failed ({})", error);
            return false;
        }
        // Clear stale errors so setup only reports failures caused here.
        while (glGetError() != GL_NO_ERROR) {}

        GLint oldFbo = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &oldFbo);
        GLint oldVao = 0;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &oldVao);
        GLint oldArrayBuffer = 0;
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &oldArrayBuffer);
        GLint oldProgram = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &oldProgram);
        GLint oldActiveTexture = 0;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &oldActiveTexture);
        glActiveTexture(GL_TEXTURE0);
        GLint oldTexture0 = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &oldTexture0);

        auto restoreState = [&] {
            glBindFramebuffer(GL_FRAMEBUFFER, oldFbo);
            glBindVertexArray(oldVao);
            glBindBuffer(GL_ARRAY_BUFFER, oldArrayBuffer);
            glUseProgram(oldProgram);
            glBindTexture(GL_TEXTURE_2D, oldTexture0);
            glActiveTexture(oldActiveTexture);
        };

        GLuint vertexShader = 0;
        GLuint yFragmentShader = 0;
        GLuint uvFragmentShader = 0;
        GLuint presentFragmentShader = 0;
        std::string failure;
        auto fail = [&](std::string const& reason) {
            if (vertexShader) glDeleteShader(vertexShader);
            if (yFragmentShader) glDeleteShader(yFragmentShader);
            if (uvFragmentShader) glDeleteShader(uvFragmentShader);
            if (presentFragmentShader) glDeleteShader(presentFragmentShader);
            destroyNv12Resources();
            restoreState();
            error = reason;
            geode::log::warn("NV12 GPU conversion setup failed ({})", reason);
            return false;
        };

        auto makeTarget = [&](GLuint& texture, GLuint& fbo, uint32_t w, uint32_t h,
                              GLint internalFormat, GLenum format, const char* label) {
            glGenTextures(1, &texture);
            if (!texture) {
                failure = std::string(label) + " texture creation failed";
                return false;
            }
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glTexImage2D(GL_TEXTURE_2D, 0, internalFormat,
                         static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0,
                         format, GL_UNSIGNED_BYTE, nullptr);
            glGenFramebuffers(1, &fbo);
            if (!fbo) {
                failure = std::string(label) + " framebuffer creation failed";
                return false;
            }
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                   GL_TEXTURE_2D, texture, 0);
            if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
                failure = std::string(label) + " framebuffer incomplete";
                return false;
            }
            return true;
        };

        if (!makeTarget(m_yTexture, m_yFbo, m_width, m_height, GL_R8, GL_RED, "Y")) {
            return fail(failure);
        }
        if (!makeTarget(m_uvTexture, m_uvFbo, m_width / 2, m_height / 2, GL_RG8, GL_RG, "UV")) {
            return fail(failure);
        }

        static constexpr const char* kVertexShader = R"(
#version 120
attribute vec2 a_position;
varying vec2 v_uv;
void main() {
    v_uv = a_position * 0.5 + 0.5;
    gl_Position = vec4(a_position, 0.0, 1.0);
}
)";
        // BT.601 limited: Y = 16/255 + 0.25679R + 0.50413G + 0.09790B.
        // u_flipV is 1 on the single-render path: the scene is rendered with
        // the normal projection, so glReadPixels' bottom-up rows need a
        // vertical flip to put the scene top in video row 0. The legacy path
        // renders with the inverted capture projection and leaves it at 0.
        static constexpr const char* kYFragmentShader = R"(
#version 120
varying vec2 v_uv;
uniform sampler2D u_scene;
uniform float u_flipV;
void main() {
    vec2 uv = vec2(v_uv.x, mix(v_uv.y, 1.0 - v_uv.y, u_flipV));
    vec3 rgb = texture2D(u_scene, uv).rgb;
    float y = 0.0627451 + 0.25679 * rgb.r + 0.50413 * rgb.g + 0.09790 * rgb.b;
    gl_FragColor = vec4(y, y, y, 1.0);
}
)";
        // Average the 2x2 source block (texel centers are half a texel from
        // this UV texel's center), then BT.601 limited chroma:
        // Cb = 128/255 - 0.14822R - 0.29099G + 0.43921B,
        // Cr = 128/255 + 0.43921R - 0.36779G - 0.07137B.
        // Cb goes to R and Cr to G so GL_RG readback yields NV12's
        // interleaved Cb,Cr byte pairs directly. The 2x2 offsets are
        // symmetric, so they stay correct after the v-flip.
        static constexpr const char* kUvFragmentShader = R"(
#version 120
varying vec2 v_uv;
uniform vec2 u_texelSize;
uniform sampler2D u_scene;
uniform float u_flipV;
void main() {
    vec2 uv = vec2(v_uv.x, mix(v_uv.y, 1.0 - v_uv.y, u_flipV));
    vec2 halfTexel = u_texelSize * 0.5;
    vec3 c0 = texture2D(u_scene, uv + vec2(-halfTexel.x, -halfTexel.y)).rgb;
    vec3 c1 = texture2D(u_scene, uv + vec2( halfTexel.x, -halfTexel.y)).rgb;
    vec3 c2 = texture2D(u_scene, uv + vec2(-halfTexel.x,  halfTexel.y)).rgb;
    vec3 c3 = texture2D(u_scene, uv + vec2( halfTexel.x,  halfTexel.y)).rgb;
    vec3 rgb = (c0 + c1 + c2 + c3) * 0.25;
    float cb = 0.5019608 - 0.14822 * rgb.r - 0.29099 * rgb.g + 0.43921 * rgb.b;
    float cr = 0.5019608 + 0.43921 * rgb.r - 0.36779 * rgb.g - 0.07137 * rgb.b;
    gl_FragColor = vec4(cb, cr, 0.0, 1.0);
}
)";
        // Single-render present pass: a passthrough of the scene texture. The
        // natural quad mapping (v=0 at the screen bottom) shows the FBO upright
        // because the scene was rendered with the normal projection.
        static constexpr const char* kPresentFragmentShader = R"(
#version 120
varying vec2 v_uv;
uniform sampler2D u_scene;
void main() {
    vec3 rgb = texture2D(u_scene, v_uv).rgb;
    gl_FragColor = vec4(rgb, 1.0);
}
)";

        auto shaderLog = [](GLuint shader) {
            GLint length = 0;
            glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &length);
            if (length <= 1) return std::string{};
            std::vector<char> buffer(static_cast<size_t>(length));
            glGetShaderInfoLog(shader, length, nullptr, buffer.data());
            return std::string(buffer.data());
        };
        auto programLog = [](GLuint program) {
            GLint length = 0;
            glGetProgramiv(program, GL_INFO_LOG_LENGTH, &length);
            if (length <= 1) return std::string{};
            std::vector<char> buffer(static_cast<size_t>(length));
            glGetProgramInfoLog(program, length, nullptr, buffer.data());
            return std::string(buffer.data());
        };
        auto compileShader = [&](GLenum type, const char* source, GLuint& shader,
                                 const char* label) {
            shader = glCreateShader(type);
            if (!shader) {
                failure = std::string(label) + " shader creation failed";
                return false;
            }
            glShaderSource(shader, 1, &source, nullptr);
            glCompileShader(shader);
            GLint compiled = GL_FALSE;
            glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
            if (compiled == GL_FALSE) {
                failure = std::string(label) + " shader compile failed: " + shaderLog(shader);
                return false;
            }
            return true;
        };
        auto linkProgram = [&](GLuint vertex, GLuint fragment, GLuint& program,
                               const char* label) {
            program = glCreateProgram();
            if (!program) {
                failure = std::string(label) + " program creation failed";
                return false;
            }
            glAttachShader(program, vertex);
            glAttachShader(program, fragment);
            glBindAttribLocation(program, 0, "a_position");
            glLinkProgram(program);
            GLint linked = GL_FALSE;
            glGetProgramiv(program, GL_LINK_STATUS, &linked);
            if (linked == GL_FALSE) {
                failure = std::string(label) + " program link failed: " + programLog(program);
                return false;
            }
            return true;
        };

        if (!compileShader(GL_VERTEX_SHADER, kVertexShader, vertexShader, "vertex")) {
            return fail(failure);
        }
        if (!compileShader(GL_FRAGMENT_SHADER, kYFragmentShader, yFragmentShader, "Y")) {
            return fail(failure);
        }
        if (!linkProgram(vertexShader, yFragmentShader, m_yProgram, "Y")) {
            return fail(failure);
        }
        glDeleteShader(yFragmentShader);
        yFragmentShader = 0;
        if (!compileShader(GL_FRAGMENT_SHADER, kUvFragmentShader, uvFragmentShader, "UV")) {
            return fail(failure);
        }
        if (!linkProgram(vertexShader, uvFragmentShader, m_uvProgram, "UV")) {
            return fail(failure);
        }

        // Present is only used by the single-render path. A failure here must
        // not fail the session: leave m_presentProgram at zero so start() can
        // fall back to the legacy double-render path.
        if (compileShader(GL_FRAGMENT_SHADER, kPresentFragmentShader, presentFragmentShader,
                          "present")) {
            if (linkProgram(vertexShader, presentFragmentShader, m_presentProgram, "present")) {
                glUseProgram(m_presentProgram);
                m_presentSceneLocation = glGetUniformLocation(m_presentProgram, "u_scene");
                if (m_presentSceneLocation >= 0) glUniform1i(m_presentSceneLocation, 0);
            } else {
                geode::log::warn(
                    "Single-render present setup failed ({}); using the double-render path",
                    failure);
                if (m_presentProgram) {
                    glDeleteProgram(m_presentProgram);
                    m_presentProgram = 0;
                }
                m_presentSceneLocation = -1;
                failure.clear();
            }
            glDeleteShader(presentFragmentShader);
            presentFragmentShader = 0;
        } else {
            if (presentFragmentShader) {
                glDeleteShader(presentFragmentShader);
                presentFragmentShader = 0;
            }
            geode::log::warn(
                "Single-render present shader failed ({}); using the double-render path",
                failure);
            failure.clear();
        }

        glDeleteShader(vertexShader);
        vertexShader = 0;
        glDeleteShader(uvFragmentShader);
        uvFragmentShader = 0;

        glGenVertexArrays(1, &m_quadVao);
        if (!m_quadVao) return fail("fullscreen-triangle VAO creation failed");
        glBindVertexArray(m_quadVao);
        glGenBuffers(1, &m_quadVbo);
        if (!m_quadVbo) return fail("fullscreen-triangle VBO creation failed");
        constexpr GLfloat kTriangle[] = {-1.f, -1.f, 3.f, -1.f, -1.f, 3.f};
        glBindBuffer(GL_ARRAY_BUFFER, m_quadVbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(kTriangle), kTriangle, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        glBindVertexArray(0);
        glBindBuffer(GL_ARRAY_BUFFER, 0);

        glUseProgram(m_yProgram);
        m_ySceneLocation = glGetUniformLocation(m_yProgram, "u_scene");
        if (m_ySceneLocation >= 0) glUniform1i(m_ySceneLocation, 0);
        m_yFlipVLocation = glGetUniformLocation(m_yProgram, "u_flipV");
        if (m_yFlipVLocation >= 0) glUniform1f(m_yFlipVLocation, 0.f);
        glUseProgram(m_uvProgram);
        m_uvSceneLocation = glGetUniformLocation(m_uvProgram, "u_scene");
        if (m_uvSceneLocation >= 0) glUniform1i(m_uvSceneLocation, 0);
        m_uvTexelSizeLocation = glGetUniformLocation(m_uvProgram, "u_texelSize");
        if (m_uvTexelSizeLocation >= 0) {
            glUniform2f(m_uvTexelSizeLocation,
                        1.f / static_cast<float>(m_width),
                        1.f / static_cast<float>(m_height));
        }
        m_uvFlipVLocation = glGetUniformLocation(m_uvProgram, "u_flipV");
        if (m_uvFlipVLocation >= 0) glUniform1f(m_uvFlipVLocation, 0.f);

        GLenum glError = glGetError();
        if (glError != GL_NO_ERROR) {
            return fail("GL error " + std::to_string(glError) + " during setup");
        }

        restoreState();
        geode::log::debug(
            "NV12 GPU conversion ready: Y {}x{}, UV {}x{} (GL_R8/GL_RG8)",
            m_width, m_height, m_width / 2, m_height / 2);
        return true;
    }

    void destroyNv12Resources() {
        if (m_yProgram) glDeleteProgram(m_yProgram);
        if (m_uvProgram) glDeleteProgram(m_uvProgram);
        if (m_presentProgram) glDeleteProgram(m_presentProgram);
        if (m_quadVao) glDeleteVertexArrays(1, &m_quadVao);
        if (m_quadVbo) glDeleteBuffers(1, &m_quadVbo);
        if (m_yTexture) glDeleteTextures(1, &m_yTexture);
        if (m_uvTexture) glDeleteTextures(1, &m_uvTexture);
        if (m_yFbo) glDeleteFramebuffers(1, &m_yFbo);
        if (m_uvFbo) glDeleteFramebuffers(1, &m_uvFbo);
        m_yProgram = 0;
        m_uvProgram = 0;
        m_presentProgram = 0;
        m_quadVao = 0;
        m_quadVbo = 0;
        m_yTexture = 0;
        m_uvTexture = 0;
        m_yFbo = 0;
        m_uvFbo = 0;
        m_ySceneLocation = -1;
        m_uvSceneLocation = -1;
        m_uvTexelSizeLocation = -1;
        m_yFlipVLocation = -1;
        m_uvFlipVLocation = -1;
        m_presentSceneLocation = -1;
    }

    /// Runs both conversion passes over the scene texture. Entered with the
    /// scene FBO bound (just rendered); restores every piece of GL state it
    /// touches, including the scene FBO binding. Per-frame cost is one
    /// fullscreen triangle per plane; blend/depth/cull are disabled so the
    /// passes write exact texel values.
    void runNv12Conversion() {
        if (!m_yProgram || !m_uvProgram || !m_quadVao || !m_texture) return;

        GLint oldProgram = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &oldProgram);
        GLint oldVao = 0;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &oldVao);
        GLint oldFbo = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &oldFbo);
        std::array<GLint, 4> oldViewport{};
        glGetIntegerv(GL_VIEWPORT, oldViewport.data());
        GLint oldActiveTexture = 0;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &oldActiveTexture);
        glActiveTexture(GL_TEXTURE0);
        GLint oldTexture0 = 0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &oldTexture0);
        glBindTexture(GL_TEXTURE_2D, m_texture);

        const bool blendEnabled = glIsEnabled(GL_BLEND) != 0;
        const bool depthEnabled = glIsEnabled(GL_DEPTH_TEST) != 0;
        const bool stencilEnabled = glIsEnabled(GL_STENCIL_TEST) != 0;
        const bool scissorEnabled = glIsEnabled(GL_SCISSOR_TEST) != 0;
        const bool ditherEnabled = glIsEnabled(GL_DITHER) != 0;
        const bool cullEnabled = glIsEnabled(GL_CULL_FACE) != 0;
        GLint oldCullMode = GL_BACK;
        glGetIntegerv(GL_CULL_FACE_MODE, &oldCullMode);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DITHER);
        glDisable(GL_CULL_FACE);

        glBindVertexArray(m_quadVao);

        glBindFramebuffer(GL_FRAMEBUFFER, m_yFbo);
        glViewport(0, 0, m_width, m_height);
        glUseProgram(m_yProgram);
        if (m_ySceneLocation >= 0) glUniform1i(m_ySceneLocation, 0);
        if (m_yFlipVLocation >= 0) glUniform1f(m_yFlipVLocation, m_flipV ? 1.f : 0.f);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        glBindFramebuffer(GL_FRAMEBUFFER, m_uvFbo);
        glViewport(0, 0, static_cast<GLsizei>(m_width / 2), static_cast<GLsizei>(m_height / 2));
        glUseProgram(m_uvProgram);
        if (m_uvSceneLocation >= 0) glUniform1i(m_uvSceneLocation, 0);
        if (m_uvTexelSizeLocation >= 0) {
            glUniform2f(m_uvTexelSizeLocation,
                        1.f / static_cast<float>(m_width),
                        1.f / static_cast<float>(m_height));
        }
        if (m_uvFlipVLocation >= 0) glUniform1f(m_uvFlipVLocation, m_flipV ? 1.f : 0.f);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        glUseProgram(oldProgram);
        glBindVertexArray(oldVao);
        glBindFramebuffer(GL_FRAMEBUFFER, oldFbo);
        glViewport(oldViewport[0], oldViewport[1], oldViewport[2], oldViewport[3]);
        glBindTexture(GL_TEXTURE_2D, oldTexture0);
        glActiveTexture(oldActiveTexture);
        glCullFace(oldCullMode);
        if (blendEnabled) glEnable(GL_BLEND);
        if (depthEnabled) glEnable(GL_DEPTH_TEST);
        if (stencilEnabled) glEnable(GL_STENCIL_TEST);
        if (scissorEnabled) glEnable(GL_SCISSOR_TEST);
        if (ditherEnabled) glEnable(GL_DITHER);
        if (cullEnabled) glEnable(GL_CULL_FACE);
    }

    uint32_t m_width;
    uint32_t m_height;
    // NV12 conversion targets/programs; all zero unless the setup in
    // createNv12Resources() succeeded.
    GLuint m_yTexture = 0;
    GLuint m_yFbo = 0;
    GLuint m_uvTexture = 0;
    GLuint m_uvFbo = 0;
    GLuint m_yProgram = 0;
    GLuint m_uvProgram = 0;
    GLuint m_presentProgram = 0;
    GLuint m_quadVao = 0;
    GLuint m_quadVbo = 0;
    GLint m_ySceneLocation = -1;
    GLint m_uvSceneLocation = -1;
    GLint m_uvTexelSizeLocation = -1;
    GLint m_yFlipVLocation = -1;
    GLint m_uvFlipVLocation = -1;
    GLint m_presentSceneLocation = -1;
    // Single-render conversion flip. False for the legacy inverted-projection
    // path; true when the scene is rendered with the normal projection.
    bool m_flipV = false;
    GLuint m_fbo = 0;
    GLuint m_texture = 0;
    GLint m_oldFBO = 0;
    GLint m_oldRBO = 0;
    std::array<PboSlot, kPboCount> m_pbo{};
    uint64_t m_pboSequence = 0;
    int m_copyFailureLogs = 0;
};

Recorder::Recorder() = default;

Recorder::~Recorder() {
    if (auto session = m_session) {
        session->cancelRequested.store(true, std::memory_order_release);
        session->abortRequested.store(true, std::memory_order_release);
        session->audioAbortRequested.store(true, std::memory_order_release);
        session->queue.stop();
        // The audio task holds its own Session reference, so cancel it directly
        // rather than waiting for the Session to be destroyed.
        session->audioTask.cancel();
        session->audioDoneNotify.notifyOne();
    }
    // Destruction is the only hard-abort path. The TaskHolder cancels the
    // in-flight coroutine; stop()/cancel() deliberately use the session flags
    // so the task can still send FINAL/ABORT and run finishSessionState.
    m_lifecycleTask.cancel();
}

RecorderState Recorder::state() const {
    return m_state.load(std::memory_order_acquire);
}

uint32_t Recorder::fps() const {
    auto session = m_session;
    return session ? session->settings.fps : 60;
}

double Recorder::endscreenSeconds() const {
    auto session = m_session;
    return session ? session->settings.endscreenSeconds : 3.4;
}

bool Recorder::autoStopOnMusic() const {
    auto session = m_session;
    return session ? session->settings.autoStopOnMusic : false;
}

bool Recorder::forceTps() const {
    auto session = m_session;
    return session ? session->settings.forceTps : false;
}

bool Recorder::hidePreview() const {
    auto session = m_session;
    return session ? session->settings.hidePreview : false;
}

bool Recorder::singleRender() const {
    auto session = m_session;
    return session ? session->settings.singleRender : false;
}

bool Recorder::previewAtCaptureRate() const {
    auto session = m_session;
    return session ? session->settings.previewAtCaptureRate : false;
}

bool Recorder::isCapturing() const {
    return m_capturing;
}

void Recorder::requestCapture() {
    if (!isRecording()) return;
    if (m_capturePending < kMaxPendingCaptureTicks) ++m_capturePending;
}

uint32_t Recorder::consumeCaptureRequests() {
    const uint32_t pending = m_capturePending;
    m_capturePending = 0;
    return pending;
}

bool Recorder::hasRenderedFrame() const {
    return m_fboRendered;
}

bool Recorder::hasPendingRecording() const {
    return m_pendingRecord;
}

void Recorder::requestPendingRecording() {
    m_pendingRecord = true;
}

void Recorder::clearPendingRecording() {
    m_pendingRecord = false;
}

double Recorder::forceTpsAccumulator() const {
    return m_forceTpsAccumulator;
}

void Recorder::setForceTpsAccumulator(double value) {
    m_forceTpsAccumulator = value;
}

Recorder& Recorder::get() {
    static Recorder instance;
    return instance;
}

void Recorder::reportError(std::string const& error) {
    geode::log::error("Recorder error: {}", error);
    geode::queueInMainThread([error] {
        RecordingFailedEvent().send(error);
    });
}

void Recorder::reportCompletion(bool ok, std::string message, std::string path) {
    geode::log::info("Recording finalized: ok={} path={} message={}", ok, path, message);
    geode::queueInMainThread([ok, message = std::move(message), path = std::move(path)]() mutable {
        RecordingStoppedEvent().send(ok, std::move(message), std::move(path));
    });
}

void Recorder::reportStarted() {
    // Only announce a session that is still recording when the event is
    // observed. The user may have stopped or cancelled while the start worker
    // was handing off.
    geode::queueInMainThread([this] {
        if (m_state.load(std::memory_order_acquire) == RecorderState::Recording) {
            RecordingStartedEvent().send();
        }
    });
}

void Recorder::logFrameStats(Session const& session, uint32_t sent) const {
    geode::log::debug(
        "Frame handoff: sent {} (captured {}, duplicated {}, dropped {}); "
        "audio: {} Hz/{} ch, sent {} samples, produced {}, consumed {}, "
        "ring peak {}, dropped {}",
        sent,
        session.captured.load(std::memory_order_relaxed),
        session.duplicated.load(std::memory_order_relaxed),
        session.dropped.load(std::memory_order_relaxed),
        session.settings.audioSampleRate,
        session.settings.audioChannels,
        session.audioSamplesSent.load(std::memory_order_relaxed),
        session.audio.producedFrames(),
        session.audio.consumedFrames(),
        session.audio.peakPendingFrames(),
        session.audio.droppedFrames());

    geode::log::info(
        "PBO readback: polls {}, ready {}, not-ready {}, issues {}, copies {}, "
        "copy failures {}, no free buffer {}",
        session.pboPolls, session.pboReady, session.pboNotReady, session.pboIssues,
        session.pboCopies, session.pboCopyFailures, session.pboNoFree);

    if (!session.timingEnabled) return;

    auto frame = session.frameTotal.summary();
    auto reserve = session.reserve.summary();
    auto render = session.render.summary();
    auto readback = session.readback.summary();
    auto pboCopy = session.pboCopy.summary();
    auto publish = session.publish.summary();
    auto send = session.socketSend.summary();
    auto audioSend = session.audioSocketSend.summary();
    auto finalize = session.finalize.summary();

    geode::log::info(
        "Timing ms: frame p50/p95/p99 {:.3f}/{:.3f}/{:.3f} (max {:.3f}, n={}); "
        "other stages p50/p95: "
        "reserve {:.3f}/{:.3f}, render {:.3f}/{:.3f}, "
        "readback {:.3f}/{:.3f}, pbo copy {:.3f}/{:.3f}, publish {:.3f}/{:.3f}, "
        "video send {:.3f}/{:.3f}, audio send {:.3f}/{:.3f}",
        frame.p50Ms, frame.p95Ms, frame.p99Ms, frame.maxMs, frame.count,
        reserve.p50Ms, reserve.p95Ms, render.p50Ms, render.p95Ms,
        readback.p50Ms, readback.p95Ms, pboCopy.p50Ms, pboCopy.p95Ms,
        publish.p50Ms, publish.p95Ms,
        send.p50Ms, send.p95Ms, audioSend.p50Ms, audioSend.p95Ms);
    geode::log::info(
        "Timing startup: request {:.2f} ms, total {:.2f} ms (audio {:.2f}, spawn {:.2f}, "
        "video connect {:.2f}, audio connect {:.2f}, setup {:.2f}); "
        "first frame {:.2f} ms; finalize {:.2f} ms (n={})",
        session.startupRequestMs, session.startupTotalMs, session.startupAudioMs,
        session.startupSpawnMs, session.startupVideoConnectMs,
        session.startupAudioConnectMs, session.startupSetupMs,
        session.firstFrameMs.load(std::memory_order_relaxed),
        finalize.count ? finalize.p50Ms : -1.0, finalize.count);
}

arc::Future<bool> Recorder::waitForAudioDoneAsync(std::shared_ptr<Session> session) {
    // Use one overall deadline, so a spurious or early wake cannot extend the
    // bound. The notify is only a wake-up; audioDone is the source of truth.
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (!session->audioDone.load(std::memory_order_acquire)) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - Clock::now());
        if (remaining.count() <= 0) co_return false;
        auto result = co_await arc::timeout(
            asp::time::Duration::fromMillis(static_cast<uint64_t>(remaining.count())),
            session->audioDoneNotify.notified());
        if (!result) co_return false;
    }
    co_return true;
}

arc::Future<> Recorder::finalizeAndReportAsync(std::shared_ptr<Session> session, uint32_t sentFrames) {
    // The audio worker owns the final sample count. Wait for its drain (the
    // helper rejects a FINAL whose counts do not match), but never block the
    // runtime forever if the audio socket is wedged.
    uint64_t audioSamples = 0;
    if (session->settings.audioEnabled) {
        if (!co_await waitForAudioDoneAsync(session)) {
            geode::log::warn("Audio worker did not finish before FINAL; sending current count");
        }
        audioSamples = session->audioSamplesSent.load(std::memory_order_acquire);
    }

    protocol::FinalStatus status;
    const auto finalizeBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
    auto finishResult = co_await session->ipc.finish(sentFrames, audioSamples, status);
    if (session->timingEnabled) {
        session->finalize.record(Clock::now() - finalizeBegin);
    }
    std::string path = session->ipc.outputPath().empty()
        ? session->settings.output : session->ipc.outputPath();

    if (finishResult) {
        auto reasonLength = std::min<uint32_t>(status.reasonLength, sizeof(status.reason));
        std::string reason(status.reason, reasonLength);
        geode::log::info("IPC final status: frames={} ffmpeg_exit={} ok={}",
                         status.frames, status.ffmpegExit, status.ok != 0);
        if (status.ok) {
            reportCompletion(true, "Recording saved.", path);
        } else {
            reportCompletion(false,
                reason.empty() ? "ffmpeg failed to finalize the video" : reason, path);
        }
    } else {
        reportCompletion(false, finishResult.unwrapErr(), path);
    }
    co_return;
}

arc::Future<> Recorder::runAudioWorkerAsync(std::shared_ptr<Session> session) {
    const uint32_t channels = session->settings.audioChannels;
    constexpr uint32_t kChunkFrames = 4096;
    session->audioScratch.resize(static_cast<size_t>(kChunkFrames) * channels);

    uint64_t sent = 0;
    uint32_t generation = 0;

    auto fail = [this, session](std::string const& message) {
        session->audioAbortRequested.store(true, std::memory_order_release);
        session->abortRequested.store(true, std::memory_order_release);
        session->queue.stop();
        RecorderState expected = RecorderState::Recording;
        m_state.compare_exchange_strong(expected, RecorderState::Aborting,
                                        std::memory_order_acq_rel);
        reportError(message);
    };
    // A send/reset that observes the session stopping is not an error: the
    // abort path should report once, not turn an intentional cancel into a
    // user-visible failure.
    auto stopping = [session] {
        return session->audioAbortRequested.load(std::memory_order_acquire) ||
               session->cancelRequested.load(std::memory_order_acquire);
    };

    // Discard changes arrive from the game thread. Both streams carry the
    // same generation so the helper can drop in-flight stale PCM safely.
    auto applyReset = [&]() -> arc::Future<bool> {
        generation = session->resetGeneration.load(std::memory_order_acquire);
        auto resetResult = co_await session->audioIpc.reset(generation);
        if (!resetResult) {
            if (!stopping()) {
                auto resetError = resetResult.unwrapErr();
                fail(resetError.empty() ? "failed to reset audio stream" : resetError);
            }
            co_return false;
        }
        sent = 0;
        session->audioSamplesSent.store(0, std::memory_order_release);
        co_return true;
    };

    auto pump = [&]() -> arc::Future<bool> {
        const uint32_t got = session->audio.read(session->audioScratch.data(), kChunkFrames);
        if (got == 0) co_return true;

        // A reset may have landed while the samples were being copied.
        if (session->resetGeneration.load(std::memory_order_acquire) != generation) {
            const bool resetOk = co_await applyReset();
            co_return resetOk;
        }
        const auto bytes = static_cast<size_t>(got) * channels * sizeof(float);
        const auto audioSendBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
        auto sendResult = co_await session->audioIpc.sendPcm(
            reinterpret_cast<uint8_t const*>(session->audioScratch.data()), bytes,
            generation, sent);
        if (session->timingEnabled) {
            session->audioSocketSend.record(Clock::now() - audioSendBegin);
        }
        if (!sendResult) {
            if (!stopping()) {
                auto sendError = sendResult.unwrapErr();
                fail(sendError.empty() ? "failed to send PCM" : sendError);
            }
            co_return false;
        }
        sent += got;
        session->audioSamplesSent.store(sent, std::memory_order_release);
        co_return true;
    };

    while (!session->audioAbortRequested.load(std::memory_order_acquire)) {
        if (!session->audioGateOpen.load(std::memory_order_acquire)) {
            // Nothing has been captured yet, so any PCM in the ring is
            // pre-roll. Do not publish it before video frame 0 exists.
            if (session->captureStopped.load(std::memory_order_acquire)) break;
            co_await arc::sleep(asp::time::Duration::fromMillis(1));
            continue;
        }
        if (session->resetGeneration.load(std::memory_order_acquire) != generation) {
            if (!co_await applyReset()) break;
        }
        if (!co_await pump()) break;
        if (!session->audio.hasPending()) {
            // captureStopped is published only after the DSP has been removed,
            // so once it is set and the ring is empty this is the real tail.
            if (session->captureStopped.load(std::memory_order_acquire)) break;
            co_await arc::sleep(asp::time::Duration::fromMillis(1));
        }
    }

    if (session->audioAbortRequested.load(std::memory_order_acquire)) {
        auto abortResult = co_await session->audioIpc.abort(
            session->resetGeneration.load(std::memory_order_acquire));
        if (!abortResult) {
            auto abortError = abortResult.unwrapErr();
            if (!abortError.empty()) {
                geode::log::warn("Could not abort audio stream: {}", abortError);
            }
        }
    } else {
        // The DSP has been stopped by teardown(); drain whatever it already
        // published, then tell the helper that the audio tail is complete.
        if (!session->audioGateOpen.load(std::memory_order_acquire)) {
            // A stop before the first frame produced no video; discard the
            // startup pre-roll instead of muxing audio with no picture.
            session->audio.clear();
        }
        for (;;) {
            const uint32_t got = session->audio.read(session->audioScratch.data(), kChunkFrames);
            if (got == 0) break;
            const auto bytes = static_cast<size_t>(got) * channels * sizeof(float);
            const auto audioSendBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
            auto sendResult = co_await session->audioIpc.sendPcm(
                reinterpret_cast<uint8_t const*>(session->audioScratch.data()), bytes,
                generation, sent);
            if (session->timingEnabled) {
                session->audioSocketSend.record(Clock::now() - audioSendBegin);
            }
            if (!sendResult) {
                if (!stopping()) {
                    auto sendError = sendResult.unwrapErr();
                    fail(sendError.empty() ? "failed to drain PCM" : sendError);
                }
                break;
            }
            sent += got;
            session->audioSamplesSent.store(sent, std::memory_order_release);
        }
        auto finishResult = co_await session->audioIpc.finish(
            session->resetGeneration.load(std::memory_order_acquire), sent);
        if (!finishResult) {
            auto finishError = finishResult.unwrapErr();
            if (!finishError.empty()) reportError(finishError);
        }
    }
    session->audioDone.store(true, std::memory_order_release);
    session->audioDoneNotify.notifyOne();
    co_return;
}

arc::Future<> Recorder::runVideoWorkerAsync(std::shared_ptr<Session> session) {
    geode::utils::thread::setName("VAAPI Recorder IPC");

    auto abortSession = [this, session](std::string const& message, uint32_t sent) -> arc::Future<> {
        // A socket failure caused by an intentional cancel is not an error;
        // the helper still needs the abort marker, but the user should not see
        // a recorder failure for a take they already discarded.
        const bool stopping = session->cancelRequested.load(std::memory_order_acquire) ||
                              session->abortRequested.load(std::memory_order_acquire);
        session->abortRequested.store(true, std::memory_order_release);
        session->audioAbortRequested.store(true, std::memory_order_release);
        session->queue.stop();
        session->ipc.close();
        if (!stopping) reportError(message);
        logFrameStats(*session, sent);
        RecorderState expected = RecorderState::Recording;
        m_state.compare_exchange_strong(expected, RecorderState::Aborting,
                                        std::memory_order_acq_rel);
        co_return;
    };

    auto finishSession = [this, session](uint32_t sent) -> arc::Future<> {
        if (session->abortRequested.load(std::memory_order_acquire)) {
            session->audioAbortRequested.store(true, std::memory_order_release);
            if (session->ipc.connected()) {
                auto abortResult = co_await session->ipc.abort();
                if (!abortResult) {
                    geode::log::warn("Could not request helper discard: {}", abortResult.unwrapErr());
                }
            }
        } else {
            co_await finalizeAndReportAsync(session, sent);
        }
        session->ipc.close();
        logFrameStats(*session, sent);
        co_return;
    };

    if (m_state.load(std::memory_order_acquire) != RecorderState::Recording) {
        session->queue.stop();
        co_await finishSession(0);
        co_return;
    }

    uint32_t index = 0;
    uint64_t frameGeneration = session->queue.generation();

    for (;;) {
        // Handle discard request (queued by discardFrames()).
        if (session->queue.consumeDiscard()) {
            const uint32_t generation = session->resetGeneration.load(std::memory_order_acquire);
            auto discardResult = co_await session->ipc.discardAttempt(generation);
            if (!discardResult) {
                co_await abortSession(discardResult.unwrapErr(), index);
                co_return;
            }
            index = 0;
            frameGeneration = session->queue.generation();
            continue;
        }

        FrameQueue::Message message;
        auto result = co_await session->queue.waitAsync(message);
        if (result == FrameQueue::WaitResult::Discard) continue;
        if (result == FrameQueue::WaitResult::Stop) break;

        if (message.generation != frameGeneration ||
            (message.duplicate && !session->queue.hasLastFrame())) {
            session->queue.release(message.slot);
            session->dropped.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        auto* pixels = message.duplicate ? session->queue.lastFrameData()
                                         : session->queue.data(message.slot);
        bool sentFrame = false;
        std::string sendError;
        if (pixels) {
            const auto sendBegin = session->timingEnabled ? Clock::now() : Clock::time_point{};
            auto sendResult = co_await session->ipc.sendFrame(
                pixels, session->queue.size(), index);
            if (session->timingEnabled) {
                session->socketSend.record(Clock::now() - sendBegin);
            }
            sentFrame = static_cast<bool>(sendResult);
            if (!sendResult) sendError = sendResult.unwrapErr();
        }
        if (!pixels || !sentFrame) {
            co_await abortSession(sendError.empty() ? "frame queue slot is unavailable" : sendError, index);
            co_return;
        }
        ++index;

        if (!message.duplicate) {
            // Remember in a dedicated buffer, then return the ring slot so
            // the producer can capture again even at depth 1.
            session->queue.rememberFrame(message.slot);
            session->queue.release(message.slot);
        }
    }

    co_await finishSession(index);
    co_return;
}

arc::Future<> Recorder::runLifecycleAsync(std::shared_ptr<Session> session) {
    auto canceled = [&] {
        return session->cancelRequested.load(std::memory_order_acquire);
    };

    auto finish = [&]() -> arc::Future<> {
        session->queue.stop();
        finishSessionState(session);
        co_return;
    };

    auto fail = [&](std::string message) -> arc::Future<> {
        if (!canceled()) reportError(message);
        co_await finish();
        co_return;
    };

    LaunchInfo launch;
    launch.helperPath = session->settings.helperPath;
    launch.ffmpegPath = session->settings.ffmpegPath;
    launch.device = session->settings.device;
    launch.output = session->settings.output;
    launch.sessionLog = session->settings.sessionLog;
    launch.port = session->settings.port;
    launch.audioPort = session->settings.audioPort;
    launch.token = session->settings.token;
    launch.width = session->settings.width;
    launch.height = session->settings.height;
    launch.fps = session->settings.fps;
    launch.codec = session->settings.codec;
    launch.quality = session->settings.quality;
    launch.asyncDepth = session->settings.asyncDepth;
    launch.bDepth = session->settings.bDepth;
    launch.gop = session->settings.gop;
    launch.tileColumns = session->settings.tileColumns;
    launch.tileRows = session->settings.tileRows;
    launch.tileGroups = session->settings.tileGroups;
    launch.debugTiming = session->settings.debugTiming;

    std::string error;
    if (canceled()) {
        co_await finish();
        co_return;
    }

    // spawnHelper uses CreateProcessA and file I/O; run it off the async
    // runtime's blocking pool (not the async executor thread).
    bool spawned = false;
    std::string spawnError;
    co_await arc::spawnBlocking<void>([&] {
        spawned = spawnHelper(launch, spawnError);
    });
    if (!spawned) {
        co_await fail(spawnError);
        co_return;
    }
    session->startupSpawnMs = elapsedMs(session->startBegin);

    // The helper opens its PCM listener only after the video handshake, so the
    // video socket must be connected before audio starts retrying.
    const auto videoConnectBegin = Clock::now();
    auto videoConn = co_await session->ipc.connect(session->settings, &session->cancelRequested);
    if (!videoConn) {
        co_await fail(videoConn.unwrapErr());
        co_return;
    }
    session->startupVideoConnectMs = elapsedMs(videoConnectBegin);

    if (session->settings.audioEnabled) {
        const auto audioConnectBegin = Clock::now();
        auto audioConn = co_await session->audioIpc.connect(
            session->settings.audioPort, session->settings.token,
            &session->cancelRequested);
        if (!audioConn) {
            std::string abortError;
            (void)co_await session->ipc.abort();
            session->ipc.close();
            co_await fail(audioConn.unwrapErr());
            co_return;
        }
        session->startupAudioConnectMs = elapsedMs(audioConnectBegin);
    }

    RecorderState expected = RecorderState::Starting;
    if (!m_state.compare_exchange_strong(expected, RecorderState::Recording,
                                         std::memory_order_acq_rel)) {
        // cancel() won the race while the sockets were being prepared.
        (void)co_await session->ipc.abort();
        session->ipc.close();
        session->audioIpc.close();
        co_await finish();
        co_return;
    }
    postStateChange(RecorderState::Starting, RecorderState::Recording);

    if (session->cancelRequested.load(std::memory_order_acquire)) {
        // cancel() set the flag just before the state flipped to Recording.
        // Discard instead of announcing a session the user already stopped.
        expected = RecorderState::Recording;
        if (m_state.compare_exchange_strong(expected, RecorderState::Aborting,
                                            std::memory_order_acq_rel)) {
            postStateChange(RecorderState::Recording, RecorderState::Aborting);
        }
        (void)co_await session->ipc.abort();
        session->ipc.close();
        session->audioIpc.close();
        co_await finish();
        co_return;
    }

    session->startupTotalMs = elapsedMs(session->startBegin);
    geode::log::info(
        "Recording started: {}x{}@{} -> {} (AV1 CQP {}, async_depth {}, b_depth {}, gop {}, "
        "tiles {}x{}, frame queue {}, audio {}, readback {}, format {})",
        session->settings.width, session->settings.height, session->settings.fps,
        session->settings.output, session->settings.quality, session->settings.asyncDepth,
        session->settings.bDepth, session->settings.gop, session->settings.tileColumns,
        session->settings.tileRows, session->settings.queueDepth,
        session->settings.audioSampleRate
            ? std::to_string(session->settings.audioSampleRate) + " Hz/" +
                  std::to_string(session->settings.audioChannels) + " ch"
            : "disabled",
        "PBO async",
        "NV12");
    if (session->timingEnabled) {
        geode::log::info(
            "Startup timing: request {:.2f} ms, total {:.2f} ms (audio {:.2f}, spawn {:.2f}, "
            "video connect {:.2f}, audio connect {:.2f}, setup {:.2f})",
            session->startupRequestMs, session->startupTotalMs, session->startupAudioMs,
            session->startupSpawnMs, session->startupVideoConnectMs,
            session->startupAudioConnectMs, session->startupSetupMs);
    }

    // The audio task runs independently of the FMOD DSP thread. It only reads
    // the lock-free ring and writes the dedicated PCM socket, so it can live on
    // the Arc runtime just like the video worker.
    if (session->settings.audioEnabled) {
        auto audioSession = session;
        session->audioTask.spawn(
            "VAAPI Recorder audio",
            [this, audioSession]() { return runAudioWorkerAsync(audioSession); },
            []() {}
        );
    }

    reportStarted();
    co_await runVideoWorkerAsync(session);

    // In the normal path finalizeAndReportAsync() already waited for the audio
    // tail before sending FINAL. On abort, the video worker only sets the abort
    // flag, so wait for the audio task to send its abort marker before closing
    // the socket under it.
    if (session->settings.audioEnabled) {
        if (!co_await waitForAudioDoneAsync(session)) {
            geode::log::warn("Audio worker did not finish before session teardown; cancelling it");
            session->audioTask.cancel();
        }
    }

    session->ipc.close();
    session->audioIpc.close();
    finishSessionState(session);
    co_return;
}

bool Recorder::start(RecorderSettings settings, std::string& error) {
    if (!prepareRecorderPaths(settings, error)) {
        return false;
    }

    RecorderState expected = RecorderState::Idle;
    if (!m_state.compare_exchange_strong(expected, RecorderState::Starting,
                                         std::memory_order_acq_rel)) {
        switch (expected) {
            case RecorderState::Starting:
                error = "Recording is already starting.";
                break;
            case RecorderState::Recording:
                error = "Recording is already active.";
                break;
            case RecorderState::Finalizing:
                error = "The previous recording is still finalizing.";
                break;
            case RecorderState::Aborting:
                error = "The previous recording is still shutting down.";
                break;
            default:
                error = "Recorder is busy.";
                break;
        }
        return false;
    }
    postStateChange(expected, RecorderState::Starting);

    const auto startBegin = Clock::now();
    auto session = std::make_shared<Session>();
    session->settings = std::move(settings);
    session->startBegin = startBegin;
    session->timingEnabled = session->settings.debugTiming;
    session->reserve.setEnabled(session->timingEnabled);
    session->render.setEnabled(session->timingEnabled);
    session->readback.setEnabled(session->timingEnabled);
    session->pboCopy.setEnabled(session->timingEnabled);
    session->publish.setEnabled(session->timingEnabled);
    session->socketSend.setEnabled(session->timingEnabled);
    session->audioSocketSend.setEnabled(session->timingEnabled);
    session->frameTotal.setEnabled(session->timingEnabled);
    session->finalize.setEnabled(session->timingEnabled);

    if (session->settings.audioEnabled) {
        uint32_t rate = 0;
        uint32_t channels = 0;
        if (!AudioCapture::get().start(&session->audio, rate, channels, error)) {
            m_state.store(RecorderState::Idle, std::memory_order_release);
            postStateChange(RecorderState::Starting, RecorderState::Idle);
            return false;
        }
        session->settings.audioSampleRate = rate;
        session->settings.audioChannels = channels;
    } else {
        session->settings.audioSampleRate = 0;
        session->settings.audioChannels = 0;
    }
    session->startupAudioMs = elapsedMs(startBegin);

    // The frame queue, FBO, and projection delegate are main-thread resources.
    // Create them before the worker wakes so the first captured frame has a
    // destination, but do not expose Recording until the sockets are ready.
    const auto setupBegin = Clock::now();

    m_session = session;
    m_capturePending = 0;
    m_deferredDuplicateFrames = 0;
    m_fboRendered = false;
    m_renderTexture = std::make_unique<RenderTexture>(
        session->settings.width, session->settings.height);
    std::string setupError;
    if (!m_renderTexture->begin(setupError)) {
        // NV12/PBO setup is required; there is no fallback path. Tear down
        // like the AudioCapture failure above: nothing has been queued,
        // connected, or installed yet, so releasing the render texture,
        // the session, and the audio tap is the whole cleanup.
        AudioCapture::get().stop();
        m_renderTexture->end();
        m_renderTexture.reset();
        m_session.reset();
        error = "NV12/PBO capture setup failed: " + setupError;
        m_state.store(RecorderState::Idle, std::memory_order_release);
        postStateChange(RecorderState::Starting, RecorderState::Idle);
        return false;
    }

    // The present pass is only needed by single-render. If it failed to set
    // up, keep the session alive on the legacy double-render path. The
    // conversion orientation follows whichever path is active.
    if (session->settings.singleRender && !m_renderTexture->presentReady()) {
        geode::log::warn(
            "Single-render present unavailable; falling back to the double-render path");
        session->settings.singleRender = false;
    }
    m_renderTexture->setFlipV(session->settings.singleRender);

    const auto frameSize = protocol::frameBytes(
        session->settings.width, session->settings.height);
    session->queue.reset(session->settings.queueDepth, frameSize);

    auto director = cocos2d::CCDirector::sharedDirector();
    if (!session->settings.singleRender) {
        // Legacy path: the capture projection is inverted and the conversion
        // shader leaves the orientation alone.
        m_oldProjectionDelegate = director->m_pProjectionDelegate;
        m_newProjectionDelegate = new ProjectionDelegate();
        director->m_pProjectionDelegate = m_newProjectionDelegate;
    } else {
        m_oldProjectionDelegate = nullptr;
        m_newProjectionDelegate = nullptr;
    }
    session->startupSetupMs = elapsedMs(setupBegin);

    geode::log::info(
        "Recording requested: {}x{}@{} -> {} (AV1 CQP {}, async_depth {}, b_depth {}, gop {}, "
        "tiles {}x{}, frame queue {}, audio {}, readback {}, format {})",
        session->settings.width, session->settings.height, session->settings.fps,
        session->settings.output, session->settings.quality, session->settings.asyncDepth,
        session->settings.bDepth, session->settings.gop, session->settings.tileColumns,
        session->settings.tileRows, session->settings.queueDepth,
        session->settings.audioSampleRate
            ? std::to_string(session->settings.audioSampleRate) + " Hz/" +
                  std::to_string(session->settings.audioChannels) + " ch"
            : "disabled",
        "PBO async",
        "NV12");

    // The game-thread cost of a start request. Everything after this point is
    // spawn/connect/handshake on the lifecycle worker.
    session->startupRequestMs = elapsedMs(startBegin);
    if (session->timingEnabled) {
        geode::log::info("Start request: {:.2f} ms on the main thread",
                         session->startupRequestMs);
    }

    // Run the lifecycle as an Arc task owned by the recorder. stop()/cancel()
    // signal it through the session flags; only Recorder destruction aborts it.
    m_lifecycleTask.spawn(
        "VAAPI Recorder lifecycle",
        [this, session]() { return runLifecycleAsync(session); },
        []() {}
    );
    return true;
}

void Recorder::teardownCapture(bool flushPending) {
    // Flush the last in-flight PBO(s) before stopping the queue so a normal
    // stop does not lose the final frame. Cancel/failure paths skip this.
    if (flushPending) flushPendingFrames();

    // Stop new PCM from entering the ring, but leave already buffered samples
    // for the audio worker to drain. Audio is no longer paced by video frames.
    AudioCapture::get().stop();
    if (m_session) {
        m_session->captureStopped.store(true, std::memory_order_release);
        m_session->queue.stop();
    }

    if (m_renderTexture) {
        m_renderTexture->end();
        m_renderTexture.reset();
    }

    m_capturePending = 0;
    m_deferredDuplicateFrames = 0;
    m_fboRendered = false;

    auto director = cocos2d::CCDirector::sharedDirector();
    if (m_newProjectionDelegate && director->m_pProjectionDelegate == m_newProjectionDelegate) {
        director->m_pProjectionDelegate = m_oldProjectionDelegate;
        delete m_newProjectionDelegate;
        director->setProjection(cocos2d::kCCDirectorProjection2D);
    }
    m_newProjectionDelegate = nullptr;
    m_oldProjectionDelegate = nullptr;
}

void Recorder::flushPendingFrames() {
    auto session = m_session;
    if (!session || !m_renderTexture) return;

    // Bounded wait so a wedged GPU cannot hang the stop keybind. Normal
    // readbacks complete in well under a frame, so this is almost always empty.
    const auto deadline = Clock::now() + std::chrono::milliseconds(100);
    for (;;) {
        auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(
            deadline - Clock::now());
        if (remaining.count() < 0) break;

        const int pbo = m_renderTexture->pollPbo(session->queue.generation(), remaining);
        if (pbo < 0) break;

        size_t slot = FrameQueue::kDuplicate;
        uint64_t generation = 0;
        if (!session->queue.reserve(slot, generation)) {
            m_renderTexture->dropPbo(pbo);
            break;
        }
        if (slot == FrameQueue::kDuplicate) {
            // reserve() already queued the duplicate marker.
            m_renderTexture->dropPbo(pbo);
            session->duplicated.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        bool copied = m_renderTexture->copyPbo(
            pbo, session->queue.data(slot), session->queue.size(),
            session->timingEnabled ? &session->pboCopy : nullptr);
        if (copied) {
            session->queue.publish(slot, generation);
            session->captured.fetch_add(1, std::memory_order_relaxed);
            if (session->timingEnabled) {
                double expectedFirstFrame = -1.0;
                session->firstFrameMs.compare_exchange_strong(
                    expectedFirstFrame, elapsedMs(session->startBegin),
                    std::memory_order_relaxed);
            }
            flushDeferredDuplicates(*session);
        } else {
            session->queue.release(slot);
        }
    }
}

bool Recorder::stop() {
    // Harvest the last in-flight PBO frame while the state still reads Recording
    // so the video worker is still draining the queue. teardownCapture() also
    // flushes as a backstop, but by then the worker may already have left its
    // loop, which would strand the final frame.
    flushPendingFrames();

    RecorderState expected = RecorderState::Recording;
    if (!m_state.compare_exchange_strong(expected, RecorderState::Finalizing,
                                         std::memory_order_acq_rel)) {
        return false;
    }
    postStateChange(expected, RecorderState::Finalizing);
    teardownCapture(true);
    if (m_session) m_session->cleanupDone.store(true, std::memory_order_release);
    geode::log::info("Recording stopped; helper is finalizing the file.");
    return true;
}

bool Recorder::cancel() {
    for (;;) {
        const auto current = m_state.load(std::memory_order_acquire);
        if (current == RecorderState::Idle || current == RecorderState::Finalizing) {
            return false;
        }
        if (current == RecorderState::Aborting) return true;

        auto session = m_session;
        if (session) {
            session->cancelRequested.store(true, std::memory_order_release);
            session->abortRequested.store(true, std::memory_order_release);
            session->audioAbortRequested.store(true, std::memory_order_release);
        }

        RecorderState expected = current;
        if (!m_state.compare_exchange_strong(expected, RecorderState::Aborting,
                                             std::memory_order_acq_rel)) {
            // The start worker moved Starting -> Recording; retry on that path.
            continue;
        }
        postStateChange(expected, RecorderState::Aborting);

        teardownCapture(false);
        if (session) session->cleanupDone.store(true, std::memory_order_release);
        geode::log::info(current == RecorderState::Starting
            ? "Recording start cancelled; no footage will be written."
            : "Recording cancelled; helper will discard the footage.");
        return true;
    }
}

void Recorder::finishSessionState(std::shared_ptr<Session> const& session) {
    // Always finish on the main thread: m_session, the FBO, and the projection
    // delegate are main-thread state. The lambda also covers start failures,
    // where the background worker exits before capture was ever torn down.
    geode::queueInMainThread([this, session] {
        if (m_session == session) {
            if (!session->cleanupDone.exchange(true, std::memory_order_acq_rel)) {
                teardownCapture(false);
            }
            m_session.reset();
        }

        // Only clear the states this session can be in; never clobber a newer
        // session. Starting covers spawn/connect/handshake failure, where the
        // worker exits before recording ever began.
        RecorderState expected = RecorderState::Aborting;
        if (!m_state.compare_exchange_strong(expected, RecorderState::Idle,
                                             std::memory_order_acq_rel)) {
            expected = RecorderState::Finalizing;
            if (!m_state.compare_exchange_strong(expected, RecorderState::Idle,
                                                 std::memory_order_acq_rel)) {
                expected = RecorderState::Starting;
                if (!m_state.compare_exchange_strong(expected, RecorderState::Idle,
                                                     std::memory_order_acq_rel)) {
                    return;
                }
            }
        }
        postStateChange(expected, RecorderState::Idle);
    });
}

void Recorder::discardFrames() {
    auto session = m_session;
    if (!session || !isRecording()) return;
    // Drop capture ticks requested before the reset so the first post-reset
    // frame follows the reset timing, and forget the previous attempt's FBO
    // so capture-rate preview renders the reset state instead of holding it.
    m_capturePending = 0;
    m_deferredDuplicateFrames = 0;
    m_fboRendered = false;
    // One generation is shared by both streams. The video worker sends it in
    // the reset frame payload; the audio worker sends it on the PCM socket.
    const uint32_t generation = session->audioGeneration.fetch_add(1) + 1u;
    session->resetGeneration.store(generation, std::memory_order_release);
    session->audioDiscardRequested.store(true, std::memory_order_release);
    session->queue.requestDiscard();
    session->audio.clear();
    session->captured.store(0, std::memory_order_release);
}

bool Recorder::harvestCompletedFrame(Session& session) {
    const bool timing = session.timingEnabled;
    const uint64_t generation = session.queue.generation();
    bool queued = false;

    // Before starting a new readback, harvest the oldest completed one.
    // Zero timeout: a frame that is not ready becomes a duplicate marker,
    // exactly like a full queue. (A 3 ms bounded
    // wait was tried in the Step 2.6 follow-up and changed nothing —
    // 170 vs 174 not-ready polls at 4K — because the stalls are
    // multi-tick GPU backlogs, not short fence overruns; reverted.)
    const int ready = m_renderTexture->pollPbo(generation, std::chrono::nanoseconds{0});
    ++session.pboPolls;
    if (ready >= 0) {
        ++session.pboReady;
        size_t slot = FrameQueue::kDuplicate;
        uint64_t slotGeneration = 0;
        const auto reserveBegin = timing ? Clock::now() : Clock::time_point{};
        const bool reserved = session.queue.reserve(slot, slotGeneration);
        if (timing) session.reserve.record(Clock::now() - reserveBegin);
        if (!reserved) {
            m_renderTexture->dropPbo(ready);
            return false;
        }

        if (slot == FrameQueue::kDuplicate) {
            // reserve() queued the duplicate marker because the queue is full.
            m_renderTexture->dropPbo(ready);
            session.duplicated.fetch_add(1, std::memory_order_relaxed);
            queued = true;
        } else {
            const auto copyBegin = timing ? Clock::now() : Clock::time_point{};
            const bool copied = m_renderTexture->copyPbo(
                ready, session.queue.data(slot), session.queue.size(),
                timing ? &session.pboCopy : nullptr);
            if (copied) {
                ++session.pboCopies;
                const auto publishBegin = timing ? Clock::now() : Clock::time_point{};
                session.queue.publish(slot, slotGeneration);
                if (timing) session.publish.record(Clock::now() - publishBegin);
                session.captured.fetch_add(1, std::memory_order_relaxed);
                if (timing) {
                    double expectedFirstFrame = -1.0;
                    session.firstFrameMs.compare_exchange_strong(
                        expectedFirstFrame, elapsedMs(session.startBegin),
                        std::memory_order_relaxed);
                }
                queued = true;
            } else {
                ++session.pboCopyFailures;
                session.queue.release(slot);
            }
        }
    } else if (session.queue.hasLastFrame()) {
        ++session.pboNotReady;
        // The previous readback is still in flight; keep output paced with
        // the worker's retained last frame instead of blocking the game.
        session.queue.publishDuplicate();
        session.duplicated.fetch_add(1, std::memory_order_relaxed);
        queued = true;
    } else {
        ++session.pboNotReady;
    }
    if (queued) flushDeferredDuplicates(session);
    return queued;
}

void Recorder::publishDuplicateFrames(Session& session, uint32_t count) {
    if (count == 0) return;
    for (uint32_t i = 0; i < count; ++i) {
        session.queue.publishDuplicate();
    }
    session.duplicated.fetch_add(count, std::memory_order_relaxed);
}

void Recorder::flushDeferredDuplicates(Session& session) {
    if (m_deferredDuplicateFrames == 0) return;
    const uint32_t count = m_deferredDuplicateFrames;
    m_deferredDuplicateFrames = 0;
    publishDuplicateFrames(session, count);
}

void Recorder::captureFrame(cocos2d::CCNode* node) {
    auto session = m_session;
    if (!session || !m_renderTexture || !isRecording()) return;

    ScopedCaptureFlag capturing(m_capturing);
    const bool timing = session->timingEnabled;
    const auto frameBegin = timing ? Clock::now() : Clock::time_point{};

    auto alignAudio = [&] {
        // Align PCM to the first real frame. Helper startup and the loopback
        // handshake can produce a few hundred ms of audio before any picture
        // exists; sending it would make the muxed audio trail the video. This
        // runs when frame 0 is issued, not when its copy is published on the
        // next tick, so sample 0 still matches video frame 0.
        if (!session->audioGateOpen.exchange(true, std::memory_order_acq_rel)) {
            session->audio.clear();
            geode::log::debug("Audio aligned to frame 0 at sample {}",
                              session->audio.producedFrames());
        }
    };

    harvestCompletedFrame(*session);

    const int pbo = m_renderTexture->acquirePbo();
    if (pbo >= 0 && node) {
        ++session->pboIssues;
        // Capture the current picture into the next pack buffer. The fence
        // is checked on a later tick, so nothing here waits for the GPU.
        // The legacy path renders with the inverted capture projection.
        m_renderTexture->renderToFbo(
            node, true, timing ? &session->render : nullptr);
        m_renderTexture->issuePbo(
            pbo, session->queue.generation(),
            timing ? &session->readback : nullptr);
        alignAudio();
    } else if (pbo < 0) {
        ++session->pboNoFree;
    }

    if (timing) session->frameTotal.record(Clock::now() - frameBegin);
}

void Recorder::renderSingleFrame(cocos2d::CCNode* node, uint32_t captureTicks) {
    auto session = m_session;
    if (!session || !m_renderTexture || !isRecording() || !node) return;

    const bool timing = session->timingEnabled;
    const auto frameBegin = timing ? Clock::now() : Clock::time_point{};

    auto alignAudio = [&] {
        if (!session->audioGateOpen.exchange(true, std::memory_order_acq_rel)) {
            session->audio.clear();
            geode::log::debug("Audio aligned to frame 0 at sample {}",
                              session->audio.producedFrames());
        }
    };

    if (captureTicks > 0) {
        // Harvest the previous readback before issuing the new one, matching
        // the legacy path's one-tick latency.
        const bool queued = harvestCompletedFrame(*session);

        const int pbo = m_renderTexture->acquirePbo();
        if (pbo >= 0) {
            ++session->pboIssues;
            {
                // The nested node->visit() must fall through to the vanilla
                // visit, and the shader-layer hook must not apply the legacy
                // capture flip on this path.
                ScopedCaptureFlag capturing(m_capturing);
                m_renderTexture->renderToFbo(
                    node, false, timing ? &session->render : nullptr);
            }
            m_renderTexture->issuePbo(
                pbo, session->queue.generation(),
                timing ? &session->readback : nullptr);
            m_fboRendered = true;
            alignAudio();
        } else {
            ++session->pboNoFree;
            // The PBO ring is full. A visible preview still needs a new
            // render or the screen would freeze; with hide-preview there is
            // nothing to present, so skip the render like the legacy path.
            if (!hidePreview()) {
                ScopedCaptureFlag capturing(m_capturing);
                m_renderTexture->renderToFbo(
                    node, false, timing ? &session->render : nullptr);
                m_fboRendered = true;
            }
        }

        // A laggy display frame can cover several simulation capture ticks
        // (Force TPS runs 240 Hz substeps between visits). This visit rendered
        // and will read back one frame; fill the remaining output ticks with
        // duplicate markers so the video timeline keeps real-time duration and
        // does not speed up. Defer only if no frame exists to duplicate yet.
        if (captureTicks > 1) {
            const uint32_t extras = captureTicks - 1;
            if (queued || session->queue.hasLastFrame()) {
                publishDuplicateFrames(*session, extras);
            } else {
                m_deferredDuplicateFrames = std::min(
                    kMaxPendingCaptureTicks, m_deferredDuplicateFrames + extras);
            }
        }
    } else {
        // Display-rate preview: render the scene every display frame even
        // when no capture is due. No capture logic runs.
        ScopedCaptureFlag capturing(m_capturing);
        m_renderTexture->renderToFbo(
            node, false, timing ? &session->render : nullptr);
        m_fboRendered = true;
    }

    if (timing) session->frameTotal.record(Clock::now() - frameBegin);
}

void Recorder::presentSingleFrame() {
    if (!m_renderTexture || !isRecording() || !m_fboRendered) return;
    m_renderTexture->present();
}

} // namespace vaapi_recorder

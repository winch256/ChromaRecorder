// Copyright (c) 2026 FonPhone
// This program and the accompanying materials are made available under
// the terms of the Eclipse Public License 2.0 which is available at
// https://www.eclipse.org/legal/epl-2.0/
// SPDX-License-Identifier: EPL-2.0

// Native AMF encoder helper for ChromaRecorder.
// Receives framed NV12 frames over loopback TCP and pipes them into the
// bundled ffmpeg, which encodes AV1 with AMD's AMF runtime (av1_amf).

#include "../../shared/protocol.hpp"
#include "../../shared/ffmpeg_options.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

using namespace chroma_recorder::protocol;
namespace ffmpeg_options = chroma_recorder::ffmpeg_options;

// Async-signal-safe cancellation flag. readExact() checks it between syscalls,
// and the signal handlers are installed without SA_RESTART so a blocked read or
// select wakes up promptly.
volatile std::sig_atomic_t g_cancelRequested = 0;

void handleSignal(int) {
    g_cancelRequested = 1;
}

void installSignalHandlers() {
    struct sigaction action {};
    action.sa_handler = handleSignal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    ::sigaction(SIGTERM, &action, nullptr);
    ::sigaction(SIGINT, &action, nullptr);
    // The Wine session that launched the helper can deliver a hangup when the
    // game dies. Treat it like a normal cancel so buffered sessions are
    // cleaned up instead of leaving crash debris behind.
    ::sigaction(SIGHUP, &action, nullptr);
}

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Options {
    uint16_t port = 0;
    uint16_t audioPort = 0;
    uint64_t token = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 60;
    uint32_t codec = 2; // AV1; argv-only (not a wire field)
    std::string output;
    std::string tempDir = "/dev/shm";
    std::string diagnosticsDir;
    std::string log;
    // Bundled ffmpeg (av1_amf build) inside the .geode resources. There is
    // deliberately no /usr/bin fallback: the mod only uses the bundled copy.
    std::string ffmpeg;
    // Directory holding libamfrt64.so.1/libamdenc64.so. Prepended to
    // LD_LIBRARY_PATH for the ffmpeg child only; empty means ffmpeg's own
    // directory derived below (mod passes its resources directory).
    std::string amfDir;
    bool debugTiming = false;
    int watchdogSeconds = 30; // post-connection quiet-period abort; 0 disables
    bool testFailRestart = false; // test-only fault injection for the reset path
    // Validation-only mode: check the option string's names against the
    // bundled ffmpeg's av1_amf help and write ok/error to resultFile.
    bool validateOnly = false;
    std::string validateOptions;
    std::string resultFile;
};

using SteadyClock = std::chrono::steady_clock;

std::mutex g_logMutex;
std::ofstream g_logSink;

/// Opens an optional sidecar for every logLine() call. The playtest harness
/// passes this because Wine hides the helper's stderr; normal installs leave
/// it empty and keep writing only to stderr.
void openSessionLog(const std::string& path) {
    if (path.empty()) return;
    namespace fs = std::filesystem;
    std::error_code ec;
    auto parent = fs::path(path).parent_path();
    if (!parent.empty()) fs::create_directories(parent, ec);
    std::lock_guard<std::mutex> lock(g_logMutex);
    g_logSink.open(path, std::ios::binary | std::ios::trunc);
    if (!g_logSink) {
        std::fprintf(stderr, "[chromarecorder-helper][warn] cannot open session log %s\n", path.c_str());
    }
}

void logLine(const char* level, const std::string& message) {
    std::fprintf(stderr, "[chromarecorder-helper][%s] %s\n", level, message.c_str());
    std::lock_guard<std::mutex> lock(g_logMutex);
    if (g_logSink) {
        g_logSink << "[chromarecorder-helper][" << level << "] " << message << '\n';
        g_logSink.flush();
    }
}

/// Diagnostics that are only useful when profiling; --debug-timing enables them
/// without cluttering normal field logs.
void logDebug(const Options& opt, const std::string& message) {
    if (opt.debugTiming) logLine("debug", message);
}

double elapsedMs(SteadyClock::time_point start) {
    return std::chrono::duration<double, std::milli>(SteadyClock::now() - start).count();
}

double spanMs(SteadyClock::time_point start, SteadyClock::time_point end) {
    return std::chrono::duration<double, std::milli>(end - start).count();
}

bool setCloseOnExec(int fd) {
    const int flags = ::fcntl(fd, F_GETFD);
    if (flags < 0) return false;
    return ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC) == 0;
}

std::string formatMs(double value) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.2f", value);
    return buffer;
}

std::string errorMessage(const std::string& what) {
    return what + ": " + std::strerror(errno);
}

/// Sets LD_LIBRARY_PATH for an ffmpeg child so FFmpeg's dlopen of
/// libamfrt64.so.1 (and AMF's own load of libamdenc64.so next to it) finds
/// the bundled runtime. Falls back to the ffmpeg binary's directory when
/// --amf-dir was not given. Must be called in the forked child only.
void prependAmfDirToLibraryPath(const Options& opt) {
    std::string dir = opt.amfDir;
    if (dir.empty()) {
        const auto slash = opt.ffmpeg.find_last_of('/');
        if (slash != std::string::npos && slash > 0) dir = opt.ffmpeg.substr(0, slash);
    }
    if (dir.empty()) return;
    const char* existing = ::getenv("LD_LIBRARY_PATH");
    std::string value = dir;
    if (existing && *existing) value += ":" + std::string(existing);
    ::setenv("LD_LIBRARY_PATH", value.c_str(), 1);
}

/// Runs the bundled ffmpeg's encoder help and collects the av1_amf private
/// option names. Generic codec options used by the default string are added
/// explicitly because they are not printed in the encoder help.
bool loadEncoderOptionNames(const Options& opt, std::set<std::string>& names,
                            std::string& error) {
    names.clear();
    int pipeFd[2];
    if (::pipe(pipeFd) < 0) {
        error = errorMessage("pipe");
        return false;
    }
    pid_t child = ::fork();
    if (child < 0) {
        error = errorMessage("fork");
        ::close(pipeFd[0]);
        ::close(pipeFd[1]);
        return false;
    }
    if (child == 0) {
        ::close(pipeFd[0]);
        ::dup2(pipeFd[1], STDOUT_FILENO);
        ::dup2(pipeFd[1], STDERR_FILENO);
        if (pipeFd[1] != STDOUT_FILENO && pipeFd[1] != STDERR_FILENO) ::close(pipeFd[1]);
        prependAmfDirToLibraryPath(opt);
        std::vector<std::string> args = {
            opt.ffmpeg, "-hide_banner", "-h", "encoder=av1_amf",
        };
        std::vector<char*> argv;
        for (auto& arg : args) argv.push_back(arg.data());
        argv.push_back(nullptr);
        ::execvp(opt.ffmpeg.c_str(), argv.data());
        std::fprintf(stderr, "execvp failed: %s\n", std::strerror(errno));
        ::_exit(127);
    }

    ::close(pipeFd[1]);
    std::string output;
    char buffer[4096];
    for (;;) {
        ssize_t got = ::read(pipeFd[0], buffer, sizeof(buffer));
        if (got > 0) {
            output.append(buffer, static_cast<size_t>(got));
            continue;
        }
        if (got < 0 && errno == EINTR) continue;
        break;
    }
    ::close(pipeFd[0]);
    int status = 0;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        error = "could not query bundled ffmpeg encoder options (exit " +
                std::to_string(WIFEXITED(status) ? WEXITSTATUS(status) : -1) + ")";
        return false;
    }

    std::size_t lineStart = 0;
    while (lineStart < output.size()) {
        std::size_t lineEnd = output.find('\n', lineStart);
        if (lineEnd == std::string::npos) lineEnd = output.size();
        std::string line = output.substr(lineStart, lineEnd - lineStart);
        lineStart = lineEnd + 1;
        std::size_t pos = line.find_first_not_of(" \t");
        if (pos == std::string::npos || line[pos] != '-') continue;
        ++pos;
        std::size_t nameEnd = pos;
        while (nameEnd < line.size() &&
               line[nameEnd] != ' ' && line[nameEnd] != '\t' && line[nameEnd] != '=') {
            ++nameEnd;
        }
        if (nameEnd > pos) names.insert(line.substr(pos, nameEnd - pos));
    }
    // ffmpeg's private encoder list omits generic options and the codec
    // selector; those are part of the supported encode command line.
    names.insert("c:v");
    names.insert("g");
    if (names.size() <= 2) {
        error = "bundled ffmpeg did not report any av1_amf options";
        return false;
    }
    return true;
}

bool writeValidationResult(const std::string& path, bool ok, const std::string& message) {
    namespace fs = std::filesystem;
    std::string sanitized = message;
    for (char& c : sanitized) {
        if (c == '\n' || c == '\r') c = ' ';
    }
    const std::string temp = path + ".tmp";
    {
        std::ofstream file(temp, std::ios::binary | std::ios::trunc);
        if (!file) return false;
        file << (ok ? "ok\n" : "error\n") << sanitized << '\n';
        file.flush();
        if (!file) return false;
    }
    std::error_code ec;
    fs::rename(temp, path, ec);
    if (ec) {
        fs::remove(temp, ec);
        return false;
    }
    return true;
}

int runOptionsValidation(const Options& opt) {
    std::set<std::string> names;
    std::string error;
    if (!loadEncoderOptionNames(opt, names, error)) {
        writeValidationResult(opt.resultFile, false, error);
        return 0;
    }
    std::vector<std::string> tokens;
    std::string tokenError;
    bool ok = ffmpeg_options::tokenize(opt.validateOptions, tokens, tokenError);
    if (ok) ok = ffmpeg_options::validate(opt.validateOptions, names, tokens, error);
    else error = tokenError;
    if (!writeValidationResult(opt.resultFile, ok, ok ? "" : error)) {
        logLine("error", "cannot write validation result: " + opt.resultFile);
        return 1;
    }
    return 0;
}

bool parseUnsignedOption(char const* text, uint64_t minValue, uint64_t maxValue,
                         uint64_t& value) {
    if (!text || *text == '\0') return false;
    // Require plain decimal digits so signs, whitespace, and trailing junk are
    // rejected instead of silently wrapping through atoi().
    for (char const* cursor = text; *cursor; ++cursor) {
        if (*cursor < '0' || *cursor > '9') return false;
    }
    errno = 0;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(text, &end, 10);
    if (errno == ERANGE || end == text || *end != '\0') return false;
    if (parsed < minValue || parsed > maxValue) return false;
    value = static_cast<uint64_t>(parsed);
    return true;
}

bool parseArgs(int argc, char** argv, Options& out) {
    auto next = [&](int& i) -> bool { return ++i < argc; };
    for (int i = 1; i < argc; ++i) {
        std::string key = argv[i];
        if (key == "--port") {
            if (!next(i)) return false;
            uint64_t value = 0;
            if (!parseUnsignedOption(argv[i], 1024, 65535, value)) return false;
            out.port = static_cast<uint16_t>(value);
        } else if (key == "--audio-port") {
            if (!next(i)) return false;
            uint64_t value = 0;
            if (!parseUnsignedOption(argv[i], 1024, 65535, value)) return false;
            out.audioPort = static_cast<uint16_t>(value);
        } else if (key == "--token") {
            if (!next(i)) return false;
            uint64_t value = 0;
            if (!parseUnsignedOption(argv[i], 1, UINT64_MAX, value)) return false;
            out.token = value;
        } else if (key == "--width") {
            if (!next(i)) return false;
            uint64_t value = 0;
            if (!parseUnsignedOption(argv[i], 2, 16384, value)) return false;
            out.width = static_cast<uint32_t>(value);
        } else if (key == "--height") {
            if (!next(i)) return false;
            uint64_t value = 0;
            if (!parseUnsignedOption(argv[i], 2, 16384, value)) return false;
            out.height = static_cast<uint32_t>(value);
        } else if (key == "--fps") {
            if (!next(i)) return false;
            uint64_t value = 0;
            if (!parseUnsignedOption(argv[i], 1, 120, value)) return false;
            out.fps = static_cast<uint32_t>(value);
        } else if (key == "--codec") {
            if (!next(i)) return false;
            uint64_t value = 0;
            if (!parseUnsignedOption(argv[i], 2, 2, value)) return false;
            out.codec = static_cast<uint32_t>(value);
        } else if (key == "--validate-options") {
            if (!next(i)) return false;
            out.validateOnly = true;
            out.validateOptions = argv[i];
        } else if (key == "--result-file") {
            if (!next(i)) return false;
            out.resultFile = argv[i];
        } else if (key == "--output") {
            if (!next(i)) return false;
            out.output = argv[i];
        } else if (key == "--temp-dir") {
            if (!next(i)) return false;
            out.tempDir = argv[i];
        } else if (key == "--diagnostics-dir") {
            if (!next(i)) return false;
            out.diagnosticsDir = argv[i];
        } else if (key == "--log") {
            if (!next(i)) return false;
            out.log = argv[i];
        } else if (key == "--ffmpeg") {
            if (!next(i)) return false;
            out.ffmpeg = argv[i];
        } else if (key == "--amf-dir") {
            if (!next(i)) return false;
            out.amfDir = argv[i];
        } else if (key == "--debug-timing") {
            out.debugTiming = true;
        } else if (key == "--watchdog-seconds") {
            if (!next(i)) return false;
            uint64_t value = 0;
            if (!parseUnsignedOption(argv[i], 0, 3600, value)) return false;
            out.watchdogSeconds = static_cast<int>(value);
        } else if (key == "--test-fail-restart") {
            out.testFailRestart = true;
        } else if (key == "--help") {
            std::fprintf(stderr,
                "usage: chromarecorder-helper --port N --audio-port N --token N "
                "--width N --height N --fps N --output PATH "
                "[--temp-dir DIR] [--diagnostics-dir DIR] [--codec N] [--ffmpeg PATH] [--amf-dir DIR] "
                "[--debug-timing] [--watchdog-seconds N] [--log PATH]\n"
                "       chromarecorder-helper --validate-options STRING --result-file PATH "
                "--ffmpeg PATH [--amf-dir DIR]\n"
                "  temp-dir:       temporary buffer directory; default /dev/shm\n"
                "  diagnostics-dir: persistent directory for failure status and ffmpeg logs\n"
                "  watchdog:       quiet-period abort in seconds; 0 disables\n"
                "  audio:          f32le rate/channels arrive in the video handshake\n"
                "  encode options: ffmpeg encoder arguments arrive in the video handshake\n");
            std::exit(0);
        } else {
            logLine("error", "unknown argument: " + key);
            return false;
        }
    }

    if (out.validateOnly) {
        return !out.resultFile.empty() && out.resultFile.front() == '/' &&
               !out.ffmpeg.empty();
    }
    if (out.codec != 2) return false; // AV1 is the only encoder
    if (out.output.size() >= sizeof(Ack{}.path)) return false;
    if (out.tempDir.empty() || out.tempDir.front() != '/') return false;
    if (!out.diagnosticsDir.empty() && out.diagnosticsDir.front() != '/') return false;

    return out.port != 0 && out.audioPort != 0 && out.audioPort != out.port &&
           out.token != 0 && out.width != 0 && out.height != 0 &&
           out.width % 2 == 0 && out.height % 2 == 0 &&
           out.fps != 0 && !out.output.empty() && !out.ffmpeg.empty();
}

bool readExact(int fd, void* buffer, size_t length) {
    auto* bytes = static_cast<uint8_t*>(buffer);
    size_t done = 0;
    while (done < length) {
        if (g_cancelRequested) return false;
        ssize_t got = ::read(fd, bytes + done, length - done);
        if (got == 0) return false;
        if (got < 0) {
            if (errno == EINTR) {
                if (g_cancelRequested) return false;
                continue;
            }
            // SO_RCVTIMEO expiry is a failed read, never a commit.
            return false;
        }
        done += static_cast<size_t>(got);
    }
    return true;
}

bool setReceiveTimeout(int fd, int seconds) {
    timeval tv{};
    tv.tv_sec = seconds > 0 ? seconds : 1;
    return ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0;
}

bool writeAll(int fd, const void* buffer, size_t length) {
    auto* bytes = static_cast<const uint8_t*>(buffer);
    size_t done = 0;
    while (done < length) {
        ssize_t sent = ::write(fd, bytes + done, length - done);
        if (sent < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        done += static_cast<size_t>(sent);
    }
    return true;
}

bool sendAck(int fd, uint8_t accepted, const std::string& path) {
    Ack ack;
    ack.accepted = accepted;
    ack.pathLength = static_cast<uint32_t>(std::min<size_t>(path.size(), sizeof(ack.path) - 1));
    std::memcpy(ack.path, path.data(), ack.pathLength);
    ack.path[ack.pathLength] = '\0';
    return writeAll(fd, &ack, sizeof(ack));
}

bool sendFinalStatus(int fd, bool ok, uint64_t frames, int ffmpegExit,
                     const std::string& reason, const std::string& path) {
    FinalStatus status;
    status.magic = kStatusMagic;
    status.ok = ok ? 1 : 0;
    status.frames = static_cast<uint32_t>(std::min<uint64_t>(frames, 0xFFFFFFFFu));
    status.ffmpegExit = ffmpegExit;
    status.reasonLength = static_cast<uint32_t>(std::min<size_t>(reason.size(), sizeof(status.reason)));
    std::memcpy(status.reason, reason.data(), status.reasonLength);
    status.pathLength = static_cast<uint32_t>(std::min<size_t>(path.size(), sizeof(status.path) - 1));
    std::memcpy(status.path, path.data(), status.pathLength);
    status.path[status.pathLength] = '\0';
    return writeAll(fd, &status, sizeof(status));
}

std::string jsonEscape(const std::string& value) {
    std::string result;
    for (unsigned char c : value) {
        switch (c) {
            case '\\': result += "\\\\"; break;
            case '"':  result += "\\\""; break;
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            default:
                if (c < 0x20) {
                    char escaped[7];
                    std::snprintf(escaped, sizeof(escaped), "\\u%04x", c);
                    result += escaped;
                } else {
                    result += static_cast<char>(c);
                }
        }
    }
    return result;
}

void writeStatus(const std::string& path, bool ok, uint64_t frames, int ffmpegExit,
                 const std::string& reason = {}) {
    if (path.empty()) return;
    std::error_code ec;
    auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);
    if (ec) return;
    std::ofstream file(path, std::ios::trunc);
    if (!file) return;
    file << "{\n"
         << "  \"ok\": " << (ok ? "true" : "false") << ",\n"
         << "  \"frames\": " << frames << ",\n"
         << "  \"ffmpeg_exit\": " << ffmpegExit << ",\n"
         << "  \"reason\": \"" << jsonEscape(reason) << "\"\n"
         << "}\n";
}

bool waitForClient(int listener, int timeoutSeconds) {
    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(listener, &readfds);
    timeval tv{timeoutSeconds, 0};
    int ready = ::select(listener + 1, &readfds, nullptr, nullptr, &tv);
    return ready > 0 && FD_ISSET(listener, &readfds);
}

/// Wait for the PCM client while also watching the video socket. The mod
/// connects video first, then audio; if that second connection fails it sends
/// an abort on the video socket. Detecting it here avoids publishing any
/// diagnostic artifacts for a session that was explicitly discarded.
enum class AudioWaitResult { Ready, Timeout, Canceled, Error };

AudioWaitResult waitForAudioClient(int listener, int videoClient, int timeoutSeconds) {
    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(listener, &readfds);
    FD_SET(videoClient, &readfds);
    timeval tv{timeoutSeconds, 0};
    const int ready = ::select(std::max(listener, videoClient) + 1, &readfds,
                               nullptr, nullptr, &tv);
    if (ready < 0) {
        if (errno == EINTR && g_cancelRequested) return AudioWaitResult::Canceled;
        return AudioWaitResult::Error;
    }
    if (ready == 0) return AudioWaitResult::Timeout;
    if (FD_ISSET(listener, &readfds)) return AudioWaitResult::Ready;

    if (FD_ISSET(videoClient, &readfds)) {
        FrameHeader header{};
        const ssize_t got = ::recv(videoClient, &header, sizeof(header), MSG_PEEK);
        if (got <= 0) return AudioWaitResult::Canceled;
        if (static_cast<size_t>(got) >= sizeof(header) && header.size == 0) {
            return AudioWaitResult::Canceled;
        }
        // No video frames are expected before the PCM handshake. Treat any
        // other early payload as a discarded attempt rather than storing it.
        return AudioWaitResult::Canceled;
    }
    return AudioWaitResult::Error;
}

/// Never overwrite an existing recording: append _2, _3, ... before the extension.
std::string uniquePath(const std::string& requested) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path base(requested);
    if (!fs::exists(base, ec)) return requested;

    const auto stem = base.stem().string();
    const auto extension = base.extension().string();
    const auto parent = base.parent_path();

    for (int suffix = 2; suffix < 10000; ++suffix) {
        fs::path candidate = parent / (stem + "_" + std::to_string(suffix) + extension);
        if (!fs::exists(candidate, ec)) return candidate.string();
    }
    logLine("warn", "could not find a free filename; falling back to requested path");
    return requested;
}

std::string diagnosticBasePath(const Options& opt, const std::string& output) {
    if (opt.diagnosticsDir.empty()) return {};
    const auto outputStem = std::filesystem::path(output).stem().string();
    if (outputStem.empty()) return {};
    return (std::filesystem::path(opt.diagnosticsDir) /
            (outputStem + "_" + std::to_string(opt.token))).string();
}

constexpr const char* kTempPrefix = "chromarecorder-";

struct TempAttempt {
    std::string video;
    std::string audio;   // raw f32le PCM until the final mux
    std::string mixed;   // video + FLAC, still temporary
    std::string log;
};

void removePath(const std::string& path) {
    if (path.empty()) return;
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

void clearAttempt(TempAttempt& attempt) {
    removePath(attempt.video);
    removePath(attempt.audio);
    removePath(attempt.mixed);
    removePath(attempt.log);
    attempt.video.clear();
    attempt.audio.clear();
    attempt.mixed.clear();
    attempt.log.clear();
}

/// mkstemp gives us a unique, file-descriptor-backed path in the selected
/// temporary directory (tmpfs by default, or the output folder in Storage mode).
bool makeAttempt(TempAttempt& attempt, const std::string& tempDir,
                 bool audioEnabled, std::string& error) {
    namespace fs = std::filesystem;
    std::string pattern = (fs::path(tempDir) / (std::string(kTempPrefix) + "XXXXXX")).string();
    std::vector<char> name(pattern.begin(), pattern.end());
    name.push_back('\0');
    int fd = ::mkstemp(name.data());
    if (fd < 0) {
        error = errorMessage("mkstemp in " + tempDir);
        return false;
    }
    ::close(fd);
    attempt.video = name.data();
    attempt.audio = audioEnabled ? attempt.video + std::string(".pcm") : std::string();
    attempt.mixed = audioEnabled ? attempt.video + std::string(".mux.mp4") : std::string();
    attempt.log = attempt.video + ".log";
    return true;
}

/// Removes stale helper buffers left behind by a crashed session. Only the
/// helper's own prefix is touched, and only files older than 24 hours so a
/// concurrently running session's buffers are never removed.
void cleanupStaleAttempts(const std::string& tempDir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::directory_iterator it(tempDir, fs::directory_options::skip_permission_denied, ec);
    if (ec) return;
    const auto now = fs::file_time_type::clock::now();
    const auto cutoff = now - std::chrono::hours(24);
    int removed = 0;
    for (const auto& entry : it) {
        std::error_code entryEc;
        if (!entry.is_regular_file(entryEc) || entryEc) continue;
        const auto filename = entry.path().filename().string();
        if (filename.rfind(kTempPrefix, 0) != 0) continue;
        const auto writeTime = entry.last_write_time(entryEc);
        if (entryEc || writeTime >= cutoff) continue;
        entryEc.clear();
        if (fs::remove(entry.path(), entryEc) && !entryEc) ++removed;
    }
    if (removed > 0) {
        logLine("info", "removed " + std::to_string(removed) +
                            " stale temporary file(s) from " + tempDir);
    }
}

/// Best-effort check used to turn a late ffmpeg failure into a clear storage
/// full message. A tiny remaining margin is treated as full.
bool temporaryStorageFull(const std::string& tempDir) {
    struct statvfs info {};
    if (::statvfs(tempDir.c_str(), &info) != 0) return false;
    const unsigned long long available =
        static_cast<unsigned long long>(info.f_bavail) * static_cast<unsigned long long>(info.f_frsize);
    return available < 1024ull * 1024ull;
}

/// State shared by the video loop and the dedicated PCM reader thread.
struct SharedAudioState {
    std::mutex mutex;
    int fd = -1;
    std::atomic<uint32_t> generation{0};
    std::atomic<uint64_t> expectedSample{0};
    std::atomic<bool> paused{false};
    std::atomic<bool> stop{false};
    std::atomic<bool> aborted{false};
    std::atomic<bool> done{false};
    std::atomic<bool> failed{false};
    std::atomic<bool> sawFinal{false};
    std::atomic<uint64_t> finalSampleIndex{0};
    uint64_t writtenSamples = 0; // guarded by mutex
    uint64_t staleSamples = 0;   // guarded by mutex
    uint64_t gapSamples = 0;     // guarded by mutex
    std::atomic<int> writeErrno{0};
};

void closeSharedPcm(SharedAudioState& audio) {
    std::lock_guard<std::mutex> lock(audio.mutex);
    if (audio.fd >= 0) ::close(audio.fd);
    audio.fd = -1;
}

bool openSharedPcm(const std::string& path, SharedAudioState& audio, std::string& error) {
    closeSharedPcm(audio);
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        error = errorMessage("open temporary audio buffer");
        return false;
    }
    std::lock_guard<std::mutex> lock(audio.mutex);
    audio.fd = fd;
    return true;
}

void resetPcmBuffer(SharedAudioState& audio, uint32_t generation) {
    std::lock_guard<std::mutex> lock(audio.mutex);
    if (audio.fd >= 0) {
        ::lseek(audio.fd, 0, SEEK_SET);
        ::ftruncate(audio.fd, 0);
    }
    audio.generation.store(generation, std::memory_order_release);
    audio.expectedSample.store(0, std::memory_order_release);
    audio.writtenSamples = 0;
    audio.staleSamples = 0;
    audio.gapSamples = 0;
}

bool writePcmChunk(SharedAudioState& audio, uint32_t generation, uint64_t sampleIndex,
                   const uint8_t* data, size_t size, size_t sampleBytes) {
    const uint64_t frames = size / sampleBytes;
    std::lock_guard<std::mutex> lock(audio.mutex);
    if (audio.paused.load(std::memory_order_acquire) ||
        generation != audio.generation.load(std::memory_order_acquire) ||
        sampleIndex < audio.expectedSample.load(std::memory_order_acquire)) {
        // A stale message from a discarded attempt must never be muxed.
        audio.staleSamples += frames;
        return true;
    }
    const uint64_t expected = audio.expectedSample.load(std::memory_order_acquire);
    if (sampleIndex > expected) {
        // Missing samples are recorded as a gap in the log; never pad with
        // silence, because that would alter the captured mix.
        audio.gapSamples += sampleIndex - expected;
    }
    if (audio.fd < 0 || !writeAll(audio.fd, data, size)) {
        audio.writeErrno.store(errno != 0 ? errno : EIO, std::memory_order_release);
        return false;
    }
    audio.expectedSample.store(sampleIndex + frames, std::memory_order_release);
    audio.writtenSamples += frames;
    return true;
}

void audioReader(int client, int videoClient, const Handshake& videoHandshake,
                 const std::string& outputPath, SharedAudioState& audio,
                 std::atomic<int64_t>& lastActivityMs) {
    auto touch = [&] { lastActivityMs.store(nowMs(), std::memory_order_release); };
    AudioHandshake request{};
    if (!readExact(client, &request, sizeof(request))) {
        logLine("error", "audio handshake was not received");
        audio.failed.store(true, std::memory_order_release);
        audio.done.store(true, std::memory_order_release);
        return;
    }
    const bool valid = request.magic == kMagic && request.version == kVersion &&
        request.token == videoHandshake.token;
    if (!sendAck(client, valid ? kAckAccepted : kAckRejected, outputPath) || !valid) {
        logLine("error", "invalid audio handshake");
        audio.failed.store(true, std::memory_order_release);
        audio.done.store(true, std::memory_order_release);
        if (videoClient >= 0) ::shutdown(videoClient, SHUT_RDWR);
        return;
    }

    const size_t sampleBytes = static_cast<size_t>(videoHandshake.audioChannels) * sizeof(float);
    std::vector<uint8_t> payload;
    for (;;) {
        AudioHeader header{};
        if (!readExact(client, &header, sizeof(header))) {
            if (!audio.stop.load(std::memory_order_acquire) &&
                !audio.aborted.load(std::memory_order_acquire)) {
                logLine("error", "audio stream closed before its final marker");
                audio.failed.store(true, std::memory_order_release);
                // Do not shutdown the video socket here: the video thread is
                // typically frames behind (blocked writing to ffmpeg), and
                // shutdown discards video data still in flight, turning a
                // clean EOF at a frame boundary into a spurious truncated
                // payload. The video loop sees the peer's FIN itself once it
                // has drained its buffered frames.
            }
            break;
        }
        touch();
        const auto type = static_cast<AudioMessageType>(header.type);
        if (type == AudioMessageType::Abort && header.size == 0) {
            audio.aborted.store(true, std::memory_order_release);
            audio.stop.store(true, std::memory_order_release);
            // Do not shutdown the video socket here (same reason as the EOF
            // branch above): the video loop must drain its buffered frames
            // and read the peer's video-stream ABORT header itself, which
            // a shutdown would discard mid-payload.
            break;
        }
        if (type == AudioMessageType::Final) {
            if (header.size != 0) {
                logLine("error", "invalid audio final marker");
                audio.failed.store(true, std::memory_order_release);
                if (videoClient >= 0) ::shutdown(videoClient, SHUT_RDWR);
                break;
            }
            audio.finalSampleIndex.store(header.sampleIndex, std::memory_order_release);
            audio.sawFinal.store(true, std::memory_order_release);
            break;
        }
        if (type == AudioMessageType::Reset && header.size == 0) {
            resetPcmBuffer(audio, header.generation);
            continue;
        }
        if (type != AudioMessageType::Pcm || header.size == 0 ||
            header.size % sampleBytes != 0) {
            logLine("error", "invalid audio message");
            audio.failed.store(true, std::memory_order_release);
            if (videoClient >= 0) ::shutdown(videoClient, SHUT_RDWR);
            break;
        }
        payload.resize(header.size);
        if (!readExact(client, payload.data(), payload.size())) {
            logLine("error", "truncated PCM payload");
            audio.failed.store(true, std::memory_order_release);
            if (videoClient >= 0) ::shutdown(videoClient, SHUT_RDWR);
            break;
        }
        if (!writePcmChunk(audio, header.generation, header.sampleIndex,
                           payload.data(), payload.size(), sampleBytes)) {
            logLine("error", "failed to buffer PCM in temporary storage");
            audio.failed.store(true, std::memory_order_release);
            if (videoClient >= 0) ::shutdown(videoClient, SHUT_RDWR);
            break;
        }
        touch();
    }

    audio.done.store(true, std::memory_order_release);
}

bool ensureParent(const std::string& path, std::string& error) {
    namespace fs = std::filesystem;
    auto parent = fs::path(path).parent_path();
    if (parent.empty()) return true;
    std::error_code ec;
    fs::create_directories(parent, ec);
    if (ec) {
        error = "cannot create output directory: " + ec.message();
        return false;
    }
    return true;
}

bool copyFileExclusive(const std::string& source, const std::string& destination,
                       std::string& error) {
    int input = ::open(source.c_str(), O_RDONLY);
    if (input < 0) {
        error = errorMessage("open temporary video");
        return false;
    }

    int output = ::open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (output < 0) {
        error = errorMessage("create final video");
        ::close(input);
        return false;
    }

    std::vector<uint8_t> buffer(64u * 1024u);
    bool ok = true;
    for (;;) {
        ssize_t got = ::read(input, buffer.data(), buffer.size());
        if (got < 0) {
            if (errno == EINTR) continue;
            error = errorMessage("read temporary video");
            ok = false;
            break;
        }
        if (got == 0) break;
        if (!writeAll(output, buffer.data(), static_cast<size_t>(got))) {
            error = errorMessage("write final video");
            ok = false;
            break;
        }
    }

    ::close(input);
    ::close(output);
    if (!ok) removePath(destination); // never leave a partial final video
    return ok;
}

bool copyLogFile(const std::string& source, const std::string& destination,
                 std::string& error) {
    std::ifstream input(source, std::ios::binary);
    if (!input) {
        error = "cannot open temporary ffmpeg log";
        return false;
    }
    std::ofstream output(destination, std::ios::binary | std::ios::trunc);
    if (!output) {
        error = "cannot write final ffmpeg log";
        return false;
    }
    output << input.rdbuf();
    // Inserting an empty streambuf sets failbit even though the copy succeeded.
    if (output.bad()) {
        error = "cannot finish final ffmpeg log";
        return false;
    }
    return true;
}

/// Publishes one temp file to its final name without overwriting anything.
/// On the same filesystem this is an atomic hard-link plus unlink (no copy and
/// no extra space); on another filesystem or filesystems without hard links it
/// falls back to an exclusive streaming copy.
bool moveOrCopyExclusive(const std::string& source, const std::string& destination,
                         std::string& error) {
    if (::link(source.c_str(), destination.c_str()) == 0) {
        // Temp files are created private (0600); published recordings keep the
        // same readable-by-owner/group/others mode as the copy path.
        if (::chmod(destination.c_str(), 0644) != 0) {
            logLine("warn", errorMessage("chmod published video"));
        }
        if (::unlink(source.c_str()) != 0) {
            // The final link is already complete; leftover temp files are
            // removed by clearAttempt(). Do not fail the publish over cleanup.
            logLine("warn", errorMessage("unlink temporary file after publish"));
        }
        return true;
    }
    const int linkErrno = errno;
    if (linkErrno == EEXIST) {
        error = errorMessage("publish final video");
        return false;
    }
    if (linkErrno == EXDEV || linkErrno == EPERM || linkErrno == EOPNOTSUPP ||
        linkErrno == EMLINK || linkErrno == ENOSYS || linkErrno == EINVAL) {
        return copyFileExclusive(source, destination, error);
    }
    error = errorMessage("publish final video");
    return false;
}

/// Publishes the finalized temporary video to storage.
bool publishVideo(const std::string& tempVideo, const std::string& requested,
                  std::string& finalPath, std::string& error) {
    if (!ensureParent(requested, error)) return false;

    for (int attempt = 0; attempt < 100; ++attempt) {
        auto candidate = uniquePath(requested);
        std::string publishError;
        if (moveOrCopyExclusive(tempVideo, candidate, publishError)) {
            finalPath = candidate;
            return true;
        }

        std::error_code ec;
        if (!std::filesystem::exists(candidate, ec) && !ec) {
            error = publishError;
            return false;
        }
        // Someone created the name between uniquePath() and open(); try _N.
    }

    error = "could not reserve a free final filename";
    return false;
}

struct EncoderProcess {
    pid_t child = -1;
    int videoWrite = -1;
};

std::vector<char*> buildArgv(std::vector<std::string>& args) {
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (auto& arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);
    return argv;
}

bool startEncoder(const Options& opt, const Handshake& handshake,
                  const std::string& output, const std::string& logPath,
                  EncoderProcess& encoder) {
    int pipeFd[2];
    if (::pipe(pipeFd) < 0) {
        logLine("error", errorMessage("pipe"));
        return false;
    }

    // Best-effort: the default 64 KiB pipe costs hundreds of reader/writer
    // wakeups per 4K NV12 frame (~12 MB). The kernel clamps the request to
    // /proc/sys/fs/pipe-max-size and may round it up; EPERM/ENOSPC just leaves
    // the previous size in place, so never fail the session over this.
    const int requestedPipeSize = 1024 * 1024;
    const int pipeSize = ::fcntl(pipeFd[1], F_SETPIPE_SZ, requestedPipeSize);
    if (pipeSize < 0) {
        logDebug(opt, "ffmpeg pipe size request of " +
                          std::to_string(requestedPipeSize) + " bytes failed: " +
                          errorMessage("fcntl(F_SETPIPE_SZ)"));
    } else {
        logDebug(opt, "ffmpeg pipe size = " + std::to_string(pipeSize) + " bytes");
    }

    pid_t child = ::fork();
    if (child < 0) {
        logLine("error", errorMessage("fork"));
        ::close(pipeFd[0]);
        ::close(pipeFd[1]);
        return false;
    }

    if (child == 0) {
        // Temporary encoded video and ffmpeg log are private to the user.
        ::umask(0077);
        if (pipeFd[0] != STDIN_FILENO) {
            ::dup2(pipeFd[0], STDIN_FILENO);
            ::close(pipeFd[0]);
        }
        ::close(pipeFd[1]);

        int logFd = ::open(logPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (logFd >= 0) {
            ::dup2(logFd, STDERR_FILENO);
            ::close(logFd);
        }

        const std::string dimensions = std::to_string(handshake.width) + "x" +
                                       std::to_string(handshake.height);
        // Point the bundled AMF runtime at this child only (see
        // prependAmfDirToLibraryPath). NV12 system frames are accepted by
        // av1_amf directly; there is no hwupload-style filter.
        prependAmfDirToLibraryPath(opt);

        const std::string encodeOptions(
            handshake.encodeOptions, handshake.encodeOptionsLength);
        std::vector<std::string> optionTokens;
        std::string optionError;
        if (!ffmpeg_options::tokenize(encodeOptions, optionTokens, optionError)) {
            std::fprintf(stderr, "invalid encode options: %s\n", optionError.c_str());
            ::_exit(127);
        }
        std::vector<std::string> args = {
            opt.ffmpeg,
            "-hide_banner",
            "-loglevel", "warning",
            "-f", "rawvideo",
            "-pixel_format", "nv12",
            "-video_size", dimensions,
            "-framerate", std::to_string(handshake.fps),
            "-i", "pipe:0",
        };
        args.insert(args.end(), optionTokens.begin(), optionTokens.end());
        args.push_back("-an");
        // No +faststart here: this is an intermediate file that muxAudio reads
        // locally. Faststart rewrites the entire file at EOF, which for a long
        // Storage recording can exceed the graceful-stop timeout; the final
        // mux below still writes a faststart-playable MP4.
        args.push_back("-f");
        args.push_back("mp4");
        args.push_back("-y");
        args.push_back(output);

        auto argv = buildArgv(args);
        ::execvp(opt.ffmpeg.c_str(), argv.data());
        std::fprintf(stderr, "execvp failed: %s\n", std::strerror(errno));
        ::_exit(127);
    }

    ::close(pipeFd[0]);
    encoder.child = child;
    encoder.videoWrite = pipeFd[1];
    return true;
}

bool waitForPid(pid_t child, int timeoutMs, int& status) {
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeoutMs);
    for (;;) {
        if (g_cancelRequested) return false;
        pid_t result = ::waitpid(child, &status, WNOHANG);
        if (result == child) return true;
        if (result < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (SteadyClock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

/// Bounded reap. A wedged ffmpeg is killed instead of blocking the helper
/// forever; the caller treats the forced kill as a failed process.
bool reapWithTimeout(pid_t child, int timeoutMs, int& status, bool& killed) {
    killed = false;
    if (waitForPid(child, timeoutMs, status)) return true;
    if (child > 0) {
        logLine("error", "child process " + std::to_string(child) +
                            " did not exit in time; sending SIGKILL");
        ::kill(child, SIGKILL);
    }
    killed = true;
    while (::waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    return false;
}

int waitForEncoder(EncoderProcess& encoder, int timeoutMs) {
    if (encoder.child <= 0) return -1;
    int status = 0;
    bool killed = false;
    const bool reaped = reapWithTimeout(encoder.child, timeoutMs, status, killed);
    encoder.child = -1;
    if (!reaped || killed) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

int stopEncoder(EncoderProcess& encoder, bool discard) {
    if (encoder.videoWrite >= 0) {
        ::close(encoder.videoWrite);
        encoder.videoWrite = -1;
    }
    if (encoder.child > 0 && discard) ::kill(encoder.child, SIGKILL);
    return waitForEncoder(encoder, discard ? 5000 : 15000);
}

/// Muxes the finalized temporary video with the buffered PCM into a second
/// temporary file. Keeping this separate avoids a two-pipe ffmpeg deadlock
/// while both inputs are still being written.
int muxAudio(const Options& opt, const Handshake& handshake,
             const std::string& video, const std::string& audio,
             const std::string& output, const std::string& logPath,
             std::string& error) {
    pid_t child = ::fork();
    if (child < 0) {
        error = errorMessage("fork for mux");
        return -1;
    }

    if (child == 0) {
        // The temporary muxed MP4 and ffmpeg log are private to the user.
        ::umask(0077);
        int devNull = ::open("/dev/null", O_RDONLY);
        if (devNull >= 0) {
            ::dup2(devNull, STDIN_FILENO);
            ::close(devNull);
        }
        prependAmfDirToLibraryPath(opt);
        int logFd = ::open(logPath.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (logFd >= 0) {
            ::dup2(logFd, STDERR_FILENO);
            ::close(logFd);
        }

        std::vector<std::string> args = {
            opt.ffmpeg,
            "-hide_banner",
            "-loglevel", "warning",
            "-i", video,
            "-f", "f32le",
            "-ar", std::to_string(handshake.audioSampleRate),
            "-ac", std::to_string(handshake.audioChannels),
            "-i", audio,
            "-map", "0:v:0",
            "-map", "1:a:0",
            "-c:v", "copy",
            "-c:a", "flac",
            "-sample_fmt", "s32",
            "-movflags", "+faststart",
            "-f", "mp4",
            "-y", output,
        };
        auto argv = buildArgv(args);
        ::execvp(opt.ffmpeg.c_str(), argv.data());
        std::fprintf(stderr, "execvp failed: %s\n", std::strerror(errno));
        ::_exit(127);
    }

    int status = 0;
    bool killed = false;
    // Scale the timeout with the temporary video size: final muxing copies the
    // whole video once (and +faststart shifts it again). A fixed 60 s timeout
    // is too short for multi-gigabyte long recordings on slower disks. Use a
    // conservative 20 MiB/s floor plus 60 s for FLAC encoding and startup.
    uint64_t videoBytes = 0;
    {
        std::error_code sizeEc;
        videoBytes = std::filesystem::file_size(video, sizeEc);
        if (sizeEc) videoBytes = 0;
    }
    const uint64_t scaledMs = 60000ull + (videoBytes / (20ull * 1024ull * 1024ull)) * 1000ull;
    const int timeoutMs = static_cast<int>(std::min<uint64_t>(scaledMs, 24ull * 60ull * 60ull * 1000ull));
    if (!reapWithTimeout(child, timeoutMs, status, killed)) {
        error = killed ? "mux process timed out and was killed"
                       : errorMessage("waitpid for mux");
        return -1;
    }
    if (!WIFEXITED(status)) {
        error = "mux process terminated abnormally";
        return -1;
    }
    return WEXITSTATUS(status);
}

enum class Outcome {
    Completed,
    AbortedByClient,
    StreamError,
    EncoderError,
    Canceled,
};

const char* outcomeName(Outcome outcome) {
    switch (outcome) {
        case Outcome::Completed: return "completed";
        case Outcome::AbortedByClient: return "aborted";
        case Outcome::StreamError: return "stream error";
        case Outcome::EncoderError: return "encoder error";
        case Outcome::Canceled: return "canceled";
    }
    return "unknown";
}

struct WatchdogArgs {
    std::atomic<int64_t>* lastActivityMs = nullptr;
    std::atomic<bool>* stop = nullptr;
    std::atomic<bool>* finalizing = nullptr;
    std::atomic<bool>* expired = nullptr;
    int seconds = 30;
    int videoClient = -1;
    int audioClient = -1;
};

struct Session {
    const Options& opt;
    std::string plannedOutput;
    std::string statusPath;
    int client = -1;
    int audioClient = -1;
    TempAttempt buffers;
    SharedAudioState audioState;
    std::thread audioThread;
    std::thread watchdogThread;
    std::atomic<int64_t> lastActivityMs{0};
    std::atomic<bool> watchdogStop{false};
    std::atomic<bool> watchdogExpired{false};
    std::atomic<bool> finalizing{false};
    EncoderProcess encoder;
    uint64_t frameCount = 0;
    Outcome outcome = Outcome::StreamError;
    std::string reason;
    int ffmpegExit = -1;
    bool audioEnabled = false;

    explicit Session(const Options& o) : opt(o) {}
    ~Session() { cleanup(); }

    void touch() { lastActivityMs.store(nowMs(), std::memory_order_release); }

    void note(const std::string& level, const std::string& msg) { logLine(level.c_str(), msg); }

    void joinAudio() {
        audioState.stop.store(true, std::memory_order_release);
        if (audioClient >= 0) ::shutdown(audioClient, SHUT_RDWR);
        if (audioThread.joinable()) audioThread.join();
        if (audioClient >= 0) {
            ::close(audioClient);
            audioClient = -1;
        }
    }

    void stopWatchdog() {
        watchdogStop.store(true, std::memory_order_release);
        if (watchdogThread.joinable()) watchdogThread.join();
    }

    void cleanup() {
        stopWatchdog();
        if (encoder.child > 0 || encoder.videoWrite >= 0) {
            stopEncoder(encoder, true);
        }
        audioState.stop.store(true, std::memory_order_release);
        audioState.aborted.store(audioState.aborted.load(std::memory_order_acquire) ||
                                 outcome == Outcome::AbortedByClient ||
                                 outcome == Outcome::Canceled,
                                 std::memory_order_release);
        if (audioClient >= 0) ::shutdown(audioClient, SHUT_RDWR);
        if (audioThread.joinable()) audioThread.join();
        if (audioClient >= 0) {
            ::close(audioClient);
            audioClient = -1;
        }
        closeSharedPcm(audioState);
        clearAttempt(buffers);
        if (client >= 0) {
            ::close(client);
            client = -1;
        }
    }

    void startWatchdog() {
        if (opt.watchdogSeconds <= 0) return;
        WatchdogArgs args;
        args.lastActivityMs = &lastActivityMs;
        args.stop = &watchdogStop;
        args.finalizing = &finalizing;
        args.expired = &watchdogExpired;
        args.seconds = opt.watchdogSeconds;
        args.videoClient = client;
        args.audioClient = audioClient;
        watchdogThread = std::thread([args] {
            const int64_t limit = static_cast<int64_t>(args.seconds) * 1000;
            while (!args.stop->load(std::memory_order_acquire)) {
                if (!args.finalizing->load(std::memory_order_acquire)) {
                    const int64_t last = args.lastActivityMs->load(std::memory_order_acquire);
                    if (last != 0 && nowMs() - last > limit) {
                        args.expired->store(true, std::memory_order_release);
                        if (args.videoClient >= 0) ::shutdown(args.videoClient, SHUT_RDWR);
                        if (args.audioClient >= 0) ::shutdown(args.audioClient, SHUT_RDWR);
                        return;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
            }
        });
    }

    int failAfterAck(const std::string& what, Outcome why, int exitCode) {
        outcome = why;
        reason = what;
        ffmpegExit = exitCode;
        if (outcome == Outcome::Canceled || outcome == Outcome::AbortedByClient) {
            note("info", "session ended: " + std::string(outcomeName(outcome)));
            return 0;
        }
        if (outcome == Outcome::EncoderError) {
            auto diagnosticBase = diagnosticBasePath(opt, plannedOutput);
            auto diagnosticLog = diagnosticBase.empty() ? std::string() : diagnosticBase + ".ffmpeg.log";
            if (!diagnosticBase.empty()) {
                std::string ignored;
                ensureParent(diagnosticLog, ignored);
                std::string logCopyError;
                if (copyLogFile(buffers.log, diagnosticLog, logCopyError)) {
                    if (!reason.empty()) reason += "; see " + diagnosticLog;
                    else reason = "see " + diagnosticLog;
                } else {
                    if (!reason.empty()) reason += "; ";
                    reason += "could not save ffmpeg log: " + logCopyError;
                }
                writeStatus(diagnosticBase + ".status.json", false, frameCount, ffmpegExit, reason);
            }
            sendFinalStatus(client, false, frameCount, ffmpegExit, reason, plannedOutput);
            return 1;
        }
        // Stream/setup failures are reported over the live socket only.
        sendFinalStatus(client, false, frameCount, ffmpegExit, reason, plannedOutput);
        return 1;
    }
};

int run(const Options& opt) {
    installSignalHandlers();
    const auto runStart = SteadyClock::now();
    std::set<std::string> optionNames;
    std::string optionNamesError;
    if (!loadEncoderOptionNames(opt, optionNames, optionNamesError)) {
        logLine("error", optionNamesError);
        return 1;
    }
    Session session(opt);
    session.plannedOutput = uniquePath(opt.output);
    if (session.plannedOutput != opt.output) {
        logLine("info", "output already exists; using " + session.plannedOutput);
    }
    auto diagnosticBase = diagnosticBasePath(opt, session.plannedOutput);
    session.statusPath = diagnosticBase.empty() ? std::string() : diagnosticBase + ".status.json";

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(session.plannedOutput).parent_path(), ec);
    if (ec) {
        logLine("error", "cannot create output directory: " + ec.message());
        writeStatus(session.statusPath, false, 0, -1, "cannot create output directory");
        return 1;
    }
    std::error_code tempEc;
    std::filesystem::create_directories(opt.tempDir, tempEc);
    if (tempEc) {
        logLine("error", "cannot create temporary directory " + opt.tempDir + ": " + tempEc.message());
        writeStatus(session.statusPath, false, 0, -1,
                    "cannot create temporary directory " + opt.tempDir + ": " + tempEc.message());
        return 1;
    }
    cleanupStaleAttempts(opt.tempDir);

    ::signal(SIGPIPE, SIG_IGN);

    auto canceledBeforeAck = [&] {
        if (!g_cancelRequested) return false;
        logLine("info", "helper interrupted before recording started; no artifacts");
        return true;
    };

    int listener = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) {
        logLine("error", errorMessage("socket"));
        writeStatus(session.statusPath, false, 0, -1, "socket failed");
        return 1;
    }
    if (!setCloseOnExec(listener)) {
        logLine("error", errorMessage("fcntl(FD_CLOEXEC)"));
        ::close(listener);
        writeStatus(session.statusPath, false, 0, -1, "socket setup failed");
        return 1;
    }
    int reuse = 1;
    ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(opt.port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        logLine("error", errorMessage("bind"));
        ::close(listener);
        writeStatus(session.statusPath, false, 0, -1, "bind failed");
        return 1;
    }
    if (::listen(listener, 1) < 0) {
        logLine("error", errorMessage("listen"));
        ::close(listener);
        writeStatus(session.statusPath, false, 0, -1, "listen failed");
        return 1;
    }

    logLine("info", "listening on 127.0.0.1:" + std::to_string(opt.port));
    if (!waitForClient(listener, 20)) {
        ::close(listener);
        if (canceledBeforeAck()) return 1;
        logLine("error", "no client connected within 20s");
        writeStatus(session.statusPath, false, 0, -1, "client timeout");
        return 1;
    }

    session.client = ::accept(listener, nullptr, nullptr);
    ::close(listener);
    if (session.client < 0) {
        if (canceledBeforeAck()) return 1;
        logLine("error", errorMessage("accept"));
        writeStatus(session.statusPath, false, 0, -1, "accept failed");
        return 1;
    }
    if (!setCloseOnExec(session.client)) {
        if (canceledBeforeAck()) return 1;
        logLine("error", errorMessage("fcntl(FD_CLOEXEC)"));
        ::close(session.client);
        session.client = -1;
        writeStatus(session.statusPath, false, 0, -1, "accept setup failed");
        return 1;
    }

    Handshake handshake{};
    if (!readExact(session.client, &handshake, sizeof(handshake)) ||
        handshake.magic != kMagic || handshake.version != kVersion ||
        handshake.token != opt.token || handshake.width == 0 || handshake.height == 0 ||
        handshake.width % 2 != 0 || handshake.height % 2 != 0 || handshake.fps == 0 ||
        handshake.encodeOptionsLength == 0 ||
        handshake.encodeOptionsLength > kEncodeOptionsCapacity ||
        (handshake.audioSampleRate == 0
             ? handshake.audioChannels != 0
             : handshake.audioSampleRate < 8000 || handshake.audioSampleRate > 192000 ||
                   handshake.audioChannels == 0 || handshake.audioChannels > 8)) {
        if (canceledBeforeAck()) return 1;
        logLine("error", "invalid or unsupported handshake");
        sendAck(session.client, kAckRejected, "invalid or unsupported handshake");
        writeStatus(session.statusPath, false, 0, -1, "invalid handshake");
        return 1;
    }

    const std::string encodeOptions(
        handshake.encodeOptions, handshake.encodeOptionsLength);
    {
        std::vector<std::string> tokens;
        std::string optionError;
        if (!ffmpeg_options::tokenize(encodeOptions, tokens, optionError) ||
            !ffmpeg_options::validate(encodeOptions, optionNames, tokens, optionError)) {
            logLine("error", "invalid encode options: " + optionError);
            sendAck(session.client, kAckRejected, optionError);
            writeStatus(session.statusPath, false, 0, -1,
                        "invalid encode options: " + optionError);
            return 1;
        }
    }

    session.audioEnabled = handshake.audioSampleRate != 0;
    std::string bufferError;
    if (!makeAttempt(session.buffers, opt.tempDir, session.audioEnabled, bufferError)) {
        if (canceledBeforeAck()) return 1;
        logLine("error", "temporary buffer failed: " + bufferError);
        sendAck(session.client, kAckRejected, "temporary buffer failed: " + bufferError);
        writeStatus(session.statusPath, false, 0, -1, "temporary buffer failed: " + bufferError);
        return 1;
    }
    if (session.audioEnabled &&
        !openSharedPcm(session.buffers.audio, session.audioState, bufferError)) {
        if (canceledBeforeAck()) return 1;
        logLine("error", "temporary audio buffer failed: " + bufferError);
        sendAck(session.client, kAckRejected, "temporary audio buffer failed: " + bufferError);
        writeStatus(session.statusPath, false, 0, -1,
                    "temporary audio buffer failed: " + bufferError);
        return 1;
    }
    logLine("info", "buffering " + std::string(session.audioEnabled ? "video and audio" : "video") +
                        " in " + opt.tempDir + " at " + session.buffers.video);

    if (!sendAck(session.client, kAckAccepted, session.plannedOutput)) {
        if (canceledBeforeAck()) return 1;
        logLine("error", "failed to send ack");
        writeStatus(session.statusPath, false, 0, -1, "ack failed");
        return 1;
    }
    if (opt.watchdogSeconds > 0) {
        setReceiveTimeout(session.client, opt.watchdogSeconds + 1);
    }
    session.touch();

    if (session.audioEnabled) {
        int audioListener = ::socket(AF_INET, SOCK_STREAM, 0);
        if (audioListener >= 0 && !setCloseOnExec(audioListener)) {
            logLine("error", errorMessage("fcntl(FD_CLOEXEC)"));
            ::close(audioListener);
            audioListener = -1;
        }
        if (audioListener >= 0) {
            int audioReuse = 1;
            ::setsockopt(audioListener, SOL_SOCKET, SO_REUSEADDR, &audioReuse, sizeof(audioReuse));
            sockaddr_in audioAddr{};
            audioAddr.sin_family = AF_INET;
            audioAddr.sin_port = htons(opt.audioPort);
            audioAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (::bind(audioListener, reinterpret_cast<sockaddr*>(&audioAddr), sizeof(audioAddr)) < 0 ||
                ::listen(audioListener, 1) < 0) {
                logLine("error", "audio listener failed: " + std::string(std::strerror(errno)));
                ::close(audioListener);
                audioListener = -1;
            }
        }
        const AudioWaitResult audioWait = audioListener < 0
            ? AudioWaitResult::Error
            : waitForAudioClient(audioListener, session.client, 20);
        if (audioWait == AudioWaitResult::Canceled) {
            logLine("info", "recording aborted before PCM client connected; discarding footage");
            if (audioListener >= 0) ::close(audioListener);
            return 0;
        }
        if (audioWait != AudioWaitResult::Ready) {
            const char* reason = audioWait == AudioWaitResult::Timeout
                ? "no audio client connected within 20s"
                : "audio listener failed";
            logLine("error", reason);
            if (audioListener >= 0) ::close(audioListener);
            return session.failAfterAck(reason, Outcome::StreamError, -1);
        }
        session.audioClient = ::accept(audioListener, nullptr, nullptr);
        ::close(audioListener);
        if (session.audioClient < 0) {
            logLine("error", errorMessage("accept audio client"));
            return session.failAfterAck("audio accept failed", Outcome::StreamError, -1);
        }
        if (!setCloseOnExec(session.audioClient)) {
            logLine("error", errorMessage("fcntl(FD_CLOEXEC)"));
            ::close(session.audioClient);
            session.audioClient = -1;
            return session.failAfterAck("audio client setup failed", Outcome::StreamError, -1);
        }
        if (opt.watchdogSeconds > 0) {
            setReceiveTimeout(session.audioClient, opt.watchdogSeconds + 1);
        }
        session.touch();
        const std::string audioAckPath = session.plannedOutput;
        session.audioThread = std::thread([&session, handshake, audioAckPath] {
            audioReader(session.audioClient, session.client, handshake, audioAckPath,
                        session.audioState, session.lastActivityMs);
        });
        logLine("info", "accepted PCM client on 127.0.0.1:" + std::to_string(opt.audioPort));
    }

    session.startWatchdog();

    const std::string audioInfo = session.audioEnabled
        ? std::to_string(handshake.audioSampleRate) + " Hz/" +
              std::to_string(handshake.audioChannels) + " ch f32le -> 32-bit FLAC"
        : "disabled";
    const std::string pixelFormat = "nv12";
    logLine("info", "streaming " + std::to_string(handshake.width) + "x" +
                        std::to_string(handshake.height) + "@" + std::to_string(handshake.fps) +
                        " as " + pixelFormat + " av1_amf (" + encodeOptions +
                        ", audio " + audioInfo + ")");

    if (!startEncoder(opt, handshake, session.buffers.video, session.buffers.log, session.encoder)) {
        return session.failAfterAck("could not start ffmpeg", Outcome::EncoderError, -1);
    }

    const size_t expected = frameBytes(handshake);
    std::vector<uint8_t> frame(expected);
    bool sawFinal = false;
    FinishRequest finish{};
    double firstFrameMs = -1.0;
    const auto receiveStart = SteadyClock::now();

    auto failStream = [&](const std::string& msg) {
        session.outcome = Outcome::StreamError;
        session.reason = msg;
    };
    auto failEncoder = [&](const std::string& msg) {
        session.outcome = Outcome::EncoderError;
        session.reason = msg;
    };

    for (;;) {
        if (g_cancelRequested) {
            session.outcome = Outcome::Canceled;
            session.reason = "helper interrupted";
            break;
        }
        if (session.watchdogExpired.load(std::memory_order_acquire)) {
            failStream("watchdog timeout: client stopped sending data");
            break;
        }
        FrameHeader header{};
        if (!readExact(session.client, &header, sizeof(header))) {
            if (g_cancelRequested) session.outcome = Outcome::Canceled;
            else if (session.watchdogExpired.load(std::memory_order_acquire))
                failStream("watchdog timeout: client stopped sending data");
            else if (session.audioState.aborted.load(std::memory_order_acquire))
                session.outcome = Outcome::AbortedByClient;
            else failStream("video stream closed before an explicit FINAL");
            break;
        }
        session.touch();

        const bool zeroControl = header.size == 0;
        if (header.index == kResetFrameIndex && header.size == sizeof(uint32_t)) {
            uint32_t generation = 0;
            if (!readExact(session.client, &generation, sizeof(generation))) {
                failStream("truncated discard generation");
                break;
            }
            logLine("info", "discarding attempt after " + std::to_string(session.frameCount) + " frames");
            session.audioState.paused.store(true, std::memory_order_release);
            stopEncoder(session.encoder, true);
            closeSharedPcm(session.audioState);
            clearAttempt(session.buffers);

            if (opt.testFailRestart) {
                logLine("error", "test-fail-restart: simulating restart failure");
                sendAck(session.client, kAckRejected, {});
                session.outcome = Outcome::EncoderError;
                session.reason = "simulated restart failure";
                break;
            }

            std::string restartError;
            if (!makeAttempt(session.buffers, opt.tempDir, session.audioEnabled, restartError)) {
                logLine("error", "failed to allocate temporary buffer after discard: " + restartError);
                sendAck(session.client, kAckRejected, {});
                session.outcome = Outcome::EncoderError;
                session.reason = "failed to allocate temporary buffer after discard: " + restartError;
                break;
            }
            if (session.audioEnabled &&
                !openSharedPcm(session.buffers.audio, session.audioState, restartError)) {
                logLine("error", "failed to reset temporary audio buffer: " + restartError);
                sendAck(session.client, kAckRejected, {});
                session.outcome = Outcome::EncoderError;
                session.reason = "failed to reset temporary audio buffer: " + restartError;
                break;
            }
            if (session.audioEnabled) {
                resetPcmBuffer(session.audioState, generation);
                session.audioState.paused.store(false, std::memory_order_release);
            }

            session.plannedOutput = uniquePath(opt.output);
            if (session.plannedOutput != opt.output) {
                logLine("info", "next output will be " + session.plannedOutput);
            }
            auto nextDiagnosticBase = diagnosticBasePath(opt, session.plannedOutput);
            session.statusPath = nextDiagnosticBase.empty()
                ? std::string() : nextDiagnosticBase + ".status.json";
            session.frameCount = 0;
            session.outcome = Outcome::StreamError;
            session.reason.clear();

            if (!startEncoder(opt, handshake, session.buffers.video, session.buffers.log, session.encoder)) {
                logLine("error", "failed to restart ffmpeg after discard");
                sendAck(session.client, kAckRejected, {});
                session.outcome = Outcome::EncoderError;
                session.reason = "failed to restart ffmpeg after discard";
                break;
            }
            if (!sendAck(session.client, kAckAccepted, session.plannedOutput)) {
                logLine("error", "failed to send discard ack");
                stopEncoder(session.encoder, true);
                session.outcome = Outcome::StreamError;
                session.reason = "failed to send discard ack";
                break;
            }
            session.touch();
            continue;
        }

        if (zeroControl && header.index == kAbortFrameIndex) {
            logLine("info", "recording aborted; discarding buffered footage");
            session.outcome = Outcome::AbortedByClient;
            session.audioState.aborted.store(true, std::memory_order_release);
            session.audioState.stop.store(true, std::memory_order_release);
            if (session.audioClient >= 0) ::shutdown(session.audioClient, SHUT_RDWR);
            break;
        }

        if (header.index == kFinalFrameIndex && header.size == sizeof(FinishRequest)) {
            if (!readExact(session.client, &finish, sizeof(finish))) {
                failStream("truncated FINAL request");
                break;
            }
            sawFinal = true;
            session.outcome = Outcome::Completed;
            session.touch();
            break;
        }
        if (zeroControl && header.index == kFinalFrameIndex) {
            failStream("FINAL missing v9 frame/sample counts");
            break;
        }
        if (header.size == 0) {
            failStream("unexpected control message on the video stream");
            break;
        }

        if (header.size != expected || header.index != session.frameCount) {
            failStream("unexpected video frame message (size " +
                       std::to_string(header.size) + ", index " +
                       std::to_string(header.index) + ", expected " +
                       std::to_string(session.frameCount) + ")");
            break;
        }
        if (!readExact(session.client, frame.data(), expected)) {
            failStream("truncated frame payload");
            break;
        }
        if (!writeAll(session.encoder.videoWrite, frame.data(), frame.size())) {
            failEncoder("ffmpeg closed its video input early");
            break;
        }
        if (session.frameCount == 0) firstFrameMs = elapsedMs(runStart);
        ++session.frameCount;
        session.touch();
    }

    const auto receiveEnd = SteadyClock::now();
    session.finalizing.store(true, std::memory_order_release);
    const bool graceful = session.outcome == Outcome::Completed;
    if (!graceful) {
        // Every failure path discards: never give ffmpeg a chance to finalize
        // and never wait forever for an audio stream that already failed.
        session.audioState.stop.store(true, std::memory_order_release);
        if (session.audioClient >= 0) ::shutdown(session.audioClient, SHUT_RDWR);
    }
    session.ffmpegExit = stopEncoder(session.encoder, !graceful);
    const auto encoderDone = SteadyClock::now();

    if (session.audioThread.joinable()) session.audioThread.join();
    if (session.audioClient >= 0) {
        ::close(session.audioClient);
        session.audioClient = -1;
    }
    const auto audioDone = SteadyClock::now();
    closeSharedPcm(session.audioState);
    {
        std::lock_guard<std::mutex> lock(session.audioState.mutex);
        logLine("info", "PCM buffered: " + std::to_string(session.audioState.writtenSamples) +
                            " samples, stale " + std::to_string(session.audioState.staleSamples) +
                            ", gap " + std::to_string(session.audioState.gapSamples));
    }

    const bool audioAborted = session.audioState.aborted.load(std::memory_order_acquire);
    if (audioAborted && session.outcome != Outcome::Canceled) {
        session.outcome = Outcome::AbortedByClient;
    }

    if (session.outcome != Outcome::AbortedByClient && session.outcome != Outcome::Canceled) {
        if (session.watchdogExpired.load(std::memory_order_acquire)) {
            session.outcome = Outcome::StreamError;
            if (session.reason.empty()) session.reason = "watchdog timeout: client stopped sending data";
        }
        if (g_cancelRequested) {
            session.outcome = Outcome::Canceled;
            session.reason = "helper interrupted";
        }
        if (session.audioState.failed.load(std::memory_order_acquire)) {
            session.outcome = Outcome::StreamError;
            if (session.reason.empty()) {
                if (session.audioState.writeErrno.load(std::memory_order_acquire) == ENOSPC) {
                    session.reason = "temporary storage full while buffering PCM in " + opt.tempDir;
                } else {
                    session.reason = "audio stream transfer failed";
                }
            }
        }
        if (session.ffmpegExit != 0) {
            if (session.outcome == Outcome::StreamError && session.reason.empty()) {
                session.outcome = Outcome::EncoderError;
            } else if (session.outcome != Outcome::StreamError) {
                session.outcome = Outcome::EncoderError;
            }
            if (session.reason.empty()) {
                const std::string exitReason =
                    "ffmpeg exited with code " + std::to_string(session.ffmpegExit);
                if (temporaryStorageFull(opt.tempDir)) {
                    session.reason = "temporary storage full in " + opt.tempDir + ": " + exitReason;
                } else {
                    session.reason = exitReason;
                }
            } else {
                session.reason += "; ffmpeg exited with code " + std::to_string(session.ffmpegExit);
            }
        }
        if (session.outcome != Outcome::StreamError && session.outcome != Outcome::EncoderError) {
            if (!sawFinal) {
                session.outcome = Outcome::StreamError;
                if (session.reason.empty()) session.reason = "video stream closed before an explicit FINAL";
            } else if (finish.frames != session.frameCount) {
                session.outcome = Outcome::StreamError;
                session.reason = "FINAL frame count mismatch: expected " +
                                 std::to_string(finish.frames) + " got " +
                                 std::to_string(session.frameCount);
            } else if (session.audioEnabled) {
                bool sawAudioFinal = session.audioState.sawFinal.load(std::memory_order_acquire);
                uint64_t audioFinalSamples = session.audioState.finalSampleIndex.load(std::memory_order_acquire);
                const uint64_t receivedSamples =
                    session.audioState.expectedSample.load(std::memory_order_acquire);
                if (!sawAudioFinal) {
                    session.outcome = Outcome::StreamError;
                    session.reason = "audio stream missing FINAL marker";
                } else if (audioFinalSamples != finish.audioSamples) {
                    session.outcome = Outcome::StreamError;
                    session.reason = "FINAL audio sample mismatch: video FINAL expected " +
                                     std::to_string(finish.audioSamples) +
                                     " audio FINAL reported " + std::to_string(audioFinalSamples);
                } else if (receivedSamples != finish.audioSamples) {
                    session.outcome = Outcome::StreamError;
                    session.reason = "FINAL audio sample mismatch: expected " +
                                     std::to_string(finish.audioSamples) + " received " +
                                     std::to_string(receivedSamples);
                }
            } else if (finish.audioSamples != 0) {
                session.outcome = Outcome::StreamError;
                session.reason = "FINAL audio sample mismatch: audio disabled but FINAL expected " +
                                 std::to_string(finish.audioSamples);
            }
        }
    }

    bool ok = session.outcome != Outcome::AbortedByClient &&
              session.outcome != Outcome::Canceled &&
              session.outcome != Outcome::StreamError &&
              session.outcome != Outcome::EncoderError &&
              sawFinal && session.ffmpegExit == 0;

    const auto muxStart = SteadyClock::now();
    if (ok && session.audioEnabled) {
        std::string muxError;
        int muxExit = muxAudio(opt, handshake, session.buffers.video, session.buffers.audio,
                               session.buffers.mixed, session.buffers.log, muxError);
        if (muxExit != 0) {
            ok = false;
            session.outcome = Outcome::EncoderError;
            session.reason = muxError.empty()
                ? "audio mux exited with code " + std::to_string(muxExit)
                : muxError + "; audio mux exited with code " + std::to_string(muxExit);
        } else {
            logLine("info", "muxed PCM into temporary file " + session.buffers.mixed);
            // The encoded video and raw PCM are no longer needed. Removing
            // them now keeps peak temp usage down, especially when publish
            // has to fall back to a cross-filesystem copy.
            removePath(session.buffers.video);
            removePath(session.buffers.audio);
            session.buffers.video.clear();
            session.buffers.audio.clear();
        }
    }
    const auto muxEnd = SteadyClock::now();

    std::string finalPath;
    const auto publishStart = SteadyClock::now();
    if (ok) {
        const std::string& source = session.audioEnabled ? session.buffers.mixed : session.buffers.video;
        std::string publishError;
        if (!publishVideo(source, session.plannedOutput, finalPath, publishError)) {
            ok = false;
            session.outcome = Outcome::EncoderError;
            session.reason = publishError;
            finalPath = uniquePath(session.plannedOutput);
        }
    } else {
        finalPath = uniquePath(session.plannedOutput);
    }
    const auto publishEnd = SteadyClock::now();

    // Save ffmpeg diagnostics only for encoder/publish failures, and keep them
    // outside the user's recording directory. Successful recordings have no
    // status or log sidecars; stream failures and aborts leave no artifacts.
    std::string finalLogPath;
    std::string logCopyError;
    const auto logCopyStart = SteadyClock::now();
    if (!ok && session.outcome == Outcome::EncoderError) {
        const auto diagnosticBase = diagnosticBasePath(opt, session.plannedOutput);
        if (!diagnosticBase.empty()) {
            finalLogPath = diagnosticBase + ".ffmpeg.log";
            std::string ignored;
            ensureParent(finalLogPath, ignored);
            if (copyLogFile(session.buffers.log, finalLogPath, logCopyError)) {
                if (!session.reason.empty()) session.reason += "; see " + finalLogPath;
                else session.reason = "see " + finalLogPath;
            } else {
                if (!session.reason.empty()) session.reason += "; ";
                session.reason += "could not save ffmpeg log: " + logCopyError;
            }
        }
    }
    const auto logCopyEnd = SteadyClock::now();

    if (opt.debugTiming) {
        logLine("info",
                "timing: startup=" + formatMs(spanMs(runStart, receiveStart)) +
                " ms first_frame=" +
                formatMs(firstFrameMs >= 0.0 ? firstFrameMs : -1.0) +
                " ms receive=" + formatMs(spanMs(receiveStart, receiveEnd)) +
                " ms stop_encoder=" + formatMs(spanMs(receiveEnd, encoderDone)) +
                " ms audio_join=" + formatMs(spanMs(encoderDone, audioDone)) +
                " ms mux=" + formatMs(spanMs(muxStart, muxEnd)) +
                " ms publish=" + formatMs(spanMs(publishStart, publishEnd)) +
                " ms log_copy=" + formatMs(spanMs(logCopyStart, logCopyEnd)) +
                " ms finalize=" + formatMs(spanMs(receiveEnd, publishEnd)) +
                " ms total=" + formatMs(elapsedMs(runStart)) + " ms");
    }

    logLine(ok ? "info" : "error",
            "finished frames=" + std::to_string(session.frameCount) +
            " ffmpeg_exit=" + std::to_string(session.ffmpegExit) +
            " outcome=" + outcomeName(session.outcome) +
            (session.reason.empty() ? std::string() : " reason=" + session.reason) +
            " stored=" + (ok ? finalPath : "none"));

    if (ok) {
        sendFinalStatus(session.client, true, session.frameCount, session.ffmpegExit, session.reason, finalPath);
        return 0;
    }

    if (session.outcome == Outcome::AbortedByClient || session.outcome == Outcome::Canceled) {
        // Explicit abort/cancel: no artifacts.
        return 0;
    }

    if (session.outcome == Outcome::EncoderError) {
        writeStatus(session.statusPath, false, session.frameCount,
                    session.ffmpegExit, session.reason);
        sendFinalStatus(session.client, false, session.frameCount, session.ffmpegExit,
                        session.reason, finalPath);
        return 1;
    }

    // Stream failure: report over the live socket only, never via artifacts.
    sendFinalStatus(session.client, false, session.frameCount, session.ffmpegExit,
                    session.reason, session.plannedOutput);
    return 1;
}

} // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parseArgs(argc, argv, opt)) {
        std::fprintf(stderr, "invalid arguments; try --help\n");
        return 2;
    }
    if (opt.validateOnly) {
        return runOptionsValidation(opt);
    }
    openSessionLog(opt.log);
    return run(opt);
}

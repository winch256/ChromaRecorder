#!/usr/bin/env bash
# Helper protocol matrix for docs/TESTING.md sections 2-3.
#
# Defaults to running helper/bin directly on the host. Set USE_FLATPAK=1 to run
# inside the configured Bottles sandbox instead, matching the in-game launch
# environment; that mode stages a fresh copy of helper/bin into the bottle at
# startup, so no install step is needed after rebuilding. Override either
# default with HELPER_TEST_BIN=/path:
#
#   ./scripts/run-helper-tests.sh
#   USE_FLATPAK=1 ./scripts/run-helper-tests.sh
#   HELPER_TEST_BIN=/tmp/helper ./scripts/run-helper-tests.sh
#
# Failure cases: drop-without-final, kill-after, hung-client,
# final-count-mismatch, and reset-path fault injection.
#
# Requirements: an AMD GPU with AV1 AMF support, bundled ffmpeg + AMF runtime
# in helper/bin (run ./container/build-helper.sh and ./container/build-ffmpeg.sh
# first), AMF-visible Vulkan, and /dev/shm.
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$HERE/../container/env.sh"

STAMP="$(date +%Y%m%d-%H%M%S)"
OUTDIR="${HELPER_TEST_OUTDIR:-$OUTPUT_DIR/helper-tests-$STAMP}"
LOGDIR="${HELPER_TEST_LOGDIR:-/tmp/opencode/helper-tests-$STAMP}"
USE_FLATPAK="${USE_FLATPAK:-0}"

# Host runs test helper/bin directly. The sandbox cannot see helper/bin, so
# Flatpak mode stages a fresh copy into the bottle (always refreshed) and
# tests that copy. HELPER_TEST_BIN overrides either default.
if [ -n "${HELPER_TEST_BIN:-}" ]; then
    HELPER_PATH="$HELPER_TEST_BIN"
elif [ "$USE_FLATPAK" = "1" ]; then
    HELPER_PATH="$BOTTLE_PREFIX/drive_c/chromarecorder-helper-tests/chromarecorder-helper"
    if [ ! -x "$HELPER_BUILD" ]; then
        echo "Missing helper: $HELPER_BUILD" >&2
        echo "Run ./container/build-helper.sh first." >&2
        exit 1
    fi
    mkdir -p "$(dirname "$HELPER_PATH")"
    if ! install -m 0755 "$HELPER_BUILD" "$HELPER_PATH"; then
        echo "Failed to stage helper at $HELPER_PATH" >&2
        exit 1
    fi
    # Stage the bundled ffmpeg + AMF runtime next to the helper; the sandbox
    # cannot reliably see helper/bin on the host.
    for artifact in chromarecorder-ffmpeg libamfrt64.so.1 libamdenc64.so; do
        src="$RECORDER_ROOT/helper/bin/$artifact"
        if [ ! -f "$src" ]; then
            echo "Missing bundled artifact: $src" >&2
            echo "Run ./container/build-ffmpeg.sh first." >&2
            exit 1
        fi
        install -m 0755 "$src" "$(dirname "$HELPER_PATH")/$artifact"
    done
    FFMPEG_PATH="$(dirname "$HELPER_PATH")/chromarecorder-ffmpeg"
    AMF_DIR="$(dirname "$HELPER_PATH")"
else
    HELPER_PATH="$HELPER_BUILD"
    FFMPEG_PATH="$FFMPEG_BUILD"
    AMF_DIR="$RECORDER_ROOT/helper/bin"
fi
# An explicit HELPER_TEST_BIN override keeps pointing at its own directory.
if [ -n "${HELPER_TEST_BIN:-}" ]; then
    FFMPEG_PATH="${FFMPEG_PATH:-$FFMPEG_BUILD}"
    AMF_DIR="$(dirname "$FFMPEG_PATH")"
fi

DIAGDIR="$OUTDIR/diagnostics"
mkdir -p "$OUTDIR" "$LOGDIR" "$DIAGDIR"

if [ ! -x "$HELPER_PATH" ]; then
    echo "Missing helper: $HELPER_PATH" >&2
    echo "Run ./container/build-helper.sh first." >&2
    exit 1
fi

echo "helper: $HELPER_PATH"

HELPER_CMD=("$HELPER_PATH")
if [ "$USE_FLATPAK" = "1" ]; then
    HELPER_CMD=(flatpak run --command="$HELPER_PATH" "$BOTTLE_APP_ID")
fi

PASS=0
FAIL=0
HELPER_PID=""
HELPER_LOG=""

pass() { echo "PASS $1"; PASS=$((PASS + 1)); }
fail() { echo "FAIL $1${2:+ ($2)}"; FAIL=$((FAIL + 1)); }

# Shared by launch_helper and run_client so both sides send the same encode
# options. The defaults mirror the mod setting: Balance + CAQ + motion boost,
# QVBR level 30, pre-analysis on, gop 120.
ENCODER_PRESET=balanced
ENCODER_CAQ=caq
ENCODER_BOOST=1
make_encode_options() {
    local quality=$1 gop=$2
    printf '%s' "-c:v av1_amf -usage transcoding -quality ${ENCODER_PRESET} -rc qvbr -qvbr_quality_level ${quality} -preanalysis true -g ${gop} -aq_mode ${ENCODER_CAQ} -high_motion_quality_boost_enable ${ENCODER_BOOST}"
}

# Ask the kernel for two unused loopback ports. The sockets close when Python
# exits; the tiny bind race is acceptable for a local test matrix.
pick_ports() {
    python3 - <<'PY'
import socket
sockets = []
ports = []
for _ in range(2):
    sock = socket.socket()
    sock.bind(("127.0.0.1", 0))
    sockets.append(sock)
    ports.append(sock.getsockname()[1])
print(ports[0], ports[1])
PY
}

launch_helper() {
    local out=$1 width=$2 height=$3 quality=$4 gop=$5
    shift 5
    read -r PORT AUDIO_PORT <<<"$(pick_ports)"
    HELPER_LOG="$LOGDIR/$(basename "$out").helper.log"
    "${HELPER_CMD[@]}" \
        --port "$PORT" --audio-port "$AUDIO_PORT" --token 123456789 \
        --width "$width" --height "$height" --fps 60 --codec 2 \
        --output "$out" --diagnostics-dir "$DIAGDIR" --ffmpeg "$FFMPEG_PATH" \
        --amf-dir "$AMF_DIR" --debug-timing "$@" \
        >"$HELPER_LOG" 2>&1 &
    HELPER_PID=$!
}

run_client() {
    local out=$1 width=$2 height=$3 frames=$4 quality=$5 gop=$6
    shift 6
    python3 "$HERE/helper-selftest.py" \
        --port "$PORT" --audio-port "$AUDIO_PORT" --token 123456789 \
        --width "$width" --height "$height" --fps 60 --codec 2 \
        --encode-options "$(make_encode_options "$quality" "$gop")" \
        --frames "$frames" --audio-rate 48000 --audio-channels 2 \
        --output "$out" "$@"
}

wait_helper() {
    local timeout=${1:-60}
    local deadline=$((SECONDS + timeout))
    while kill -0 "$HELPER_PID" 2>/dev/null; do
        if [ "$SECONDS" -ge "$deadline" ]; then
            kill -KILL "$HELPER_PID" 2>/dev/null || true
            wait "$HELPER_PID" 2>/dev/null || true
            return 124
        fi
        sleep 0.05
    done
    wait "$HELPER_PID"
}

check_success() {
    local name=$1 out=$2 frames=$3
    local stem=${out##*/}
    stem=${stem%.mp4}
    wait_helper 120
    local code=$?
    if [ "$code" -eq 0 ] \
        && [ -f "$out" ] \
        && [ ! -e "$out.status.json" ] \
        && [ ! -e "$out.ffmpeg.log" ] \
        && [ -z "$(ls "$DIAGDIR/$stem"_* 2>/dev/null || true)" ] \
        && grep -q "finished frames=$frames" "$HELPER_LOG" 2>/dev/null; then
        pass "$name"
        grep -o 'timing:.*' "$HELPER_LOG" | sed 's/^/      /'
    else
        fail "$name" "helper exit $code; see $HELPER_LOG"
    fi
}

check_abort() {
    local name=$1 out=$2
    local stem=${out##*/}
    stem=${stem%.mp4}
    wait_helper 60
    local code=$?
    if [ "$code" -eq 0 ] \
        && [ ! -e "$out" ] \
        && [ ! -e "$out.status.json" ] \
        && [ ! -e "$out.ffmpeg.log" ] \
        && [ -z "$(ls "$DIAGDIR/$stem"_* 2>/dev/null || true)" ] \
        && grep -q "recording aborted" "$HELPER_LOG" 2>/dev/null; then
        pass "$name"
    else
        fail "$name" "helper exit $code; artifacts: $(ls "$out"* 2>/dev/null | tr '\n' ' ')"
    fi
}

check_no_artifacts() {
    local name=$1 out=$2 expected=$3 pattern=${4:-}
    local stem=${out##*/}
    stem=${stem%.mp4}
    wait_helper 60
    local code=$?
    local artifacts diag_artifacts
    artifacts="$(ls "$out"* 2>/dev/null | tr '\n' ' ' || true)"
    diag_artifacts="$(ls "$DIAGDIR/$stem"_* 2>/dev/null | tr '\n' ' ' || true)"
    if [ "$code" -eq "$expected" ] \
        && [ -z "$artifacts" ] \
        && [ -z "$diag_artifacts" ] \
        && { [ -z "$pattern" ] || grep -q -- "$pattern" "$HELPER_LOG" 2>/dev/null; }; then
        pass "$name"
    else
        fail "$name" "helper exit $code (expected $expected); artifacts: $artifacts; see $HELPER_LOG"
    fi
}

run_success_case() {
    local name=$1 expected=$2 width=$3 height=$4 frames=$5 quality=$6 gop=$7
    shift 7
    local out="$OUTDIR/$name-$STAMP.mp4"
    launch_helper "$out" "$width" "$height" "$quality" "$gop"
    run_client "$out" "$width" "$height" "$frames" "$quality" "$gop" "$@" >/dev/null
    check_success "$name" "$out" "$expected"
}

# --- Successful encodes -----------------------------------------------------
run_success_case "1080p60-audio" 120 1920 1080 120 20 120
run_success_case "1080p60-video" 120 1920 1080 120 20 120 --no-audio
run_success_case "1080p60-nv12" 120 1920 1080 120 20 120
run_success_case "4k60-nv12" 60 3840 2160 60 20 120 --no-audio
run_success_case "audio-lead" 120 640 360 120 20 120 --audio-lead
run_success_case "double-reset" 60 640 360 120 20 120 --reset-after 30 --reset-after 60
run_success_case "double-reset-nv12" 60 640 360 120 20 120 --reset-after 30 --reset-after 60
run_success_case "extreme-low" 120 640 360 120 1 30
run_success_case "extreme-high" 120 640 360 120 51 600

run_encoder_case() {
    local name=$1 expected=$2 width=$3 height=$4 frames=$5 quality=$6 gop=$7
    local preset=$8 caq=${9} boost=${10}
    case "$preset" in
        0) ENCODER_PRESET=speed ;;
        1) ENCODER_PRESET=balanced ;;
        2) ENCODER_PRESET=quality ;;
        3) ENCODER_PRESET=high_quality ;;
    esac
    if [ "$caq" = "1" ]; then ENCODER_CAQ=caq; else ENCODER_CAQ=none; fi
    ENCODER_BOOST=$boost
    run_success_case "$name" "$expected" "$width" "$height" "$frames" "$quality" "$gop" --no-audio
    local marker
    marker="$(make_encode_options "$quality" "$gop")"
    if grep -qF -- "$marker" "$HELPER_LOG" 2>/dev/null; then
        pass "$name-encoder-settings"
    else
        fail "$name-encoder-settings" "missing '$marker' in $HELPER_LOG"
    fi
    ENCODER_PRESET=balanced
    ENCODER_CAQ=caq
    ENCODER_BOOST=1
}
run_encoder_case "encoder-speed" 30 640 360 30 20 120 0 0 0
run_encoder_case "encoder-balance" 30 640 360 30 20 120 1 1 1
run_encoder_case "encoder-quality" 30 640 360 30 20 120 2 1 1
run_encoder_case "encoder-high" 30 640 360 30 20 120 3 0 1

# --- Explicit abort: no artifacts ------------------------------------------
ABORT_OUT="$OUTDIR/abort-$STAMP.mp4"
launch_helper "$ABORT_OUT" 640 360 20 120
run_client "$ABORT_OUT" 640 360 120 20 120 --abort >/dev/null
check_abort "abort" "$ABORT_OUT"

# --- Failure cases: no partial publish, no artifacts ------------------------
DROP_AUDIO_OUT="$OUTDIR/drop-audio-$STAMP.mp4"
launch_helper "$DROP_AUDIO_OUT" 640 360 20 120
run_client "$DROP_AUDIO_OUT" 640 360 120 20 120 --drop-without-final >/dev/null 2>&1 || true
check_no_artifacts "drop-without-final-audio" "$DROP_AUDIO_OUT" 1 "closed before an explicit FINAL"

DROP_VIDEO_OUT="$OUTDIR/drop-video-$STAMP.mp4"
launch_helper "$DROP_VIDEO_OUT" 640 360 20 120
run_client "$DROP_VIDEO_OUT" 640 360 120 20 120 --no-audio --drop-without-final >/dev/null 2>&1 || true
check_no_artifacts "drop-without-final-video" "$DROP_VIDEO_OUT" 1 "closed before an explicit FINAL"

KILL_OUT="$OUTDIR/kill-after-$STAMP.mp4"
launch_helper "$KILL_OUT" 640 360 20 120
run_client "$KILL_OUT" 640 360 120 20 120 --kill-after 20 >/dev/null 2>&1 || true
check_no_artifacts "kill-after" "$KILL_OUT" 1

HUNG_OUT="$OUTDIR/hung-client-$STAMP.mp4"
launch_helper "$HUNG_OUT" 640 360 20 120 --watchdog-seconds 2
run_client "$HUNG_OUT" 640 360 1 20 120 --hung-client 5 >/dev/null 2>&1 || true
check_no_artifacts "hung-client" "$HUNG_OUT" 1 "watchdog timeout"

MISMATCH_FRAMES_OUT="$OUTDIR/mismatch-frames-$STAMP.mp4"
launch_helper "$MISMATCH_FRAMES_OUT" 640 360 20 120
run_client "$MISMATCH_FRAMES_OUT" 640 360 30 20 120 --final-count-mismatch frames >/dev/null 2>&1 || true
check_no_artifacts "final-count-mismatch-frames" "$MISMATCH_FRAMES_OUT" 1 "frame count mismatch"

MISMATCH_AUDIO_OUT="$OUTDIR/mismatch-audio-$STAMP.mp4"
launch_helper "$MISMATCH_AUDIO_OUT" 640 360 20 120
run_client "$MISMATCH_AUDIO_OUT" 640 360 30 20 120 --final-count-mismatch audio >/dev/null 2>&1 || true
check_no_artifacts "final-count-mismatch-audio" "$MISMATCH_AUDIO_OUT" 1 "audio sample mismatch"

# Fault injection: the helper's ffmpeg restart fails after a discard. It must
# exit without std::terminate and without publishing a partial MP4.
RESET_FAIL_OUT="$OUTDIR/reset-failure-$STAMP.mp4"
RESET_FAIL_STATUS="$DIAGDIR/reset-failure-${STAMP}_123456789.status.json"
launch_helper "$RESET_FAIL_OUT" 640 360 20 120 --test-fail-restart
run_client "$RESET_FAIL_OUT" 640 360 120 20 120 --reset-after 10 >/dev/null 2>&1 || true
wait_helper 60
RESET_CODE=$?
if [ "$RESET_CODE" -eq 1 ] && [ ! -e "$RESET_FAIL_OUT" ] \
    && [ -f "$RESET_FAIL_STATUS" ]; then
    pass "reset-path-failure"
else
    fail "reset-path-failure" "helper exit $RESET_CODE; see $HELPER_LOG"
fi

# --- Storage-backed temporary buffers --------------------------------------
STORAGE_TMP="$OUTDIR/tmp-storage-$STAMP"
mkdir -p "$STORAGE_TMP"
# Stale crash debris older than 24h is swept; a fresh file is left alone.
touch -d '2 days ago' "$STORAGE_TMP/chromarecorder-stale-old"
: > "$STORAGE_TMP/chromarecorder-fresh-keep"

STORAGE_AUDIO_OUT="$OUTDIR/storage-audio-$STAMP.mp4"
launch_helper "$STORAGE_AUDIO_OUT" 640 360 20 120 --temp-dir "$STORAGE_TMP"
run_client "$STORAGE_AUDIO_OUT" 640 360 120 20 120 >/dev/null
check_success "storage-audio" "$STORAGE_AUDIO_OUT" 120
STORAGE_LEFTOVERS="$(find "$STORAGE_TMP" -maxdepth 1 -name 'chromarecorder-*' ! -name 'chromarecorder-fresh-keep' -print)"
if [ -z "$STORAGE_LEFTOVERS" ] \
    && [ ! -e "$STORAGE_TMP/chromarecorder-stale-old" ] \
    && [ -e "$STORAGE_TMP/chromarecorder-fresh-keep" ] \
    && [ -f "$STORAGE_AUDIO_OUT" ] \
    && grep -q 'muxed PCM into temporary file' "$HELPER_LOG"; then
    pass "storage-cleanup-and-stale-sweep"
else
    fail "storage-cleanup-and-stale-sweep" "leftovers: $STORAGE_LEFTOVERS"
fi
rm -f "$STORAGE_TMP/chromarecorder-fresh-keep"

STORAGE_VIDEO_OUT="$OUTDIR/storage-video-$STAMP.mp4"
launch_helper "$STORAGE_VIDEO_OUT" 640 360 20 120 --temp-dir "$STORAGE_TMP"
run_client "$STORAGE_VIDEO_OUT" 640 360 120 20 120 --no-audio >/dev/null
check_success "storage-video" "$STORAGE_VIDEO_OUT" 120

STORAGE_ABORT_OUT="$OUTDIR/storage-abort-$STAMP.mp4"
launch_helper "$STORAGE_ABORT_OUT" 640 360 20 120 --temp-dir "$STORAGE_TMP"
run_client "$STORAGE_ABORT_OUT" 640 360 120 20 120 --abort >/dev/null
check_abort "storage-abort" "$STORAGE_ABORT_OUT"
STORAGE_ABORT_LEFTOVERS="$(find "$STORAGE_TMP" -maxdepth 1 -name 'chromarecorder-*' -print)"
if [ -z "$STORAGE_ABORT_LEFTOVERS" ]; then
    pass "storage-abort-cleanup"
else
    fail "storage-abort-cleanup" "$STORAGE_ABORT_LEFTOVERS"
fi

# An unusable temporary directory is rejected before accept.
BAD_TEMP_FILE="$OUTDIR/not-a-dir-$STAMP"
: > "$BAD_TEMP_FILE"
BAD_TEMP_OUT="$OUTDIR/bad-temp-$STAMP.mp4"
BAD_TEMP_STATUS="$DIAGDIR/bad-temp-${STAMP}_123456789.status.json"
launch_helper "$BAD_TEMP_OUT" 640 360 20 120 --temp-dir "$BAD_TEMP_FILE"
wait_helper 30
BAD_TEMP_CODE=$?
if [ "$BAD_TEMP_CODE" -eq 1 ] \
    && [ ! -e "$BAD_TEMP_OUT" ] \
    && [ -f "$BAD_TEMP_STATUS" ] \
    && grep -q 'cannot create temporary directory' "$HELPER_LOG"; then
    pass "invalid-temp-dir-rejected"
else
    fail "invalid-temp-dir-rejected" "helper exit $BAD_TEMP_CODE; see $HELPER_LOG"
fi
rm -f "$BAD_TEMP_FILE"

# --- Invalid settings rejected before recording ----------------------------
VALID_CLI_ARGS=(
    --port 27183 --audio-port 27184 --token 123456789
    --width 640 --height 360 --fps 60 --codec 2
    --output "$OUTDIR/invalid-$STAMP.mp4"
)
reject_invalid_cli() {
    local name=$1
    shift
    local code=0
    timeout 5 "${HELPER_CMD[@]}" "${VALID_CLI_ARGS[@]}" "$@" >/dev/null 2>&1 || code=$?
    if [ "$code" -eq 2 ]; then
        pass "$name"
    else
        fail "$name" "helper exit $code (expected 2)"
    fi
}
reject_invalid_cli "unknown-argument-rejected" --unknown-option
reject_invalid_cli "non-numeric-width-rejected" --width 640x

# --- Option-name validation mode --------------------------------------------
VALIDATE_RESULT="$OUTDIR/validate-$STAMP.result"
run_validation() {
    local name=$1 options=$2 expected=$3
    rm -f "$VALIDATE_RESULT"
    timeout 10 "${HELPER_CMD[@]}" --validate-options "$options" \
        --result-file "$VALIDATE_RESULT" --ffmpeg "$FFMPEG_PATH" \
        --amf-dir "$AMF_DIR" >/dev/null 2>&1
    if [ -f "$VALIDATE_RESULT" ] && grep -q "^${expected}$" "$VALIDATE_RESULT"; then
        pass "$name"
    else
        fail "$name" "result: $(cat "$VALIDATE_RESULT" 2>/dev/null | tr '\n' ' ')"
    fi
}
run_validation "validate-default-options" "$(make_encode_options 30 120)" ok
run_validation "validate-unknown-option" "-c:v av1_amf -bogus_flag 1" error
run_validation "validate-missing-codec" "-quality balanced" error
rm -f "$VALIDATE_RESULT"

# --- No RAM leftovers ------------------------------------------------------
LEFTOVERS="$(ls /dev/shm/chromarecorder-* 2>/dev/null || true)"
if [ -n "$LEFTOVERS" ]; then
    fail "no-shm-leftovers" "$LEFTOVERS"
else
    pass "no-shm-leftovers"
fi

echo "RESULT pass=$PASS fail=$FAIL"
echo "outputs: $OUTDIR"
echo "logs:    $LOGDIR"
exit "$FAIL"

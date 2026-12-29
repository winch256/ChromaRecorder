#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

echo "==> Building Win64 Geode mod in container"
for artifact in "$HELPER_BUILD" "$FFMPEG_BUILD" "$AMF_RT_BUILD" "$AMF_ENC_BUILD"; do
    if [ ! -f "$artifact" ]; then
        echo "Missing build artifact: $artifact" >&2
        echo "Run ./container/build-all.sh first (helper, then ffmpeg/AMF, then mod)." >&2
        exit 1
    fi
done
# The .geode bundles the helper, bundled AMF ffmpeg, and the AMF runtime
# libraries so a fresh install needs no manual path setup.
mkdir -p "$RECORDER_ROOT/mod/resources"
install -m 0755 "$HELPER_BUILD" "$RECORDER_ROOT/mod/resources/chromarecorder-helper"
install -m 0755 "$FFMPEG_BUILD" "$RECORDER_ROOT/mod/resources/chromarecorder-ffmpeg"
install -m 0644 "$AMF_RT_BUILD" "$RECORDER_ROOT/mod/resources/libamfrt64.so.1"
install -m 0644 "$AMF_ENC_BUILD" "$RECORDER_ROOT/mod/resources/libamdenc64.so"

# Always set the harness option explicitly: reusing a build directory that was
# once configured for the harness must not leak playtest code into a release.
if [ "${CHROMARECORDER_PLAYTEST:-0}" = "1" ]; then
    PLAYTEST_ARG="-DCHROMARECORDER_PLAYTEST=ON"
else
    PLAYTEST_ARG="-DCHROMARECORDER_PLAYTEST=OFF"
fi
BUILD_ARGS="-- $PLAYTEST_ARG"
podman run --rm \
    -v "$RECORDER_ROOT:/workspace:z" \
    -w /workspace/mod \
    -e HOST_UID="$HOST_UID" -e HOST_GID="$HOST_GID" \
    -e BUILD_ARGS="$BUILD_ARGS" \
    "$BUILD_IMAGE" \
    bash -lc 'build win $BUILD_ARGS && chown -R "$HOST_UID:$HOST_GID" /workspace/mod/build-win'

ls -lh "$MOD_GEODE"

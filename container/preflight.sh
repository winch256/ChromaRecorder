#!/usr/bin/env bash
# Host-side environment verification. Runs before any recorder code exists.
set -uo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

FAILED=0
ok()   { printf '  [ OK ] %s\n' "$1"; }
warn() { printf '  [WARN] %s\n' "$1"; }
bad()  { printf '  [FAIL] %s\n' "$1"; FAILED=1; }
section() { printf '\n== %s\n' "$1"; }

section "Podman build image"
if podman image exists "$BUILD_IMAGE"; then ok "$BUILD_IMAGE present"; else bad "$BUILD_IMAGE missing (run build-image.sh)"; fi

section "Host GPU / Vulkan (AMF backend)"
if [ -r /dev/dri/renderD128 ]; then ok "/dev/dri/renderD128 readable"; else bad "render node missing"; fi
if command -v vulkaninfo >/dev/null 2>&1; then
    if vulkaninfo --summary 2>/dev/null | grep -qE 'AMD Radeon|RADV|AMDVLK'; then
        ok "AMD Vulkan device visible (AMF initializes through Vulkan)"
    else
        warn "no AMD Vulkan device found; bundled AMF ffmpeg will fail to encode"
    fi
else
    warn "vulkaninfo missing; cannot confirm the AMD Vulkan ICD AMF needs"
fi

section "Bundled ffmpeg / AMF runtime"
BUNDLED_FFMPEG="$RECORDER_ROOT/helper/bin/chromarecorder-ffmpeg"
BUNDLED_AMF_DIR="$RECORDER_ROOT/helper/bin"
for p in "$BUNDLED_FFMPEG" "$BUNDLED_AMF_DIR/libamfrt64.so.1" "$BUNDLED_AMF_DIR/libamdenc64.so"; do
    if [ -f "$p" ]; then ok "$p"; else bad "$p missing (run ./container/build-ffmpeg.sh)"; fi
done
if [ -x "$BUNDLED_FFMPEG" ]; then
    if LD_LIBRARY_PATH="$BUNDLED_AMF_DIR" "$BUNDLED_FFMPEG" -hide_banner -encoders 2>/dev/null | grep -q " av1_amf "; then
        ok "bundled ffmpeg has av1_amf"
    else
        bad "bundled ffmpeg missing av1_amf"
    fi
    OUT="${TMPDIR:-/tmp}/chromarecorder-preflight-host.mp4"
    if LD_LIBRARY_PATH="$BUNDLED_AMF_DIR" "$BUNDLED_FFMPEG" -hide_banner -loglevel error \
        -f lavfi -i testsrc=size=640x360:rate=30 -frames:v 10 \
        -pix_fmt nv12 -c:v av1_amf -rc qvbr -qvbr_quality_level 23 -preanalysis 1 \
        -y "$OUT" >/dev/null 2>&1; then
        ok "host bundled-AMF encode succeeded"
    else
        bad "host bundled-AMF encode failed"
    fi
    rm -f "$OUT"
fi

section "Bottles paths"
for p in "$BOTTLE_PREFIX" "$GD_DIR/GeometryDash.exe" "$GD_DIR/geode/mods"; do
    if [ -e "$p" ]; then ok "$p"; else bad "$p missing"; fi
done
BUNDLED_HELPER="$RECORDER_ROOT/mod/resources/chromarecorder-helper"
if [ -x "$BUNDLED_HELPER" ]; then ok "bundled helper staged at $BUNDLED_HELPER"; else warn "bundled helper not staged yet (run ./container/build-all.sh)"; fi
for p in chromarecorder-ffmpeg libamfrt64.so.1 libamdenc64.so; do
    if [ -f "$RECORDER_ROOT/mod/resources/$p" ]; then ok "bundled $p staged in mod/resources"; else warn "bundled $p not staged yet (run ./container/build-all.sh)"; fi
done

section "Bottles sandbox bundled ffmpeg / AMF"
# The sandbox cannot see helper/bin on the host, so stage a fresh copy into
# the bottle (the same staging run-helper-tests.sh uses in Flatpak mode).
SANDBOX_STAGE_DIR="$BOTTLE_PREFIX/drive_c/chromarecorder-helper-tests"
mkdir -p "$SANDBOX_STAGE_DIR"
if [ -x "$BUNDLED_FFMPEG" ]; then
    install -m 0755 "$BUNDLED_FFMPEG" "$SANDBOX_STAGE_DIR/chromarecorder-ffmpeg"
    install -m 0644 "$BUNDLED_AMF_DIR/libamfrt64.so.1" "$BUNDLED_AMF_DIR/libamdenc64.so" "$SANDBOX_STAGE_DIR/"
fi
SANDBOX_FFMPEG="$SANDBOX_STAGE_DIR/chromarecorder-ffmpeg"
SANDBOX_TEST="set -e
export LD_LIBRARY_PATH='$SANDBOX_STAGE_DIR'
trap \"rm -f /tmp/chromarecorder-preflight-sandbox.mp4\" EXIT
'$SANDBOX_FFMPEG' -hide_banner -encoders 2>/dev/null | grep -q ' av1_amf ' || exit 3
'$SANDBOX_FFMPEG' -hide_banner -loglevel error \\
  -f lavfi -i testsrc=size=640x360:rate=30 -frames:v 10 \\
  -pix_fmt nv12 -c:v av1_amf -rc qvbr -qvbr_quality_level 23 -preanalysis 1 \\
  -y /tmp/chromarecorder-preflight-sandbox.mp4"
if flatpak run --command=sh "$BOTTLE_APP_ID" -c "$SANDBOX_TEST" >/dev/null 2>&1; then
    ok "sandbox bundled-ffmpeg + AMF encode succeeded"
else
    bad "sandbox bundled-ffmpeg + AMF encode failed"
fi

section "Wine native process launch (start /unix)"
WINE_BIN="$(ls -d "$BOTTLES_DATA"/runners/*/bin/wine 2>/dev/null | sort | tail -1)"
if [ -z "$WINE_BIN" ]; then
    bad "no Wine runner found under $BOTTLES_DATA/runners"
else
    WINE_TEST="export WINEPREFIX='$BOTTLE_PREFIX'
rm -f /tmp/wine-preflight
'$WINE_BIN' cmd /c 'start /unix /usr/bin/touch /tmp/wine-preflight' >/dev/null 2>&1
i=0
while [ \$i -lt 50 ]; do
  [ -f /tmp/wine-preflight ] && exit 0
  sleep 0.1
  i=\$((i + 1))
done
exit 1"
    if flatpak run --command=sh "$BOTTLE_APP_ID" -c "$WINE_TEST" >/dev/null 2>&1; then
        ok "Wine start /unix spawned a native process"
    else
        bad "Wine start /unix test failed"
    fi
fi

printf '\n'
if [ "$FAILED" -eq 0 ]; then
    echo "Preflight PASSED"
else
    echo "Preflight FAILED"
fi
exit "$FAILED"

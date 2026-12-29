#!/usr/bin/env bash
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"

# Builds the bundled Linux ffmpeg (av1_amf) and extracts the AMD AMF runtime
# libraries it dlopens at runtime. Outputs land in helper/bin/ and are staged
# into the .geode by build-mod.sh next to the helper:
#   helper/bin/chromarecorder-ffmpeg   ffmpeg with --enable-amf (static libs)
#   helper/bin/libamfrt64.so.1         AMD AMF runtime (26.20)
#   helper/bin/libamdenc64.so          AMF encode-core library (loaded by libamfrt64)
#
# ffmpeg is built in a pinned Ubuntu 24.04 image (glibc 2.39): the Geode
# build image's glibc 2.43+ is newer than the Bottles sandbox runtime's
# 2.42, so a binary linked there fails to load in the sandbox
# ("version `GLIBC_2.43' not found"), and a fully static glibc binary crashes
# under dlopen. Dynamic libc/libm from the sandbox is what we target.
# libamfrt64.so.1 needs libc/libm/libdrm/libstdc++ from the sandbox, which
# Bottles provides. The GPU driver is NOT bundled: AMF on Linux initializes
# through Vulkan, so the sandbox needs an AMD Vulkan ICD (Mesa RADV works).

FFMPEG_VERSION="${FFMPEG_VERSION:-8.0.1}"
FFMPEG_SHA256="05ee0b03119b45c0bdb4df654b96802e909e0a752f72e4fe3794f487229e5a41"
AMF_SDK_TAG="${AMF_SDK_TAG:-v1.5.3}"
AMF_RUNTIME_RELEASE="${AMF_RUNTIME_RELEASE:-26.20}"
# Pinned RPM file names from https://repo.radeon.com/amf/<release>/rhel/10.0/packages/main/x86_64/
AMF_RPM="amf-amdgpu-pro-26.20.618-1.x86_64.rpm"
AMF_ENC_RPM="libamdenc-amdgpu-pro-26.20.618-1.x86_64.rpm"
AMF_REPO="https://repo.radeon.com/amf/${AMF_RUNTIME_RELEASE}/rhel/10.0/packages/main/x86_64"

echo "==> Building bundled AMF ffmpeg $FFMPEG_VERSION in container"
podman run --rm \
    -v "$RECORDER_ROOT:/workspace:z" \
    -w /workspace \
    -e HOST_UID="$HOST_UID" -e HOST_GID="$HOST_GID" \
    -e FFMPEG_VERSION="$FFMPEG_VERSION" -e FFMPEG_SHA256="$FFMPEG_SHA256" \
    -e AMF_SDK_TAG="$AMF_SDK_TAG" -e AMF_REPO="$AMF_REPO" \
    -e AMF_RPM="$AMF_RPM" -e AMF_ENC_RPM="$AMF_ENC_RPM" \
    "${FFMPEG_BUILD_IMAGE:-docker.io/library/ubuntu:24.04}" \
    bash -lc '
        set -euo pipefail
        export DEBIAN_FRONTEND=noninteractive
        if ! command -v gcc >/dev/null 2>&1; then
            apt-get update -qq
            apt-get install -y -qq gcc g++ make pkg-config rpm2cpio cpio curl git ca-certificates xz-utils >/dev/null
        fi

        WORK="$(mktemp -d)"
        trap "rm -rf $WORK" EXIT
        cd "$WORK"

        echo "==> Downloading FFmpeg $FFMPEG_VERSION"
        curl -fsSL -o ffmpeg.tar.xz "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.xz"
        echo "$FFMPEG_SHA256  ffmpeg.tar.xz" | sha256sum -c -

        echo "==> Downloading AMF SDK headers ($AMF_SDK_TAG, sparse)"
        # The full tag tarball is ~600 MB; ffmpeg only needs the public headers.
        git clone --depth 1 --branch "$AMF_SDK_TAG" --filter=blob:none --sparse \
            https://github.com/GPUOpen-LibrariesAndSDKs/AMF.git amf-sdk
        (cd amf-sdk && git sparse-checkout set amf/public/include)
        # FFmpeg includes <AMF/core/Version.h>, so expose an AMF/ include root.
        mkdir -p "$WORK/amf-include"
        ln -s "$WORK/amf-sdk/amf/public/include" "$WORK/amf-include/AMF"
        AMF_INC="$WORK/amf-include"
        test -f "$AMF_INC/AMF/components/VideoEncoderAV1.h"

        tar xf ffmpeg.tar.xz
        cd "ffmpeg-$FFMPEG_VERSION"

        echo "==> Configuring ffmpeg (av1_amf, static libraries)"
        ./configure --cc=gcc --cxx=g++ \
            --prefix="$WORK/install" \
            --enable-amf \
            --extra-cflags="-I$AMF_INC" \
            --disable-shared --enable-static \
            --disable-x86asm \
            --disable-doc --disable-ffplay --disable-ffprobe \
            --disable-network --disable-autodetect \
            --disable-encoders --enable-encoder=av1_amf,flac \
            --disable-decoders --enable-decoder=pcm_f32le,flac,rawvideo,wrapped_avframe \
            --disable-muxers --enable-muxer=mp4,null \
            --disable-demuxers --enable-demuxer=mov,mp4,rawvideo,pcm_f32le \
            --disable-parsers --enable-parser=av1,h264,hevc,aac,flac \
            --extra-libs="-ldl"

        echo "==> Building ffmpeg"
        make -j"$(nproc)" >/dev/null
        make install >/dev/null

        echo "==> Extracting AMF runtime libraries"
        mkdir -p amf-rt enc-rt
        curl -fsSL -o amf.rpm "$AMF_REPO/$AMF_RPM"
        curl -fsSL -o enc.rpm "$AMF_REPO/$AMF_ENC_RPM"
        (cd amf-rt && rpm2cpio ../amf.rpm | cpio -idm --quiet)
        (cd enc-rt && rpm2cpio ../enc.rpm | cpio -idm --quiet)
        RT="$(find amf-rt enc-rt -name "libamfrt64.so.*" -type f | head -1)"
        ENC="$(find enc-rt -name "libamdenc64.so.*" -type f | head -1)"
        test -n "$RT" && test -n "$ENC"

        mkdir -p /workspace/helper/bin
        install -m 0755 "$WORK/install/bin/ffmpeg" /workspace/helper/bin/chromarecorder-ffmpeg
        install -m 0644 "$RT" /workspace/helper/bin/libamfrt64.so.1
        install -m 0644 "$ENC" /workspace/helper/bin/libamdenc64.so

        echo "==> Verifying bundled ffmpeg"
        LD_LIBRARY_PATH=/workspace/helper/bin \
            /workspace/helper/bin/chromarecorder-ffmpeg -hide_banner -encoders 2>/dev/null \
            | grep -q " av1_amf "
        chown -R "$HOST_UID:$HOST_GID" /workspace/helper/bin
    '

ls -lh "$FFMPEG_BUILD" "$AMF_RT_BUILD" "$AMF_ENC_BUILD"

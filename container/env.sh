#!/usr/bin/env bash
# Shared configuration for all scripts. Safe to source multiple times.

RECORDER_ROOT="${RECORDER_ROOT:-$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)}"
BUILD_IMAGE="${BUILD_IMAGE:-gd-recorder-build:local}"
HOST_UID="${HOST_UID:-$(id -u)}"
HOST_GID="${HOST_GID:-$(id -g)}"

BOTTLE_APP_ID="${BOTTLE_APP_ID:-com.usebottles.bottles}"
BOTTLES_DATA="${BOTTLES_DATA:-$HOME/.var/app/com.usebottles.bottles/data/bottles}"
BOTTLE_NAME="${BOTTLE_NAME:-Geometry Dash}"          # display name used by the Bottles CLI
BOTTLE_PATH="${BOTTLE_PATH:-Geometry-Dash}"            # on-disk bottle directory
BOTTLE_PREFIX="${BOTTLE_PREFIX:-$BOTTLES_DATA/bottles/$BOTTLE_PATH}"
GD_DIR="${GD_DIR:-$BOTTLE_PREFIX/drive_c/Geometry Dash}"

# Keep these paths portable. The mod converts Wine/Windows paths for the
# helper and quotes them, so spaces and shell metacharacters are supported.
MODS_DIR="$GD_DIR/geode/mods"
OUTPUT_DIR="${OUTPUT_DIR:-$BOTTLE_PREFIX/drive_c/chromarecorder-renders}"
MOD_ID="fonphone.chromarecorder"
CONFIG_DIR="$GD_DIR/geode/config/$MOD_ID"

MOD_GEODE="$RECORDER_ROOT/mod/build-win/fonphone.chromarecorder.geode"
HELPER_BUILD="$RECORDER_ROOT/helper/bin/chromarecorder-helper"
FFMPEG_BUILD="$RECORDER_ROOT/helper/bin/chromarecorder-ffmpeg"
AMF_RT_BUILD="$RECORDER_ROOT/helper/bin/libamfrt64.so.1"
AMF_ENC_BUILD="$RECORDER_ROOT/helper/bin/libamdenc64.so"

export RECORDER_ROOT BUILD_IMAGE HOST_UID HOST_GID FFMPEG_BUILD AMF_RT_BUILD AMF_ENC_BUILD
export BOTTLE_APP_ID BOTTLES_DATA BOTTLE_NAME BOTTLE_PATH BOTTLE_PREFIX GD_DIR
export MODS_DIR OUTPUT_DIR MOD_ID CONFIG_DIR
export MOD_GEODE HELPER_BUILD

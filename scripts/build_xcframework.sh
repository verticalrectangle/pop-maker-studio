#!/usr/bin/env bash
# build_xcframework.sh — cross-compile pms-engine for iOS and package it as
# pms_engine.xcframework for the pms-ios app.
#
#   scripts/build_xcframework.sh [out-dir]
#   PMS_SLICES="device"            only the arm64 device slice
#   PMS_SLICES="device simulator"  default: device + the host's simulator slice
#
# Prereqs under $PMS_IOS_TOOLS (default ~/tools): ios.toolchain.cmake, ninja,
# whisper-ios (device install), ort-ios/onnxruntime.xcframework and
# ort-ios-cmake/include. The simulator's whisper install is built on first use
# from $WHISPER_SRC. Run from the engine repo root.
set -euo pipefail
cd "$(dirname "$0")/.."
BREW="$(command -v brew || echo /usr/local/bin/brew)"; eval "$("$BREW" shellenv)"
CMAKE="$(command -v cmake || echo "$HOME/tools/cmake-3.31.4-macos-universal/CMake.app/Contents/bin/cmake")"
NINJA="$(command -v ninja || echo "$HOME/tools/ninja")"
TOOLS=${PMS_IOS_TOOLS:-$HOME/tools}
WHISPER_SRC=${WHISPER_SRC:-$HOME/dev/whisper.cpp}
OUT=${1:-$HOME/dev/pms-ios/Engine/build}
SLICES=${PMS_SLICES:-device simulator}
ORT_XCF="$TOOLS/ort-ios/onnxruntime.xcframework"

[ -f vendor/imgui/imgui.h ] || git submodule update --init --depth 1 vendor/imgui

if [ "$(uname -m)" = arm64 ]; then SIM_PLATFORM=SIMULATORARM64; else SIM_PLATFORM=SIMULATOR64; fi

build_sim_whisper() {
    "$CMAKE" -B "$TOOLS/whisper-ios-sim-build" -S "$WHISPER_SRC" -G Ninja \
        -DCMAKE_MAKE_PROGRAM="$NINJA" \
        -DCMAKE_TOOLCHAIN_FILE="$TOOLS/ios.toolchain.cmake" \
        -DPLATFORM="$SIM_PLATFORM" -DDEPLOYMENT_TARGET=17.0 -DENABLE_BITCODE=OFF \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$TOOLS/whisper-ios-sim" \
        -DBUILD_SHARED_LIBS=OFF -DGGML_NATIVE=OFF -DGGML_OPENMP=OFF \
        -DGGML_METAL=ON -DGGML_METAL_EMBED_LIBRARY=ON \
        -DWHISPER_BUILD_EXAMPLES=OFF -DWHISPER_BUILD_TESTS=OFF -DWHISPER_BUILD_SERVER=OFF
    "$NINJA" -C "$TOOLS/whisper-ios-sim-build" install
    mkdir -p "$TOOLS/whisper-ios-sim/bin"   # whisper-config.cmake insists it exists
    rm -rf "$TOOLS/whisper-ios-sim-build"
}

# build_slice <build dir> <toolchain platform> <whisper install> <ORT slice>
build_slice() {
    local dir=$1 platform=$2 whisper=$3 ort=$4
    mkdir -p "$dir/ort/lib" "$dir/xcf/headers"
    ln -sfn "$TOOLS/ort-ios-cmake/include" "$dir/ort/include"
    ln -sfn "$ORT_XCF/$ort/onnxruntime.framework/onnxruntime" "$dir/ort/lib/libonnxruntime.a"
    "$CMAKE" -B "$dir" -S . -G Ninja \
        -DCMAKE_MAKE_PROGRAM="$NINJA" \
        -DCMAKE_TOOLCHAIN_FILE="$TOOLS/ios.toolchain.cmake" \
        -DPLATFORM="$platform" -DDEPLOYMENT_TARGET=17.0 -DENABLE_BITCODE=OFF \
        -DPMS_ENGINE_ONLY=ON -DPMS_HEADLESS=ON -DCMAKE_BUILD_TYPE=Release \
        -DONNXRUNTIME_ROOT="$PWD/$dir/ort" \
        -Dwhisper_DIR="$whisper/lib/cmake/whisper" \
        -Dggml_DIR="$whisper/lib/cmake/ggml"
    "$NINJA" -C "$dir" pms-engine
    # One static lib for the app: engine + whisper/ggml. ORT stays its own
    # xcframework; the app declares the system frameworks.
    libtool -static -no_warning_for_no_symbols -o "$dir/xcf/libpms-engine-full.a" \
        "$dir/libpms-engine.a" "$whisper"/lib/libwhisper.a "$whisper"/lib/libggml*.a
    cp src/pms_engine.h "$dir/xcf/headers/"
}

LIBS=()
for slice in $SLICES; do
    case $slice in
    device)
        build_slice build-ios OS64 "$TOOLS/whisper-ios" ios-arm64
        LIBS+=(-library build-ios/xcf/libpms-engine-full.a -headers build-ios/xcf/headers) ;;
    simulator)
        [ -f "$TOOLS/whisper-ios-sim/lib/libwhisper.a" ] || build_sim_whisper
        build_slice build-ios-sim "$SIM_PLATFORM" "$TOOLS/whisper-ios-sim" ios-arm64_x86_64-simulator
        LIBS+=(-library build-ios-sim/xcf/libpms-engine-full.a -headers build-ios-sim/xcf/headers) ;;
    *) echo "unknown slice: $slice" >&2; exit 2 ;;
    esac
done

# The bridging header reads Engine/include; keep it identical to the library's.
PMS_IOS_DIR=$(dirname "$(dirname "$OUT")")
[ -d "$PMS_IOS_DIR/Engine/include" ] && cp src/pms_engine.h "$PMS_IOS_DIR/Engine/include/pms_engine.h"

mkdir -p "$OUT"
rm -rf "$OUT/pms_engine.xcframework" "$OUT/onnxruntime.xcframework"
xcodebuild -create-xcframework "${LIBS[@]}" -output "$OUT/pms_engine.xcframework"
cp -R "$ORT_XCF" "$OUT/"
echo "built: $OUT/pms_engine.xcframework ($SLICES)"

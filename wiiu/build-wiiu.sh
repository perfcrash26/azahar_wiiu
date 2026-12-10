#!/bin/sh
# Build Azahar Wii U. From the repo root, inside the Docker image from wiiu/Dockerfile:
#   git submodule update --init --recursive
#   docker build -t azahar-wiiu wiiu
#   docker run --rm -v "$PWD":/src azahar-wiiu wiiu/build-wiiu.sh
# Output: build-wiiu/src/citra_wiiu/citra_wiiu.rpx, plus wiiu/dist/ = the files to publish
# (azahar_wiiu.wuhb + license.txt + THIRD-PARTY-NOTICES-WiiU.md + SHA256SUMS).
# Environment: BUILD_DIR (default build-wiiu), JOBS (default: all cores; lower it if the compiler runs out of
# memory), APP_NAME (the Wii U Menu tile, default "Azahar" plus the release tag when HEAD is tagged), RELEASE
# (default ON: profiling and UDP logging off by default, see wiiu/BUILDING-WiiU.md; RELEASE=OFF for a dev build).
set -e
cd "$(dirname "$0")/.."
BUILD_DIR=${BUILD_DIR:-build-wiiu}
JOBS=${JOBS:-$(nproc)}
DEPS=wiiu/build
mkdir -p "$DEPS"
git config --global --add safe.directory '*' 2>/dev/null || true

# CafeGLSL (github.com/Exzap/CafeGLSL, MIT): compiles the GLSL shaders to GX2 on the console
CAFEGLSL_URL=https://github.com/Exzap/CafeGLSL/releases/download/v1.0.0-rc1/cafeglsl-1.0.0-rc1-wiiu-ppc.tar.xz
CAFEGLSL_SHA256=4c18928e9f0c56d041352d6b676c8bdd5b9f89a9c0f61b25fa56207a45aec0fc
if [ ! -f "$DEPS/cafeglsl/lib/libcafeglsl.a" ]; then
    echo ">> CafeGLSL"
    curl -fsSL -o "$DEPS/cafeglsl.tar.xz" "$CAFEGLSL_URL"
    echo "$CAFEGLSL_SHA256  $DEPS/cafeglsl.tar.xz" | sha256sum -c -
    rm -rf "$DEPS/cafeglsl" && mkdir "$DEPS/cafeglsl"
    tar -C "$DEPS/cafeglsl" --strip-components=1 -xJf "$DEPS/cafeglsl.tar.xz"
    [ -f "$DEPS/cafeglsl/lib/libcafeglsl.a" ] || { echo "!! CafeGLSL archive layout changed"; exit 1; }
fi

# dynarmic (its ARM decoder front end is linked): 32-bit fixes for the PowerPC target, applied once.
# The cryptopp and enet fixes in externals/wiiu/ are applied by CMake.
if patch -N --dry-run -s -p1 -d externals/dynarmic -i ../dynarmic-wiiu-32bit.patch >/dev/null 2>&1; then
    echo ">> dynarmic: applying externals/dynarmic-wiiu-32bit.patch"
    patch -N -s -p1 -d externals/dynarmic -i ../dynarmic-wiiu-32bit.patch
fi

echo ">> configure ($BUILD_DIR)"
powerpc-eabi-cmake -S . -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=Release -DENABLE_WIIU=ON \
    -DENABLE_QT=OFF -DENABLE_TESTS=OFF -DENABLE_ROOM=OFF -DENABLE_WEB_SERVICE=OFF \
    -DENABLE_SCRIPTING=OFF -DENABLE_GDBSTUB=OFF -DENABLE_CUBEB=OFF -DENABLE_OPENAL=OFF \
    -DENABLE_LIBUSB=OFF -DENABLE_OPENGL=OFF -DENABLE_VULKAN=OFF -DUSE_SYSTEM_SDL2=ON \
    -DCITRA_USE_PRECOMPILED_HEADERS=OFF -DCITRA_WARNINGS_AS_ERRORS=OFF -DENABLE_LTO=OFF \
    -DCAFEGLSL_ROOT="$(pwd)/$DEPS/cafeglsl" -DCITRA_WIIU_RELEASE=${RELEASE:-ON}

echo ">> build (-j$JOBS)"
ninja -C "$BUILD_DIR" -j"$JOBS" citra_wiiu

TAG=$(git describe --tags --exact-match 2>/dev/null || true)
if [ -z "$APP_NAME" ]; then
    APP_NAME="Azahar"
    case "$TAG" in citra-exp*) APP_NAME="Azahar Exp${TAG#citra-exp}" ;; esac
    # builds before the final release (RELEASE=OFF) are "Exp# diag": logging and profiling on
    [ "${RELEASE:-ON}" = "ON" ] || [ "$APP_NAME" = "Azahar" ] || APP_NAME="$APP_NAME diag"
fi
echo ">> dist: wiiu/dist/ (tile \"$APP_NAME\")"
rm -rf wiiu/dist && mkdir -p wiiu/dist
wuhbtool "$BUILD_DIR/src/citra_wiiu/citra_wiiu.rpx" wiiu/dist/azahar_wiiu.wuhb \
    --name="$APP_NAME" --short-name="$APP_NAME" --author="Azahar Emulator Project" --icon=wiiu/azahar-icon-128.png
cp license.txt wiiu/THIRD-PARTY-NOTICES-WiiU.md wiiu/dist/
( cd wiiu/dist && sha256sum azahar_wiiu.wuhb license.txt THIRD-PARTY-NOTICES-WiiU.md > SHA256SUMS )
ls -l wiiu/dist

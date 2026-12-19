#!/usr/bin/env bash
# Builds and runs the Wii U host unit tests (wiiu_host_tests, ctest) in a stock Ubuntu container.
#   wiiu/tests/host/run-docker.sh [ctest args...]
# Env: DOCKER_CONTEXT (docker's own) picks the host; HOST_ROOT = the repo root as the Docker host sees it
# (default: this checkout); JOBS (default 4); BUILD = build dir under the root (default build-host-tests);
# BE=0 skips the big-endian pass.
# Needs the submodules externals/catch2, fmt, boost, xxHash and nihstro:
#   git submodule update --init --depth 1 externals/catch2 externals/fmt externals/boost externals/xxHash externals/nihstro
set -euo pipefail
trap 'echo "!! run-docker.sh failed at line $LINENO: $BASH_COMMAND" >&2' ERR
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=${HOST_ROOT:-$(cd "$HERE/../../.." && pwd)}
IMAGE=azahar-host-tests
BUILD=${BUILD:-build-host-tests}
JOBS=${JOBS:-4}
if [ -z "${HOST_ROOT:-}" ] && [ ! -f "$ROOT/externals/catch2/CMakeLists.txt" ]; then
    echo "!! externals/catch2 is empty: init the submodules (see the header of this script)" >&2
    exit 1
fi
echo "--> $(date +%T) image $IMAGE"
docker build -q -t "$IMAGE" - < "$HERE/Dockerfile" > /dev/null
# one pass: <build dir> [cmake args]
pass() {
    local dir=$1; shift
    echo "--> $(date +%T) $dir: configure, build ($JOBS jobs), ctest"
    docker run --rm -v "$ROOT:/src" -w /src "$IMAGE" sh -c "
        cmake -S wiiu/tests/host -B $dir -G Ninja $* > $dir.log 2>&1 || { tail -30 $dir.log; exit 1; }
        cmake --build $dir -j $JOBS >> $dir.log 2>&1 || { grep -E 'error|Error' $dir.log | head -40; exit 1; }
        ctest --test-dir $dir --output-on-failure $CTEST_ARGS"
}
CTEST_ARGS="$*"
pass "$BUILD"
# BE=0 skips the big-endian pass (32-bit PowerPC under qemu-user, the Wii U's byte order)
[ "${BE:-1}" = 0 ] || pass "$BUILD-be" -DCMAKE_TOOLCHAIN_FILE=/src/wiiu/tests/host/ppc-be.cmake
echo "--> $(date +%T) done"

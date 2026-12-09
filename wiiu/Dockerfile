# Build environment for Azahar Wii U.
#
# devkitPro's devkitPPC image ships the Wii U toolchain (devkitPPC, wut, wut-tools with wuhbtool, wiiu-cmake) and
# the wiiu-sdl2 portlib; cmake and ninja are added. wiiu/build-wiiu.sh fetches the one other input (CafeGLSL's Wii U
# release) and checks it.
#
# From the repo root:
#   git submodule update --init --recursive
#   docker build -t azahar-wiiu wiiu
#   docker run --rm -v "$PWD":/src azahar-wiiu wiiu/build-wiiu.sh
# devkitPPC image of 2026-10-16 (GCC 16.2, wut 1.9.1), the toolchain Exp1 to Exp3 were built with
FROM devkitpro/devkitppc@sha256:d50f8a886f2ce1d3c22685a774afb0845379876b47d9b41a9b729f4f63a54813

RUN apt-get update \
 && apt-get install -y --no-install-recommends cmake ninja-build make patch git curl xz-utils ca-certificates \
 && rm -rf /var/lib/apt/lists/*

ENV DEVKITPRO=/opt/devkitpro \
    DEVKITPPC=/opt/devkitpro/devkitPPC
ENV PATH=${DEVKITPRO}/portlibs/wiiu/bin:${DEVKITPRO}/tools/bin:${DEVKITPPC}/bin:${PATH}

WORKDIR /src

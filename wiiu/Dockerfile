# Build environment for Azahar Wii U: everything the build needs, so one docker run builds the app.
#
# devkitPro's devkitPPC image ships the Wii U toolchain (devkitPPC, wut, wut-tools with wuhbtool) and the wiiu-sdl2
# portlib; cmake, ninja and patch are added, and CafeGLSL's Wii U release is fetched and checked here.
#
# From the repo root:
#   git submodule update --init --recursive
#   docker build -t azahar-wiiu wiiu
#   docker run --rm -e GH_OWNER -v "$PWD":/src azahar-wiiu sh -c 'cmake --preset wiiu -DGH_OWNER=$GH_OWNER && cmake --build --preset wiiu'
# devkitPPC image of 2026-10-16 (GCC 16.2, wut 1.9.1), the toolchain Exp1 to Exp3 were built with
FROM devkitpro/devkitppc@sha256:d50f8a886f2ce1d3c22685a774afb0845379876b47d9b41a9b729f4f63a54813

RUN apt-get update \
 && apt-get install -y --no-install-recommends cmake ninja-build make patch git curl xz-utils ca-certificates \
 && rm -rf /var/lib/apt/lists/*

# CafeGLSL (github.com/Exzap/CafeGLSL, MIT): compiles the emulator's GLSL shaders to GX2 on the console
ARG CAFEGLSL_URL=https://github.com/Exzap/CafeGLSL/releases/download/v1.0.0-rc1/cafeglsl-1.0.0-rc1-wiiu-ppc.tar.xz
ARG CAFEGLSL_SHA256=4c18928e9f0c56d041352d6b676c8bdd5b9f89a9c0f61b25fa56207a45aec0fc
RUN curl -fsSL -o /tmp/cafeglsl.tar.xz "$CAFEGLSL_URL" \
 && echo "$CAFEGLSL_SHA256  /tmp/cafeglsl.tar.xz" | sha256sum -c - \
 && mkdir -p /opt/cafeglsl && tar -C /opt/cafeglsl --strip-components=1 -xJf /tmp/cafeglsl.tar.xz \
 && rm /tmp/cafeglsl.tar.xz && test -f /opt/cafeglsl/lib/libcafeglsl.a

# the mounted checkout belongs to another user: let git read it (version, build number and tag)
RUN git config --system --add safe.directory '*'

ENV DEVKITPRO=/opt/devkitpro \
    DEVKITPPC=/opt/devkitpro/devkitPPC \
    CAFEGLSL_ROOT=/opt/cafeglsl
ENV PATH=${DEVKITPRO}/portlibs/wiiu/bin:${DEVKITPRO}/tools/bin:${DEVKITPPC}/bin:${PATH}

WORKDIR /src

# Image for the Wii U host unit tests (wiiu/tests/host): a stock compiler and CMake, plus a 32-bit
# big-endian PowerPC cross compiler and qemu-user for the big-endian run (ppc-be.cmake).
FROM ubuntu:24.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        g++ cmake ninja-build ca-certificates g++-powerpc-linux-gnu qemu-user git \
    && rm -rf /var/lib/apt/lists/*

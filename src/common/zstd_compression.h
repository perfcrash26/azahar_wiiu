// Copyright 2020-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// Copyright 2019 yuzu Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include <span>
#include <streambuf>
#include <unordered_map>
#include <vector>

#include <boost/serialization/array.hpp>
#include <boost/serialization/unordered_map.hpp>
#include "common/archives.h"
#include "common/common_types.h"

namespace Common::Compression {

/**
 * Compresses a source memory region with Zstandard and returns the compressed data in a vector.
 *
 * @param source the uncompressed source memory region.
 * @param compression_level the used compression level. Should be between 1 and 22.
 *
 * @return the compressed data.
 */
[[nodiscard]] std::vector<u8> CompressDataZSTD(std::span<const u8> source, s32 compression_level);

/**
 * Compresses a source memory region with Zstandard with the default compression level and returns
 * the compressed data in a vector.
 *
 * @param source the uncompressed source memory region.
 *
 * @return the compressed data.
 */
[[nodiscard]] std::vector<u8> CompressDataZSTDDefault(std::span<const u8> source);

/**
 * Gets the decompressed size of the specified Zstandard compressed memory region.
 *
 * @param compressed the compressed source memory region.
 *
 * @return the size of the decompressed data.
 */
[[nodiscard]] std::size_t GetDecompressedSize(std::span<const u8> compressed);

/**
 * Decompresses a source memory region with Zstandard and returns the uncompressed data in a vector.
 *
 * @param compressed the compressed source memory region.
 *
 * @return the decompressed data.
 */
[[nodiscard]] std::vector<u8> DecompressDataZSTD(std::span<const u8> compressed);

/// Streaming zstd for large serialized data (save states): bytes written to this streambuf are
/// compressed into `out` as they arrive (one zstd frame, finished by Finish()), so the data is never
/// held uncompressed in memory.
class ZstdOutStreamBuf final : public std::streambuf {
public:
    explicit ZstdOutStreamBuf(std::vector<u8>& out);
    ~ZstdOutStreamBuf() override;
    bool Finish();

protected:
    int_type overflow(int_type ch) override;

private:
    bool Push(int mode);
    std::vector<u8>& out;
    void* ctx;
    char buf[1 << 16];
};

/// Streaming zstd decompression of [data, data + size) (any zstd frames, with or without a
/// content size)
class ZstdInStreamBuf final : public std::streambuf {
public:
    ZstdInStreamBuf(const u8* data, std::size_t size);
    ~ZstdInStreamBuf() override;

protected:
    int_type underflow() override;

private:
    const u8* src;
    std::size_t src_size;
    std::size_t src_pos = 0;
    void* ctx;
    char buf[1 << 16];
};

} // namespace Common::Compression

namespace FileUtil {

using ProgressCallback = void(std::size_t, std::size_t);

bool CompressZ3DSFile(const std::string& src_file, const std::string& dst_file,
                      const std::array<u8, 4>& underlying_magic, size_t frame_size,
                      std::function<ProgressCallback>&& update_callback = nullptr,
                      std::unordered_map<std::string, std::vector<u8>> metadata = {});

bool DeCompressZ3DSFile(const std::string& src_file, const std::string& dst_file,
                        std::function<ProgressCallback>&& update_callback = nullptr);

} // namespace FileUtil
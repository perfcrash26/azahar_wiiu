// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// I8 gx2_displaylists: the record path of gxlab kdl (guests/3ds/kdl.cpp, console-exact in kdl7), pure
// part (no GX2 calls: the console side is a Sink in diag/displaylist.cpp, the x86 test a fake one,
// wiiu/tests/host/gx2/displaylist_test.cpp).
//
// A segment = consecutive draws of the GX2 rasterizer with no GPU sync or side pass between them. Its
// GX2 commands go into a display list (GX2BeginDisplayListEx on a ring block) instead of the command
// buffer; the list is called (GX2CallDisplayList) when the segment is cut: before any GX2 sync /
// context switch / clear (the d0 wrappers call Cut), at the end of a PICA command list, after
// max_draws draws. The GPU sees the same commands in the same order as the immediate path, plus:
//  - the SQ config packet in its idle form (kSqIdleWords: EVENT_WRITE 6 + WAIT_UNTIL 3D idle +
//    SET_CONFIG_REG SQ_CONFIG..SQ_STACK_RESOURCE_MGMT_2, the console words of
//    GX2SetShaderMode(UNIFORM_BLOCK) minus VGT_GS_MODE / SURFACE_SYNC) before every draw of a list
//    but its first whose texture set, VS or PS differs from the previous draw's (kdl7 sqcfg=changes,
//    sqform=idle; kdl6: lists drift on the console without it, the bare config block stalls the GPU);
//  - each list block is flushed from the CPU cache before recording (GX2 writes lists through the
//    write-gather pipe: dirty lines of the block would be written back over the list later);
//  - every list and the packet are 32-byte padded with type-2 NOPs.
// Replay of a recorded list on a later frame (no CPU work for a repeated draw sequence) is NOT here
// yet: it needs per-draw validation of state, surfaces and guest memory (see the plan, I8 status).

#pragma once

#include <array>
#include <cstdint>
#include <cstring>

namespace GX2DL {

constexpr uint32_t kNop = 0x80000000u; // PM4 type-2 NOP
constexpr uint32_t kAlign = 32;
constexpr uint32_t Pad32(uint32_t n) {
    return (n + kAlign - 1) & ~(kAlign - 1);
}
// console GX2SetShaderMode(UNIFORM_BLOCK) words (kdl6 log), minus VGT_GS_MODE and SURFACE_SYNC
constexpr uint32_t kSqIdleWords[12] = {0xc0004600, 0x00000006,                       // EVENT_WRITE 6
                                       0x00002010, 0x00008000,                       // WAIT_UNTIL 3D idle
                                       0xc0066800, 0x00000300, 0x1b000008, 0x403000c8, // SET_CONFIG_REG
                                       0x00000000, 0x04043088, 0x004000c0, 0x00000000}; // SQ_CONFIG..
constexpr uint32_t kSqPacketWords = Pad32(sizeof(kSqIdleWords)) / 4; // 16 (64 bytes)
inline void BuildSqPacket(uint32_t* out) {
    for (uint32_t i = 0; i < kSqPacketWords; i++)
        out[i] = i < 12 ? kSqIdleWords[i] : kNop;
}

/// What decides the SQ packet: the bound texture images (3 units + 3 LUTs), the VS and the PS
struct DrawKey {
    std::array<uintptr_t, 8> w{};
    bool operator==(const DrawKey& o) const {
        return w == o.w;
    }
};

enum class SqMode : uint8_t { Off = 0, Changes = 1, Every = 2 }; // gx2_dl_sqcfg (1 = decided)
enum CutReason : uint8_t { CutSync = 0, CutFull, CutListEnd, CutCount };

struct Stats {
    uint64_t lists = 0, draws = 0, sq = 0, bytes = 0, waits = 0, flushed = 0;
    std::array<uint64_t, CutCount> cuts{};
};

/// Sink (the GX2 side):
///   void Flush(void* p, uint32_t n)            DCFlushRange
///   void Begin(void* p, uint32_t cap)          GX2BeginDisplayListEx(p, cap, FALSE)
///   uint32_t End(void* p)                      GX2EndDisplayList (bytes; 0 = failed)
///   void Call(const void* p, uint32_t n)       GX2CallDisplayList
///   void Copy(const void* p, uint32_t n)       GX2CopyDisplayList (the packet, inside the open list)
///   uint64_t Fence()                           the timestamp of the submission a call goes into
///   bool Done(uint64_t fence)                  retired >= fence
///   void Wait(uint64_t fence)                  flush if not submitted yet, GX2WaitTimeStamp
template <class Sink>
class Recorder {
public:
    static constexpr uint32_t kBlocks = 8;

    /// arena: kBlocks * block_bytes, 32-byte aligned; sq_packet: kSqPacketWords words, flushed
    Recorder(Sink& sink_, uint8_t* arena_, uint32_t block_bytes_, const uint32_t* sq_packet_)
        : sink{sink_}, arena{arena_}, block_bytes{block_bytes_}, sq_packet{sq_packet_} {}

    SqMode sq_mode = SqMode::Changes;
    uint32_t max_draws = 32;
    Stats stats;

    bool IsOpen() const {
        return open;
    }

    /// Before a draw's GX2 state (the context is current): opens a list (flush, begin) or, inside
    /// one, places the SQ packet where the key changed (never before a list's first draw)
    void BeforeDraw(const DrawKey& key) {
        if (open && draws >= max_draws)
            Close(CutFull);
        if (!open) {
            OpenBlock();
        } else if (sq_mode == SqMode::Every || (sq_mode == SqMode::Changes && !(key == last))) {
            sink.Copy(sq_packet, kSqPacketWords * 4);
            stats.sq++;
        }
        last = key;
        draws++;
        stats.draws++;
    }

    /// Ends the open list and calls it (nothing open: no-op)
    void Close(CutReason why) {
        if (!open)
            return;
        open = false;
        uint8_t* p = Block(cur);
        uint32_t n = sink.End(p);
        if (n == 0 || n > block_bytes) {
            // failed / overflowed: nothing recorded can be trusted; never call it
            used[cur] = block_bytes;
            failed++;
            return;
        }
        const uint32_t padded = Pad32(n);
        if (padded != n) {
            uint32_t* w = reinterpret_cast<uint32_t*>(p + n);
            for (uint32_t i = 0; i < (padded - n) / 4; i++)
                w[i] = kNop;
            sink.Flush(p + (n & ~(kAlign - 1)), kAlign);
        }
        used[cur] = padded;
        sink.Call(p, padded);
        fence[cur] = sink.Fence();
        stats.lists++;
        stats.bytes += padded;
        stats.cuts[why]++;
        cur = (cur + 1) % kBlocks;
    }

    uint32_t failed = 0;

private:
    uint8_t* Block(uint32_t i) const {
        return arena + static_cast<size_t>(i) * block_bytes;
    }
    void OpenBlock() {
        if (fence[cur] && !sink.Done(fence[cur])) {
            sink.Wait(fence[cur]);
            stats.waits++;
        }
        // the lines a CPU write can have touched: the whole block the first time, else the last
        // list's padded size (pad words are the only CPU writes)
        const uint32_t n = used[cur] ? used[cur] : block_bytes;
        sink.Flush(Block(cur), n);
        stats.flushed += n;
        sink.Begin(Block(cur), block_bytes);
        open = true;
        draws = 0;
    }

    Sink& sink;
    uint8_t* arena;
    uint32_t block_bytes;
    const uint32_t* sq_packet;
    bool open = false;
    uint32_t cur = 0, draws = 0;
    DrawKey last{};
    std::array<uint64_t, kBlocks> fence{};
    std::array<uint32_t, kBlocks> used{};
};

} // namespace GX2DL

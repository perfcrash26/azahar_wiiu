// Copyright 2023-2024 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include "common/bit_field.h"

namespace Service::GSP {

/// GSP command ID
enum class CommandId : u32 {
    RequestDma = 0x00,
    SubmitCmdList = 0x01,
    MemoryFill = 0x02,
    DisplayTransfer = 0x03,
    TextureCopy = 0x04,
    CacheFlush = 0x05,
};

struct DmaCommand {
    u32_le source_address;
    u32_le dest_address;
    u32_le size;
};

struct SubmitCmdListCommand {
    u32_le address;
    u32_le size;
    u32_le flags;
    u32_le unused[3];
    u32_le do_flush;
};

struct MemoryFillCommand {
    u32_le start1;
    u32_le value1;
    u32_le end1;

    u32_le start2;
    u32_le value2;
    u32_le end2;

    u16_le control1;
    u16_le control2;
};

struct DisplayTransferCommand {
    u32_le in_buffer_address;
    u32_le out_buffer_address;
    u32_le in_buffer_size;
    u32_le out_buffer_size;
    u32_le flags;
};

struct TextureCopyCommand {
    u32_le in_buffer_address;
    u32_le out_buffer_address;
    u32_le size;
    u32_le in_width_gap;
    u32_le out_width_gap;
    u32_le flags;
};

struct CacheFlushCommand {
    struct {
        u32_le address;
        u32_le size;
    } regions[3];
};

/// GSP command
struct Command {
    union {
        BitFieldLE<0, 8, CommandId> id;
        BitFieldLE<8, 8, u32> unknown1;
        BitFieldLE<16, 8, u32> stop;
        BitFieldLE<24, 8, u32> unknown2;
    };
    union {
        DmaCommand dma_request;
        SubmitCmdListCommand submit_gpu_cmdlist;
        MemoryFillCommand memory_fill;
        DisplayTransferCommand display_transfer;
        TextureCopyCommand texture_copy;
        CacheFlushCommand cache_flush;
        std::array<u8, 0x1C> raw_data;
    };
};
static_assert(sizeof(Command) == 0x20, "Command struct has incorrect size");

/// GSP shared memory GX command buffer header
struct CommandBuffer {
    static constexpr u32 STATUS_STOPPED = 0x1;
    static constexpr u32 STATUS_CMD_FAILED = 0x80;
    union {
        u32_le hex;

        // Current command index. This index is updated by GSP module after loading the command
        // data, right before the command is processed. When this index is updated by GSP module,
        // the total commands field is decreased by one as well.
        BitFieldLE<0, 8, u32> index;

        // Total commands to process, must not be value 0 when GSP module handles commands. This
        // must be <=15 when writing a command to shared memory. This is incremented by the
        // application when writing a command to shared memory, after increasing this value
        // TriggerCmdReqQueue is only used if this field is value 1.
        BitFieldLE<8, 8, u32> number_commands;

        // When any of the following flags are set to 1, the GSP module stops processing the
        // commands in the command buffer.
        BitFieldLE<16, 8, u32> status;
        BitFieldLE<24, 8, u32> should_stop;
    };

    u32_le unk[7];

    Command commands[0xF];
};
static_assert(sizeof(CommandBuffer) == 0x200, "CommandBuffer struct has incorrect size");

} // namespace Service::GSP

// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// predictirq: a submitted command list and the lists it jumps to, as the emulation thread (or the
// predasync worker) read them when the command was queued, in host byte order. The GPU thread's
// PicaCore runs these instead of guest memory the game may have rewritten since.

#pragma once

#include <deque>
#include <iterator>
#include <utility>
#include <vector>
#include "common/common_types.h"
#include "video_core/wiiu/gpu_thread/list_pool.h"

namespace VideoCore {

class PreloadedLists {
public:
    using SubList = std::pair<PAddr, std::vector<u32>>;

    /// GPU thread, before the command runs: the copies for it (the previous ones go back to the pool)
    void Set(PAddr addr, std::vector<u32>&& words, std::vector<SubList>&& jumps) {
        ListPool::Give(std::move(first)); // predpool
        first = std::move(words);
        first_addr = addr;
        for (auto& left : subs)
            ListPool::Give(std::move(left.second));
        subs.assign(std::make_move_iterator(jumps.begin()), std::make_move_iterator(jumps.end()));
    }

    /// The submitted list at `addr` (size in bytes): true when the copy was put into cmd_list.
    /// Otherwise the copy is dropped and the caller reads guest memory.
    template <typename CommandList>
    bool TakeFirst(CommandList& cmd_list, PAddr addr, u32 size) {
        if (first.empty() || first_addr != addr || first.size() != size / 4) {
            first.clear();
            return false;
        }
        // (subs stay for the jumps of this list)
        cmd_list.addr = addr;
        cmd_list.swapped.swap(first);
        Start(cmd_list, size);
        ListPool::Give(std::move(first)); // (the previous list's copy; predpool)
        first.clear();
        return true;
    }

    /// The list a command-buffer jump reaches, in jump order: as TakeFirst
    template <typename CommandList>
    bool TakeSub(CommandList& cmd_list, PAddr addr, u32 size) {
        if (subs.empty() || subs.front().first != addr || subs.front().second.size() != size / 4) {
            subs.clear();
            return false;
        }
        cmd_list.addr = addr;
        ListPool::Give(std::move(cmd_list.swapped)); // predpool
        cmd_list.swapped = std::move(subs.front().second);
        subs.pop_front();
        Start(cmd_list, size);
        return true;
    }

private:
    template <typename CommandList>
    static void Start(CommandList& cmd_list, u32 size) {
        cmd_list.head = cmd_list.swapped.data();
        cmd_list.length = size / 4;
        cmd_list.current_index = 0;
    }

    std::vector<u32> first;
    PAddr first_addr = 0;
    std::deque<SubList> subs;
};

} // namespace VideoCore

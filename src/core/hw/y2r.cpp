// Copyright 2015 Citra Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <cstring>
#include "common/logging/log.h"
#include "common/microprofile.h"
#include "core/hle/service/cam/y2r_u.h"
#include "core/hw/y2r.h"
#include "core/hw/y2r_fast.h"
#include "core/hw/y2r_ref.h"
#include "core/memory.h"

namespace HW::Y2R {

bool g_fast = false;

MICROPROFILE_DEFINE(Y2R_PerformConversion, "Y2R", "PerformConversion", MP_RGB(185, 66, 245));

namespace {

Fast::Scratch g_scratch;

#ifndef CITRA_WIIU_RELEASE
// diag builds, key on: one Y2RFAST line per new configuration (first 16), so a kit shows which path a game takes
void LogConfig(const Service::Y2R::ConversionConfiguration& c, Fast::Path why) {
    static Service::Y2R::ConversionConfiguration last{};
    static bool any = false;
    static int lines = 0;
    if (lines >= 16 || (any && std::memcmp(&c.input_format, &last.input_format, 8) == 0 &&
                        c.coefficients == last.coefficients && c.src_Y.transfer_unit == last.src_Y.transfer_unit &&
                        c.src_Y.gap == last.src_Y.gap && c.dst.transfer_unit == last.dst.transfer_unit &&
                        c.dst.gap == last.dst.gap && c.src_YUYV.transfer_unit == last.src_YUYV.transfer_unit))
        return;
    any = true;
    last = c;
    ++lines;
    LOG_INFO(Service_Y2R,
             "Y2RFAST {} in={} out={} rot={} blk={} {}x{} coef={},{},{},{},{},{},{},{} srcY {}/{} srcU {}/{} "
             "yuyv {}/{} dst {}/{} alpha={}",
             Fast::PathName(why), static_cast<int>(c.input_format), static_cast<int>(c.output_format),
             static_cast<int>(c.rotation), static_cast<int>(c.block_alignment), c.input_line_width,
             c.input_lines, c.coefficients[0], c.coefficients[1], c.coefficients[2], c.coefficients[3],
             c.coefficients[4], c.coefficients[5], c.coefficients[6], c.coefficients[7], c.src_Y.transfer_unit,
             c.src_Y.gap, c.src_U.transfer_unit, c.src_U.gap, c.src_YUYV.transfer_unit, c.src_YUYV.gap,
             c.dst.transfer_unit, c.dst.gap, c.alpha);
}

#endif
} // namespace

/**
 * Performs a Y2R colorspace conversion: the reference (y2r_ref.h: upstream's converter, with its notes on the
 * hardware) or, with the y2rfast key, the bit-exact fast path (y2r_fast.h) for the configurations it accepts.
 */
void PerformConversion(Memory::MemorySystem& memory, Service::Y2R::ConversionConfiguration cvt) {
    MICROPROFILE_SCOPE(Y2R_PerformConversion);
    if (g_fast) {
        Fast::Path why;
        const bool done = Fast::Convert(memory, cvt, g_scratch, &why);
#ifndef CITRA_WIIU_RELEASE // diag builds only (release builds log nothing)
        LogConfig(cvt, why);
#endif
        if (done)
            return;
    }
    Ref::PerformConversion(memory, cvt);
}

} // namespace HW::Y2R

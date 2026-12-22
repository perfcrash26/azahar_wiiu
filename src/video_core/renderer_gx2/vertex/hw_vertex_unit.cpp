// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

// One translation unit for the hardware-vertex draw (the gx2_hw_vertex.cpp of before the split):
// The build has no LTO: per-draw and per-vertex steps must share a translation unit to inline.
// The parts are listed in src/video_core/CMakeLists.txt as HEADER_FILE_ONLY (compiled here only).

#include "video_core/renderer_gx2/vertex/draw.cpp"
#include "video_core/renderer_gx2/vertex/arrays.cpp"
#include "video_core/renderer_gx2/vertex/route.cpp"
#include "video_core/renderer_gx2/vertex/gs_draw.cpp"
#include "video_core/renderer_gx2/vertex/program_scan.cpp"
#include "video_core/renderer_gx2/vertex/hw_options.cpp"
#include "video_core/renderer_gx2/diag/vertex_debug.cpp"
#include "video_core/renderer_gx2/diag/draw_counters.cpp"

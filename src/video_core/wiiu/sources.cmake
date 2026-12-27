# Wii U modules of video_core (included by video_core/CMakeLists.txt): the GPU thread and the GSP
# command handoff, the interrupt predictor, the CPU vertex-shading helpers, the frame hooks and
# the GPU front end's diagnostics. Plain C++ (no GX2): they build on any host.
target_sources(video_core PRIVATE
    wiiu/diag/gpu_diag.cpp
    wiiu/diag/gpu_diag.h
    wiiu/diag/pica_diag.cpp
    wiiu/diag/pica_diag.h
    wiiu/diag/reg_census.cpp
    wiiu/diag/reg_census.h
    wiiu/diag/reg_census_glue.h
    wiiu/gpu_thread/gpu_thread.cpp
    wiiu/gpu_thread/gpu_thread.h
    wiiu/gpu_thread/gsp_queue.cpp
    wiiu/gpu_thread/gsp_queue.h
    wiiu/gpu_thread/idle_rules.h
    wiiu/gpu_thread/fs_memo_rules.h
    wiiu/gpu_thread/list_pool.h
    wiiu/gpu_thread/overlay_rules.h
    wiiu/gpu_thread/pica_d6.cpp
    wiiu/gpu_thread/preloaded_lists.h
    wiiu/irq/copy_delay.h
    wiiu/irq/irq_predictor.cpp
    wiiu/irq/irq_predictor.h
    wiiu/irq/irq_rules.h
    wiiu/fbprof.cpp
    wiiu/fbprof.h
    wiiu/frame_hooks.cpp
    wiiu/frame_hooks.h
    wiiu/vsh/decoded_interpreter.cpp
    wiiu/vsh/decoded_interpreter.h
    wiiu/vsh/parallel_vs.cpp
    wiiu/vsh/parallel_vs.h
    wiiu/vsh/vertex_workers.cpp
    wiiu/vsh/vertex_workers.h
)

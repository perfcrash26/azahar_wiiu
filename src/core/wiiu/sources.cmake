# Wii U modules of core (included by core/CMakeLists.txt): page marks (the GPU write map, the
# vtxguard read guards and their pure rules).
target_sources(citra_core PRIVATE
    wiiu/pagemarks/guard_rules.h
    wiiu/pagemarks/page_marks.cpp
    wiiu/pagemarks/page_marks.h
    wiiu/pagemarks/trap_log.h
    wiiu/pagemarks/write_map.h
)

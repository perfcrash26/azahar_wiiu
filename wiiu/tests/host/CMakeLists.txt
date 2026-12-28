# Wii U host unit tests: pure parts of the Wii U port (no GX2, no console, no game files), one Catch2
# executable run by ctest. Builds on any Linux / macOS host, x86_64 or arm64, without devkitPro:
#   cmake -S wiiu/tests/host -B build-host && cmake --build build-host -j && ctest --test-dir build-host
# or in Docker: wiiu/tests/host/run-docker.sh. Needs the submodules externals/catch2, fmt, boost, xxHash, nihstro.
cmake_minimum_required(VERSION 3.20)
project(azahar_wiiu_host_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

get_filename_component(AZAHAR_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
set(AZAHAR_SRC "${AZAHAR_ROOT}/src")
set(AZAHAR_EXT "${AZAHAR_ROOT}/externals")

option(AZAHAR_HOST_TESTS_SYSTEM_CATCH2 "Use an installed Catch2 3 instead of externals/catch2" OFF)
if (AZAHAR_HOST_TESTS_SYSTEM_CATCH2)
    find_package(Catch2 3 REQUIRED)
else()
    set(CATCH_INSTALL_DOCS OFF CACHE BOOL "")
    set(CATCH_INSTALL_EXTRAS OFF CACHE BOOL "")
    add_subdirectory("${AZAHAR_EXT}/catch2" catch2 EXCLUDE_FROM_ALL)
    list(APPEND CMAKE_MODULE_PATH "${AZAHAR_EXT}/catch2/extras")
endif()
include(CTest)
include(Catch)

# common/setting_keys.h (generated in Azahar's build; settings.h needs it): the same CMake script, run in a build folder
set(AZAHAR_GEN "${CMAKE_CURRENT_BINARY_DIR}/gen")
file(MAKE_DIRECTORY "${AZAHAR_GEN}/common")
configure_file("${AZAHAR_SRC}/common/setting_keys.h.in" "${AZAHAR_GEN}/common/setting_keys.h.in" COPYONLY)
execute_process(COMMAND ${CMAKE_COMMAND} -P "${AZAHAR_ROOT}/CMakeModules/GenerateSettingKeys.cmake"
                WORKING_DIRECTORY "${AZAHAR_GEN}" RESULT_VARIABLE AZAHAR_GEN_RESULT)
if (NOT AZAHAR_GEN_RESULT EQUAL 0)
    message(FATAL_ERROR "GenerateSettingKeys.cmake failed")
endif()

# Azahar sources the tests link (pure code only)
add_library(azahar_host_src STATIC
    ${AZAHAR_SRC}/azahar_wiiu/battery/config.cpp
    ${AZAHAR_SRC}/azahar_wiiu/battery/seed_home.cpp
    ${AZAHAR_SRC}/azahar_wiiu/ui/title_text.cpp
    ${AZAHAR_SRC}/common/wiiu/home.cpp
    ${AZAHAR_SRC}/video_core/texture/etc1.cpp
    ${AZAHAR_SRC}/video_core/renderer_gx2/pixel/standin.cpp
    ${AZAHAR_SRC}/video_core/shader/generator/pica_fs_config.cpp
    # direct GX2 vertex compiler and the PICA interpreter it is checked against (vsdirect/)
    ${AZAHAR_SRC}/video_core/renderer_gx2/vertex/gx2_direct/r700/backend.cpp
    ${AZAHAR_SRC}/video_core/renderer_gx2/vertex/gx2_direct/r700/picavs.cpp
    # gsgpu: geometry-shader draws on the GPU, the pure parts (gx2/gsgpu_test.cpp)
    ${AZAHAR_SRC}/video_core/renderer_gx2/vertex/gx2_direct/gs_route.cpp
    ${AZAHAR_SRC}/video_core/shader/generator/shader_uniforms.cpp
    ${AZAHAR_SRC}/video_core/shader/shader_interpreter.cpp
    ${AZAHAR_SRC}/video_core/wiiu/vsh/decoded_interpreter.cpp
    ${AZAHAR_SRC}/video_core/shader/generator/shader_gen.cpp
    ${AZAHAR_SRC}/video_core/pica/shader_setup.cpp
    ${AZAHAR_SRC}/video_core/pica/shader_unit.cpp
    ${AZAHAR_SRC}/video_core/pica/primitive_assembly.cpp # shadowskip (gpu/shadow_skip_test.cpp)
    # guest hook table (core/guest_hooks_test.cpp; ResetTranslationBuffer is a stub there)
    ${AZAHAR_SRC}/core/arm/dyncom/guest_hooks.cpp
    # waitskip: loop signatures (core/waitskip_test.cpp)
    ${AZAHAR_SRC}/core/wiiu/waitskip/waitskip_sigs.cpp
)
target_include_directories(azahar_host_src PUBLIC
    ${AZAHAR_SRC}
    ${AZAHAR_GEN}
    ${AZAHAR_EXT}/fmt/include
    ${AZAHAR_EXT}/boost
    ${AZAHAR_EXT}/xxHash
    ${AZAHAR_EXT}/nihstro/include
    ${AZAHAR_EXT}/microprofile
)
target_compile_definitions(azahar_host_src PUBLIC FMT_HEADER_ONLY XXH_INLINE_ALL MICROPROFILE_ENABLED=0
    ENABLE_SOFTWARE_RENDERER # settings.h wants a renderer; nothing here uses one
    AZAHAR_R700_MUTANTS # the direct compiler's planted bugs for T4 (r700/backend.h); never in the Wii U build
    AZAHAR_GH_OWNER="perfcrash26") # common/wiiu/home.h; see home_owner_tests below
target_compile_options(azahar_host_src PRIVATE -w)

add_executable(wiiu_host_tests
    app/battery_config_test.cpp
    app/home_paths_test.cpp
    app/battery_seed_test.cpp
    app/title_text_test.cpp
    app/save_hotkey_test.cpp
    gx2/census_test.cpp
    gx2/cfsplit_test.cpp
    gx2/displaylist_test.cpp
    gx2/fbmemo_test.cpp
    gx2/gsgpu_test.cpp
    gx2/inplace_test.cpp
    gx2/lutring_test.cpp
    gx2/op_prof_test.cpp
    gx2/standin_test.cpp
    gx2/texdec_test.cpp
    gx2/texdec_routing_test.cpp
    gx2/texture_rules_test.cpp
    gx2/vcache_test.cpp
    gx2/vspath_keys_test.cpp
    gx2/wordfetch_test.cpp
    gpu/irq_rules_test.cpp
    gpu/reg_census_test.cpp
    gpu/write_map_test.cpp
    gpu/overlay_test.cpp
    gpu/idle_rules_test.cpp
    gpu/shadow_skip_test.cpp
    core/guard_rules_test.cpp
    core/byte_order_test.cpp
    core/exclusive_rules_test.cpp
    core/guest_prof_test.cpp
    core/guest_hooks_test.cpp
    core/waitskip_test.cpp
    core/one_prof_test.cpp
    core/media_swar_test.cpp
    core/cdp_mode_test.cpp
    core/vfp_rz_test.cpp
    core/y2r_fast_test.cpp
    support/log_stub.cpp
    vsdirect/programs.cpp
    vsdirect/t1_encoder_test.cpp
    vsdirect/t2_t3_test.cpp
    vsdirect/t4_mutants_test.cpp
    vsdirect/t5_vsloop_test.cpp
    vsdirect/vsdirect.cpp
)
target_link_libraries(wiiu_host_tests PRIVATE azahar_host_src Catch2::Catch2WithMain)
target_compile_definitions(wiiu_host_tests PRIVATE
    AZAHAR_HOST_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data"
    AZAHAR_HOST_TEST_DATA_VSDIRECT="${CMAKE_CURRENT_SOURCE_DIR}/vsdirect/data")

catch_discover_tests(wiiu_host_tests)

# The owner's name in the SD folders (common/wiiu/home.h): the app gets it from CMakeModules/GhOwner.cmake; here
# fixed, so the path tests know what to expect: perfcrash26 in wiiu_host_tests, a fork's name in home_owner_tests
# (home.cpp built again with it). The owner rules themselves: wiiu/tests/release/test-owner.sh (needs git).
add_executable(home_owner_tests app/home_paths_test.cpp ${AZAHAR_SRC}/common/wiiu/home.cpp)
target_include_directories(home_owner_tests PRIVATE ${AZAHAR_SRC})
target_compile_definitions(home_owner_tests PRIVATE AZAHAR_GH_OWNER="fork-user_2" AZAHAR_HOST_TEST_FORK_OWNER)
target_link_libraries(home_owner_tests PRIVATE Catch2::Catch2WithMain)
catch_discover_tests(home_owner_tests TEST_PREFIX "fork owner: ")
find_program(AZAHAR_HOST_GIT git)
if (AZAHAR_HOST_GIT)
    add_test(NAME "owner rules (CMake and gh-owner.sh)" COMMAND bash "${AZAHAR_ROOT}/wiiu/tests/release/test-owner.sh")
endif()

# Optional, not a test: regenerates pixel/standin_ps.inc with an x86 CafeGLSL build (include/, lib/libcafeglsl.a)
set(AZAHAR_CAFEGLSL_X86_DIR "" CACHE PATH "x86 CafeGLSL (include, lib) for the standin_gen tool")
if (AZAHAR_CAFEGLSL_X86_DIR)
    add_executable(standin_gen tools/standin_gen.cpp support/log_stub.cpp)
    target_include_directories(standin_gen PRIVATE ${AZAHAR_CAFEGLSL_X86_DIR}/include)
    target_link_libraries(standin_gen PRIVATE azahar_host_src
        ${AZAHAR_CAFEGLSL_X86_DIR}/lib/libcafeglsl.a z pthread dl)
endif()

# vfprz: the host FPU's rounding mode is changed at run time in this file
set_source_files_properties(core/vfp_rz_test.cpp PROPERTIES COMPILE_OPTIONS "-frounding-math")

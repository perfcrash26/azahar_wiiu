add_executable(citra_wiiu
    atomic64.cpp
    battery.cpp
    battery.h
    d0_count.cpp
    d0_count.h
    d0_gx2_list.h
    d0_gx2wrap.S
    emu_window_wiiu.cpp
    emu_window_wiiu.h
    entropy.cpp
    gx2_output.cpp
    gx2_output.h
    input_script.cpp
    input_script.h
    input_wiiu.cpp
    input_wiiu.h
    fastmem_tools.cpp
    fastmem_tools.h
    guest_threads.cpp
    guest_threads.h
    main.cpp
    picker.cpp
    picker.h
    picker_font.h
    udplog.c
    udplog.h
)

create_target_directory_groups(citra_wiiu)

target_link_libraries(citra_wiiu PRIVATE citra_common citra_core video_core audio_core input_common network)
target_link_libraries(citra_wiiu PRIVATE SDL2::SDL2 ${PLATFORM_LIBRARIES} Threads::Threads)

# every OSReport line also goes to UDP :4405 and the SD log (udplog.c)
target_link_options(citra_wiiu PRIVATE -Wl,--wrap=OSReport)
# D0c: newlib lock / condition calls counted (d0_count.cpp)
target_link_options(citra_wiiu PRIVATE -Wl,--wrap=__syscall_lock_acquire -Wl,--wrap=__syscall_lock_acquire_recursive -Wl,--wrap=__syscall_cond_signal -Wl,--wrap=__syscall_cond_broadcast -Wl,--wrap=__syscall_cond_wait -Wl,--wrap=__syscall_malloc_lock)
# D0: GX2 call counts (d0_gx2wrap.S trampolines for the functions in d0_gx2_list.h)
target_link_options(citra_wiiu PRIVATE -Wl,--wrap=GX2Invalidate -Wl,--wrap=GX2SetAttribBuffer -Wl,--wrap=GX2DrawEx -Wl,--wrap=GX2DrawIndexedEx -Wl,--wrap=GX2SetScissor -Wl,--wrap=GX2SetCullOnlyControl -Wl,--wrap=GX2InitSampler -Wl,--wrap=GX2SetViewport -Wl,--wrap=GX2SetPixelTexture -Wl,--wrap=GX2SetPixelSampler -Wl,--wrap=GX2SetColorControl -Wl,--wrap=GX2SetColorBuffer -Wl,--wrap=GX2SetPixelUniformBlock -Wl,--wrap=GX2SetDepthOnlyControl -Wl,--wrap=GX2SetVertexUniformBlock -Wl,--wrap=GX2SetStencilMask -Wl,--wrap=GX2SetDepthStencilControl -Wl,--wrap=GX2SetDepthBuffer -Wl,--wrap=GX2SetAlphaTest -Wl,--wrap=GX2SetVertexShader -Wl,--wrap=GX2SetPixelShader -Wl,--wrap=GX2SetFetchShader -Wl,--wrap=GX2SetBlendControl -Wl,--wrap=GX2SetBlendConstantColor -Wl,--wrap=GX2SetRasterizerClipControlEx -Wl,--wrap=GX2InitSamplerXYFilter -Wl,--wrap=GX2InitSamplerClamping -Wl,--wrap=GX2InitSamplerBorderType -Wl,--wrap=GX2Flush -Wl,--wrap=GX2DrawDone -Wl,--wrap=GX2ClearColor -Wl,--wrap=GX2ClearDepthStencilEx -Wl,--wrap=GX2CopyColorBufferToScanBuffer -Wl,--wrap=GX2SetContextState -Wl,--wrap=GX2InitFetchShaderEx -Wl,--wrap=GX2SampleTopGPUCycle -Wl,--wrap=GX2SampleBottomGPUCycle)

wut_create_rpx(citra_wiiu)

# The Wii U Menu tile: "Azahar", "Azahar Exp3" when the checkout is the tag citra-exp3 (git, or GIT-TAG in an exported
# tree), plus " diag" for a diag build (CITRA_WIIU_RELEASE=OFF) of a tagged level. CITRA_WIIU_APP_NAME overrides it.
set(CITRA_WIIU_APP_NAME "" CACHE STRING "Wii U Menu tile name (empty: derived from the release tag)")
set(app_name "${CITRA_WIIU_APP_NAME}")
if (NOT app_name)
    set(app_name "Azahar")
    set(app_tag "")
    if (EXISTS "${PROJECT_SOURCE_DIR}/GIT-TAG")
        file(STRINGS "${PROJECT_SOURCE_DIR}/GIT-TAG" app_tag LIMIT_COUNT 1)
    else()
        find_package(Git QUIET)
        if (GIT_FOUND)
            execute_process(COMMAND "${GIT_EXECUTABLE}" describe --tags --exact-match
                            WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}" OUTPUT_VARIABLE app_tag
                            OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        endif()
    endif()
    if (app_tag MATCHES "^citra-exp(.+)$")
        set(app_name "Azahar Exp${CMAKE_MATCH_1}")
        if (NOT CITRA_WIIU_RELEASE)
            string(APPEND app_name " diag")
        endif()
    endif()
endif()
message(STATUS "Wii U tile: ${app_name}")
wut_create_wuhb(citra_wiiu NAME "${app_name}" SHORTNAME "${app_name}" AUTHOR "Azahar Emulator Project"
                ICON "${PROJECT_SOURCE_DIR}/wiiu/azahar-icon-128.png" OUTPUT "${CMAKE_BINARY_DIR}/azahar_wiiu.wuhb")

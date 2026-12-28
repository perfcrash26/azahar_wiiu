add_executable(azahar_wiiu
    app/app.h
    app/app_main.cpp
    app/emu_thread.cpp
    app/exit.cpp
    app/keys_apply.cpp
    app/lifecycle.cpp
    app/main.cpp
    app/session.cpp
    app/session.h
    battery/battery.h
    battery/checkpoint.cpp
    battery/config.cpp
    battery/config.h
    battery/input_script.cpp
    battery/input_script.h
    battery/runner.cpp
    battery/seed_home.cpp
    battery/seed_home.h
    compat/atomic64.cpp
    compat/entropy.cpp
    diag/coreinit_exports.cpp
    diag/coreinit_exports.h
    diag/guest_threads.cpp
    diag/guest_threads.h
    diag/measure.cpp
    diag/measure.h
    diag/memrace.cpp
    diag/memrace.h
    diag/run_watch.cpp
    diag/run_watch.h
    input/input_wiiu.cpp
    input/input_wiiu.h
    input/save_hotkey.h
    output/emu_window_wiiu.cpp
    output/emu_window_wiiu.h
    output/gx2_output.cpp
    output/gx2_output.h
    output/gx2_sync_wrap.cpp
    output/sdl_wiiu_internal.h
    storage/picker.cpp
    storage/picker.h
    storage/settings.cpp
    storage/settings.h
    storage/states.cpp
    storage/states.h
    ui/azahar_logo.h
    ui/canvas.cpp
    ui/font6x8.h
    ui/game_titles.cpp
    ui/load_screen.cpp
    ui/splash.cpp
    ui/title_text.cpp
    ui/title_text.h
    ui/ui.h
    ui/version.cpp
)

create_target_directory_groups(azahar_wiiu)

target_link_libraries(azahar_wiiu PRIVATE citra_common citra_core video_core audio_core input_common network)
target_link_libraries(azahar_wiiu PRIVATE SDL2::SDL2 ${PLATFORM_LIBRARIES} Threads::Threads)

# The version on the splash and the picker: the Azahar release this port is based on, and the Exp level being built
set(AZAHAR_WIIU_BASE "2126.2")
set(AZAHAR_WIIU_LEVEL "Exp6" CACHE STRING "Exp level shown on the splash and the picker")
target_compile_definitions(azahar_wiiu PRIVATE AZAHAR_WIIU_BASE="${AZAHAR_WIIU_BASE}"
                           AZAHAR_WIIU_LEVEL="${AZAHAR_WIIU_LEVEL}")

# every OSReport line also goes to UDP :4405 and the SD log (udplog.c)
target_link_options(azahar_wiiu PRIVATE -Wl,--wrap=OSReport)
# I8: output/gx2_sync_wrap.cpp (GX2 syncs end the open display list first)
target_link_options(azahar_wiiu PRIVATE -Wl,--wrap=GX2WaitTimeStamp -Wl,--wrap=GX2SwapScanBuffers -Wl,--wrap=GX2ConvertDepthBufferToTextureSurface
    -Wl,--wrap=GX2Flush -Wl,--wrap=GX2DrawDone -Wl,--wrap=GX2ClearColor -Wl,--wrap=GX2ClearDepthStencilEx
    -Wl,--wrap=GX2CopyColorBufferToScanBuffer -Wl,--wrap=GX2SetContextState)

wut_create_rpx(azahar_wiiu)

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
    if (app_tag MATCHES "^(citra|azahar-wiiu)-exp(.+)$")
        set(app_name "Azahar Exp${CMAKE_MATCH_2}")
        if (NOT CITRA_WIIU_RELEASE)
            string(APPEND app_name " diag")
        endif()
    endif()
endif()
message(STATUS "Wii U tile: ${app_name}")
# The owner the app was built for (CMakeModules/GhOwner.cmake), readable in the wuhb: its content is stored as is,
# so wiiu/tools/release-zip.py checks this line against the publishing account (the app does not read it)
set(wuhb_content "${CMAKE_BINARY_DIR}/wuhb-content")
file(CONFIGURE OUTPUT "${wuhb_content}/gh-owner.txt" CONTENT "AZAHAR_GH_OWNER=${GH_OWNER_RESOLVED}\n")
wut_create_wuhb(azahar_wiiu NAME "${app_name}" SHORTNAME "${app_name}" AUTHOR "Azahar Emulator Project" CONTENT "${wuhb_content}"
                ICON "${PROJECT_SOURCE_DIR}/wiiu/azahar-icon-128.png" OUTPUT "${CMAKE_BINARY_DIR}/azahar_wiiu.wuhb")

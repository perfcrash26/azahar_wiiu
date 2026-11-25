add_executable(citra_wiiu
    atomic64.cpp
    battery.cpp
    battery.h
    emu_window_wiiu.cpp
    emu_window_wiiu.h
    entropy.cpp
    gx2_output.cpp
    gx2_output.h
    input_script.cpp
    input_script.h
    input_wiiu.cpp
    input_wiiu.h
    main.cpp
    udplog.c
    udplog.h
)

create_target_directory_groups(citra_wiiu)

target_link_libraries(citra_wiiu PRIVATE citra_common citra_core video_core audio_core input_common network)
target_link_libraries(citra_wiiu PRIVATE SDL2::SDL2 ${PLATFORM_LIBRARIES} Threads::Threads)

# every OSReport line also goes to UDP :4405 and the SD log (udplog.c)
target_link_options(citra_wiiu PRIVATE -Wl,--wrap=OSReport)

wut_create_rpx(citra_wiiu)

wut_create_wuhb(citra_wiiu NAME "Azahar" SHORTNAME "Azahar" AUTHOR "Azahar Emulator Project")

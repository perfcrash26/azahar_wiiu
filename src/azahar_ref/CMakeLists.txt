# Headless Linux reference runner for the Wii U battery (see main_ref.cpp)
add_executable(azahar_ref
    main_ref.cpp
    ../azahar_wiiu/battery/checkpoint.cpp
    ../azahar_wiiu/battery/config.cpp
    ../azahar_wiiu/battery/runner.cpp
    ../azahar_wiiu/battery/seed_home.cpp
    ../azahar_wiiu/diag/guest_threads.cpp
    ../azahar_wiiu/battery/input_script.cpp
    ../azahar_wiiu/input/input_wiiu.cpp
)
target_link_libraries(azahar_ref PRIVATE citra_common citra_core video_core audio_core input_common network)
if (TARGET SDL2::SDL2)
    target_link_libraries(azahar_ref PRIVATE SDL2::SDL2)
else()
    # PowerPC qemu reference: no SDL2, script input only
    target_include_directories(azahar_ref PRIVATE sdl_stub)
endif()
target_link_libraries(azahar_ref PRIVATE ${PLATFORM_LIBRARIES} Threads::Threads)

# Headless Linux reference runner for the Wii U battery (see main_ref.cpp)
add_executable(citra_ref
    main_ref.cpp
    ../citra_wiiu/battery.cpp
    ../citra_wiiu/input_script.cpp
    ../citra_wiiu/input_wiiu.cpp
)
target_link_libraries(citra_ref PRIVATE citra_common citra_core video_core audio_core input_common network)
if (TARGET SDL2::SDL2)
    target_link_libraries(citra_ref PRIVATE SDL2::SDL2)
else()
    # PowerPC qemu reference: no SDL2, script input only
    target_include_directories(citra_ref PRIVATE sdl_stub)
endif()
target_link_libraries(citra_ref PRIVATE ${PLATFORM_LIBRARIES} Threads::Threads)

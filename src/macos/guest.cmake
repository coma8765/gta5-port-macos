include(src/macos/audio.cmake)

add_library(ps5_guest_window STATIC src/macos/guest_input.mm src/macos/guest_window.mm)
target_include_directories(ps5_guest_window PUBLIC src include)
target_compile_options(ps5_guest_window PRIVATE -fobjc-arc)
target_link_libraries(ps5_guest_window PUBLIC "-framework AppKit" "-framework Metal" "-framework QuartzCore")

if(BUILD_TESTING)
    foreach(name IN ITEMS guest_keyboard guest_window guest_tiles guest_frames)
        add_executable(${name}_test tests/macos/${name}.cpp)
        target_link_libraries(${name}_test PRIVATE ps5_guest_window)
        add_test(NAME macos.${name} COMMAND ${name}_test)
    endforeach()
endif()

# Opt-in display test. CTest stays headless.
if(BUILD_TESTING)
    add_executable(guest_presentation EXCLUDE_FROM_ALL tests/macos/guest_presentation.mm)
    target_compile_options(guest_presentation PRIVATE -fobjc-arc)
    target_link_libraries(guest_presentation PRIVATE ps5_guest_window)
endif()

if(BUILD_TESTING AND TARGET ps5_cpu)
    add_executable(guest_surface_test tests/macos/guest_surface.cpp)
    target_link_libraries(guest_surface_test PRIVATE ps5_guest_window ps5_cpu)
    ps5_sign_cpu(guest_surface_test)
    add_test(NAME macos.guest_surface COMMAND guest_surface_test)
    set_tests_properties(macos.guest_surface PROPERTIES SKIP_RETURN_CODE 77)
endif()

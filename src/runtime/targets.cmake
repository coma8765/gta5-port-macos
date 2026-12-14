add_library(ps5_display STATIC src/services/display.cpp)
target_include_directories(ps5_display PUBLIC include src)

add_library(ps5_runtime STATIC src/runtime/preflight.cpp src/runtime/startup.cpp)
target_include_directories(ps5_runtime PUBLIC src)
target_link_libraries(ps5_runtime PRIVATE ps5_content PUBLIC ps5_loader)

# The read-only CLI never registers an execution backend.
add_executable(ps5run src/cli/main.cpp)
target_link_libraries(ps5run PRIVATE ps5_runtime)

if(APPLE)
    add_executable(ps5_bounded src/cli/bounded.cpp)
    target_link_libraries(ps5_bounded PRIVATE ps5_runtime)
endif()

if(TARGET ps5_cpu)
    target_sources(ps5_runtime PRIVATE src/services/vorbis.cpp)
    set(PS5_STB_VORBIS_FILE "" CACHE FILEPATH "Optional local copy of the pinned stb_vorbis.c")
    if(PS5_STB_VORBIS_FILE)
        # https://raw.githubusercontent.com/nothings/stb/21866938dc8288aec83f31bb02e655a0d3847cd7/stb_vorbis.c
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${PS5_STB_VORBIS_FILE}")
        file(READ "${PS5_STB_VORBIS_FILE}" vorbis_source)
        string(SHA256 vorbis_hash "${vorbis_source}")
        if(NOT vorbis_hash STREQUAL "97a8febc738e6a29fafc8d8bc557c7f17ad3db7ba6544485f59395cc6008b764")
            message(FATAL_ERROR "PS5_STB_VORBIS_FILE does not match pinned stb revision 21866938")
        endif()
        # Keep the API private to the adapter's anonymous namespace. The
        # decoder rebuilds its CRC table on every open, so isolate threads.
        string(REPLACE "extern \"C\" {" "extern \"C++\" {" vorbis_source "${vorbis_source}")
        string(REPLACE "static uint32 crc_table[256]" "static thread_local uint32 crc_table[256]"
               vorbis_source "${vorbis_source}")
        set(vorbis_include "${CMAKE_CURRENT_BINARY_DIR}/ps5_stb_vorbis.inc")
        file(CONFIGURE OUTPUT "${vorbis_include}" CONTENT "@vorbis_source@" @ONLY)
        unset(vorbis_source)
        set_property(SOURCE src/services/vorbis.cpp APPEND PROPERTY COMPILE_DEFINITIONS
                     "PS5_STB_VORBIS_INCLUDE=\"${vorbis_include}\"")
    endif()
    target_sources(ps5_runtime PRIVATE src/runtime/bounded.cpp src/runtime/session.cpp src/services/read.cpp
        src/services/init_env.cpp src/services/atexit.cpp src/services/constructors.cpp
        src/runtime/dt_init.cpp)
    target_sources(ps5_runtime PRIVATE src/runtime/generated_startup.cpp)
    target_link_libraries(ps5_runtime PUBLIC ps5_cpu)
    target_sources(ps5_runtime PRIVATE src/runtime/draw.cpp src/runtime/graphics.cpp)
    target_sources(ps5_runtime PRIVATE src/runtime/native_startup.cpp)
    target_link_libraries(ps5_runtime PRIVATE ps5_gpu)
endif()

if(BUILD_TESTING)
    if(TARGET ps5_bounded)
        set(bounded_test_command "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/integration/bounded.py" "$<TARGET_FILE:ps5_bounded>")
        add_test(NAME runtime.gate COMMAND ${bounded_test_command} "${FIXTURE_DIR}")
        if(PS5_PRIVATE_IMAGE)
            add_test(NAME private_gate COMMAND ${bounded_test_command} "${PS5_PRIVATE_IMAGE}")
            set_tests_properties(private_gate PROPERTIES LABELS private TIMEOUT 30)
        endif()
    endif()
    set(preflight_test "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/integration/preflight.py" "$<TARGET_FILE:ps5run>" "${FIXTURE_DIR}")
    add_test(NAME runtime.preflight COMMAND ${preflight_test})
    add_executable(offers_test tests/integration/offers.cpp)
    target_link_libraries(offers_test PRIVATE ps5_runtime)
    set(offers_test_command "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/integration/offers.py" "$<TARGET_FILE:ps5run>" "$<TARGET_FILE:offers_test>")
    add_test(NAME runtime.offers COMMAND ${offers_test_command} "${FIXTURE_DIR}/C")
    if(PS5_PRIVATE_IMAGE)
        add_test(NAME private_offers COMMAND ${offers_test_command} "${PS5_PRIVATE_IMAGE}" private)
        set_tests_properties(private_offers PROPERTIES LABELS private TIMEOUT 30)
        add_executable(backing_test tests/integration/backing.cpp)
        target_link_libraries(backing_test PRIVATE ps5_content ps5_loader)
        add_test(NAME private_backing COMMAND backing_test "${PS5_PRIVATE_IMAGE}")
        set_tests_properties(private_backing PROPERTIES LABELS private TIMEOUT 15)
        add_test(NAME private_preflight COMMAND ${preflight_test} "${PS5_PRIVATE_IMAGE}")
        set_tests_properties(private_preflight PROPERTIES LABELS private TIMEOUT 30)
    endif()
    set(callable_test "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/integration/callable.py" "$<TARGET_FILE:ps5run>" "${FIXTURE_LLVM}")
    if(TARGET ps5_cpu)
        add_executable(vorbis_test tests/services/vorbis.cpp)
        target_link_libraries(vorbis_test PRIVATE ps5_runtime)
        if(PS5_STB_VORBIS_FILE)
            find_program(PS5_FFMPEG ffmpeg)
        endif()
        if(PS5_STB_VORBIS_FILE AND PS5_FFMPEG)
            set(tone "${CMAKE_CURRENT_BINARY_DIR}/ps5-tone.ogg")
            add_test(NAME services.vorbis.tone COMMAND "${PS5_FFMPEG}" -v error -nostdin -y
                -f lavfi -i sine=frequency=440:sample_rate=48000:duration=0.256
                -ac 2 -c:a vorbis -strict experimental "${tone}")
            set_tests_properties(services.vorbis.tone PROPERTIES FIXTURES_SETUP vorbis_tone TIMEOUT 10)
            add_test(NAME services.vorbis COMMAND vorbis_test "${tone}")
            set_tests_properties(services.vorbis PROPERTIES FIXTURES_REQUIRED vorbis_tone)
        else()
            add_test(NAME services.vorbis COMMAND vorbis_test)
        endif()
        add_executable(bounded_test tests/runtime/bounded.cpp)
        target_link_libraries(bounded_test PRIVATE ps5_runtime ps5_loader)
        add_dependencies(bounded_test fixtures)
        ps5_sign_cpu(bounded_test)
        add_test(NAME runtime.bounded COMMAND bounded_test "${FIXTURE_DIR}/C/eboot.bin")
        set_tests_properties(runtime.bounded PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)

        add_executable(traps_test tests/runtime/traps.cpp)
        target_link_libraries(traps_test PRIVATE ps5_runtime ps5_loader)
        ps5_sign_cpu(traps_test)
        add_test(NAME runtime.traps COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/integration/traps.py" "$<TARGET_FILE:traps_test>" "${FIXTURE_LLVM}")
        set_tests_properties(runtime.traps PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)
        add_executable(startup_test tests/cpu/startup.cpp)
        target_link_libraries(startup_test PRIVATE ps5_runtime)
        ps5_sign_cpu(startup_test)
        add_test(NAME runtime.startup COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/cpu/startup.py" "$<TARGET_FILE:startup_test>" "${FIXTURE_LLVM}")
        set_tests_properties(runtime.startup PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)

        add_executable(native_startup_test tests/cpu/native.cpp)
        target_link_libraries(native_startup_test PRIVATE ps5_runtime)
        ps5_sign_cpu(native_startup_test)
        add_test(NAME runtime.native_startup COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/cpu/native.py" "$<TARGET_FILE:native_startup_test>" "${FIXTURE_LLVM}")
        set_tests_properties(runtime.native_startup PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)

        add_executable(indirect_test tests/integration/indirect.cpp)
        target_link_libraries(indirect_test PRIVATE ps5_loader ps5_cpu)
        ps5_sign_cpu(indirect_test)
        add_test(NAME runtime.indirect COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/integration/indirect.py" "$<TARGET_FILE:indirect_test>" "${FIXTURE_LLVM}")
        set_tests_properties(runtime.indirect PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)

        add_executable(session_test tests/integration/session.cpp tests/integration/fixtures.cpp)
        target_link_libraries(session_test PRIVATE ps5_runtime ps5_content ps5_loader)
        add_dependencies(session_test fixtures)
        ps5_sign_cpu(session_test)
        list(APPEND callable_test "$<TARGET_FILE:session_test>" "${FIXTURE_DIR}")
        add_test(NAME runtime.session COMMAND session_test "${FIXTURE_DIR}")
        add_test(NAME runtime.read COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/integration/read.py" "$<TARGET_FILE:session_test>" "${FIXTURE_DIR}")
        set_tests_properties(runtime.session runtime.read PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)
    endif()
    add_test(NAME runtime.callable COMMAND ${callable_test})
endif()

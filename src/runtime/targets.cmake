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

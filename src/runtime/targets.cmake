add_library(ps5_runtime STATIC src/runtime/preflight.cpp)
target_include_directories(ps5_runtime PUBLIC src)
target_link_libraries(ps5_runtime PRIVATE ps5_content ps5_loader)

# The read-only CLI never registers an execution backend.
add_executable(ps5run src/cli/main.cpp)
target_link_libraries(ps5run PRIVATE ps5_runtime)

if(TARGET ps5_cpu)
    target_sources(ps5_runtime PRIVATE src/runtime/session.cpp src/services/read.cpp)
    target_link_libraries(ps5_runtime PUBLIC ps5_cpu)
endif()

if(BUILD_TESTING)
    set(preflight_test "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/integration/preflight.py" "$<TARGET_FILE:ps5run>" "${FIXTURE_DIR}")
    add_test(NAME runtime.preflight COMMAND ${preflight_test})
    if(PS5_PRIVATE_IMAGE)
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

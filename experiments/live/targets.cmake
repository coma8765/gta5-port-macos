if(APPLE AND TARGET ps5_cpu AND BUILD_TESTING)
    add_executable(native_boundary_test tests/runtime/native_boundary.cpp)
    target_link_libraries(native_boundary_test PRIVATE ps5_runtime)
    ps5_sign_cpu(native_boundary_test)
    add_test(NAME runtime.native_boundary COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/cpu/native.py" "$<TARGET_FILE:native_boundary_test>" "${FIXTURE_LLVM}")
    set_tests_properties(runtime.native_boundary PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)

    add_executable(ps5_live experiments/live/main.cpp experiments/live/start.cpp)
    target_link_libraries(ps5_live PRIVATE ps5_runtime ps5_content)
    target_compile_definitions(ps5_live PRIVATE
        LIVE_PYTHON="${Python3_EXECUTABLE}"
        LIVE_SCRIPT="${PROJECT_SOURCE_DIR}/tests/cpu/serialized.py"
        LIVE_BUILD="${CMAKE_BINARY_DIR}")
    ps5_sign_cpu(ps5_live)
    add_test(NAME runtime.live_gate COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/integration/live.py" "$<TARGET_FILE:ps5_live>")
    if(PS5_PRIVATE_IMAGE)
        add_executable(live_plan_test tests/integration/live_plan.cpp)
        target_include_directories(live_plan_test PRIVATE experiments/live)
        target_link_libraries(live_plan_test PRIVATE ps5_runtime)
        add_test(NAME private_live_plan COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/integration/live_plan.py" "$<TARGET_FILE:ps5run>"
            "$<TARGET_FILE:live_plan_test>" "${PS5_PRIVATE_IMAGE}")
        set_tests_properties(private_live_plan PROPERTIES LABELS private TIMEOUT 45)
        add_test(NAME private_live_prepare COMMAND "${Python3_EXECUTABLE}"
            "${PROJECT_SOURCE_DIR}/tests/integration/live.py" "$<TARGET_FILE:ps5_live>" "${PS5_PRIVATE_IMAGE}")
        set_tests_properties(private_live_prepare PROPERTIES LABELS private TIMEOUT 30)
    endif()
endif()

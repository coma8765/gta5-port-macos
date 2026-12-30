add_test(NAME fixture_digests COMMAND ${generate} --compare)
add_test(NAME dependency_relocation COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/loader/dependency.py" "$<TARGET_FILE:ps5_startup>"
    "${FIXTURE_DIR}" "${FIXTURE_LLVM}")
foreach(component IN ITEMS content loader)
    add_executable(${component}_test ${component}/test.cpp)
    target_link_libraries(${component}_test PRIVATE ps5_${component})
    add_test(NAME ${component} COMMAND ${component}_test)
endforeach()
add_test(NAME truncated_wrapper COMMAND ps5_startup "${FIXTURE_DIR}/bad")
set_tests_properties(truncated_wrapper PROPERTIES PASS_REGULAR_EXPRESSION "invalid_test_wrapper")
# The optimized native library has no Python module. Keep the originally
# configured wheel available to the independent Python startup test.
set(wheel_root "$CACHE{UNICORN_ROOT}")
if(TARGET ps5_unicorn AND EXISTS "${wheel_root}/__init__.py")
    get_filename_component(unicorn_path "${wheel_root}" DIRECTORY)
    add_test(NAME synthetic_startup COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/startup.py" "$<TARGET_FILE:ps5_startup>"
        "${FIXTURE_DIR}" "${FIXTURE_LLVM}/llvm-readobj" "$<TARGET_FILE:ps5_unicorn>")
    set_tests_properties(synthetic_startup PROPERTIES ENVIRONMENT "PYTHONPATH=${unicorn_path}" TIMEOUT 20 SKIP_RETURN_CODE 77)
elseif(PS5_CPU)
    message(WARNING "Synthetic execution requires the Unicorn 2.1.4 Python package. See README.md.")
endif()
set(PS5_PRIVATE_IMAGE "" CACHE FILEPATH "Opt into the PLAN.md appendix image check")
if(PS5_PRIVATE_IMAGE)
    add_test(NAME private_inventory COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/integration/private.py" "$<TARGET_FILE:ps5_startup>" "${PS5_PRIVATE_IMAGE}")
    set_tests_properties(private_inventory PROPERTIES LABELS private TIMEOUT 15)
endif()

add_executable(indexed_preflight "${PROJECT_SOURCE_DIR}/tools/indexed_preflight.cpp")
target_include_directories(indexed_preflight PRIVATE
    "${PROJECT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/experiments/live")
target_link_libraries(indexed_preflight PRIVATE ps5_gpu)
add_test(NAME gpu.analyze_submission COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tools/test_analyze_gpu_submission.py")
set_tests_properties(gpu.analyze_submission PROPERTIES
    ENVIRONMENT "INDEXED_PREFLIGHT=$<TARGET_FILE:indexed_preflight>" TIMEOUT 30)

add_test(NAME gpu.analyze_ownership COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tools/test_gpu_ownership.py")

add_test(NAME gpu.analyze_shaders COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tools/test_analyze_shaders.py")

add_test(NAME gpu.shader_report COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tools/test_shader_report.py")

add_test(NAME gpu.graphics_archive COMMAND "${Python3_EXECUTABLE}" -B
    "${PROJECT_SOURCE_DIR}/tools/test_extract_graphics.py")

add_test(NAME gpu.shader_export_worker COMMAND "${Python3_EXECUTABLE}" -B -m unittest
    test_export_shader_projection test_dynamic_storage_proof test_metal_pack test_metal_artifact_cache)
set_tests_properties(gpu.shader_export_worker PROPERTIES
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}/tools/anyps5" TIMEOUT 90)

add_test(NAME services.trace COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/service_trace.py")

if(APPLE)
    add_executable(service_timer_fixture services/service_timer.cpp)
    target_include_directories(service_timer_fixture PRIVATE "${PROJECT_SOURCE_DIR}/experiments/live")
    add_test(NAME services.calibration COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/service_calibration.py" "$<TARGET_FILE:service_timer_fixture>")
endif()

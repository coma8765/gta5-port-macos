add_executable(gpu_decode c1.cpp)
target_link_libraries(gpu_decode PRIVATE ps5_gpu)

if(BUILD_TESTING)
    add_executable(gpu_test ../../tests/gpu/test.cpp)
    add_test(NAME gpu.miniatures COMMAND gpu_test)
    target_link_libraries(gpu_test PRIVATE ps5_gpu)
    add_test(NAME gpu.c1 COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/gpu/c1.py" "$<TARGET_FILE:gpu_decode>")
    if(APPLE)
        enable_language(OBJCXX)
        add_executable(gpu_offscreen offscreen.cpp offscreen.mm)
        set_target_properties(gpu_offscreen PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
        target_compile_options(gpu_offscreen PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
        target_link_libraries(gpu_offscreen PRIVATE ps5_gpu "-framework Metal" "-framework Foundation")
        add_test(NAME gpu.offscreen COMMAND gpu_offscreen)
        set_tests_properties(gpu.offscreen PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
    endif()
endif()

# Explicit opt-in. No network or third-party input during configure, build or CTest.
add_custom_target(gpu_capture
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/capture.py"
          "$<TARGET_FILE:gpu_decode>" "${CMAKE_CURRENT_BINARY_DIR}/cache"
  DEPENDS gpu_decode VERBATIM)

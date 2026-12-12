option(PS5_GPU_COMPARE "Compare direct Metal with validated SPIR-V via MoltenVK" OFF)

if(BUILD_TESTING OR PS5_GPU_COMPARE)
    add_library(comparison_workload STATIC workload.cpp)
    target_link_libraries(comparison_workload PUBLIC ps5_gpu)
    target_include_directories(comparison_workload PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/..")
endif()

if(BUILD_TESTING)
    add_executable(comparison_test ../../../tests/gpu/comparison.cpp)
    target_link_libraries(comparison_test PRIVATE comparison_workload)
    add_test(NAME gpu.comparison.workload COMMAND comparison_test)
endif()

if(NOT PS5_GPU_COMPARE)
    return()
endif()
if(NOT APPLE)
    message(FATAL_ERROR "PS5_GPU_COMPARE requires macOS and Metal")
endif()

find_path(VULKAN_HEADERS vulkan/vulkan.h REQUIRED)
find_library(MOLTENVK_LIBRARY NAMES MoltenVK REQUIRED)
find_program(GLSLANG NAMES glslangValidator glslang REQUIRED)
find_program(SPIRV_VAL spirv-val REQUIRED)

add_executable(gpu_compare main.mm pipeline.cpp vulkan.cpp)
target_compile_options(gpu_compare PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
target_include_directories(gpu_compare PRIVATE "${VULKAN_HEADERS}")
target_link_libraries(gpu_compare PRIVATE comparison_workload gpu_readback "${MOLTENVK_LIBRARY}")

foreach(stage IN ITEMS vert frag)
    set(source "${CMAKE_CURRENT_SOURCE_DIR}/triangle.${stage}")
    set(binary "${CMAKE_CURRENT_BINARY_DIR}/triangle.${stage}.spv")
    # Publish only validated modules, even when rebuilding after a failure.
    add_custom_command(OUTPUT "${binary}"
        COMMAND "${GLSLANG}" -V --target-env vulkan1.1 -o "${binary}.tmp" "${source}"
        COMMAND "${SPIRV_VAL}" --target-env vulkan1.1 "${binary}.tmp"
        COMMAND "${CMAKE_COMMAND}" -E rename "${binary}.tmp" "${binary}"
        DEPENDS "${source}" "${GLSLANG}" "${SPIRV_VAL}" VERBATIM)
    target_sources(gpu_compare PRIVATE "${binary}")
    string(TOUPPER "${stage}" suffix)
    target_compile_definitions(gpu_compare PRIVATE TRIANGLE_${suffix}_SPV="${binary}")
endforeach()

if(BUILD_TESTING)
    add_test(NAME gpu.comparison.pixels COMMAND gpu_compare --verify)
    set_tests_properties(gpu.comparison.pixels PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
endif()

add_custom_target(gpu_benchmark
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/benchmark.py" "$<TARGET_FILE:gpu_compare>"
    DEPENDS gpu_compare USES_TERMINAL VERBATIM)

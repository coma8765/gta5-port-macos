# Apple-only execution layer. The portable decoder remains linkable without
# Objective-C++, a device, a window or a CPU execution backend.
add_library(ps5_gpu_metal STATIC
    src/gpu/metal/fill_renderer.mm
    src/gpu/metal/batch_renderer.mm)
target_compile_options(ps5_gpu_metal PRIVATE -fobjc-arc)
target_link_libraries(ps5_gpu_metal PUBLIC ps5_gpu PRIVATE
    "-framework Metal" "-framework Foundation")

if(BUILD_TESTING)
    add_executable(gpu_filter_test tests/gpu/filter.cpp)
    target_link_libraries(gpu_filter_test PRIVATE ps5_gpu)
    add_test(NAME gpu.filter COMMAND gpu_filter_test)

    add_executable(gpu_filter_metal_test tests/gpu/filter.mm)
    target_compile_options(gpu_filter_metal_test PRIVATE -fobjc-arc)
    target_link_libraries(gpu_filter_metal_test PRIVATE ps5_gpu_metal)
    add_test(NAME gpu.filter.metal COMMAND gpu_filter_metal_test)
    set_tests_properties(gpu.filter.metal PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

    add_executable(gpu_metal_caches_test tests/gpu/metal_caches.mm)
    target_compile_options(gpu_metal_caches_test PRIVATE -fobjc-arc)
    target_link_libraries(gpu_metal_caches_test PRIVATE ps5_gpu_metal)
    add_test(NAME gpu.metal.caches COMMAND gpu_metal_caches_test)
    set_tests_properties(gpu.metal.caches PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

    add_executable(gpu_alpha_composite_test tests/gpu/alpha_composite.cpp)
    target_link_libraries(gpu_alpha_composite_test PRIVATE ps5_gpu)
    add_test(NAME gpu.alpha_composite COMMAND gpu_alpha_composite_test)

    add_executable(gpu_alpha_composite_metal_test tests/gpu/alpha_composite.mm)
    target_compile_options(gpu_alpha_composite_metal_test PRIVATE -fobjc-arc)
    target_link_libraries(gpu_alpha_composite_metal_test PRIVATE ps5_gpu_metal)
    add_test(NAME gpu.alpha_composite.metal COMMAND gpu_alpha_composite_metal_test)
    set_tests_properties(gpu.alpha_composite.metal PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

    add_executable(gpu_platform_test tests/gpu/metal_platform.mm)
    target_compile_options(gpu_platform_test PRIVATE -fobjc-arc)
    target_link_libraries(gpu_platform_test PRIVATE ps5_gpu_metal)
    add_test(NAME gpu.metal.platform COMMAND gpu_platform_test)
    set_tests_properties(gpu.metal.platform PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
endif()

target_sources(ps5_gpu_metal PRIVATE src/gpu/metal/executor.mm)
if(BUILD_TESTING)
    add_executable(gpu_procedural_metal_test tests/gpu/procedural_metal.mm)
    target_compile_options(gpu_procedural_metal_test PRIVATE -fobjc-arc)
    target_link_libraries(gpu_procedural_metal_test PRIVATE ps5_gpu_metal)
    add_test(NAME gpu.metal.procedural COMMAND gpu_procedural_metal_test)
    set_tests_properties(gpu.metal.procedural PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
endif()

if(BUILD_TESTING)
    add_executable(gpu_executor_test tests/gpu/metal_executor.mm)
    target_compile_options(gpu_executor_test PRIVATE -fobjc-arc)
    target_link_libraries(gpu_executor_test PRIVATE ps5_gpu_metal)
    add_test(NAME gpu.metal.executor COMMAND gpu_executor_test)
    set_tests_properties(gpu.metal.executor PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
endif()

if(BUILD_TESTING)
    # Explicit display probe only. Keep the default build and CTest headless.
    add_executable(gpu_executor_window EXCLUDE_FROM_ALL tests/gpu/executor_window.mm)
    target_compile_options(gpu_executor_window PRIVATE -fobjc-arc)
    target_link_libraries(gpu_executor_window PRIVATE ps5_guest_window ps5_gpu_metal)
endif()

if(BUILD_TESTING)
    add_executable(gpu_streamed_viewports_test tests/gpu/streamed_viewports.cpp)
    target_link_libraries(gpu_streamed_viewports_test PRIVATE ps5_gpu_metal)
    add_test(NAME gpu.metal.streamed_viewports COMMAND gpu_streamed_viewports_test)
    set_tests_properties(gpu.metal.streamed_viewports PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

    add_executable(gpu_batch_profiles_test tests/gpu/batch_profiles.cpp)
    target_link_libraries(gpu_batch_profiles_test PRIVATE ps5_gpu_metal)
    add_test(NAME gpu.metal.batch_profiles COMMAND gpu_batch_profiles_test)
    set_tests_properties(gpu.metal.batch_profiles PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
endif()

if(BUILD_TESTING)
    add_executable(gpu_batch_programs_test tests/gpu/batch_programs.cpp)
    target_link_libraries(gpu_batch_programs_test PRIVATE ps5_gpu_metal)
    add_test(NAME gpu.metal.batch_programs COMMAND gpu_batch_programs_test)
    set_tests_properties(gpu.metal.batch_programs PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
endif()

if(BUILD_TESTING)
    add_executable(gpu_observed_profiles_test tests/gpu/observed_profiles.cpp)
    target_link_libraries(gpu_observed_profiles_test PRIVATE ps5_gpu_metal)
    add_test(NAME gpu.metal.observed_profiles COMMAND gpu_observed_profiles_test)
    set_tests_properties(gpu.metal.observed_profiles PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
endif()

if(BUILD_TESTING)
    add_executable(gpu_mixed_sequence_metal_test tests/gpu/mixed_sequence_metal.cpp)
    target_link_libraries(gpu_mixed_sequence_metal_test PRIVATE ps5_gpu_metal)
    add_test(NAME gpu.metal.mixed_sequence COMMAND gpu_mixed_sequence_metal_test)
    set_tests_properties(gpu.metal.mixed_sequence PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
endif()

if(BUILD_TESTING)
    add_executable(gpu_color_program_metal_test tests/gpu/color_program_metal.mm)
    target_compile_options(gpu_color_program_metal_test PRIVATE -fobjc-arc)
    target_link_libraries(gpu_color_program_metal_test PRIVATE ps5_gpu_metal)
    add_test(NAME gpu.metal.color_program COMMAND gpu_color_program_metal_test)
    set_tests_properties(gpu.metal.color_program PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
endif()

if(BUILD_TESTING)
    add_executable(gpu_batch_color_test tests/gpu/batch_color.cpp)
    target_link_libraries(gpu_batch_color_test PRIVATE ps5_gpu_metal)
    add_test(NAME gpu.metal.batch_color COMMAND gpu_batch_color_test)
    set_tests_properties(gpu.metal.batch_color PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
endif()

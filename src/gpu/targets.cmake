add_library(ps5_gpu STATIC src/gpu/commands.cpp src/gpu/shader/literal.cpp
    src/gpu/shader/pair.cpp src/gpu/queue.cpp src/gpu/capture.cpp src/gpu/replay.cpp
    src/gpu/submission.cpp src/gpu/compiled_draw.cpp src/gpu/bridge.cpp)
target_include_directories(ps5_gpu PUBLIC include src)
target_link_libraries(ps5_gpu PRIVATE ZLIB::ZLIB)

if(BUILD_TESTING)
    add_executable(gpu_procedural_test tests/gpu/procedural.cpp)
    target_link_libraries(gpu_procedural_test PRIVATE ps5_gpu)
    add_test(NAME gpu.procedural COMMAND gpu_procedural_test)
endif()

if(BUILD_TESTING)
    add_executable(gpu_metal_slots_test tests/gpu/metal_slots.cpp)
    target_link_libraries(gpu_metal_slots_test PRIVATE ps5_gpu)
    add_test(NAME gpu.metal.slots COMMAND gpu_metal_slots_test)
endif()

if(BUILD_TESTING)
    add_executable(gpu_surface_history_test tests/gpu/surface_history.cpp)
    target_link_libraries(gpu_surface_history_test PRIVATE ps5_gpu)
    add_test(NAME gpu.surface_history COMMAND gpu_surface_history_test)
endif()

if(BUILD_TESTING)
    add_executable(gpu_mixed_sequence_test tests/gpu/mixed_sequence.cpp)
    target_link_libraries(gpu_mixed_sequence_test PRIVATE ps5_gpu)
    add_test(NAME gpu.mixed_sequence COMMAND gpu_mixed_sequence_test)
endif()

if(BUILD_TESTING)
    add_executable(gpu_color_program_test tests/gpu/color_program.cpp)
    target_link_libraries(gpu_color_program_test PRIVATE ps5_gpu)
    add_test(NAME gpu.color_program COMMAND gpu_color_program_test)
endif()

if(BUILD_TESTING)
    add_executable(gpu_ordered_draws_test tests/gpu/ordered_draws.cpp)
    target_link_libraries(gpu_ordered_draws_test PRIVATE ps5_gpu)
    add_test(NAME gpu.ordered_draws COMMAND gpu_ordered_draws_test)
endif()

if(BUILD_TESTING)
    add_executable(gpu_indexed_instance_bounds_test tests/gpu/indexed_instance_bounds.cpp)
    target_link_libraries(gpu_indexed_instance_bounds_test PRIVATE ps5_gpu)
    add_test(NAME gpu.indexed.instance_bounds COMMAND gpu_indexed_instance_bounds_test)
endif()

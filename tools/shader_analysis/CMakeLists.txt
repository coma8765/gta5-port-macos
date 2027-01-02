cmake_minimum_required(VERSION 3.20)
project(shader_inventory LANGUAGES CXX)
get_filename_component(EMULATOR_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(ANYPS5_ROOT "" CACHE PATH "AnyPS5 7251c7a862859da6026950850db2287ae027ba14")
set(front "${ANYPS5_ROOT}/core/shader/recompiler")
set(direct "${EMULATOR_ROOT}/tools/anyps5")
if(NOT EXISTS "${front}/RdnaDecoder/src/RdnaInstructionDecoder.cpp" OR NOT EXISTS "${direct}/archive_vertex.hpp")
  message(FATAL_ERROR "Set ANYPS5_ROOT to the pinned AnyPS5 source directory")
endif()
if(EXISTS "${ANYPS5_ROOT}/.git")
  execute_process(COMMAND git -C "${ANYPS5_ROOT}" rev-parse HEAD OUTPUT_VARIABLE ref OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
  if(NOT ref STREQUAL "7251c7a862859da6026950850db2287ae027ba14")
    message(FATAL_ERROR "Use AnyPS5 7251c7a862859da6026950850db2287ae027ba14")
  endif()
endif()
find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
find_package(ZLIB REQUIRED)
set(headers "${front}/RdnaDecoder/include/RdnaDecoder")
file(GLOB scan_headers CONFIGURE_DEPENDS "${direct}/archive_*.hpp")
add_custom_command(OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/names.hpp"
  COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/names.py" "${headers}" "${direct}" "${CMAKE_CURRENT_BINARY_DIR}/names.hpp"
  DEPENDS names.py "${headers}/RdnaOpcode.hpp" "${headers}/RdnaInstruction.hpp" ${scan_headers} VERBATIM)
# Match the compiler slice used by tools/anyps5/archive_ir.cpp.
add_library(frontend STATIC
    "${front}/ControlFlow/src/ControlFlowGraph.cpp"
    "${front}/ControlFlow/src/GraphBuilder.cpp")
target_compile_features(frontend PUBLIC cxx_std_23)
target_compile_options(frontend PRIVATE -include string)
target_include_directories(frontend PUBLIC "${ANYPS5_ROOT}/core/libs" "${front}" "${front}/ControlFlow/include" "${front}/Optimization/include")
foreach(component RdnaDecoder IntermediateRepresentation Translation)
  file(GLOB_RECURSE sources CONFIGURE_DEPENDS "${front}/${component}/src/*.cpp")
  target_sources(frontend PRIVATE ${sources})
  target_include_directories(frontend PUBLIC "${front}/${component}/include")
endforeach()
add_executable(shader_probe probe.cpp "${CMAKE_CURRENT_BINARY_DIR}/names.hpp")
target_include_directories(shader_probe PRIVATE "${direct}" "${EMULATOR_ROOT}/src" "${EMULATOR_ROOT}/include" "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(shader_probe PRIVATE frontend ZLIB::ZLIB)
# Read embedded programs through the project content and module readers.
target_sources(shader_probe PRIVATE embedded.cpp indexed_plan.cpp
  "${EMULATOR_ROOT}/src/gpu/commands.cpp"
  "${EMULATOR_ROOT}/src/gpu/submission.cpp"
  "${EMULATOR_ROOT}/src/loader/module.cpp"
  "${EMULATOR_ROOT}/src/content/directory.cpp"
  "${EMULATOR_ROOT}/src/content/exfat.cpp"
  "${EMULATOR_ROOT}/src/content/metadata.cpp"
  "${EMULATOR_ROOT}/src/content/image.cpp")
if(APPLE)
  enable_language(OBJCXX)
  target_sources(shader_probe PRIVATE metal.mm)
  set_target_properties(shader_probe PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
  set_source_files_properties(metal.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
  target_link_libraries(shader_probe PRIVATE "-framework Metal" "-framework Foundation")
  target_compile_definitions(shader_probe PRIVATE CHECK_METAL=1)
endif()

include(CTest)
if(BUILD_TESTING)
  set(golden_dir "${EMULATOR_ROOT}/tests/gpu/golden")
  target_compile_definitions(shader_probe PRIVATE CHECK_SHADER_GOLDEN=1)
  target_include_directories(shader_probe PRIVATE "${golden_dir}")
  set(golden_check "${Python3_EXECUTABLE}" -B "${golden_dir}/check.py" --probe "$<TARGET_FILE:shader_probe>")
  add_test(NAME gpu.golden.aw.manifest COMMAND "${Python3_EXECUTABLE}" -B "${golden_dir}/test_manifest.py")
  add_test(NAME gpu.golden.aw.translation COMMAND ${golden_check})
  set_tests_properties(gpu.golden.aw.translation PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
  if(APPLE)
    target_sources(shader_probe PRIVATE "${golden_dir}/render.mm")
    set_source_files_properties("${golden_dir}/render.mm" PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    add_test(NAME gpu.golden.aw.metal COMMAND ${golden_check} --metal)
    set_tests_properties(gpu.golden.aw.metal PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
  endif()

  # Verified graphics draw fixtures run host checks before requesting a device.
  add_test(NAME gpu.golden.aw.graphics COMMAND ${golden_check} --graphics)
  set_tests_properties(gpu.golden.aw.graphics PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)

  target_compile_definitions(shader_probe PRIVATE CHECK_COMPUTE_FIXTURE=1)
  add_test(NAME gpu.geometry_front COMMAND "${Python3_EXECUTABLE}" -B
    "${CMAKE_CURRENT_SOURCE_DIR}/front_boundary/test_boundary.py" "$<TARGET_FILE:shader_probe>")
  add_test(NAME gpu.indexed_images COMMAND "${Python3_EXECUTABLE}" -B
    "${EMULATOR_ROOT}/tools/test_indexed_images.py" --probe "$<TARGET_FILE:shader_probe>")
  add_test(NAME gpu.compute_calls COMMAND "${CMAKE_COMMAND}" -E env
    "PS5_TEST_SHADER_PROBE=$<TARGET_FILE:shader_probe>" "${Python3_EXECUTABLE}" -B
    "${EMULATOR_ROOT}/tools/test_shader_1663.py")
  add_test(NAME gpu.shader_1662 COMMAND "${Python3_EXECUTABLE}" -B
    "${EMULATOR_ROOT}/tools/test_shader_1662.py" --probe "$<TARGET_FILE:shader_probe>" --source)
  foreach(issue 1660 1661 1666 1688 1689 1690 1691 1693 1788 vector_alu graph)
    add_test(NAME gpu.shader_${issue} COMMAND "${Python3_EXECUTABLE}" -B
      "${EMULATOR_ROOT}/tools/test_shader_${issue}.py" --probe "$<TARGET_FILE:shader_probe>")
  endforeach()
  foreach(issue 1667 1668 1669 1692 1694 1695 1696 1697 2022)
    add_test(NAME gpu.shader_${issue} COMMAND "${CMAKE_COMMAND}" -E env
      "PS5_TEST_SHADER_PROBE=$<TARGET_FILE:shader_probe>" "${Python3_EXECUTABLE}" -B
      "${EMULATOR_ROOT}/tools/test_shader_${issue}.py")
  endforeach()
  add_test(NAME gpu.shader_progress COMMAND "${Python3_EXECUTABLE}" -B
    "${EMULATOR_ROOT}/tools/test_shader_progress.py" --probe "$<TARGET_FILE:shader_probe>")
  add_test(NAME gpu.shader_probe COMMAND "${CMAKE_COMMAND}" -E env
    "PS5_TEST_SHADER_PROBE=$<TARGET_FILE:shader_probe>" "${Python3_EXECUTABLE}" -B
    "${EMULATOR_ROOT}/tools/test_analyze_shaders.py")
  add_test(NAME gpu.archive_comparisons COMMAND "${CMAKE_COMMAND}" -E env
    "PS5_TEST_SHADER_PROBE=$<TARGET_FILE:shader_probe>" "${Python3_EXECUTABLE}" -B
    "${direct}/test_archive_comparisons.py")
  foreach(case vertex_nlt vertex_vcc_direct vertex_third_wait vertex_scc_pair vertex_exec_wide vertex_scc_wide vertex_scaled_mac vertex_vcc_exponent vertex_join_descriptor)
    add_test(NAME gpu.${case} COMMAND "${CMAKE_COMMAND}" -E env
      "PS5_TEST_SHADER_PROBE=$<TARGET_FILE:shader_probe>" "PS5_TEST_CXX=${CMAKE_CXX_COMPILER}"
      "${Python3_EXECUTABLE}" -B "${direct}/test_${case}.py")
    # Match the probe's SDK when a generated C++ control invokes the compiler directly.
    if(APPLE AND IS_ABSOLUTE "${CMAKE_OSX_SYSROOT}")
      set_property(TEST gpu.${case} APPEND PROPERTY ENVIRONMENT "SDKROOT=${CMAKE_OSX_SYSROOT}")
    endif()
  endforeach()
  foreach(component bindings vertex pixel smem memory vertex_scc_word vertex_exec_literal_pair vertex_exec_pair vertex_vcc_indirect
                    buffer_writeback pixel_image_rebind pixel_exec_spill pixel_wqm_spill vertex_xy_select program_rebind relative
                    pixel_filtered_quad pixel_filtered_binding pixel_packed_coverage pixel_terminal_compare pixel_terminal_depth
                    pixel_sample_vote vertex_join_pair
                    pixel_exec_72 pixel_exec_descriptor_96 pixel_exec_early_quad
                    pixel_exec_middle_descriptor pixel_exec_polarity pixel_exec_quad_112
                    pixel_exec_short_quad pixel_exec_sparse_quad pixel_late_descriptor_eight pixel_late_exec_quad
                    pixel_high_lane_ownership pixel_lane_word_28 pixel_mask_pair_196 pixel_quad_opposite_vcc
                    pixel_scc_descriptor_mask pixel_scc_word_120 pixel_scc_word_mask pixel_taken_vote_word
                    pixel_after_exec_inputs pixel_exec_indirect_pair pixel_exec_s40_quad pixel_exec_word_184
                    pixel_filtered_word pixel_indexed_filter pixel_mad_entry pixel_reloaded_exec_word
                    pixel_single_scc_quad vertex_scc_raw_word
                    pixel_bfe_entry pixel_mixed_pack
                    vertex_count_arm vertex_direct_count vertex_scc_word_shape vertex_count_xy
                    vertex_scc_direct_quad vertex_entry_vote_pair
                    vertex_scc_pointer_quad vertex_exec_two_joins vertex_exec_descriptor_980
                    pixel_saved_vote pixel_exec_wide_payload pixel_nested_exec_pair pixel_exec_descriptor_pair
                    pixel_exec_descriptor_84 pixel_exec_second_descriptor
                    pixel_exec_late_descriptor pixel_nested_late_descriptor
                    pixel_single_exec_pair pixel_exec_quad_reload
                    pixel_cmpx_lt_restore pixel_guarded_move pixel_packed_abs
                    pixel_dual_scc_pair pixel_pair_compare pixel_pair_multiply pixel_pair_word
                    pixel_pair_quad pixel_second_multiply pixel_second_quad
                    pixel_sibling_save pixel_sibling_word pixel_sibling_join pixel_outer_vm_wait
                    pixel_post_sibling_word pixel_final_sample_join
                    pixel_exec_buffer_eight pixel_direct_exec_word pixel_direct_exec_112 pixel_quad_taken_scc
                    pixel_signed_quad_112 pixel_signed_eight_100 pixel_signed_eight_empty
                    pixel_signed_quad_264 pixel_signed_quad_264_empty
                    pixel_exec_quad_632 pixel_nested_compare_764
                    pixel_vcc_descriptor_72 pixel_exec_sampler_396 pixel_exec_descriptor_272
                    pixel_vcc_formatted_184 pixel_vcc_nested_204 pixel_vcc_parent_212
                    pixel_sampler_after_reuse_408 pixel_exec_child_288
                    pixel_saved_vcc_word pixel_multi_vote_word pixel_multi_vote_xyz pixel_guarded_sample_152)
    set(test_target archive_${component}_test)
    add_executable(${test_target} "${direct}/${test_target}.cpp")
    target_include_directories(${test_target} PRIVATE "${EMULATOR_ROOT}/src" "${EMULATOR_ROOT}/include")
    target_link_libraries(${test_target} PRIVATE frontend)
    add_test(NAME gpu.archive_${component} COMMAND ${test_target})
  endforeach()
  add_executable(archive_volume_grid_test volume_grid_test.cpp "${EMULATOR_ROOT}/src/gpu/commands.cpp")
  target_include_directories(archive_volume_grid_test PRIVATE "${EMULATOR_ROOT}/src" "${EMULATOR_ROOT}/include")
  target_compile_features(archive_volume_grid_test PRIVATE cxx_std_23)
  add_test(NAME gpu.archive_volume_grid COMMAND archive_volume_grid_test)
  add_executable(archive_automatic_pixel_test automatic_pixel_test.cpp
    "${EMULATOR_ROOT}/src/gpu/commands.cpp"
    "${EMULATOR_ROOT}/src/gpu/submission.cpp")
  target_include_directories(archive_automatic_pixel_test PRIVATE
    "${direct}" "${EMULATOR_ROOT}/src" "${EMULATOR_ROOT}/include")
  target_link_libraries(archive_automatic_pixel_test PRIVATE frontend ZLIB::ZLIB)
  add_test(NAME gpu.archive_automatic_pixel COMMAND archive_automatic_pixel_test)
  # Exercise the registered primitive mode against the reduced draw packet.
  target_sources(archive_vertex_test PRIVATE
    "${EMULATOR_ROOT}/src/gpu/commands.cpp"
    "${EMULATOR_ROOT}/src/gpu/submission.cpp")
  target_link_libraries(archive_vertex_test PRIVATE ZLIB::ZLIB)
endif()

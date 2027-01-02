cmake_minimum_required(VERSION 3.20)
project(anyps5_metal_pack LANGUAGES CXX)

include("${CMAKE_CURRENT_SOURCE_DIR}/cross.cmake")

add_executable(translate_stage translate_stage.cpp)
target_compile_features(translate_stage PRIVATE cxx_std_20)
target_link_libraries(translate_stage PRIVATE cross_msl)

if(APPLE)
  enable_language(OBJCXX)
  include(CTest)
  set(tools compile_modules execute_draw wave_probe wave_dispatch dense_fragment)
  if(BUILD_TESTING)
    list(APPEND tools bridge_bindings_test)
  endif()
  foreach(tool IN LISTS tools)
    add_executable(${tool} ${tool}.mm)
    set_target_properties(${tool} PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
    target_compile_options(${tool} PRIVATE -fobjc-arc)
    target_link_libraries(${tool} PRIVATE cross_msl "-framework Metal" "-framework Foundation")
  endforeach()
  if(BUILD_TESTING)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME metal.array_shape COMMAND Python3::Interpreter -B
      "${CMAKE_CURRENT_SOURCE_DIR}/test_array_shape.py" $<TARGET_FILE:translate_stage>)
    add_test(NAME metal.native_barycentric COMMAND Python3::Interpreter -B
      "${CMAKE_CURRENT_SOURCE_DIR}/test_native_barycentric.py" $<TARGET_FILE:translate_stage>)
    add_test(NAME metal.composition COMMAND Python3::Interpreter -B -m unittest
      test_metal_regions test_rt16_composition test_metal_pack test_metal_artifact_cache)
    set_tests_properties(metal.composition PROPERTIES WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/..")
    add_executable(precise_arithmetic_test precise_arithmetic_test.cpp)
    target_compile_features(precise_arithmetic_test PRIVATE cxx_std_20)
    add_test(NAME metal.precise_arithmetic COMMAND precise_arithmetic_test)
    add_executable(uniform_vote_test uniform_vote_test.cpp)
    target_compile_features(uniform_vote_test PRIVATE cxx_std_20)
    target_link_libraries(uniform_vote_test PRIVATE cross_msl)
    add_test(NAME metal.uniform_vote COMMAND uniform_vote_test)
    foreach(case IN ITEMS loop_masks scalar_product)
      add_executable(${case}_test ${case}_test.cpp)
      target_compile_features(${case}_test PRIVATE cxx_std_20)
      target_link_libraries(${case}_test PRIVATE cross_msl)
      add_test(NAME metal.${case} COMMAND ${case}_test)
    endforeach()
    add_test(NAME metal.dense_fragment COMMAND dense_fragment --self-test)
    set_tests_properties(metal.dense_fragment PROPERTIES SKIP_RETURN_CODE 77)
    find_program(SPIRV_AS spirv-as)
    if(SPIRV_AS)
      get_filename_component(spirv_bin "${SPIRV_AS}" DIRECTORY)
      add_test(NAME metal.vertex_ballot COMMAND Python3::Interpreter -B
        "${CMAKE_CURRENT_SOURCE_DIR}/test_vertex_ballot.py" $<TARGET_FILE:translate_stage> "${SPIRV_AS}")
      if(EXISTS "${spirv_bin}/spirv-val" AND EXISTS "${spirv_bin}/spirv-dis")
        add_test(NAME metal.stage_contract COMMAND Python3::Interpreter -B
          "${CMAKE_CURRENT_SOURCE_DIR}/../test_stage_compiler.py" $<TARGET_FILE:translate_stage>
          "${SPIRV_AS}" "${spirv_bin}/spirv-val")
        add_test(NAME metal.physical COMMAND Python3::Interpreter
          "${CMAKE_CURRENT_SOURCE_DIR}/test_physical.py" $<TARGET_FILE:execute_draw> "${spirv_bin}")
        set_tests_properties(metal.physical PROPERTIES SKIP_RETURN_CODE 77)
        add_test(NAME metal.outputs COMMAND Python3::Interpreter
          "${CMAKE_CURRENT_SOURCE_DIR}/test_outputs.py" $<TARGET_FILE:execute_draw> "${spirv_bin}")
        set_tests_properties(metal.outputs PROPERTIES SKIP_RETURN_CODE 77)
      endif()
      add_test(NAME metal.reference_disassembly COMMAND Python3::Interpreter
        "${CMAKE_CURRENT_SOURCE_DIR}/test_reference_disassembly.py")
      add_test(NAME metal.uniform_reference COMMAND Python3::Interpreter
        "${CMAKE_CURRENT_SOURCE_DIR}/test_uniform_reference.py")
      add_test(NAME metal.wave_quad COMMAND Python3::Interpreter
        "${CMAKE_CURRENT_SOURCE_DIR}/test_wave_quad.py" $<TARGET_FILE:execute_draw> "${SPIRV_AS}")
      set_tests_properties(metal.wave_quad PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME metal.draw COMMAND Python3::Interpreter
        "${CMAKE_CURRENT_SOURCE_DIR}/test_draw.py" $<TARGET_FILE:execute_draw> "${SPIRV_AS}")
      set_tests_properties(metal.draw PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME metal.bindings COMMAND bridge_bindings_test "${CMAKE_CURRENT_BINARY_DIR}/size_table.spv")
      set_tests_properties(metal.bindings PROPERTIES FIXTURES_REQUIRED size_table SKIP_RETURN_CODE 77)
      add_test(NAME metal.wave_probe COMMAND Python3::Interpreter
        "${CMAKE_CURRENT_SOURCE_DIR}/test_wave_probe.py" $<TARGET_FILE:wave_probe>
        "${CMAKE_CURRENT_BINARY_DIR}/vertex_lane.spv" "${CMAKE_CURRENT_BINARY_DIR}/size_table.spv")
      set_tests_properties(metal.wave_probe PROPERTIES FIXTURES_REQUIRED "vertex_lane;size_table" SKIP_RETURN_CODE 77)
      foreach(case size_table vertex_lane vertex_ballot)
        set(module "${CMAKE_CURRENT_BINARY_DIR}/${case}.spv")
        add_test(NAME metal.assemble_${case} COMMAND "${SPIRV_AS}" --target-env vulkan1.1
          "${CMAKE_CURRENT_SOURCE_DIR}/${case}.spvasm" -o "${module}")
        set_tests_properties(metal.assemble_${case} PROPERTIES FIXTURES_SETUP ${case})
        add_test(NAME metal.compile_${case} COMMAND compile_modules "${module}")
        set_tests_properties(metal.compile_${case} PROPERTIES FIXTURES_REQUIRED ${case} SKIP_RETURN_CODE 77)
      endforeach()
      add_test(NAME metal.dispatch_control COMMAND Python3::Interpreter
        "${CMAKE_CURRENT_SOURCE_DIR}/test_wave_dispatch.py" $<TARGET_FILE:wave_dispatch> "${SPIRV_AS}")
      set_tests_properties(metal.dispatch_control PROPERTIES SKIP_RETURN_CODE 77)
      add_test(NAME metal.dispatch COMMAND wave_dispatch --self-test "${CMAKE_CURRENT_BINARY_DIR}/vertex_ballot.spv")
      set_tests_properties(metal.dispatch PROPERTIES FIXTURES_REQUIRED vertex_ballot SKIP_RETURN_CODE 77)
      set_tests_properties(metal.compile_vertex_lane PROPERTIES PASS_REGULAR_EXPRESSION "ok vertex-kernel")
    endif()
  endif()
endif()

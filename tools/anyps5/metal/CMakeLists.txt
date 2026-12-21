cmake_minimum_required(VERSION 3.20)
project(anyps5_metal_pack LANGUAGES CXX)

set(SPIRV_CROSS_ROOT "" CACHE PATH "Pinned SPIRV-Cross source checkout")
set(SPIRV_CROSS_BUILD "" CACHE PATH "Native build with the MSL, GLSL and core static libraries")
execute_process(
  COMMAND git -C "${SPIRV_CROSS_ROOT}" rev-parse HEAD
  OUTPUT_VARIABLE revision OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
if(NOT revision STREQUAL "d8e3e2b141b8c8a167b2e3984736a6baacff316c")
  message(FATAL_ERROR "Wrong SPIRV-Cross revision")
endif()
execute_process(
  COMMAND git -C "${SPIRV_CROSS_ROOT}" diff --quiet HEAD --
  COMMAND_ERROR_IS_FATAL ANY)

add_library(cross_msl INTERFACE)
target_include_directories(cross_msl INTERFACE "${SPIRV_CROSS_ROOT}")
foreach(component msl glsl core)
  target_link_libraries(cross_msl INTERFACE "${SPIRV_CROSS_BUILD}/libspirv-cross-${component}.a")
endforeach()

add_executable(translate_stage translate_stage.cpp)
target_compile_features(translate_stage PRIVATE cxx_std_20)
target_link_libraries(translate_stage PRIVATE cross_msl)

if(APPLE)
  enable_language(OBJCXX)
  add_executable(compile_modules compile_modules.mm)
  set_target_properties(compile_modules PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
  target_compile_options(compile_modules PRIVATE -fobjc-arc)
  target_link_libraries(compile_modules PRIVATE cross_msl "-framework Metal" "-framework Foundation")
  include(CTest)
  if(BUILD_TESTING)
    find_program(SPIRV_AS spirv-as)
    if(SPIRV_AS)
      foreach(case size_table vertex_lane)
        set(module "${CMAKE_CURRENT_BINARY_DIR}/${case}.spv")
        add_test(NAME metal.assemble_${case} COMMAND "${SPIRV_AS}" --target-env vulkan1.1
          "${CMAKE_CURRENT_SOURCE_DIR}/${case}.spvasm" -o "${module}")
        set_tests_properties(metal.assemble_${case} PROPERTIES FIXTURES_SETUP ${case})
        add_test(NAME metal.compile_${case} COMMAND compile_modules "${module}")
        set_tests_properties(metal.compile_${case} PROPERTIES FIXTURES_REQUIRED ${case} SKIP_RETURN_CODE 77)
      endforeach()
      set_tests_properties(metal.compile_vertex_lane PROPERTIES PASS_REGULAR_EXPRESSION "ok vertex-kernel")
    endif()
  endif()
endif()

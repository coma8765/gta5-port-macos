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

add_executable(translate_stage translate_stage.cpp)
target_compile_features(translate_stage PRIVATE cxx_std_20)
target_include_directories(translate_stage PRIVATE "${SPIRV_CROSS_ROOT}")
foreach(component msl glsl core)
  target_link_libraries(translate_stage PRIVATE "${SPIRV_CROSS_BUILD}/libspirv-cross-${component}.a")
endforeach()

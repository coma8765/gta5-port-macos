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

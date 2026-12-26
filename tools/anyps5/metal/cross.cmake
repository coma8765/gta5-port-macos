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

# The pinned MSL backend emits mesh entry points, but its subgroup lane
# qualifier switch predates them. Use the native lane argument, without
# deriving a lane from local thread order or rewriting guest operations.
# Generate only in the build tree and keep the upstream checkout pristine.
function(add_mesh_backend)
  file(READ "${SPIRV_CROSS_ROOT}/spirv_msl.cpp" source)
  set(anchor [=[SPIRV_CROSS_THROW("SubgroupLocalInvocationId is handled specially with emulation.");]=])
  string(FIND "${source}" "${anchor}" pos)
  string(FIND "${source}" "${anchor}" last REVERSE)
  if(pos LESS 0 OR NOT pos EQUAL last)
    message(FATAL_ERROR "Unexpected SPIRV-Cross subgroup qualifier")
  endif()
  set(extra [=[
        if (execution.model == ExecutionModelMeshEXT && msl_options.supports_msl_version(3, 0))
            return "thread_index_in_simdgroup";
]=])
  string(REPLACE "${anchor}" "${anchor}\n${extra}" source "${source}")
  set(path "${CMAKE_CURRENT_BINARY_DIR}/mesh_msl.cpp")
  file(CONFIGURE OUTPUT "${path}" CONTENT "@source@" @ONLY)
  add_library(mesh_backend STATIC "${path}")
  target_include_directories(mesh_backend PRIVATE "${SPIRV_CROSS_ROOT}")
  set_target_properties(mesh_backend PROPERTIES CXX_STANDARD 11 CXX_STANDARD_REQUIRED YES)
  foreach(component glsl core)
    target_link_libraries(mesh_backend PUBLIC "${SPIRV_CROSS_BUILD}/libspirv-cross-${component}.a")
  endforeach()
  target_include_directories(mesh_backend INTERFACE "${SPIRV_CROSS_ROOT}")
endfunction()

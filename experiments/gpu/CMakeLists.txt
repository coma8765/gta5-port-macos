add_executable(gpu_decode decode.cpp)
target_compile_features(gpu_decode PRIVATE cxx_std_20)
if(BUILD_TESTING)
  add_executable(gpu_test ../../tests/gpu/test.cpp)
  target_compile_features(gpu_test PRIVATE cxx_std_20)
  target_include_directories(gpu_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  add_test(NAME gpu.miniatures COMMAND gpu_test)
endif()

# Explicit opt-in. No network or third-party input during configure, build or CTest.
add_custom_target(gpu_capture
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/capture.py"
          "$<TARGET_FILE:gpu_decode>" "${CMAKE_CURRENT_BINARY_DIR}/cache"
  DEPENDS gpu_decode VERBATIM)

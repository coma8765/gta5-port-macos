set(compute_gpu "${EMULATOR_ROOT}/src/gpu")
add_library(golden_fill STATIC "${compute_gpu}/commands.cpp" "${compute_gpu}/submission.cpp"
  "${compute_gpu}/metal/fill_renderer.mm")
target_include_directories(golden_fill PUBLIC "${EMULATOR_ROOT}/src" "${EMULATOR_ROOT}/include"
  "${compute_gpu}/metal")
target_compile_features(golden_fill PUBLIC cxx_std_23)
target_link_libraries(golden_fill PUBLIC ZLIB::ZLIB "-framework Metal" "-framework Foundation")
add_executable(compute_golden "${golden_dir}/compute.mm")
target_link_libraries(compute_golden PRIVATE golden_fill)
add_executable(golden_fill_control "${golden_dir}/../fill_metal.mm")
target_link_libraries(golden_fill_control PRIVATE golden_fill)
foreach(target golden_fill compute_golden golden_fill_control)
  set_target_properties(${target} PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
  target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
endforeach()
add_test(NAME gpu.golden.compute.host COMMAND compute_golden --host)
add_test(NAME gpu.golden.compute.metal COMMAND "${Python3_EXECUTABLE}" -B
  "${golden_dir}/compute.py" --control "$<TARGET_FILE:compute_golden>")
add_test(NAME gpu.golden.compute.inventory COMMAND "${Python3_EXECUTABLE}" -B
  "${golden_dir}/compute.py" "$<TARGET_FILE:shader_probe>" "$<TARGET_FILE:compute_golden>")
add_test(NAME gpu.fill.metal COMMAND golden_fill_control)
set_tests_properties(gpu.golden.compute.metal gpu.golden.compute.inventory gpu.fill.metal
  PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)

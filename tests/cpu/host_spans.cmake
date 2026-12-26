# Included alongside the native service fixtures with fixture-only statistics.
add_executable(native_host_spans_test tests/cpu/native_host_spans.cpp)
target_compile_definitions(native_host_spans_test PRIVATE PS5_ARM_NATIVE_READ_STATS)
target_link_libraries(native_host_spans_test PRIVATE ps5_cpu)
ps5_sign_cpu(native_host_spans_test)

foreach(mode IN ITEMS native no_pages no_native)
    set(test_name cpu.native_host_spans)
    if(NOT mode STREQUAL "native")
        string(APPEND test_name "_${mode}")
    endif()
    add_test(NAME ${test_name} COMMAND native_host_spans_test ${mode})
    set_tests_properties(${test_name} PROPERTIES TIMEOUT 30 ENVIRONMENT
        "PS5_FEX_PRIMARY=1;PS5_FEX_CONTINUOUS=1;PS5_FEX_AOT_CACHE=")
endforeach()
unset(test_name)

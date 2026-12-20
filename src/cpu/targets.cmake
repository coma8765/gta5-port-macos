if(BUILD_TESTING AND PS5_CPU)
    add_test(NAME cpu_serialized_report COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/cpu/test_serialized.py")
endif()

if(NOT TARGET ps5_unicorn)
    return()
endif()

add_executable(ps5_rosetta_helper src/cpu/rosetta_helper.cpp)
set_target_properties(ps5_rosetta_helper PROPERTIES OSX_ARCHITECTURES x86_64)
add_custom_command(TARGET ps5_rosetta_helper POST_BUILD
    COMMAND codesign --force --sign - --options runtime "$<TARGET_FILE:ps5_rosetta_helper>" VERBATIM)

add_library(ps5_cpu STATIC src/cpu/unicorn.cpp src/cpu/rosetta.cpp)
target_include_directories(ps5_cpu PUBLIC include PRIVATE "${CPU_INCLUDE}")
target_link_libraries(ps5_cpu PRIVATE "${CPU_LIBRARY}")

function(ps5_sign_cpu target)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND codesign --force --sign - --options runtime --entitlements
            "${PROJECT_SOURCE_DIR}/experiments/cpu/entitlements.plist"
            "$<TARGET_FILE:${target}>" VERBATIM)
endfunction()

if(BUILD_TESTING)
    add_executable(shifts_test tests/cpu/shifts.cpp)
    target_link_libraries(shifts_test PRIVATE ps5_cpu)
    ps5_sign_cpu(shifts_test)
    add_test(NAME cpu.shifts COMMAND shifts_test)
    set_tests_properties(cpu.shifts PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)
    # Instrument only the test backend, leaving the production hook unchanged.
    add_executable(vector_test tests/cpu/vector.cpp src/cpu/unicorn.cpp src/cpu/rosetta.cpp)
    target_compile_definitions(vector_test PRIVATE PS5_TEST_DEADLINE_POLLS)
    target_include_directories(vector_test PRIVATE include "${CPU_INCLUDE}")
    target_link_libraries(vector_test PRIVATE "${CPU_LIBRARY}")
    ps5_sign_cpu(vector_test)
    add_test(NAME cpu.vector COMMAND vector_test)
    set_tests_properties(cpu.vector PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)
    add_executable(complement_copy_test tests/cpu/complement_copy.cpp src/cpu/unicorn.cpp src/cpu/rosetta.cpp)
    target_compile_definitions(complement_copy_test PRIVATE PS5_TEST_DEADLINE_POLLS)
    target_include_directories(complement_copy_test PRIVATE include src/cpu "${CPU_INCLUDE}")
    target_link_libraries(complement_copy_test PRIVATE "${CPU_LIBRARY}")
    add_dependencies(complement_copy_test ps5_rosetta_helper)
    add_test(NAME cpu.arm64_batches COMMAND complement_copy_test --arm64)
    set_tests_properties(cpu.arm64_batches PROPERTIES TIMEOUT 15 SKIP_RETURN_CODE 77)
    add_test(NAME cpu.rosetta COMMAND complement_copy_test --rosetta)
    set_tests_properties(cpu.rosetta PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77)
    if(EXISTS "${CPU_INCLUDE}/unicorn/x86-checked-guard.h")
        add_test(NAME cpu.arm64_batches_guard COMMAND complement_copy_test --arm64-guard)
        set_tests_properties(cpu.arm64_batches_guard PROPERTIES TIMEOUT 15 SKIP_RETURN_CODE 77)
        add_test(NAME cpu.rosetta_guard COMMAND complement_copy_test --rosetta-guard)
        set_tests_properties(cpu.rosetta_guard PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77)
    endif()
    ps5_sign_cpu(complement_copy_test)
    add_test(NAME cpu.complement_copy COMMAND complement_copy_test)
    set_tests_properties(cpu.complement_copy PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)
    add_executable(bmi_test tests/cpu/bmi.cpp)
    target_link_libraries(bmi_test PRIVATE ps5_cpu)
    ps5_sign_cpu(bmi_test)
    add_test(NAME cpu.bmi COMMAND bmi_test)
    set_tests_properties(cpu.bmi PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)
    add_executable(vector_blend_test tests/cpu/vector_blend.cpp)
    target_link_libraries(vector_blend_test PRIVATE ps5_cpu)
    ps5_sign_cpu(vector_blend_test)
    add_test(NAME cpu.vector_blend COMMAND vector_blend_test)
    set_tests_properties(cpu.vector_blend PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)
    add_executable(cpu_test tests/cpu/test.cpp)
    target_link_libraries(cpu_test PRIVATE ps5_cpu)
    ps5_sign_cpu(cpu_test)
    add_test(NAME cpu_control COMMAND cpu_test)
endif()

add_custom_command(OUTPUT serialized.inc
    COMMAND "${CMAKE_CXX_COMPILER}" -target x86_64-none-elf -c
        "${PROJECT_SOURCE_DIR}/experiments/cpu/serialized.S" -o serialized.o
    COMMAND "${CPU_OBJCOPY}" -O binary -j .text serialized.o serialized.bin
    COMMAND /usr/bin/xxd -i serialized.bin serialized.inc
    DEPENDS experiments/cpu/serialized.S experiments/cpu/tick.S VERBATIM)
add_executable(ps5_serialized experiments/cpu/serialized.cpp "${CMAKE_BINARY_DIR}/serialized.inc")
target_include_directories(ps5_serialized PRIVATE "${CMAKE_BINARY_DIR}" "${CPU_INCLUDE}")
target_compile_definitions(ps5_serialized PRIVATE PS5_CONFIGURATION="$<CONFIG>")
target_link_libraries(ps5_serialized PRIVATE ps5_runtime)
ps5_sign_cpu(ps5_serialized)
if(BUILD_TESTING)
    add_test(NAME cpu_serialized COMMAND ps5_serialized 0)
    add_test(NAME cpu_serialized_tick COMMAND ps5_serialized smoke)
    set_tests_properties(cpu_control cpu_serialized cpu_serialized_tick
        PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)
endif()

option(PS5_CPU_REUSE_MXCSR "Skip redundant sticky flag work in checked scalar VEX operations" ON)
if(NOT PS5_CPU_REUSE_MXCSR)
    add_compile_definitions(PS5_CPU_CLASSIC_MXCSR)
endif()

if(BUILD_TESTING AND PS5_CPU)
    if(Python3_VERSION VERSION_GREATER_EQUAL 3.10)
        add_test(NAME cpu.arm_profile COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/cpu/test_arm_profile.py")
        add_test(NAME cpu.arm_runtime_criteria COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/cpu/test_arm_runtime_criteria.py")
        add_test(NAME cpu.arm_transitions COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tools/test_arm_transitions.py")
        add_test(NAME cpu.arm_inventory COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/cpu/test_arm_inventory.py")
        add_test(NAME cpu.arm_checked_audit COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/cpu/test_arm_checked_audit.py")
        add_test(NAME cpu.static_coverage COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/cpu/test_static_coverage.py")
        add_test(NAME cpu.static_coverage_n0 COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/cpu/test_static_coverage_n0.py")
        add_test(NAME cpu.arm_call_coverage COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/cpu/test_arm_call_coverage.py")
        set_tests_properties(cpu.static_coverage_n0 cpu.arm_call_coverage PROPERTIES SKIP_RETURN_CODE 77)
    endif()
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

option(PS5_CPU_PROFILE_GENERATE "Instrument the CPU adapter for Clang PGO" OFF)
set(PS5_CPU_PROFILE_USE "" CACHE FILEPATH "Merged Clang profile for the CPU adapter")
if(PS5_CPU_PROFILE_GENERATE AND PS5_CPU_PROFILE_USE)
    message(FATAL_ERROR "Choose either CPU profile generation or use")
endif()
if(PS5_CPU_PROFILE_GENERATE)
    target_compile_options(ps5_cpu PRIVATE -fprofile-instr-generate)
    target_link_options(ps5_cpu INTERFACE -fprofile-instr-generate)
elseif(PS5_CPU_PROFILE_USE)
    if(NOT EXISTS "${PS5_CPU_PROFILE_USE}")
        message(FATAL_ERROR "Missing CPU profile")
    endif()
    target_compile_options(ps5_cpu PRIVATE "-fprofile-instr-use=${PS5_CPU_PROFILE_USE}"
        -Werror=profile-instr-out-of-date)
    set_property(SOURCE src/cpu/unicorn.cpp src/cpu/rosetta.cpp src/cpu/arm_native.cpp
        src/cpu/fexcore.cpp src/cpu/fex_state.cpp src/cpu/fex_memory.cpp APPEND PROPERTY
        OBJECT_DEPENDS "${PS5_CPU_PROFILE_USE}")
endif()

function(ps5_sign_cpu target)
    # Only the synthetic controls and differential tests need direct access
    # to the reference engines. Live applications use the public CPU API.
    get_target_property(sources ${target} SOURCES)
    if(sources MATCHES "(^|/|;)tests/")
        target_include_directories(${target} BEFORE PRIVATE "${PROJECT_SOURCE_DIR}/tests/reference")
    endif()
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND codesign --force --sign - --options runtime --entitlements
            "${PROJECT_SOURCE_DIR}/experiments/cpu/entitlements.plist"
            "$<TARGET_FILE:${target}>" VERBATIM)
endfunction()
include("${CMAKE_CURRENT_LIST_DIR}/train.cmake")

if(BUILD_TESTING)
    add_executable(cold_cache_test tests/cpu/cold_cache.cpp src/cpu/cold_cache.cpp)
    target_include_directories(cold_cache_test PRIVATE src)
    add_test(NAME cpu.cold_cache COMMAND cold_cache_test)
    add_executable(cpu_checkpoint_test tests/cpu/checkpoint.cpp)
    target_link_libraries(cpu_checkpoint_test PRIVATE ps5_cpu)
    target_include_directories(cpu_checkpoint_test PRIVATE src)
    ps5_sign_cpu(cpu_checkpoint_test)
    add_test(NAME cpu.checkpoint COMMAND cpu_checkpoint_test)
    set_tests_properties(cpu.checkpoint PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)

    add_executable(native_blocks_test tests/cpu/native_blocks.cpp)
    target_link_libraries(native_blocks_test PRIVATE ps5_cpu)
    ps5_sign_cpu(native_blocks_test)
    add_test(NAME cpu.native_blocks COMMAND native_blocks_test)
    set_tests_properties(cpu.native_blocks PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
    if(PS5_BUILT_CHECKED_CPU)
        add_test(NAME cpu.register_reuse COMMAND native_blocks_test --register-reuse)
        set_tests_properties(cpu.register_reuse PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77
            ENVIRONMENT "PS5_TCG_REGISTER_REUSE=1")
        add_test(NAME cpu.register_spans COMMAND native_blocks_test --register-reuse)
        set_tests_properties(cpu.register_spans PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77
            ENVIRONMENT "PS5_TCG_REGISTER_REUSE=1;PS5_FEX_TCG_SPANS=1")
        add_test(NAME cpu.memory_reuse COMMAND native_blocks_test --memory-reuse)
        set_tests_properties(cpu.memory_reuse PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77
            ENVIRONMENT "PS5_TCG_MEMORY_REUSE=1;PS5_FEX_TCG_SPANS=1;PS5_TCG_REGISTER_REUSE=1")
    endif()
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
    set(vector_cases broadcast128 hsub word_shuffle f16c permil packed_wrap scoped_double packed_widen vector_flags)
    foreach(case IN LISTS vector_cases)
        add_executable(${case}_test tests/cpu/${case}.cpp)
        target_link_libraries(${case}_test PRIVATE ps5_cpu)
        ps5_sign_cpu(${case}_test)
        add_test(NAME cpu.${case} COMMAND ${case}_test)
        set_tests_properties(cpu.${case} PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)
    endforeach()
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

include("${CMAKE_CURRENT_LIST_DIR}/fex_build.cmake")
option(PS5_ARM_MEMORY_SAMPLE "Separate ARM checks and scalar payloads for diagnostic PC sampling" OFF)
option(PS5_ARM_MEMORY_STATS "Count native data checks and region searches per frame" OFF)
option(PS5_ARM_DISPATCH_STATS "Trace native edges and checked calls per frame" OFF)
if(PS5_ARM_DISPATCH_STATS AND NOT PS5_FEXCORE)
    message(FATAL_ERROR "PS5_ARM_DISPATCH_STATS needs checked FEX")
endif()
option(PS5_ARM_HOST_SPAN_STATS "Count checked service spans and shared host writes" OFF)
if(PS5_ARM_HOST_SPAN_STATS AND NOT PS5_FEXCORE)
    message(FATAL_ERROR "Host span counters require checked FEX and a native program")
endif()
option(PS5_ARM_WORKER_SHADOW "Compare paused guest banks on their native worker" OFF)
if(PS5_ARM_WORKER_SHADOW AND NOT PS5_FEXCORE)
    message(FATAL_ERROR "PS5_ARM_WORKER_SHADOW needs checked FEX")
endif()
option(PS5_ARM_SERVICE_PROBE "Build observational ARM ordinary-service counters" OFF)
if(PS5_ARM_SERVICE_PROBE AND NOT PS5_FEXCORE)
    message(FATAL_ERROR "PS5_ARM_SERVICE_PROBE needs checked FEX")
endif()
option(PS5_ARM_WINDOW_REPLAY "Measure sampled native window hits in memory" OFF)
set(PS5_ARM_NATIVE_HEADER "" CACHE FILEPATH "Trusted private generated ARM64 program")
option(PS5_ARM_STATIC_LAUNCH "Prepare signed, selection-specific ARM workers in a local Release build" OFF)
if(PS5_ARM_STATIC_LAUNCH)
    if(NOT PS5_FEXCORE OR NOT PS5_FEX_CHECKED_IR OR NOT BUILD_TESTING
       OR NOT CMAKE_GENERATOR STREQUAL "Unix Makefiles" OR NOT CMAKE_BUILD_TYPE STREQUAL "Release"
       OR PS5_ARM_NATIVE_HEADER OR PS5_ARM_NATIVE_HEADERS OR PS5_ARM_WARM_HEADERS OR PS5_ARM_NATIVE_FIXTURE
       OR PS5_FEX_STATIC_HEADER OR PS5_FEX_REGIONS_FIXTURE OR PS5_SSH_BENCH OR PS5_CPU_AUTO_PGO)
        message(FATAL_ERROR "Static launch requires a clean Release Unix Makefiles build with checked FEX and automatic PGO disabled")
    endif()
    if(NOT EXISTS "${CPU_INCLUDE}/unicorn/x86-checked-ret.h")
        message(FATAL_ERROR "Static launch requires unicorn/x86-checked-ret.h for service resume. "
            "Enable PS5_OPTIMIZED_UNICORN with PS5_UNICORN_ARCHIVE or set UNICORN_ROOT to a checked prefix.")
    endif()
    add_test(NAME cpu.static_configure COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/cpu/static_configure.py" "${CMAKE_COMMAND}"
        "-DFEX_ROOT=${FEX_ROOT}" "-DCMAKE_OSX_SYSROOT=${CMAKE_OSX_SYSROOT}" "-DFIXTURE_LLVM=${FIXTURE_LLVM}")
    set(PS5_ARM_NATIVE_HEADER "${PROJECT_SOURCE_DIR}/src/cpu/static_unbound.hpp")
    set_property(TARGET ps5_cpu PROPERTY EXPORT_COMPILE_COMMANDS ON)
endif()
# Peek only at the generated preamble. Keep standalone, fixture and diagnostic
# builds unchanged and let an explicit CMake cache setting win.
set(arm_combined_default OFF)
if(PS5_FEXCORE AND PS5_ARM_NATIVE_HEADER AND EXISTS "${PS5_ARM_NATIVE_HEADER}"
   AND NOT IS_DIRECTORY "${PS5_ARM_NATIVE_HEADER}" AND NOT PS5_ARM_WINDOW_REPLAY
   AND NOT PS5_ARM_TRACE_FRAME AND NOT PS5_ARM_MEMORY_SAMPLE AND NOT PS5_ARM_MEMORY_STATS)
    file(READ "${PS5_ARM_NATIVE_HEADER}" arm_preamble LIMIT 256)
    if(arm_preamble MATCHES "#define PS5_ARM_OWNER_GRAPHS 2[\r\n]")
        set(arm_combined_default ON)
    endif()
endif()
if(PS5_ARM_STATIC_LAUNCH)
    set(arm_combined_default ON)
endif()
option(PS5_ARM_SERVICE_RESUME "Reuse checked resident controls after a native service" ${arm_combined_default})
if(PS5_ARM_SERVICE_RESUME AND NOT PS5_FEXCORE)
    message(FATAL_ERROR "Service resume requires checked FEX")
endif()
option(PS5_ARM_FIXED_PAGES "Share proved fixed read pages within a native dispatch" ${arm_combined_default})
if(PS5_ARM_STATIC_LAUNCH AND (NOT PS5_ARM_FIXED_PAGES OR NOT PS5_ARM_SERVICE_RESUME))
    message(FATAL_ERROR "Static launch requires fixed pages and service resume")
endif()
if(PS5_ARM_MEMORY_SAMPLE AND (NOT PS5_FEXCORE OR NOT PS5_ARM_PC_SAMPLE OR
                            PS5_ARM_MEMORY_STATS OR PS5_ARM_FIXED_PAGES OR PS5_ARM_WINDOW_REPLAY))
    message(FATAL_ERROR "ARM memory sampling requires checked FEX and PC sampling without counters, fixed pages or window replay")
endif()
if(PS5_ARM_FIXED_PAGES AND (NOT PS5_FEXCORE OR PS5_ARM_WINDOW_REPLAY OR PS5_ARM_MEMORY_STATS))
    message(FATAL_ERROR "Fixed pages require checked FEX without memory counters or replay")
endif()
if(PS5_ARM_WINDOW_REPLAY AND (NOT PS5_FEXCORE OR PS5_ARM_MEMORY_STATS))
    message(FATAL_ERROR "Window replay requires checked FEX without memory counters")
endif()
set(PS5_ARM_TRACE_FRAME "OFF" CACHE STRING "Diagnostic native block trace frame, one-based, or OFF")
if(NOT "${PS5_ARM_TRACE_FRAME}" STREQUAL "OFF")
    if(NOT PS5_FEXCORE OR NOT "${PS5_ARM_TRACE_FRAME}" MATCHES "^[1-9][0-9]*$" OR
       PS5_ARM_TRACE_FRAME GREATER 4294967295)
        message(FATAL_ERROR "PS5_ARM_TRACE_FRAME requires checked FEX and a positive 32-bit frame number")
    endif()
endif()
set(PS5_ARM_WARM_HEADERS "" CACHE STRING "Experimental data-only warm modules from trusted generated owner headers")
if(PS5_ARM_WARM_HEADERS AND (NOT PS5_FEXCORE OR PS5_ARM_NATIVE_HEADER OR PS5_ARM_NATIVE_HEADERS
   OR PS5_ARM_NATIVE_FIXTURE OR NOT PS5_ARM_FIXED_PAGES OR NOT PS5_ARM_SERVICE_RESUME))
    message(FATAL_ERROR "Warm modules need checked FEX with fixed pages, service resume and no linked selection")
endif()
set(PS5_ARM_NATIVE_HEADERS "" CACHE STRING "Semicolon-separated trusted generated ARM64 headers")
if(PS5_ARM_NATIVE_HEADERS AND NOT PS5_FEXCORE)
    message(FATAL_ERROR "Native programs require PS5_FEXCORE")
endif()
if(PS5_FEXCORE)
    option(PS5_FEX_REPLAY "Enable diagnostic in-memory replay of a sampled guest quantum" OFF)
    set(PS5_FEX_STATIC_HEADER "" CACHE FILEPATH "Trusted, privately generated static region header")
    option(PS5_FEX_REGIONS_FIXTURE "Build static region tests with synthetic code" OFF)
    if(PS5_FEX_REGIONS_FIXTURE)
        if(PS5_FEX_STATIC_HEADER OR NOT BUILD_TESTING)
            message(FATAL_ERROR "Static fixture needs BUILD_TESTING and no private region header")
        endif()
        set(PS5_FEX_STATIC_HEADER "${CMAKE_CURRENT_BINARY_DIR}/fixture_regions.hpp")
        set(fixture "${CMAKE_CURRENT_BINARY_DIR}/region-fixture.bin")
        add_custom_command(OUTPUT "${PS5_FEX_STATIC_HEADER}"
            COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/cpu/fex_regions_aot.py" --fixture "${fixture}"
            COMMAND "${CMAKE_COMMAND}" -E rm -f "${PS5_FEX_STATIC_HEADER}.tmp"
            COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tools/fex_regions_aot.py" --raw "${fixture}"
                    --base 0x1700000 --entry 0x1700000 --output "${PS5_FEX_STATIC_HEADER}.tmp"
            COMMAND "${CMAKE_COMMAND}" -E rename "${PS5_FEX_STATIC_HEADER}.tmp" "${PS5_FEX_STATIC_HEADER}"
            DEPENDS tools/fex_regions_aot.py tests/cpu/fex_regions_aot.py VERBATIM)
        add_custom_target(static_fixture DEPENDS "${PS5_FEX_STATIC_HEADER}")
    endif()
    include("${CMAKE_CURRENT_LIST_DIR}/native_programs.cmake")
    if(PS5_ARM_WARM_HEADERS)
        set(PS5_ARM_NATIVE_HEADER "${CMAKE_CURRENT_BINARY_DIR}/arm_modules.hpp")
        ps5_warm_packages(arm_modules "${PS5_ARM_NATIVE_HEADER}" ${PS5_ARM_WARM_HEADERS})
    endif()
    if(PS5_ARM_NATIVE_HEADERS)
        if(PS5_ARM_NATIVE_HEADER OR PS5_ARM_FIXED_PAGES)
            message(FATAL_ERROR "PS5_ARM_NATIVE_HEADERS excludes the single header and fixed-page specialization")
        endif()
        foreach(header IN LISTS PS5_ARM_NATIVE_HEADERS)
            if(NOT EXISTS "${header}" OR IS_DIRECTORY "${header}")
                message(FATAL_ERROR "Missing generated ARM64 program")
            endif()
        endforeach()
        set(PS5_ARM_NATIVE_HEADER "${CMAKE_CURRENT_BINARY_DIR}/native_registry.hpp")
        ps5_native_registry("${PS5_ARM_NATIVE_HEADER}" ${PS5_ARM_NATIVE_HEADERS})
    endif()
    set(arm_lowerers tools/graph_scalar.py tools/native_legacy.py tools/native_mmx.py tools/native_sse_moves.py
                     tools/native_sse_packed.py tools/native_sse_scalar.py
                     tools/native_vex.py tools/native_moves.py tools/native_masked.py tools/native_packed.py
                     tools/native_integer.py tools/native_atomic.py tools/native_cache.py tools/native_strings.py tools/native_fp.py tools/native_x87.py)
    option(PS5_ARM_NATIVE_FIXTURE "Generate the synthetic ARM64 execution test" OFF)
    if(PS5_ARM_NATIVE_FIXTURE)
        if(PS5_ARM_NATIVE_HEADER OR NOT BUILD_TESTING)
            message(FATAL_ERROR "ARM fixture needs testing and no private header")
        endif()
        set(PS5_ARM_NATIVE_HEADER "${CMAKE_CURRENT_BINARY_DIR}/native_fixture.hpp")
        if(PS5_ARM_DISPATCH_STATS)
            set(PS5_ARM_NATIVE_HEADER "${CMAKE_CURRENT_BINARY_DIR}/native_fixture_dispatch.hpp")
            set(dispatch_args --dispatch-stats)
        endif()
        set(native_image "${CMAKE_CURRENT_BINARY_DIR}/native_fixture.bin")
        add_custom_command(OUTPUT "${PS5_ARM_NATIVE_HEADER}"
            COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/cpu/fex_regions_aot.py" --fixture "${native_image}"
            COMMAND "${CMAKE_COMMAND}" -E rm -f "${PS5_ARM_NATIVE_HEADER}.tmp"
            COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tools/arm_native.py" --raw "${native_image}"
                    --base 0x1700000 ${dispatch_args} --output "${PS5_ARM_NATIVE_HEADER}.tmp"
            COMMAND "${CMAKE_COMMAND}" -E rename "${PS5_ARM_NATIVE_HEADER}.tmp" "${PS5_ARM_NATIVE_HEADER}"
            DEPENDS tools/arm_native.py tools/native_region.py tools/native_frame.py ${arm_lowerers} tools/fex_regions_aot.py tests/cpu/fex_regions_aot.py VERBATIM)
        set(fixture_sources "${PS5_ARM_NATIVE_HEADER}")
        # The multi-program fixture cannot use the single-program page
        # table. Trace and replay builds deliberately retain service exits.
        if(PS5_ARM_SERVICE_RESUME AND NOT PS5_ARM_FIXED_PAGES AND NOT PS5_ARM_TRACE_FRAME
           AND NOT PS5_ARM_WINDOW_REPLAY AND NOT PS5_FEX_REPLAY)
            set(native_scalar_fixture ON)
            set(service_header "${CMAKE_CURRENT_BINARY_DIR}/service_fixture.hpp")
            if(PS5_ARM_DISPATCH_STATS)
                set(service_header "${CMAKE_CURRENT_BINARY_DIR}/service_fixture_dispatch.hpp")
            endif()
            set(service_image "${CMAKE_CURRENT_BINARY_DIR}/service_fixture.bin")
            set(service_include "${CMAKE_CURRENT_BINARY_DIR}/service_fixture.inc")
            add_custom_command(OUTPUT "${service_header}" "${service_include}"
                COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/cpu/fex_regions_aot.py"
                        --service-fixture "${service_image}" --include "${service_include}"
                COMMAND "${CMAKE_COMMAND}" -E rm -f "${service_header}.tmp"
                COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tools/arm_native.py"
                        --raw "${service_image}" --base 0x1800000 --compiled-services ${dispatch_args}
                        --output "${service_header}.tmp"
                COMMAND "${CMAKE_COMMAND}" -E rename "${service_header}.tmp" "${service_header}"
                DEPENDS tools/arm_native.py tools/native_graph_emit.py tools/native_region.py tools/native_frame.py
                    ${arm_lowerers} tools/fex_regions_aot.py tests/cpu/fex_regions_aot.py VERBATIM)
            set(PS5_ARM_NATIVE_HEADER "${CMAKE_CURRENT_BINARY_DIR}/fixture_registry.hpp")
            ps5_native_registry("${PS5_ARM_NATIVE_HEADER}" "${fixture_sources}" "${service_header}")
            list(APPEND fixture_sources "${service_header}" "${service_include}")
        endif()
        add_custom_target(arm_fixture DEPENDS ${fixture_sources})
    endif()
    if(PS5_ARM_DISPATCH_STATS AND NOT PS5_ARM_NATIVE_HEADER)
        message(FATAL_ERROR "PS5_ARM_DISPATCH_STATS requires a generated native program")
    endif()
    if(PS5_ARM_HOST_SPAN_STATS AND NOT PS5_ARM_NATIVE_HEADER)
        message(FATAL_ERROR "Host span counters require a native program or fixture")
    endif()
    if(PS5_ARM_SERVICE_RESUME AND NOT PS5_ARM_NATIVE_HEADER)
        message(FATAL_ERROR "Service resume requires a native program or fixture")
    endif()
    if(PS5_ARM_MEMORY_SAMPLE AND NOT PS5_ARM_NATIVE_HEADER)
        message(FATAL_ERROR "ARM memory sampling requires a generated native program")
    endif()
    if(PS5_ARM_FIXED_PAGES AND NOT PS5_ARM_NATIVE_HEADER)
        message(FATAL_ERROR "PS5_ARM_FIXED_PAGES requires a generated native program")
    endif()
    if(PS5_ARM_WINDOW_REPLAY AND NOT PS5_ARM_NATIVE_HEADER)
        message(FATAL_ERROR "Window replay requires a native program or fixture")
    endif()
    if(PS5_ARM_TRACE_FRAME AND NOT PS5_ARM_NATIVE_HEADER)
        message(FATAL_ERROR "PS5_ARM_TRACE_FRAME requires a generated native program")
    endif()
    if(PS5_ARM_WORKER_SHADOW AND NOT PS5_ARM_NATIVE_HEADER)
        message(FATAL_ERROR "PS5_ARM_WORKER_SHADOW requires a generated native program")
    endif()
    if(PS5_ARM_SERVICE_PROBE AND NOT PS5_ARM_NATIVE_HEADER)
        message(FATAL_ERROR "PS5_ARM_SERVICE_PROBE requires a generated native program")
    endif()
    if(PS5_FEX_STATIC_HEADER AND PS5_ARM_NATIVE_HEADER)
        message(FATAL_ERROR "Choose exactly one private compiler")
    endif()
    foreach(adapter IN ITEMS ps5_cpu cpu_training_adapter)
        if(TARGET ${adapter})
            target_sources(${adapter} PRIVATE src/cpu/fexcore.cpp src/cpu/fex_memory.cpp src/cpu/fex_state.cpp)
            target_compile_definitions(${adapter} PRIVATE PS5_FEXCORE)
            if(PS5_ARM_NATIVE_HEADER)
                target_sources(${adapter} PRIVATE src/cpu/arm_native.cpp)
                if(PS5_ARM_WARM_HEADERS)
                    add_dependencies(${adapter} arm_modules)
                    target_sources(${adapter} PRIVATE src/cpu/native_module.cpp)
                    target_compile_definitions(${adapter} PRIVATE PS5_ARM_WARM_MODULES)
                endif()
                if(PS5_ARM_MEMORY_SAMPLE)
                    target_compile_definitions(${adapter} PRIVATE PS5_ARM_MEMORY_SAMPLE)
                endif()
                if(PS5_ARM_SERVICE_RESUME)
                    target_compile_definitions(${adapter} PRIVATE PS5_ARM_SERVICE_RESUME)
                endif()
                if(PS5_ARM_FIXED_PAGES)
                    target_compile_definitions(${adapter} PRIVATE PS5_ARM_FIXED_PAGES)
                endif()
                if(PS5_ARM_WINDOW_REPLAY)
                    target_compile_definitions(${adapter} PUBLIC PS5_ARM_WINDOW_REPLAY)
                endif()
                if(PS5_ARM_MEMORY_STATS)
                    target_compile_definitions(${adapter} PUBLIC PS5_ARM_MEMORY_STATS)
                    target_compile_definitions(${adapter} PRIVATE PS5_ARM_OFFSET_STATS)
                endif()
                if(PS5_ARM_DISPATCH_STATS)
                    target_compile_definitions(${adapter} PUBLIC PS5_ARM_DISPATCH_STATS)
                endif()
                if(PS5_ARM_HOST_SPAN_STATS)
                    target_compile_definitions(${adapter} PRIVATE PS5_ARM_HOST_SPAN_STATS)
                endif()
                if(PS5_ARM_WORKER_SHADOW)
                    target_compile_definitions(${adapter} PUBLIC PS5_ARM_WORKER_SHADOW)
                endif()
                if(PS5_ARM_SERVICE_PROBE)
                    target_compile_definitions(${adapter} PUBLIC PS5_ARM_SERVICE_PROBE)
                endif()
                if(PS5_ARM_TRACE_FRAME)
                    target_compile_definitions(${adapter} PRIVATE PS5_ARM_TRACE_FRAME=${PS5_ARM_TRACE_FRAME})
                endif()
                target_compile_definitions(${adapter} INTERFACE PS5_ARM_NATIVE_SERVICES)
                target_compile_definitions(${adapter} PRIVATE PS5_ARM_NATIVE_HEADER="${PS5_ARM_NATIVE_HEADER}")
                if(PS5_ARM_NATIVE_FIXTURE)
                    target_compile_definitions(${adapter} PRIVATE PS5_ARM_NATIVE_FIXTURE)
                    add_dependencies(${adapter} arm_fixture)
                endif()
            endif()
            if(PS5_FEX_STATIC_HEADER)
                target_compile_definitions(${adapter} PRIVATE PS5_FEX_STATIC_HEADER="${PS5_FEX_STATIC_HEADER}")
                if(PS5_FEX_REGIONS_FIXTURE)
                    add_dependencies(${adapter} static_fixture)
                endif()
            endif()
            if(PS5_FEX_BUILD_BLOCK_PROFILE)
                target_compile_definitions(${adapter} PRIVATE PS5_FEX_BUILD_BLOCK_PROFILE)
            endif()
            if(PS5_FEX_REPLAY)
                target_compile_definitions(${adapter} PRIVATE PS5_FEX_REPLAY)
            endif()
            if(PS5_FEX_CHECKED_IR)
                target_compile_definitions(${adapter} PRIVATE PS5_FEX_CHECKED_IR)
                if(NOT PS5_ARM_NATIVE_HEADER AND NOT PS5_FEX_STATIC_HEADER)
                    target_sources(${adapter} PRIVATE src/cpu/cold_compiler.cpp
                        src/cpu/cold_cache.cpp src/cpu/cold_recipe_session.cpp)
                    target_compile_definitions(${adapter} PRIVATE PS5_ARM_COLD_OWNER INTERFACE PS5_ARM_NATIVE_SERVICES)
                    if(PS5_ARM_MEMORY_STATS)
                        target_compile_definitions(${adapter} PUBLIC PS5_ARM_MEMORY_STATS)
                    endif()
                endif()
            endif()
            target_include_directories(${adapter} SYSTEM PRIVATE "${FEX_ROOT}/include" "${FEX_ROOT}/generated")
            target_link_libraries(${adapter} PRIVATE "${FEX_ROOT}/lib/libFEXCore.a")
        endif()
    endforeach()
    set_source_files_properties(src/cpu/fexcore.cpp src/cpu/fex_state.cpp PROPERTIES
        COMPILE_DEFINITIONS "FMT_HEADER_ONLY=1;NDEBUG")
    if(BUILD_TESTING)
        if(PS5_FEX_REPLAY)
            add_executable(fex_replay_test tests/cpu/fex_replay.cpp)
            target_link_libraries(fex_replay_test PRIVATE ps5_cpu)
            ps5_sign_cpu(fex_replay_test)
            add_test(NAME cpu.fex_replay COMMAND fex_replay_test)
            set_tests_properties(cpu.fex_replay PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77
                ENVIRONMENT "PS5_FEX_AOT_CACHE=" PASS_REGULAR_EXPRESSION "FEX_REPLAY status=matched")
        endif()
        if(PS5_ARM_WINDOW_REPLAY)
            add_executable(native_window_replay_test tests/cpu/native_window_replay.cpp src/cpu/fex_memory.cpp)
            target_compile_definitions(native_window_replay_test PRIVATE PS5_ARM_WINDOW_REPLAY PS5_ARM_NATIVE_HEADER="native_trace.hpp")
            target_include_directories(native_window_replay_test PRIVATE include src/cpu tests/cpu "${CPU_INCLUDE}")
            add_test(NAME cpu.native_window_replay COMMAND native_window_replay_test)
        endif()
        if(PS5_ARM_STATIC_LAUNCH OR PS5_ARM_NATIVE_FIXTURE)
            add_test(NAME cpu.native_static_spans COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_arm_spans.py")
            add_test(NAME cpu.native_static_decode COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_arm_decode.py")
            foreach(suite IN ITEMS reference_static reference_graph reference_resume replay)
                add_test(NAME cpu.arm_${suite} COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tools/test_arm_${suite}.py")
            endforeach()
        endif()
        if(PS5_ARM_NATIVE_FIXTURE OR PS5_ARM_WARM_HEADERS)
            set(warm_test_header "${CMAKE_CURRENT_BINARY_DIR}/warm_fixture.hpp")
            add_custom_command(OUTPUT "${warm_test_header}"
                "${CMAKE_CURRENT_BINARY_DIR}/warm_1.hpp" "${CMAKE_CURRENT_BINARY_DIR}/warm_2.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/warm_fixture-0.bin" "${CMAKE_CURRENT_BINARY_DIR}/warm_fixture-1.bin"
                "${CMAKE_CURRENT_BINARY_DIR}/warm_invalid.hpp" "${CMAKE_CURRENT_BINARY_DIR}/warm_invalid.bin"
                COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/cpu/native_modules.py" "${CMAKE_CURRENT_BINARY_DIR}"
                DEPENDS tests/cpu/native_modules.py tools/arm_modules.py tools/arm_native.py ${arm_lowerers} tools/native_graph.py
                    tools/native_graph_emit.py tools/graph_offsets.py tools/graph_grants.py tools/graph_state.py
                    tools/graph_flags.py tools/graph_flag_flow.py tools/fex_regions_aot.py VERBATIM)
            add_executable(native_modules_test tests/cpu/native_modules.cpp src/cpu/fex_memory.cpp
                           src/cpu/native_module.cpp "${warm_test_header}")
            target_compile_definitions(native_modules_test PRIVATE PS5_ARM_NATIVE_HEADER="${warm_test_header}"
                                       PS5_ARM_WARM_MODULES PS5_ARM_SERVICE_RESUME PS5_ARM_FIXED_PAGES)
            target_include_directories(native_modules_test PRIVATE include src "${CPU_INCLUDE}" "${CMAKE_CURRENT_BINARY_DIR}")
            ps5_sign_cpu(native_modules_test)
            add_test(NAME cpu.native_modules COMMAND native_modules_test)
        endif()
        add_executable(native_memory_stats_test tests/cpu/native_memory_stats.cpp src/cpu/fex_memory.cpp)
        target_compile_definitions(native_memory_stats_test PRIVATE PS5_ARM_MEMORY_STATS PS5_ARM_NATIVE_HEADER="native_trace.hpp")
        target_include_directories(native_memory_stats_test PRIVATE include src/cpu tests/cpu "${CPU_INCLUDE}")
        add_test(NAME cpu.native_memory_stats COMMAND native_memory_stats_test)
        add_executable(fex_arena_test tests/cpu/fex_arena.cpp src/cpu/fex_memory.cpp)
        target_compile_definitions(fex_arena_test PRIVATE PS5_ARM_MEMORY_STATS)
        target_include_directories(fex_arena_test PRIVATE include)
        add_test(NAME cpu.fex_arena COMMAND fex_arena_test)
        add_executable(native_memory_test tests/cpu/native_memory.cpp)
        target_link_libraries(native_memory_test PRIVATE ps5_cpu)
        add_test(NAME cpu.native_memory COMMAND native_memory_test)
        if(PS5_ARM_NATIVE_FIXTURE)
            set(dynamic_header "${CMAKE_CURRENT_BINARY_DIR}/native_dynamic.hpp")
            add_custom_command(OUTPUT "${dynamic_header}"
                COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/cpu/native_dynamic.py" "${dynamic_header}"
                DEPENDS tests/cpu/native_dynamic.py tools/arm_native.py tools/native_graph.py tools/native_graph_emit.py
                        tools/graph_offsets.py tools/graph_grants.py tools/graph_state.py
                        tools/graph_flags.py tools/graph_flag_flow.py ${arm_lowerers} tools/native_region.py
                        tools/native_frame.py tools/fex_regions_aot.py VERBATIM)
            add_executable(native_dynamic_test tests/cpu/native_dynamic.cpp src/cpu/fex_memory.cpp "${dynamic_header}")
            target_compile_definitions(native_dynamic_test PRIVATE PS5_ARM_MEMORY_STATS PS5_ARM_NATIVE_HEADER="${dynamic_header}")
            target_include_directories(native_dynamic_test PRIVATE include src/cpu "${CPU_INCLUDE}")
            ps5_sign_cpu(native_dynamic_test)
            add_test(NAME cpu.native_dynamic COMMAND native_dynamic_test)
            add_executable(native_service_xmm_test tests/cpu/native_service_xmm.cpp)
            target_compile_definitions(native_service_xmm_test PRIVATE PS5_ARM_NATIVE_HEADER="${PS5_ARM_NATIVE_HEADER}")
            target_include_directories(native_service_xmm_test PRIVATE src "${CPU_INCLUDE}")
            target_link_libraries(native_service_xmm_test PRIVATE ps5_cpu)
            ps5_sign_cpu(native_service_xmm_test)
            add_test(NAME cpu.native_service_xmm COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/native_service_xmm.py" "$<TARGET_FILE:native_service_xmm_test>")
            set_tests_properties(cpu.native_service_xmm PROPERTIES TIMEOUT 30)
            if(PS5_ARM_SERVICE_RESUME)
                add_executable(native_service_resume_test tests/cpu/native_service_resume.cpp)
                target_link_libraries(native_service_resume_test PRIVATE ps5_cpu)
                ps5_sign_cpu(native_service_resume_test)
                add_test(NAME cpu.native_service_resume COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/cpu/native_service_resume.py" "$<TARGET_FILE:native_service_resume_test>" ${dispatch_args})
                set_tests_properties(cpu.native_service_resume PROPERTIES TIMEOUT 60)
            endif()
            add_executable(native_service_calls_test tests/cpu/native_service_calls.cpp)
            if(native_scalar_fixture)
                foreach(target IN ITEMS native_service_calls_test native_service_xmm_test native_service_resume_test)
                    target_include_directories(${target} PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}")
                    target_compile_definitions(${target} PRIVATE PS5_ARM_SERVICE_RESUME)
                    add_dependencies(${target} arm_fixture)
                endforeach()
            endif()
            target_compile_definitions(ps5_cpu PRIVATE PS5_ARM_NATIVE_READ_STATS)
            include("${PROJECT_SOURCE_DIR}/tests/cpu/host_spans.cmake")
            add_executable(native_host_spans_bench EXCLUDE_FROM_ALL tests/cpu/native_host_spans_bench.cpp)
            target_compile_definitions(native_host_spans_bench PRIVATE PS5_ARM_NATIVE_READ_STATS)
            target_include_directories(native_host_spans_bench PRIVATE src)
            target_link_libraries(native_host_spans_bench PRIVATE ps5_cpu)
            ps5_sign_cpu(native_host_spans_bench)
            target_compile_definitions(native_service_calls_test PRIVATE PS5_ARM_NATIVE_READ_STATS)
            target_include_directories(native_service_calls_test PRIVATE src)
            target_link_libraries(native_service_calls_test PRIVATE ps5_cpu)
            ps5_sign_cpu(native_service_calls_test)
            add_test(NAME cpu.native_service_calls COMMAND native_service_calls_test)
            set_tests_properties(cpu.native_service_calls PROPERTIES TIMEOUT 30 ENVIRONMENT
                "PS5_FEX_PRIMARY=1;PS5_FEX_CONTINUOUS=1")
            add_test(NAME cpu.native_service_calls_no_fences COMMAND native_service_calls_test)
            set_tests_properties(cpu.native_service_calls_no_fences PROPERTIES TIMEOUT 30 ENVIRONMENT
                "PS5_FEX_PRIMARY=1;PS5_FEX_CONTINUOUS=1;PS5_FEX_GPU_PAGES=0")
            if(PS5_ARM_SERVICE_PROBE)
                add_executable(native_service_shadow_test tests/cpu/native_service_shadow.cpp)
                target_include_directories(native_service_shadow_test PRIVATE src)
                target_link_libraries(native_service_shadow_test PRIVATE ps5_cpu)
                ps5_sign_cpu(native_service_shadow_test)
                add_test(NAME cpu.native_service_shadow COMMAND native_service_shadow_test)
                set_tests_properties(cpu.native_service_shadow PROPERTIES TIMEOUT 30 ENVIRONMENT
                    "PS5_FEX_PRIMARY=1;PS5_FEX_CONTINUOUS=1;PS5_FEX_LAZY_STATE=1;PS5_FEX_BANKS=1;PS5_FEX_GPU_PAGES=1;PS5_FEX_TIMING=1")
            endif()
            set(program_headers "")
            foreach(program IN ITEMS a b c)
                list(APPEND program_headers "${CMAKE_CURRENT_BINARY_DIR}/program_${program}.hpp")
            endforeach()
            set(registry "${CMAKE_CURRENT_BINARY_DIR}/test_registry.hpp")
            ps5_native_registry("${registry}" ${program_headers})
            add_custom_command(OUTPUT ${program_headers}
                COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/cpu/native_programs.py" ${program_headers}
                DEPENDS tools/arm_native.py tools/native_region.py tools/native_frame.py ${arm_lowerers}
                        tools/native_graph.py tools/native_graph_emit.py tools/graph_offsets.py tools/graph_grants.py
                        tools/graph_state.py tools/graph_flags.py tools/graph_flag_flow.py
                        tools/fex_regions_aot.py tests/cpu/native_programs.py VERBATIM)
            add_executable(native_programs_test tests/cpu/native_programs.cpp src/cpu/arm_native.cpp
                           src/cpu/fex_memory.cpp ${program_headers})
            target_compile_definitions(native_programs_test PRIVATE PS5_ARM_NATIVE_HEADER="${registry}")
            target_include_directories(native_programs_test PRIVATE include src "${CPU_INCLUDE}")
            add_test(NAME cpu.native_programs COMMAND native_programs_test)
            set(span_header "${CMAKE_CURRENT_BINARY_DIR}/native_spans.hpp")
            add_custom_command(OUTPUT "${span_header}" "${CMAKE_CURRENT_BINARY_DIR}/native_spans.inc"
                COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/cpu/native_spans.py" "${span_header}"
                DEPENDS tools/arm_native.py tools/native_region.py tools/native_frame.py ${arm_lowerers} tools/fex_regions_aot.py
                        tools/arm_static.py tools/arm_decode.py tools/arm_tables.py tests/cpu/native_spans.py VERBATIM)
            add_executable(native_spans_test tests/cpu/native_spans.cpp src/cpu/arm_native.cpp
                           src/cpu/fex_memory.cpp "${span_header}")
            target_compile_definitions(native_spans_test PRIVATE PS5_ARM_NATIVE_HEADER="${span_header}")
            target_include_directories(native_spans_test PRIVATE include src "${CPU_INCLUDE}" "${CMAKE_CURRENT_BINARY_DIR}")
            add_test(NAME cpu.native_spans COMMAND native_spans_test)
            foreach(frame IN ITEMS 1 3)
                set(target native_trace_${frame}_test)
                add_executable(${target} tests/cpu/native_trace.cpp src/cpu/arm_native.cpp src/cpu/fex_memory.cpp)
                target_compile_definitions(${target} PRIVATE PS5_ARM_NATIVE_HEADER="native_trace.hpp" PS5_ARM_TRACE_FRAME=${frame})
                target_include_directories(${target} PRIVATE include src/cpu tests/cpu "${CPU_INCLUDE}")
                add_test(NAME cpu.native_trace_${frame} COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/cpu/native_trace.py" "$<TARGET_FILE:${target}>" "${frame}")
            endforeach()
            set(move_header "${CMAKE_CURRENT_BINARY_DIR}/native_moves.hpp")
            set(move_image "${CMAKE_CURRENT_BINARY_DIR}/native_moves.bin")
            add_custom_command(OUTPUT "${move_header}"
                COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/cpu/native_moves.py" --fixture "${move_image}"
                COMMAND "${CMAKE_COMMAND}" -E rm -f "${move_header}.tmp"
                COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tools/arm_native.py" --raw "${move_image}"
                        --base 0x1620000 --output "${move_header}.tmp"
                COMMAND "${CMAKE_COMMAND}" -E rename "${move_header}.tmp" "${move_header}"
                DEPENDS tools/arm_native.py tools/native_region.py tools/native_frame.py ${arm_lowerers} tools/fex_regions_aot.py tests/cpu/native_moves.py VERBATIM)
            add_executable(native_moves_test tests/cpu/native_moves.cpp src/cpu/arm_native.cpp "${move_header}")
            target_compile_definitions(native_moves_test PRIVATE PS5_ARM_NATIVE_HEADER="${move_header}")
            target_include_directories(native_moves_test PRIVATE src "${CPU_INCLUDE}")
            target_link_libraries(native_moves_test PRIVATE ps5_cpu)
            ps5_sign_cpu(native_moves_test)
            add_test(NAME cpu.native_moves COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/native_moves.py" "$<TARGET_FILE:native_moves_test>")
            set(graph_sources "${CMAKE_CURRENT_BINARY_DIR}/native_graph_transfer.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_ordinary.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_checked.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_selected.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_granted.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_offset.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_lazy.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_lazy_offset.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_accounted.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_accounted_granted.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_accounted_lazy_offset.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_flow.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_accounted_flow_offset.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_accounted_frame_lazy_offset.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_accounted_frame_flow_offset.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_transfer_data.cpp"
                              "${CMAKE_CURRENT_BINARY_DIR}/native_graph_accounted_frame_flow_data_offset.cpp")
            add_custom_command(OUTPUT ${graph_sources}
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_transfer.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_ordinary.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_checked.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_selected.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_granted.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_offset.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_lazy.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_lazy_offset.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_accounted.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_accounted_granted.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_accounted_lazy_offset.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_flow.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_accounted_flow_offset.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_accounted_frame_lazy_offset.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_accounted_frame_flow_offset.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_transfer_data.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_accounted_frame_flow_data_offset.hpp"
                "${CMAKE_CURRENT_BINARY_DIR}/native_graph_image.hpp"
                COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/cpu/native_graph_fixture.py"
                        "${CMAKE_CURRENT_BINARY_DIR}" "$<BOOL:${PS5_ARM_MEMORY_STATS}>"
                DEPENDS src/cpu/arm_native.cpp tests/cpu/native_graph_fixture.py tools/arm_native.py
                        tools/native_graph.py tools/native_graph_emit.py tools/graph_grants.py tools/graph_offsets.py
                        tools/graph_state.py tools/graph_flags.py tools/graph_flag_flow.py
                        tools/native_region.py tools/native_frame.py ${arm_lowerers} tools/fex_regions_aot.py VERBATIM)
            add_executable(native_graph_test tests/cpu/native_graph.cpp src/cpu/fex_memory.cpp ${graph_sources})
            if(PS5_ARM_MEMORY_STATS)
                target_compile_definitions(native_graph_test PRIVATE PS5_ARM_MEMORY_STATS)
            elseif(PS5_ARM_MEMORY_SAMPLE)
                target_compile_definitions(native_graph_test PRIVATE PS5_ARM_MEMORY_SAMPLE)
            endif()
            if(PS5_ARM_FIXED_PAGES)
                target_compile_definitions(native_graph_test PRIVATE PS5_ARM_FIXED_PAGES)
                add_executable(native_fixed_pages_test tests/cpu/native_fixed_pages.cpp src/cpu/fex_memory.cpp)
                target_compile_definitions(native_fixed_pages_test PRIVATE PS5_ARM_FIXED_PAGES PS5_ARM_NATIVE_HEADER="native_trace.hpp")
                target_include_directories(native_fixed_pages_test PRIVATE include src/cpu tests/cpu "${CPU_INCLUDE}")
                ps5_sign_cpu(native_fixed_pages_test)
                add_test(NAME cpu.native_fixed_pages COMMAND native_fixed_pages_test)
            endif()
            target_include_directories(native_graph_test PRIVATE include src/cpu tests/cpu "${CMAKE_CURRENT_BINARY_DIR}" "${CPU_INCLUDE}")
            target_link_libraries(native_graph_test PRIVATE "${CPU_LIBRARY}")
            ps5_sign_cpu(native_graph_test)
            add_test(NAME cpu.native_graph COMMAND native_graph_test)
            set_tests_properties(cpu.native_graph PROPERTIES TIMEOUT 30)
            add_test(NAME cpu.native_static_pointers COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_arm_pointers.py")
            add_test(NAME cpu.native_static_tables COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_arm_tables.py")
            add_test(NAME cpu.native_static_discovery COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_arm_static.py")
            add_test(NAME cpu.native_static_resume COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_arm_resume.py")
            add_test(NAME cpu.native_static_schedule COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_arm_compile_schedule.py")
            add_test(NAME cpu.native_static_admission COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_arm_admission.py")
            set_tests_properties(cpu.native_static_admission PROPERTIES TIMEOUT 60)
            add_test(NAME cpu.native_graph_plan COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_native_graph.py")
            add_test(NAME cpu.native_graph_prefix COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_graph_prefix.py")
            add_test(NAME cpu.native_graph_grants COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_graph_grants.py")
            add_test(NAME cpu.native_graph_offsets COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_graph_offsets.py")
            foreach(fixture grouped extended strings mmx x87_state)
                set(fixture_header "${CMAKE_CURRENT_BINARY_DIR}/native_${fixture}.hpp")
                set(fixture_image "${CMAKE_CURRENT_BINARY_DIR}/native_${fixture}_image.hpp")
                add_custom_command(OUTPUT "${fixture_header}" "${fixture_image}"
                    COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/cpu/native_${fixture}.py"
                            "${fixture_header}" "${fixture_image}"
                    DEPENDS tools/arm_native.py tools/native_region.py tools/native_frame.py ${arm_lowerers} tools/fex_regions_aot.py
                            tests/cpu/native_${fixture}.py VERBATIM)
                add_executable(native_${fixture}_test tests/cpu/native_${fixture}.cpp src/cpu/arm_native.cpp
                               "${fixture_header}" "${fixture_image}")
                target_compile_definitions(native_${fixture}_test PRIVATE PS5_ARM_NATIVE_HEADER="${fixture_header}")
                target_include_directories(native_${fixture}_test PRIVATE src/cpu "${CMAKE_CURRENT_BINARY_DIR}" "${CPU_INCLUDE}")
                target_link_libraries(native_${fixture}_test PRIVATE ps5_cpu)
                ps5_sign_cpu(native_${fixture}_test)
                add_test(NAME cpu.native_${fixture} COMMAND native_${fixture}_test)
            endforeach()
            set(diff_header "${CMAKE_CURRENT_BINARY_DIR}/native_differential.hpp")
            add_custom_command(OUTPUT "${diff_header}"
                COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/cpu/native_differential.py" "${diff_header}"
                DEPENDS tools/arm_native.py tools/native_region.py tools/native_frame.py ${arm_lowerers} tools/fex_regions_aot.py
                        tests/cpu/native_differential.py tests/cpu/native_fp_cases.py
                        tests/cpu/native_conversion_cases.py tests/cpu/native_fma_cases.py tests/cpu/native_sqrt_cases.py
                        tests/cpu/native_packed_cases.py tests/cpu/native_scalar_cases.py
                        tests/cpu/native_permute_cases.py tests/cpu/native_transfer_cases.py
                        tests/cpu/native_atomic_cases.py tests/cpu/native_cache_cases.py tests/cpu/native_endian_cases.py
                        tests/cpu/native_sse_moves_cases.py tests/cpu/native_sse_packed_cases.py
                        tests/cpu/native_sse_scalar_cases.py
                        tests/cpu/native_arithmetic_cases.py tests/cpu/native_shift_cases.py
                        tests/cpu/native_widen_cases.py tests/cpu/native_masked_cases.py VERBATIM)
            add_executable(native_differential_test tests/cpu/native_differential.cpp "${diff_header}")
            target_include_directories(native_differential_test PRIVATE src/cpu "${CMAKE_CURRENT_BINARY_DIR}" "${CPU_INCLUDE}")
            target_link_libraries(native_differential_test PRIVATE ps5_cpu)
            ps5_sign_cpu(native_differential_test)
            add_test(NAME cpu.native_differential COMMAND native_differential_test)
            # Substitute only the fixture's compiled program. Exercise the
            # real checked adapter and engine from the production CPU archive.
            foreach(program IN ITEMS owner static static_units)
                set(owner_target native_${program}_test)
                set(owner_header "${CMAKE_CURRENT_BINARY_DIR}/native_${program}.hpp")
                set(owner_image "${CMAKE_CURRENT_BINARY_DIR}/native_${program}.inc")
                set(owner_generate --generate)
                set(owner_mode "")
                if(program STREQUAL "static")
                    set(owner_generate --generate-static)
                    set(owner_mode --static)
                elseif(program STREQUAL "static_units")
                    set(owner_generate --generate-units)
                    set(owner_mode --static)
                endif()
                add_custom_command(OUTPUT "${owner_header}" "${owner_image}"
                    COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/cpu/native_owner.py"
                            ${owner_generate} "${owner_header}" "${owner_image}" ${dispatch_args}
                    DEPENDS tools/arm_native.py tools/arm_static.py tools/native_region.py tools/native_frame.py
                        tools/arm_prebuild.py tools/arm_decode.py tools/arm_resume.py tools/arm_pointers.py
                        tools/arm_tables.py tools/arm_switches.py
                        ${arm_lowerers} tools/fex_regions_aot.py
                        tools/native_graph.py tools/native_graph_emit.py tools/graph_offsets.py tools/graph_grants.py
                        tools/graph_state.py tools/graph_flags.py tools/graph_flag_flow.py
                        tools/native_warm.py tests/cpu/native_owner.py VERBATIM)
                add_executable(${owner_target} tests/cpu/native_owner.cpp src/cpu/arm_native.cpp
                    "${owner_header}" "${owner_image}")
                target_compile_definitions(${owner_target} PRIVATE PS5_ARM_NATIVE_HEADER="${owner_header}"
                    PS5_TEST_OWNER_IMAGE="${owner_image}")
                target_include_directories(${owner_target} PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}" "${CPU_INCLUDE}")
                target_link_libraries(${owner_target} PRIVATE ps5_cpu)
                ps5_sign_cpu(${owner_target})
                # The replay adapter is a reference probe with no live owner.
                if(NOT PS5_FEX_REPLAY)
                    add_test(NAME cpu.native_${program} COMMAND "${Python3_EXECUTABLE}" -B
                        "${PROJECT_SOURCE_DIR}/tests/cpu/native_owner.py" "$<TARGET_FILE:${owner_target}>" ${owner_mode})
                    set_tests_properties(cpu.native_${program} PROPERTIES TIMEOUT 30)
                endif()
            endforeach()
            add_executable(arm_warm_test tests/cpu/arm_warm.cpp)
            target_link_libraries(arm_warm_test PRIVATE ps5_cpu)
            ps5_sign_cpu(arm_warm_test)
            add_test(NAME cpu.arm_warm COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/arm_warm.py" "$<TARGET_FILE:arm_warm_test>")
            set_tests_properties(cpu.arm_warm PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
            add_executable(native_threads_test tests/cpu/native_threads.cpp)
            target_include_directories(native_threads_test PRIVATE src)
            target_link_libraries(native_threads_test PRIVATE ps5_cpu)
            ps5_sign_cpu(native_threads_test)
            add_test(NAME cpu.native_threads COMMAND native_threads_test)
            set_tests_properties(cpu.native_threads PROPERTIES TIMEOUT 30 ENVIRONMENT
                "PS5_FEX_PRIMARY=1;PS5_FEX_CONTINUOUS=1")
            add_test(NAME cpu.native_warm_sites COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_native_warm.py")
            add_test(NAME cpu.native_startup COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_native_startup.py")
            add_test(NAME cpu.native_integer COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/test_native_integer.py")
            add_executable(arm_native_test tests/cpu/fex_regions_aot.cpp)
            target_link_libraries(arm_native_test PRIVATE ps5_cpu)
            target_include_directories(arm_native_test PRIVATE experiments/live src)
            target_compile_definitions(arm_native_test PRIVATE PS5_TEST_NATIVE_LAUNCH)
            ps5_sign_cpu(arm_native_test)
            if(NOT PS5_FEX_REPLAY)
                add_test(NAME cpu.arm_native COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/cpu/arm_native.py" "$<TARGET_FILE:arm_native_test>" ${dispatch_args})
            endif()
        endif()
        add_test(NAME cpu.fex_build COMMAND "${CMAKE_COMMAND}" "-DFEX_ROOT=${FEX_ROOT}"
            "-DPS5_FEX_BUILD_BLOCK_PROFILE=${PS5_FEX_BUILD_BLOCK_PROFILE}"
            -P "${PROJECT_SOURCE_DIR}/tests/cpu/fex_build.cmake")
        add_test(NAME cpu.fex_goal30 COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/cpu/test_fex_goal30.py")
        add_test(NAME cpu.fex_block_profile COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/cpu/test_fex_block_profile.py")
        add_test(NAME cpu.fex_attribution COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/cpu/test_fex_attribution.py")
        add_test(NAME cpu.fex_profile COMMAND "${Python3_EXECUTABLE}"
            "${PROJECT_SOURCE_DIR}/tests/cpu/fex_profile.py" "$<TARGET_FILE:fex_vectors_test>")
        add_test(NAME cpu.fex_fallback COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/cpu/test_fex_bench.py" "$<TARGET_FILE:fex_regions_test>")
        set_tests_properties(cpu.fex_fallback PROPERTIES TIMEOUT 30 ENVIRONMENT "PS5_FEX_AOT_CACHE=")
        set_property(TEST cpu.fex_fallback APPEND PROPERTY ENVIRONMENT
            "PS5_TEST_FEX_FLOAT=$<TARGET_FILE:fex_float_test>")
        if(PS5_FEX_CHECKED_IR)
            set_property(TEST cpu.fex_fallback APPEND PROPERTY ENVIRONMENT "PS5_TEST_EXPECT_FEX_IR=1")
        endif()
        set_tests_properties(cpu.fex_profile PROPERTIES TIMEOUT 30)
        file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" frontend
            REGEX "^#define FEXCORE_CHECKED_FRONTEND_V1 ")
        if(frontend)
            file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" checked_vectors
                REGEX "^#define FEXCORE_CHECKED_VEX_V1 ")
            # CTest may run on a different Mac. Only native execution cases
            # need the signed probe, which older metrics-only prefixes lack.
            function(ps5_cold_execution_test name target)
                set(command "$<TARGET_FILE:${target}>")
                if(ARGN)
                    set(args ${ARGN})
                    list(POP_FRONT args script)
                    list(PREPEND command "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/${script}")
                    list(APPEND command ${args})
                endif()
                if(checked_vectors)
                    add_dependencies(${target} cold_capability_test)
                    list(PREPEND command "${Python3_EXECUTABLE}" -B
                        "${PROJECT_SOURCE_DIR}/tests/cpu/cold_capability.py" --require-native
                        "$<TARGET_FILE:cold_capability_test>")
                endif()
                add_test(NAME ${name} COMMAND ${command})
                if(checked_vectors)
                    set_tests_properties(${name} PROPERTIES SKIP_RETURN_CODE 77)
                endif()
            endfunction()
            file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" checked_metrics
                REGEX "^#define FEXCORE_CHECKED_METRICS_V1 ")
            if(checked_metrics AND PS5_FEX_CHECKED_IR AND NOT PS5_ARM_NATIVE_HEADER AND NOT PS5_FEX_STATIC_HEADER)
                add_executable(cold_backend_test tests/cpu/cold_backend.cpp)
                target_include_directories(cold_backend_test PRIVATE src "${CPU_INCLUDE}")
                target_link_libraries(cold_backend_test PRIVATE ps5_cpu)
                ps5_sign_cpu(cold_backend_test)
                ps5_cold_execution_test(cpu.cold_backend cold_backend_test tests/cpu/cold_backend.py)
                set_tests_properties(cpu.cold_backend PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77)
                add_executable(cold_links_test tests/cpu/cold_links.cpp)
                target_include_directories(cold_links_test PRIVATE src)
                target_link_libraries(cold_links_test PRIVATE ps5_cpu)
                ps5_sign_cpu(cold_links_test)
                ps5_cold_execution_test(cpu.cold_links cold_links_test)
                set_tests_properties(cpu.cold_links PROPERTIES TIMEOUT 30)
                add_executable(cold_recipes_test tests/cpu/cold_recipes.cpp)
                target_include_directories(cold_recipes_test PRIVATE src)
                target_link_libraries(cold_recipes_test PRIVATE ps5_cpu)
                ps5_sign_cpu(cold_recipes_test)
                ps5_cold_execution_test(cpu.cold_recipes cold_recipes_test)
                set_tests_properties(cpu.cold_recipes PROPERTIES TIMEOUT 30)
                ps5_cold_execution_test(cpu.cold_recipe_session cold_recipes_test tests/cpu/cold_recipes.py)
                set_tests_properties(cpu.cold_recipe_session PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
                add_executable(cold_optimizer_test tests/cpu/cold_optimizer.cpp)
                target_include_directories(cold_optimizer_test PRIVATE src)
                target_link_libraries(cold_optimizer_test PRIVATE ps5_cpu)
                ps5_sign_cpu(cold_optimizer_test)
                ps5_cold_execution_test(cpu.cold_optimizer cold_optimizer_test)
                set_tests_properties(cpu.cold_optimizer PROPERTIES TIMEOUT 30)
                # Background-QoS publication deadlines can expire under concurrent JIT tests.
                set_tests_properties(cpu.cold_recipes cpu.cold_recipe_session cpu.cold_optimizer
                    PROPERTIES RUN_SERIAL TRUE)
            endif()
            function(ps5_continuous_case case)
                add_executable(${case}_test tests/cpu/${case}.cpp)
                target_link_libraries(${case}_test PRIVATE ps5_cpu)
                ps5_sign_cpu(${case}_test)
                set(wrapper "${PROJECT_SOURCE_DIR}/tests/cpu/${case}.py")
                if(EXISTS "${wrapper}")
                    add_test(NAME cpu.continuous_${case} COMMAND "${Python3_EXECUTABLE}" -B
                        "${wrapper}" "$<TARGET_FILE:${case}_test>")
                else()
                    add_test(NAME cpu.continuous_${case} COMMAND ${case}_test)
                endif()
                set_tests_properties(cpu.continuous_${case} PROPERTIES TIMEOUT 30
                    ENVIRONMENT "PS5_FEX_CONTINUOUS=1;PS5_FEX_MULTIBLOCK=1;PS5_FEX_AOT_CACHE=")
            endfunction()
            file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" direct_page
                REGEX "^#define FEXCORE_CHECKED_DIRECT_PAGE_V1 ")
            if(direct_page)
                ps5_continuous_case(fex_directpage)
            endif()
            ps5_continuous_case(fex_byte_add_prefix)
            target_include_directories(fex_byte_add_prefix_test PRIVATE "${CPU_INCLUDE}")
            ps5_continuous_case(fex_byte_add)
            if(PS5_FEX_REGIONS_FIXTURE)
                ps5_continuous_case(fex_regions_aot)
                ps5_continuous_case(fex_regions_aot_shadow)
                target_include_directories(fex_regions_aot_shadow_test PRIVATE src/cpu)
                target_compile_definitions(fex_regions_aot_shadow_test PRIVATE PS5_FEX_STATIC_HEADER="${PS5_FEX_STATIC_HEADER}")
                add_test(NAME cpu.static_codegen COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/cpu/test_fex_regions_aot.py")
            endif()
            ps5_continuous_case(fex_invert_prefix)
            target_include_directories(fex_invert_prefix_test PRIVATE src/cpu "${CPU_INCLUDE}")
            ps5_continuous_case(fex_invert)
            target_include_directories(fex_invert_test PRIVATE src/cpu)
            ps5_continuous_case(fex_invert_shadow)
            target_include_directories(fex_invert_shadow_test PRIVATE src/cpu "${CPU_INCLUDE}")
            ps5_continuous_case(fex_stack)
            ps5_continuous_case(fex_cmov)
            ps5_continuous_case(fex_setcc)
            ps5_continuous_case(fex_word)
            ps5_continuous_case(fex_packed)
            ps5_continuous_case(fex_scalar)
            ps5_continuous_case(fex_byte)
            ps5_continuous_case(fex_accum)
            ps5_continuous_case(fex_widen)
            ps5_continuous_case(fex_cmovram)
            ps5_continuous_case(fex_unary)
            ps5_continuous_case(fex_vecshift)
            ps5_continuous_case(fex_movword)
            ps5_continuous_case(fex_imul)
            ps5_continuous_case(fex_legacyfp)
            ps5_continuous_case(fex_lowbyte)
            ps5_continuous_case(fex_shift)
            ps5_continuous_case(fex_ucom)
            ps5_continuous_case(fex_convert)
            ps5_continuous_case(fex_insert)
            ps5_continuous_case(fex_unaligned)
            ps5_continuous_case(fex_roots)
            ps5_continuous_case(fex_packmath)
            ps5_continuous_case(fex_fastram)
            ps5_continuous_case(fex_alignalu)
            ps5_continuous_case(fex_fpguard)
            set(dispatcher "${FEX_ROOT}/source/FEXCore/Source/Interface/Core/OpcodeDispatcher.cpp")
            if(EXISTS "${dispatcher}")
                file(STRINGS "${dispatcher}" vector_bounds REGEX "PS5_FEX_VECTOR_BOUNDS")
            endif()
            if(vector_bounds)
                add_test(NAME cpu.fex_vector_bounds COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/cpu/fex_fpguard.py" "$<TARGET_FILE:fex_fpguard_test>")
                set_tests_properties(cpu.fex_vector_bounds PROPERTIES TIMEOUT 30
                    ENVIRONMENT "PS5_FEX_VECTOR_BOUNDS=1")
            endif()
            ps5_continuous_case(fex_groupff)
            ps5_continuous_case(fex_groupf7)
            ps5_continuous_case(fex_fusetest)
            ps5_continuous_case(fex_groupf6)
            ps5_continuous_case(fex_aluimm)
            ps5_continuous_case(fex_convmove)
            ps5_continuous_case(fex_retshift)
            ps5_continuous_case(fex_movenext)
            ps5_continuous_case(fex_packednext)
            ps5_continuous_case(fex_pushimm)
            ps5_continuous_case(fex_movesplit)
            ps5_continuous_case(fex_widenbroadcast)
            foreach(case IN LISTS vector_cases)
                add_test(NAME cpu.continuous_${case} COMMAND ${case}_test --fex)
                set_tests_properties(cpu.continuous_${case} PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77
                    ENVIRONMENT "PS5_FEX_CONTINUOUS=1;PS5_FEX_PRIMARY=1;PS5_FEX_MULTIBLOCK=1")
            endforeach()
            ps5_continuous_case(fex_bmishift)
            ps5_continuous_case(fex_sibbase)
            ps5_continuous_case(fex_setram)
            ps5_continuous_case(fex_shiftqueue)
            ps5_continuous_case(fex_packedqueue)
            ps5_continuous_case(fex_rotatequeue)
            ps5_continuous_case(fex_bytequeue)
            ps5_continuous_case(fex_minqueue)
            ps5_continuous_case(fex_logicqueue)
            ps5_continuous_case(fex_fpqueue)
            ps5_continuous_case(fex_scanqueue)
            ps5_continuous_case(fex_carryqueue)
            ps5_continuous_case(fex_bcastqueue)
            ps5_continuous_case(fex_rotqueue)
            ps5_continuous_case(fex_doublequeue)
            ps5_continuous_case(fex_roundqueue)
            ps5_continuous_case(fex_movsdnext)
            ps5_continuous_case(fex_bitnext)
            ps5_continuous_case(fex_blendsnext)
            ps5_continuous_case(fex_lanesnext)
            ps5_continuous_case(fex_countnext)
            ps5_continuous_case(fex_rangereuse)
            ps5_continuous_case(fex_fphelper)
            ps5_continuous_case(fex_bankreuse)
            ps5_continuous_case(fex_lazy_state)
            target_include_directories(fex_lazy_state_test PRIVATE "${CPU_INCLUDE}")
            ps5_continuous_case(fex_checked_plan)
            ps5_continuous_case(fex_budgetreg)
            ps5_continuous_case(fex_deadline500)
            ps5_continuous_case(fex_alignpath)
            ps5_continuous_case(fex_regionsopt)
            file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" hot_regions
                REGEX "^#define FEXCORE_CHECKED_HOT_REGIONS_V1 ")
            if(hot_regions)
                add_test(NAME cpu.fex_loop_window COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tools/test_fex_loops.py"
                    "$<TARGET_FILE:fex_frontend_chain_test>" "$<TARGET_FILE:fex_regionsopt_test>")
                set_tests_properties(cpu.fex_loop_window PROPERTIES TIMEOUT 30)
                add_test(NAME cpu.continuous_fex_hotregions COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/cpu/fex_regionsopt.py" "$<TARGET_FILE:fex_regionsopt_test>" --hot)
                set_tests_properties(cpu.continuous_fex_hotregions PROPERTIES TIMEOUT 30)
            endif()
            file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" entrypair30
                REGEX "^#define FEXCORE_CHECKED_ENTRYPAIR30_V1 ")
            if(entrypair30)
                ps5_continuous_case(fex_entrypair30)
            endif()
            ps5_continuous_case(fex_guardcache)
            file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" admission
                REGEX "^#define FEXCORE_CHECKED_ADMISSION_V1 ")
            file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" restored
                REGEX "^#define FEXCORE_CHECKED_RAM_INLINE_V1 ")
            if(admission AND restored)
                foreach(case IN ITEMS raminline ramlive adjacent guardlit entryfast fastcut regcut cutmask checkpage vecproof)
                    ps5_continuous_case(fex_${case})
                    set_property(TEST cpu.continuous_fex_${case} APPEND PROPERTY ENVIRONMENT PS5_FEX_ADMIT=0)
                endforeach()
                file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" block_budget
                    REGEX "^#define FEXCORE_CHECKED_BLOCK_BUDGET_V1 ")
                if(block_budget)
                    set(pair_fixture)
                    if(entrypair30)
                        set(pair_fixture "$<TARGET_FILE:fex_entrypair30_test>")
                    endif()
                    add_test(NAME cpu.block_budget COMMAND "${Python3_EXECUTABLE}" -B
                        "${PROJECT_SOURCE_DIR}/tests/cpu/fex_blockbudget.py"
                        "$<TARGET_FILE:fex_cutmask_test>" "$<TARGET_FILE:fex_entryfast_test>"
                        "$<TARGET_FILE:fex_budgetreg_test>" ${pair_fixture})
                    set_tests_properties(cpu.block_budget PROPERTIES TIMEOUT 60)
                endif()
                file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" fex_regionpoll
                    REGEX "^#define FEXCORE_CHECKED_REGION_POLL_V1 ")
                if(fex_regionpoll)
                    add_test(NAME cpu.region_poll COMMAND "${Python3_EXECUTABLE}" -B
                        "${PROJECT_SOURCE_DIR}/tests/cpu/fex_cutmask.py" "$<TARGET_FILE:fex_cutmask_test>" --region-poll)
                    set_tests_properties(cpu.region_poll PROPERTIES TIMEOUT 60 ENVIRONMENT "PS5_FEX_ADMIT=0")
                endif()
                file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" fex_validatedrange
                    REGEX "^#define FEXCORE_CHECKED_VALIDATED_RANGE_V1 ")
                if(fex_validatedrange)
                    ps5_continuous_case(fex_validatedrange)
                endif()
                file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" fex_lazyflags
                    REGEX "^#define FEXCORE_CHECKED_LAZY_FLAGS_V1 ")
                if(fex_lazyflags)
                    ps5_continuous_case(fex_lazyflags)
                endif()
                file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" fex_regionregs
                    REGEX "^#define FEXCORE_CHECKED_REGION_REGS_V1 ")
                if(fex_regionregs)
                    ps5_continuous_case(fex_regionregs)
                endif()
                file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" fex_cheapguards
                    REGEX "^#define FEXCORE_CHECKED_CHEAP_GUARDS_V1 ")
                if(fex_cheapguards)
                    add_test(NAME cpu.cheap_guards COMMAND "${Python3_EXECUTABLE}" -B
                        "${PROJECT_SOURCE_DIR}/tests/cpu/fex_cheapguards.py"
                        "$<TARGET_FILE:fex_cutmask_test>"
                        "$<TARGET_FILE:fex_entryfast_test>")
                    set_tests_properties(cpu.cheap_guards PROPERTIES TIMEOUT 60)
                endif()
                file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" fex_cheapmemory
                    REGEX "^#define FEXCORE_CHECKED_CHEAP_MEMORY_V2 ")
                if(fex_cheapmemory)
                    ps5_continuous_case(fex_cheapmemory)
                endif()
                file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" fex_cheapentry
                    REGEX "^#define FEXCORE_CHECKED_CHEAP_ENTRY_V1 ")
                if(fex_cheapentry)
                    add_test(NAME cpu.cheap_entry COMMAND "${Python3_EXECUTABLE}" -B
                        "${PROJECT_SOURCE_DIR}/tests/cpu/fex_cheapentry.py"
                        "$<TARGET_FILE:fex_cutmask_test>"
                        "$<TARGET_FILE:fex_entryfast_test>"
                        "$<TARGET_FILE:fex_budgetreg_test>")
                    set_tests_properties(cpu.cheap_entry PROPERTIES TIMEOUT 60)
                endif()
                file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" poll_share
                    REGEX "^#define FEXCORE_CHECKED_POLL_SHARE_V1 ")
                if(poll_share)
                    foreach(case IN ITEMS cutmask checked_plan regcut)
                        add_test(NAME cpu.poll_share_${case} COMMAND "${Python3_EXECUTABLE}" -B
                            "${PROJECT_SOURCE_DIR}/tests/cpu/fex_${case}.py" "$<TARGET_FILE:fex_${case}_test>" --poll-share)
                        set_tests_properties(cpu.poll_share_${case} PROPERTIES TIMEOUT 60
                            ENVIRONMENT "PS5_FEX_ADMIT=0;PS5_FEX_RETAIN_FLAGS=1;PS5_FEX_AOT_CACHE=")
                    endforeach()
                endif()
                file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" fast_tlb
                    REGEX "^#define FEXCORE_CHECKED_FAST_TLB_V2 ")
                if(fast_tlb)
                    foreach(case IN ITEMS raminline checked_plan)
                        add_test(NAME cpu.fast_tlb_${case} COMMAND "${Python3_EXECUTABLE}" -B
                            "${PROJECT_SOURCE_DIR}/tests/cpu/fex_${case}.py" "$<TARGET_FILE:fex_${case}_test>" --fast-tlb)
                        set_tests_properties(cpu.fast_tlb_${case} PROPERTIES TIMEOUT 30
                            ENVIRONMENT "PS5_FEX_CONTINUOUS=1;PS5_FEX_MULTIBLOCK=1;PS5_FEX_AOT_CACHE=")
                    endforeach()
                endif()
                add_test(NAME cpu.continuous_fex_coldmem COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/cpu/fex_coldmem.py" "$<TARGET_FILE:fex_alignpath_test>")
                add_test(NAME cpu.continuous_fex_divss COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/cpu/fex_fphelper.py" "$<TARGET_FILE:fex_fphelper_test>" --inline-divss)
                set_tests_properties(cpu.continuous_fex_coldmem cpu.continuous_fex_divss PROPERTIES TIMEOUT 30)
            endif()
            if(admission)
                ps5_continuous_case(fex_admit)
                set_property(TEST cpu.continuous_fex_admit APPEND PROPERTY ENVIRONMENT
                    PS5_FEX_ENTRY_FAST=0 PS5_FEX_FASTCUT=0)
            endif()
            ps5_continuous_case(fex_jumpmem)
            ps5_continuous_case(fex_pendinggpu)
            add_executable(fex_frontend_chain_test tests/cpu/fex_frontend_chain.cpp)
            target_link_libraries(fex_frontend_chain_test PRIVATE ps5_cpu)
            ps5_sign_cpu(fex_frontend_chain_test)
            add_test(NAME cpu.continuous_fex_frontend_chain COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/fex_continuous.py" "$<TARGET_FILE:fex_frontend_chain_test>")
            set_tests_properties(cpu.continuous_fex_frontend_chain PROPERTIES TIMEOUT 30
                ENVIRONMENT "PS5_FEX_CONTINUOUS=1;PS5_FEX_MULTIBLOCK=1;PS5_FEX_AOT_CACHE=")
            add_test(NAME cpu.continuous_fex_vector_memory COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/cpu/fex_vector_memory.py" "$<TARGET_FILE:fex_memory_test>")
            set_tests_properties(cpu.continuous_fex_vector_memory PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77
                ENVIRONMENT "PS5_FEX_CONTINUOUS=1;PS5_FEX_MULTIBLOCK=1;PS5_FEX_AOT_CACHE=")
            foreach(case IN ITEMS fex_memory fex_vectors fex_regions fex_float)
                add_test(NAME cpu.continuous_${case} COMMAND ${case}_test)
                set_tests_properties(cpu.continuous_${case} PROPERTIES TIMEOUT 30
                    ENVIRONMENT "PS5_FEX_CONTINUOUS=1;PS5_FEX_MULTIBLOCK=1;PS5_FEX_AOT_CACHE=")
            endforeach()
        endif()
        foreach(case IN ITEMS fex_memory fex_vectors fex_regions fex_float)
            add_executable(${case}_test tests/cpu/${case}.cpp)
            target_link_libraries(${case}_test PRIVATE ps5_cpu)
            ps5_sign_cpu(${case}_test)
            add_test(NAME cpu.${case} COMMAND ${case}_test)
            set_tests_properties(cpu.${case} PROPERTIES TIMEOUT 30 ENVIRONMENT "PS5_FEX_AOT_CACHE=")
        endforeach()
        target_include_directories(fex_memory_test PRIVATE "${CPU_INCLUDE}")
        if(frontend AND PS5_FEX_CHECKED_IR AND NOT PS5_ARM_NATIVE_HEADER AND NOT PS5_FEX_STATIC_HEADER)
            add_executable(cold_guest_test tests/cpu/cold_guest.cpp)
            target_link_libraries(cold_guest_test PRIVATE ps5_cpu)
            ps5_sign_cpu(cold_guest_test)
            add_test(NAME cpu.cold_guest COMMAND cold_guest_test)
            set_tests_properties(cpu.cold_guest PROPERTIES TIMEOUT 15 SKIP_RETURN_CODE 77 ENVIRONMENT
                "PS5_FEX_AOT_CACHE=;PS5_FEX_CONTINUOUS=1;PS5_FEX_PRIMARY=1;PS5_EXPERIMENT_ARM_COLD=0")
            if(checked_vectors)
                if(NOT PS5_FEX_REPLAY)
                    add_test(NAME cpu.checkpoint_fex COMMAND cpu_checkpoint_test --checked-fex)
                    set_tests_properties(cpu.checkpoint_fex PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77
                        ENVIRONMENT "PS5_FEX_CONTINUOUS=1;PS5_FEX_PRIMARY=1;PS5_FEX_BANKS=1;PS5_FEX_LAZY_STATE=1;PS5_EXPERIMENT_ARM_COLD=0;PS5_FEX_EXPERIMENT_INVERT=0")
                endif()
                add_executable(cold_capability_test tests/cpu/cold_capability.cpp)
                # Resolve the same compiler from a fixture-only object with JIT support vetoed.
                add_executable(cold_unavailable_test tests/cpu/cold_capability.cpp src/cpu/cold_compiler.cpp)
                target_compile_definitions(cold_unavailable_test PRIVATE PS5_TEST_COLD_NO_JIT
                    "$<TARGET_PROPERTY:ps5_cpu,COMPILE_DEFINITIONS>")
                foreach(probe IN ITEMS cold_capability_test cold_unavailable_test)
                    target_include_directories(${probe} PRIVATE src)
                    target_link_libraries(${probe} PRIVATE ps5_cpu)
                    ps5_sign_cpu(${probe})
                endforeach()
                add_dependencies(cold_capability_test cold_unavailable_test)
                add_test(NAME cpu.cold_capability COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/cpu/cold_capability.py"
                    "$<TARGET_FILE:cold_capability_test>" "$<TARGET_FILE:cold_unavailable_test>")
                set_tests_properties(cpu.cold_capability PROPERTIES TIMEOUT 30)
                add_executable(cold_movsxd_test tests/cpu/cold_movsxd.cpp)
                target_include_directories(cold_movsxd_test PRIVATE src)
                target_link_libraries(cold_movsxd_test PRIVATE ps5_cpu)
                ps5_sign_cpu(cold_movsxd_test)
                add_test(NAME cpu.cold_movsxd COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/cpu/cold_movsxd.py" "$<TARGET_FILE:cold_movsxd_test>")
                set_tests_properties(cpu.cold_movsxd PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77)
                add_executable(cold_aligned_test tests/cpu/cold_aligned.cpp)
                target_include_directories(cold_aligned_test PRIVATE src)
                target_link_libraries(cold_aligned_test PRIVATE ps5_cpu)
                ps5_sign_cpu(cold_aligned_test)
                add_test(NAME cpu.cold_aligned COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/cpu/cold_aligned.py" "$<TARGET_FILE:cold_aligned_test>")
                set_tests_properties(cpu.cold_aligned PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77)
                add_executable(cold_forms_test tests/cpu/cold_forms.cpp)
                target_include_directories(cold_forms_test PRIVATE src "${PROJECT_SOURCE_DIR}")
                target_link_libraries(cold_forms_test PRIVATE ps5_cpu)
                ps5_sign_cpu(cold_forms_test)
                add_test(NAME cpu.cold_forms COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/cpu/cold_forms.py" "$<TARGET_FILE:cold_forms_test>")
                set_tests_properties(cpu.cold_forms PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77)
                if(NOT PS5_FEX_REPLAY AND EXISTS "${CPU_INCLUDE}/unicorn/x86-checked-ret.h")
                    set(service_image "${CMAKE_CURRENT_BINARY_DIR}/service_fixture.bin")
                    set(service_include "${CMAKE_CURRENT_BINARY_DIR}/service_fixture.inc")
                    add_custom_command(OUTPUT "${service_include}"
                        COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/cpu/fex_regions_aot.py"
                                --service-fixture "${service_image}" --include "${service_include}"
                        DEPENDS tests/cpu/fex_regions_aot.py VERBATIM)
                    add_custom_target(cold_service_image DEPENDS "${service_include}")
                    add_executable(cold_owner_test tests/cpu/cold_owner.cpp)
                    add_dependencies(cold_owner_test cold_service_image)
                    add_executable(cold_vex_test tests/cpu/cold_vex.cpp)
                    add_dependencies(cold_vex_test cold_service_image)
                    target_include_directories(cold_vex_test PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}" "${CPU_INCLUDE}")
                    target_link_libraries(cold_vex_test PRIVATE ps5_cpu)
                    ps5_sign_cpu(cold_vex_test)
                    ps5_cold_execution_test(cpu.cold_vex cold_vex_test tests/cpu/cold_vex.py)
                    set_tests_properties(cpu.cold_vex PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77)
                    add_executable(cold_threads_test tests/cpu/native_threads.cpp)
                    target_compile_definitions(cold_threads_test PRIVATE PS5_TEST_COLD_THREADS)
                    foreach(case IN ITEMS cold_owner cold_threads)
                        target_include_directories(${case}_test PRIVATE src "${CMAKE_CURRENT_BINARY_DIR}" "${CPU_INCLUDE}")
                        target_link_libraries(${case}_test PRIVATE ps5_cpu)
                        ps5_sign_cpu(${case}_test)
                        ps5_cold_execution_test(cpu.${case} ${case}_test)
                        set_tests_properties(cpu.${case} PROPERTIES TIMEOUT 30 ENVIRONMENT
                            "PS5_FEX_AOT_CACHE=;PS5_FEX_CONTINUOUS=1;PS5_FEX_PRIMARY=1;PS5_EXPERIMENT_ARM_COLD=1")
                    endforeach()
                endif()
                foreach(case IN ITEMS cold_rebuild cold_admission cold_movzx cold_narrow cold_widen cold_byte_logic cold_grants cold_store_imm)
                    add_executable(${case}_test tests/cpu/${case}.cpp)
                    target_include_directories(${case}_test PRIVATE src)
                    target_link_libraries(${case}_test PRIVATE ps5_cpu)
                    ps5_sign_cpu(${case}_test)
                    ps5_cold_execution_test(cpu.${case} ${case}_test tests/cpu/${case}.py)
                    set_tests_properties(cpu.${case} PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
                endforeach()
                foreach(case IN ITEMS cold_load_tail cold_stack cold_sub32 cold_compare cold_shift cold_imul cold_neg cold_insertps cold_condition)
                    add_executable(${case}_test tests/cpu/${case}.cpp)
                    target_include_directories(${case}_test PRIVATE src)
                    target_link_libraries(${case}_test PRIVATE ps5_cpu)
                    ps5_sign_cpu(${case}_test)
                    ps5_cold_execution_test(cpu.${case} ${case}_test)
                    set_tests_properties(cpu.${case} PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77 ENVIRONMENT
                        "PS5_FEX_AOT_CACHE=;PS5_FEX_CONTINUOUS=1;PS5_FEX_PRIMARY=1;PS5_FEX_PREFIX_POLLS=1;PS5_EXPERIMENT_ARM_COLD=1")
                endforeach()
                # Reuse the signed full-engine Unicorn differential, including
                # protected memory declines and observing flags after INT3.
                add_dependencies(cold_shift_test fex_shift_test)
                add_dependencies(cold_insertps_test fex_insert_test)
                add_test(NAME cpu.cold_shift_oracle COMMAND fex_shift_test)
                add_test(NAME cpu.cold_insertps_oracle COMMAND fex_insert_test)
                set_tests_properties(cpu.cold_shift_oracle cpu.cold_insertps_oracle PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77 ENVIRONMENT
                    "PS5_FEX_AOT_CACHE=;PS5_FEX_CONTINUOUS=1;PS5_FEX_PRIMARY=1;PS5_FEX_PREFIX_POLLS=1;PS5_EXPERIMENT_ARM_COLD=1")
                add_dependencies(cold_condition_test fex_cmov_test fex_setcc_test fex_cmovram_test)
                foreach(case IN ITEMS cmov setcc cmovram)
                    add_test(NAME cpu.cold_${case}_oracle COMMAND fex_${case}_test)
                    set_tests_properties(cpu.cold_${case}_oracle PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77 ENVIRONMENT
                        "PS5_FEX_AOT_CACHE=;PS5_FEX_CONTINUOUS=1;PS5_FEX_PRIMARY=1;PS5_FEX_PREFIX_POLLS=1;PS5_EXPERIMENT_ARM_COLD=1")
                endforeach()
                if(NOT PS5_FEX_REPLAY)
                    ps5_cold_execution_test(cpu.cold_first_touch cold_guest_test tests/cpu/cold_guest.py
                        "$<TARGET_FILE:fex_frontend_chain_test>")
                    set_tests_properties(cpu.cold_first_touch PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77)
                endif()
            endif()
        endif()
    endif()
endif()

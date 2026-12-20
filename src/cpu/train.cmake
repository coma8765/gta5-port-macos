# Generate a local profile from synthetic guest instructions only. Keep
# explicit profile builds independent so they can be compared and retrained.
option(PS5_CPU_AUTO_PGO "Train the checked ARM64 Release adapter at build time" ON)
if(NOT PS5_CPU_AUTO_PGO OR NOT PS5_BUILT_CHECKED_CPU OR PS5_CPU_PROFILE_GENERATE
   OR PS5_CPU_PROFILE_USE OR CMAKE_CROSSCOMPILING OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
    return()
endif()

add_library(cpu_training_adapter STATIC src/cpu/unicorn.cpp src/cpu/rosetta.cpp)
target_include_directories(cpu_training_adapter PUBLIC include PRIVATE "${CPU_INCLUDE}")
target_compile_options(cpu_training_adapter PRIVATE -fprofile-instr-generate)
target_link_options(cpu_training_adapter INTERFACE -fprofile-instr-generate)
target_link_libraries(cpu_training_adapter PRIVATE "${CPU_LIBRARY}")
set(cpu_training_inputs)
foreach(control IN ITEMS native_blocks vector_blend bmi shifts)
    set(target cpu_train_${control})
    add_executable(${target} tests/cpu/${control}.cpp)
    target_link_libraries(${target} PRIVATE cpu_training_adapter)
    ps5_sign_cpu(${target})
    set(args)
    if(control STREQUAL "native_blocks")
        set(args --benchmark)
    endif()
    set(raw "${CMAKE_CURRENT_BINARY_DIR}/${target}.profraw")
    add_custom_command(OUTPUT "${raw}"
        COMMAND "${CMAKE_COMMAND}" -E env "LLVM_PROFILE_FILE=${raw}"
            "$<TARGET_FILE:${target}>" ${args}
        DEPENDS ${target} VERBATIM)
    list(APPEND cpu_training_inputs "${raw}")
endforeach()
set(profile "${CMAKE_CURRENT_BINARY_DIR}/cpu-local.profdata")
add_custom_command(OUTPUT "${profile}"
    COMMAND xcrun llvm-profdata merge -j 2 -o "${profile}" ${cpu_training_inputs}
    DEPENDS ${cpu_training_inputs} VERBATIM)
add_custom_target(cpu_local_profile DEPENDS "${profile}")
add_dependencies(ps5_cpu cpu_local_profile)
target_compile_options(ps5_cpu PRIVATE "-fprofile-instr-use=${profile}" -Werror=profile-instr-out-of-date)
# OBJECT_DEPENDS is shared by all targets compiling the same source. Use a
# generated header on this target only so profile updates trigger recompilation.
set(stamp "${CMAKE_CURRENT_BINARY_DIR}/cpu-profile-stamp.h")
add_custom_command(OUTPUT "${stamp}" COMMAND "${CMAKE_COMMAND}" -E touch "${stamp}"
    DEPENDS "${profile}" VERBATIM)
target_sources(ps5_cpu PRIVATE "${stamp}")
target_compile_options(ps5_cpu PRIVATE -include "${stamp}")

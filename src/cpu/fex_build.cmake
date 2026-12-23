# Included only after the CPU prerequisites are available. FEX's pinned
# build script requires a native Apple Silicon shell and a single arm64 target.
set(fex_supported OFF)
set(fex_default OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Darwin" AND CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL "arm64"
   AND CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64" AND NOT CMAKE_CROSSCOMPILING
   AND (NOT CMAKE_OSX_ARCHITECTURES OR CMAKE_OSX_ARCHITECTURES STREQUAL "arm64"))
    set(fex_supported ON)
endif()
# Keep dedicated SSH qualification builds on their explicit benchmark configuration.
if(fex_supported AND NOT PS5_SSH_BENCH AND (CMAKE_BUILD_TYPE MATCHES "^[Rr][Ee][Ll][Ee][Aa][Ss][Ee]$" OR
                      "Release" IN_LIST CMAKE_CONFIGURATION_TYPES))
    set(fex_default ON)
endif()
option(PS5_FEXCORE "Build the Apple Silicon FEXCore adapter" ${fex_default})
include(CMakeDependentOption)
cmake_dependent_option(PS5_FEX_CHECKED_IR "Lower dependent MOVs via the patched FEX TLB"
    ON "PS5_FEXCORE" OFF)
if(NOT PS5_FEXCORE)
    return()
endif()

if(NOT fex_supported)
    message(FATAL_ERROR "FEXCore requires native macOS arm64. Set -DPS5_FEXCORE=OFF for other targets")
endif()

option(PS5_FEX_BUILD_BLOCK_PROFILE "Build diagnostic ARM64 block map and frame signposts" OFF)

function(ps5_fex_complete root result)
    set(${result} OFF PARENT_SCOPE)
    foreach(path IN ITEMS lib/libFEXCore.a include/FEXCore/HLE/SyscallHandler.h
            include/fmt/format.h include/ankerl/unordered_dense.h
            generated/FEXCore/Config/ConfigOptions.inl generated/FEXCore/IR/IRDefines.inc)
        if(NOT EXISTS "${root}/${path}")
            return()
        endif()
    endforeach()
    set(${result} ON PARENT_SCOPE)
endfunction()

# Test discovery inspects the installed headers during configure. Keep a
# successful prefix per toolchain and recipe, independent of user prefixes.
function(ps5_prepare_fex)
    set(recipe "${PROJECT_SOURCE_DIR}/experiments/fex")
    file(GLOB patches CONFIGURE_DEPENDS "${recipe}/*.patch")
    set(inputs "${recipe}/build.sh" ${patches})
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${inputs})
    set(key "${CMAKE_CXX_COMPILER}:${CMAKE_CXX_COMPILER_VERSION}:${CMAKE_OSX_SYSROOT}")
    foreach(input IN LISTS inputs)
        file(SHA256 "${input}" digest)
        string(APPEND key ":${digest}")
    endforeach()
    foreach(feature IN ITEMS CODE_MAP HOT_REGIONS VECTOR_BOUNDS ENTRYPAIR30 FAST_TLB POLL_SHARE
                             BLOCK_BUDGET REGION_POLL VALIDATED_RANGE LAZY_FLAGS REGION_REGS
                             CHEAP_GUARDS CHEAP_MEMORY CHEAP_ENTRY)
        if("$ENV{PS5_FEX_BUILD_${feature}}" STREQUAL "1")
            string(APPEND key ":${feature}")
        endif()
    endforeach()
    set(block_profile 0)
    if(PS5_FEX_BUILD_BLOCK_PROFILE)
        string(APPEND key ":BLOCK_PROFILE")
        set(block_profile 1)
    endif()
    string(SHA256 key "${key}")
    set(dir "${CMAKE_BINARY_DIR}/deps/fex-${key}")
    set(prefix "")
    if(EXISTS "${dir}/prefix")
        file(STRINGS "${dir}/prefix" prefix LIMIT_COUNT 1)
    endif()
    ps5_fex_complete("${prefix}" complete)
    if(NOT prefix OR NOT complete)
        # A failed fetch may leave an incomplete Git checkout. Never reuse it.
        string(RANDOM LENGTH 12 suffix)
        set(prefix "${dir}/${suffix}")
        message(STATUS "Fetching and building pinned FEXCore (offline: set FEX_ROOT, legacy: -DPS5_FEXCORE=OFF)")
        # build.sh packages static archives from single-configuration paths.
        execute_process(COMMAND "${CMAKE_COMMAND}" -E env "CMAKE_GENERATOR=Unix Makefiles"
            "PS5_FEX_BUILD_BLOCK_PROFILE=${block_profile}" bash "${recipe}/build.sh" "${prefix}" COMMAND_ERROR_IS_FATAL ANY)
        file(WRITE "${dir}/prefix" "${prefix}\n")
    endif()
    set(FEX_ROOT "${prefix}" PARENT_SCOPE)
endfunction()

set(FEX_ROOT "" CACHE PATH "Prepared prefix from experiments/fex/build.sh (empty builds pinned FEXCore)")
if(FEX_ROOT)
    get_filename_component(FEX_ROOT "${FEX_ROOT}" ABSOLUTE)
else()
    ps5_prepare_fex()
endif()
ps5_fex_complete("${FEX_ROOT}" fex_complete)
if(NOT fex_complete)
    message(FATAL_ERROR "Incomplete FEX_ROOT. Supply a prefix from experiments/fex/build.sh or clear FEX_ROOT")
endif()
if("$ENV{PS5_FEX_HOST_RAM}" STREQUAL "1")
    file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" host_ram_capability
        REGEX "^#define FEXCORE_CHECKED_HOST_RAM_V1 1$")
    if(NOT host_ram_capability)
        message(FATAL_ERROR "PS5_FEX_HOST_RAM requires a fresh FEX prefix. Rebuild or clear FEX_ROOT")
    endif()
endif()
file(STRINGS "${FEX_ROOT}/include/FEXCore/HLE/SyscallHandler.h" fex_vex
    REGEX "^#define FEXCORE_CHECKED_VEX_(V1|DOUBLE_V1) 1")
if("#define FEXCORE_CHECKED_VEX_V1 1" IN_LIST fex_vex AND
   NOT "#define FEXCORE_CHECKED_VEX_DOUBLE_V1 1" IN_LIST fex_vex)
    message(FATAL_ERROR "Stale FEX_ROOT lacks VEX_DOUBLE_V1. Rebuild in a fresh prefix or clear FEX_ROOT")
endif()
if(PS5_FEX_BUILD_BLOCK_PROFILE AND NOT EXISTS "${FEX_ROOT}/fex-block-v2")
    message(FATAL_ERROR "Diagnostic block profile requires a dedicated PS5_FEX_BUILD_BLOCK_PROFILE=1 prefix")
elseif(NOT PS5_FEX_BUILD_BLOCK_PROFILE AND EXISTS "${FEX_ROOT}/fex-block-v2")
    message(FATAL_ERROR "A profiling prefix cannot be used in a normal build")
endif()
message(STATUS "Selected FEXCore library: ${FEX_ROOT}/lib/libFEXCore.a")

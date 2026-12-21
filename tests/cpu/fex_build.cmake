cmake_minimum_required(VERSION 3.22)

# Exercise selection with the build's existing prefix. Never bootstrap in CTest.
if(NOT FEX_ROOT OR NOT IS_ABSOLUTE "${FEX_ROOT}")
    message(FATAL_ERROR "Expected an absolute FEX_ROOT from the configured build")
endif()
set(prefix "${FEX_ROOT}")
set(CMAKE_SYSTEM_NAME Darwin)
set(CMAKE_HOST_SYSTEM_PROCESSOR arm64)
set(CMAKE_SYSTEM_PROCESSOR arm64)
set(CMAKE_CROSSCOMPILING OFF)

function(check_selection config arch core checked)
    set(CMAKE_BUILD_TYPE "${config}")
    set(CMAKE_OSX_ARCHITECTURES "${arch}")
    include("${CMAKE_CURRENT_LIST_DIR}/../../src/cpu/fex_build.cmake")
    if(NOT "${PS5_FEXCORE}" STREQUAL "${core}" OR NOT "${PS5_FEX_CHECKED_IR}" STREQUAL "${checked}"
       OR NOT "${FEX_ROOT}" STREQUAL "${prefix}")
        message(FATAL_ERROR "${config} [${arch}] expected ${core}/${checked} with supplied prefix, got ${PS5_FEXCORE}/${PS5_FEX_CHECKED_IR} at ${FEX_ROOT}")
    endif()
endfunction()

function(check_defaults config arch core)
    unset(PS5_FEXCORE CACHE)
    unset(PS5_FEX_CHECKED_IR CACHE)
    check_selection("${config}" "${arch}" ${core} ${core})
endfunction()

set(PS5_SSH_BENCH ON)
check_defaults(Release arm64 OFF)
set(PS5_SSH_BENCH OFF)
check_defaults(Debug arm64 OFF)
check_defaults(Release x86_64 OFF)
check_defaults(Release "arm64;x86_64" OFF)
check_defaults(Release "" ON)
check_defaults(Release arm64 ON)

# Reconfigure with the previous checked-IR preference still cached.
set(PS5_FEXCORE OFF CACHE BOOL "" FORCE)
check_selection(Release arm64 OFF OFF)
set(PS5_FEXCORE ON CACHE BOOL "" FORCE)
check_selection(Debug arm64 ON ON)
set(PS5_FEX_CHECKED_IR OFF CACHE BOOL "" FORCE)
check_selection(Release arm64 ON OFF)

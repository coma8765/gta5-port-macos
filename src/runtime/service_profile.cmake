option(PS5_ARM_SERVICE_PROFILE "Extend manual CPU profiling to service dispatch and handlers" OFF)
if(NOT PS5_ARM_SERVICE_PROFILE)
    return()
endif()

if(NOT TARGET ps5_cpu OR NOT PS5_FEXCORE OR PS5_ARM_NATIVE_FIXTURE OR
   NOT PS5_ARM_NATIVE_HEADER OR NOT EXISTS "${PS5_ARM_NATIVE_HEADER}" OR IS_DIRECTORY "${PS5_ARM_NATIVE_HEADER}")
    message(FATAL_ERROR "PS5_ARM_SERVICE_PROFILE requires the FEX CPU and a private ARM header")
endif()
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(Apple)?Clang$")
    message(FATAL_ERROR "PS5_ARM_SERVICE_PROFILE requires Clang")
endif()
if(PS5_CPU_AUTO_PGO OR (PS5_CPU_PROFILE_GENERATE AND PS5_CPU_PROFILE_USE) OR
   (NOT PS5_CPU_PROFILE_GENERATE AND NOT PS5_CPU_PROFILE_USE))
    message(FATAL_ERROR "PS5_ARM_SERVICE_PROFILE requires exactly one manual CPU profile mode and PS5_CPU_AUTO_PGO=OFF")
endif()

# ps5_cpu already exports the instrumentation linker option. Keep the frame
# reset/dump code in bounded.cpp outside the profiled translation units.
set(arm_service_sources src/runtime/dt_init.cpp src/runtime/session.cpp)
if(PS5_CPU_PROFILE_GENERATE)
    set_property(SOURCE ${arm_service_sources} APPEND PROPERTY COMPILE_OPTIONS -fprofile-instr-generate)
else()
    if(NOT EXISTS "${PS5_CPU_PROFILE_USE}" OR IS_DIRECTORY "${PS5_CPU_PROFILE_USE}")
        message(FATAL_ERROR "PS5_ARM_SERVICE_PROFILE requires a merged CPU profile")
    endif()
    set_property(SOURCE ${arm_service_sources} APPEND PROPERTY COMPILE_OPTIONS
        "-fprofile-instr-use=${PS5_CPU_PROFILE_USE}" -Werror=profile-instr-out-of-date -Werror=profile-instr-unprofiled)
    set_property(SOURCE ${arm_service_sources} APPEND PROPERTY OBJECT_DEPENDS "${PS5_CPU_PROFILE_USE}")
endif()
unset(arm_service_sources)

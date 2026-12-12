if(BUILD_TESTING)
  add_test(NAME cpu_compare COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/cpu/test_compare.py")
endif()

if(NOT APPLE OR NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "arm64")
  message(STATUS "CPU experiments require macOS on Apple silicon")
  return()
endif()
find_program(CPU_OBJCOPY llvm-objcopy HINTS
  "$ENV{HOME}/Library/Android/sdk/ndk/23.1.7779620/toolchains/llvm/prebuilt/darwin-x86_64/bin")
if(NOT CPU_OBJCOPY)
  message(STATUS "CPU experiments skipped (set CPU_OBJCOPY to llvm-objcopy)")
  return()
endif()

# Embed the same fixed, relocation-free text in both workers.
add_custom_command(OUTPUT tick.inc
  COMMAND "${CMAKE_CXX_COMPILER}" -target x86_64-none-elf -c "${CMAKE_CURRENT_SOURCE_DIR}/tick.S" -o tick.o
  COMMAND "${CPU_OBJCOPY}" -O binary -j .text tick.o tick.bin
  COMMAND /usr/bin/xxd -i tick.bin tick.inc
  DEPENDS tick.S VERBATIM)
add_custom_target(cpu_text DEPENDS tick.inc)

function(cpu_worker target arch)
  add_executable(${target} probe.cpp)
  add_dependencies(${target} cpu_text)
  target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
  set_target_properties(${target} PROPERTIES OSX_ARCHITECTURES ${arch})
  add_custom_command(TARGET ${target} POST_BUILD
    COMMAND codesign --force --sign - --options runtime --entitlements
      "${CMAKE_CURRENT_SOURCE_DIR}/entitlements.plist" "$<TARGET_FILE:${target}>" VERBATIM)
  if(BUILD_TESTING)
    add_test(NAME ${target}_smoke COMMAND "${Python3_EXECUTABLE}"
      "${CMAKE_CURRENT_SOURCE_DIR}/../../tests/cpu/test.py" "$<TARGET_FILE:${target}>")
    set_tests_properties(${target}_smoke PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
  endif()
endfunction()

enable_language(ASM)
cpu_worker(ps5_rosetta x86_64)
target_sources(ps5_rosetta PRIVATE tick.S)
set(UNICORN_ROOT "" CACHE PATH "Unicorn installation containing include/ and lib/")
find_path(CPU_INCLUDE unicorn/unicorn.h HINTS "${UNICORN_ROOT}/include")
find_file(CPU_LIBRARY libunicorn.a HINTS "${UNICORN_ROOT}/lib" /opt/homebrew/lib)
if(CPU_INCLUDE AND CPU_LIBRARY)
  cpu_worker(ps5_unicorn arm64)
  target_include_directories(ps5_unicorn PRIVATE "${CPU_INCLUDE}")
  target_link_libraries(ps5_unicorn PRIVATE "${CPU_LIBRARY}")
else()
  message(STATUS "Unicorn experiment skipped (set UNICORN_ROOT to the library prefix)")
endif()

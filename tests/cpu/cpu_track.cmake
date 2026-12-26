if(BUILD_TESTING AND TARGET ps5_cpu AND PS5_FEXCORE AND PS5_FEX_CHECKED_IR AND frontend)
    add_custom_command(OUTPUT "${CMAKE_BINARY_DIR}/startup_isa.inc"
        COMMAND "${CMAKE_CXX_COMPILER}" -target x86_64-none-elf -c
            "${PROJECT_SOURCE_DIR}/tests/cpu/startup_isa.S" -o startup_isa.o
        COMMAND "${CPU_OBJCOPY}" -O binary -j .text startup_isa.o startup_isa.bin
        COMMAND /usr/bin/xxd -i startup_isa.bin startup_isa.inc
        DEPENDS tests/cpu/startup_isa.S VERBATIM)
    add_executable(startup_isa_test tests/cpu/startup_isa.cpp "${CMAKE_BINARY_DIR}/startup_isa.inc")
    target_include_directories(startup_isa_test PRIVATE "${CMAKE_BINARY_DIR}")
    target_link_libraries(startup_isa_test PRIVATE ps5_cpu)
    ps5_sign_cpu(startup_isa_test)
    foreach(group IN ITEMS vectors atomics)
        add_test(NAME cpu.startup_${group} COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/cpu/startup_isa.py" "$<TARGET_FILE:startup_isa_test>" "${group}")
        set_tests_properties(cpu.startup_${group} PROPERTIES TIMEOUT 60)
    endforeach()
endif()

if(BUILD_TESTING AND TARGET ps5_cpu AND PS5_FEXCORE)
    add_executable(fex_unmap_test tests/cpu/fex_unmap.cpp)
    target_link_libraries(fex_unmap_test PRIVATE ps5_cpu)
    ps5_sign_cpu(fex_unmap_test)
    add_test(NAME cpu.fex_unmap COMMAND fex_unmap_test)
    set_tests_properties(cpu.fex_unmap PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 45
        ENVIRONMENT "PS5_FEX_AOT_CACHE=")
    if(frontend AND PS5_FEX_CHECKED_IR)
        add_test(NAME cpu.continuous_fex_unmap COMMAND fex_unmap_test)
        set_tests_properties(cpu.continuous_fex_unmap PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 45
            ENVIRONMENT "PS5_FEX_CONTINUOUS=1;PS5_FEX_PRIMARY=1;PS5_FEX_JUMPMEM=1;PS5_FEX_AOT_CACHE=")
    endif()
endif()

if(TARGET scoped_workers_test)
    add_executable(scoped_recycle_test tests/runtime/scoped_recycle.cpp)
    target_include_directories(scoped_recycle_test PRIVATE experiments/live)
    target_link_libraries(scoped_recycle_test PRIVATE ps5_runtime)
    ps5_sign_cpu(scoped_recycle_test)
    add_test(NAME runtime.scoped_recycle_unicorn COMMAND scoped_recycle_test unicorn)
    set_tests_properties(runtime.scoped_recycle_unicorn PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 90)
    if(PS5_FEXCORE AND frontend)
        add_test(NAME runtime.scoped_recycle_fex COMMAND scoped_recycle_test fex)
        set_tests_properties(runtime.scoped_recycle_fex PROPERTIES TIMEOUT 90
            ENVIRONMENT "PS5_FEX_PRIMARY=1;PS5_FEX_CONTINUOUS=1")
    endif()
endif()

if(TARGET scoped_validation_fixture AND TARGET ps5_live)
    add_test(NAME runtime.scoped_recycle_live COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/runtime/scoped_recycle_live.py"
        "$<TARGET_FILE:ps5_live>" "$<TARGET_FILE:scoped_validation_fixture>"
        "$<IF:$<BOOL:${PS5_ARM_STATIC_LAUNCH}>,native,$<$<AND:$<BOOL:${PS5_FEXCORE}>,$<BOOL:${frontend}>>:fex>>")
    set_tests_properties(runtime.scoped_recycle_live PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE TIMEOUT 720)
endif()

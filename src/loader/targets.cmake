target_sources(ps5_loader PRIVATE src/loader/mapping.cpp src/loader/linker.cpp src/loader/native.cpp
                                 src/loader/bundled.cpp src/loader/initializers.cpp)
if(BUILD_TESTING)
    add_executable(loader_plan_test tests/loader/plan.cpp)
    target_link_libraries(loader_plan_test PRIVATE ps5_loader)
    add_dependencies(loader_plan_test fixtures)
    add_test(NAME loader_plan COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/loader/plan.py" "$<TARGET_FILE:loader_plan_test>"
        "${FIXTURE_DIR}" "${FIXTURE_LLVM}")
endif()

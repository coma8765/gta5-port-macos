target_sources(ps5_content PRIVATE src/content/exfat.cpp src/content/metadata.cpp)
if(BUILD_TESTING)
    add_executable(content_split_test tests/content/split.cpp)
    target_link_libraries(content_split_test PRIVATE ps5_content)
    add_test(NAME content.split COMMAND content_split_test)

    add_executable(content_overlay_test tests/content/overlay.cpp)
    target_link_libraries(content_overlay_test PRIVATE ps5_content)
    add_test(NAME content.overlay COMMAND content_overlay_test)

    add_executable(snapshot_test tests/content/snapshot.cpp)
    target_link_libraries(snapshot_test PRIVATE ps5_content)
    add_test(NAME content.snapshot COMMAND snapshot_test)

    add_executable(content_parity tests/content/parity.cpp)
    target_link_libraries(content_parity PRIVATE ps5_content)
    add_dependencies(content_parity fixtures)
    add_test(NAME content_parity COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/content/parity.py" "$<TARGET_FILE:content_parity>" "${FIXTURE_DIR}")
    if(PS5_PRIVATE_IMAGE)
        add_test(NAME content_private COMMAND content_parity "${PS5_PRIVATE_IMAGE}")
        set_tests_properties(content_private PROPERTIES LABELS private TIMEOUT 15 SKIP_RETURN_CODE 77)
    endif()
endif()

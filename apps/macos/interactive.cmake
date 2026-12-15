target_sources(ps5_ui PRIVATE Interactive.mm)
target_link_libraries(ps5_ui PRIVATE ui_scene ui_tone ui_hud)

if(BUILD_TESTING)
    set(interactive_test "${PROJECT_SOURCE_DIR}/tests/macos/interactive.py")
    add_test(NAME macos.interactive.arguments COMMAND "${Python3_EXECUTABLE}"
        "${interactive_test}" "$<TARGET_FILE:ps5_ui>" --arguments)
    # Runs in an active desktop session. Keep visible probes out of CTest.
    add_custom_target(generated_interactive_probe
        COMMAND "${Python3_EXECUTABLE}" "${interactive_test}" "$<TARGET_FILE:ps5_ui>"
        DEPENDS ps5_ui VERBATIM)
endif()

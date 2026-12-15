target_sources(ps5_ui PRIVATE Interactive.mm)
target_link_libraries(ps5_ui PRIVATE ui_scene ui_tone ui_hud)

if(BUILD_TESTING)
    set(interactive_test "${PROJECT_SOURCE_DIR}/tests/macos/interactive.py")
    add_test(NAME macos.interactive.arguments COMMAND "${Python3_EXECUTABLE}"
        "${interactive_test}" "$<TARGET_FILE:ps5_ui>" --arguments)
    add_test(NAME macos.interactive.reports COMMAND "${Python3_EXECUTABLE}"
        -B "${PROJECT_SOURCE_DIR}/tests/macos/interactive_reports.py")
    # Runs in an active desktop session. Keep visible probes out of CTest.
    add_custom_target(generated_interactive_probe
        COMMAND "${Python3_EXECUTABLE}" "${interactive_test}" "$<TARGET_FILE:ps5_ui>"
        DEPENDS ps5_ui VERBATIM)
    # Keep all desktop launches serial even when the build is parallel.
    add_custom_target(generated_interactive_desktop
        COMMAND "${Python3_EXECUTABLE}" -B "${interactive_test}" "$<TARGET_FILE:ps5_ui>" --desktop
        COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/macos/interactive_stress.py"
            "$<TARGET_FILE:ps5_ui>"
        DEPENDS ps5_ui USES_TERMINAL VERBATIM)
endif()

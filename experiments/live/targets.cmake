option(PS5_ARM_PC_SAMPLE "Enable unscored host PC sampling in ps5_live (native macOS arm64 only)" OFF)
option(PS5_ARM_OUTER_CLOCK "Measure unscored native live dispatch and service intervals" OFF)
if(PS5_ARM_OUTER_CLOCK AND (NOT fex_supported OR NOT TARGET ps5_cpu OR NOT BUILD_TESTING
                           OR NOT PS5_FEXCORE OR (NOT PS5_ARM_NATIVE_HEADER AND NOT PS5_FEX_CHECKED_IR)))
    message(FATAL_ERROR "PS5_ARM_OUTER_CLOCK requires a native macOS arm64 ps5_live build with a native program or checked IR")
endif()
if(PS5_ARM_PC_SAMPLE AND (NOT fex_supported OR NOT TARGET ps5_cpu OR NOT BUILD_TESTING))
    message(FATAL_ERROR "PS5_ARM_PC_SAMPLE requires a native macOS arm64 ps5_live build")
endif()

if(BUILD_TESTING)
    find_package(Threads REQUIRED)
    add_executable(live_shader_queue_test tests/live/shader_queue.cpp)
    target_link_libraries(live_shader_queue_test PRIVATE Threads::Threads)
    add_test(NAME live.shader.queue COMMAND live_shader_queue_test)
    set_tests_properties(live.shader.queue PROPERTIES TIMEOUT 15)
    add_executable(live_shader_session_test tests/live/shader_session.cpp)
    target_link_libraries(live_shader_session_test PRIVATE ps5_gpu Threads::Threads)
    add_test(NAME live.shader.session COMMAND live_shader_session_test)
    set_tests_properties(live.shader.session PROPERTIES TIMEOUT 20)
endif()

if(APPLE AND BUILD_TESTING)
    add_executable(scoped_validation_fixture tests/runtime/scoped_validation_fixture.cpp)

    set(PS5_WINDOW_SHADER_TOOLS "${CMAKE_BINARY_DIR}/shader-tools" CACHE PATH
        "Trusted installation of first_draw, translate_stage, SPIR-V and Metal tools")
    set(PS5_WINDOW_SHADER_WORKER "${PROJECT_SOURCE_DIR}/tools/anyps5/live_export_worker.py" CACHE FILEPATH
        "Trusted window compiler worker with its Python modules alongside it")
    add_library(window_shader_tools INTERFACE)
    target_compile_definitions(window_shader_tools INTERFACE
        LIVE_PYTHON="${Python3_EXECUTABLE}"
        LIVE_SHADER_WORKER="${PS5_WINDOW_SHADER_WORKER}"
        LIVE_SHADER_ROOT="${PS5_WINDOW_SHADER_TOOLS}")
    # Keep the worker and the modules that define its cache identity together.
    # Native compiler binaries are supplied separately by the host.
    install(FILES
        tools/anyps5/live_export_worker.py tools/anyps5/export_shader_projection.py
        tools/anyps5/frame_manifest.py tools/anyps5/prove_dynamic_storage.py
        tools/anyps5/metal_pack.py tools/anyps5/metal_pack_verify.py tools/anyps5/stage_compiler.py
        tools/anyps5/metal_artifact_cache.py tools/anyps5/barycentric.py
        tools/anyps5/metal_regions.py tools/anyps5/metal_ranges.py
        DESTINATION shader-tools/anyps5 COMPONENT window-shader-worker EXCLUDE_FROM_ALL)

    add_executable(window_shader_config_test tests/live/window_shader_config.cpp)
    target_include_directories(window_shader_config_test PRIVATE experiments/live)
    target_link_libraries(window_shader_config_test PRIVATE window_shader_tools)
    add_test(NAME live.window.shader_config COMMAND window_shader_config_test)

    add_library(live_indexed_compiler STATIC experiments/live/scoped_indexed_compiler.cpp)
    target_link_libraries(live_indexed_compiler PUBLIC ps5_gpu)
    add_executable(indexed_compiler_test tests/live/indexed_compiler.cpp)
    target_link_libraries(indexed_compiler_test PRIVATE live_indexed_compiler gpu_compiled_artifact)
    add_test(NAME live.indexed.compiler COMMAND indexed_compiler_test
        "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/live/indexed_compiler_fixture.py")
    set_tests_properties(live.indexed.compiler PROPERTIES TIMEOUT 30)
endif()

if(APPLE AND TARGET ps5_cpu AND BUILD_TESTING)
    add_executable(queue_completion_test tests/runtime/queue_completion.cpp)
    target_include_directories(queue_completion_test PRIVATE experiments/live)
    add_test(NAME runtime.queue_completion COMMAND queue_completion_test)

    foreach(batch RANGE 1 18)
        add_executable(batch${batch}_test tests/services/batch${batch}.cpp)
        target_include_directories(batch${batch}_test PRIVATE experiments/live)
        target_link_libraries(batch${batch}_test PRIVATE ps5_runtime)
        add_test(NAME services.batch${batch} COMMAND batch${batch}_test)
        if(batch GREATER 6)
            ps5_sign_cpu(batch${batch}_test)
            set_tests_properties(services.batch${batch} PROPERTIES SKIP_RETURN_CODE 77)
        endif()
    endforeach()
    foreach(service IN ITEMS native_libc native_web pad user_service memory sysmodule ngs2 heap threads strings dialogs mount format save_stat uds registration protection agc agc_sizes extra_driver extra_libc extra_save extra_intent gs_queries direct_memory label driver_state video_attribute video_buffers compare shader counter system_status thread_pad)
        add_executable(${service}_test tests/services/${service}.cpp)
        target_link_libraries(${service}_test PRIVATE ps5_runtime)
        add_test(NAME services.${service} COMMAND ${service}_test)
    endforeach()
    add_executable(native_objects_test tests/services/native_objects.cpp)
    target_link_libraries(native_objects_test PRIVATE ps5_runtime)
    ps5_sign_cpu(native_objects_test)
    add_test(NAME services.native_objects COMMAND native_objects_test)
    set_tests_properties(services.native_objects PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME services.agc_measurements COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/agc_defaults.py")
    add_executable(defaults_test tests/services/defaults.cpp)
    target_link_libraries(defaults_test PRIVATE ps5_runtime)
    ps5_sign_cpu(defaults_test)
    add_test(NAME services.defaults COMMAND defaults_test)
    set_tests_properties(services.defaults PROPERTIES SKIP_RETURN_CODE 77)
    add_executable(protect_test tests/cpu/protect.cpp)
    target_link_libraries(protect_test PRIVATE ps5_cpu)
    if(PS5_CPU_RO_TLB AND PS5_BUILT_CHECKED_CPU)
        target_compile_definitions(protect_test PRIVATE PS5_TEST_RO_TLB)
        target_include_directories(protect_test PRIVATE "${CPU_INCLUDE}")
    endif()
    ps5_sign_cpu(protect_test)
    add_test(NAME cpu.protect COMMAND protect_test)
    set_tests_properties(cpu.protect PROPERTIES SKIP_RETURN_CODE 77)
    add_executable(shared_buffer_test tests/live/shared_buffer.mm src/cpu/fex_memory.cpp)
    target_include_directories(shared_buffer_test PRIVATE experiments/live src include)
    target_compile_options(shared_buffer_test PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
    target_link_libraries(shared_buffer_test PRIVATE "-framework Metal" "-framework Foundation")
    add_test(NAME live.shared_buffer COMMAND shared_buffer_test)
    set_tests_properties(live.shared_buffer PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)

    add_executable(cross_frame_test tests/cpu/cross_frame.mm)
    target_link_libraries(cross_frame_test PRIVATE ps5_cpu "-framework Metal" "-framework Foundation")
    target_compile_options(cross_frame_test PRIVATE -fobjc-arc)
    ps5_sign_cpu(cross_frame_test)
    add_test(NAME cpu.cross_frame COMMAND cross_frame_test)
    set_tests_properties(cpu.cross_frame PROPERTIES TIMEOUT 15 SKIP_RETURN_CODE 77)
    add_executable(native_boundary_test tests/runtime/native_boundary.cpp)
    target_link_libraries(native_boundary_test PRIVATE ps5_runtime)
    ps5_sign_cpu(native_boundary_test)
    add_test(NAME runtime.native_boundary COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/cpu/native.py" "$<TARGET_FILE:native_boundary_test>" "${FIXTURE_LLVM}" --libc)
    set_tests_properties(runtime.native_boundary PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)

    add_executable(progression_batch_test tests/runtime/progression_batch.cpp)
    target_include_directories(progression_batch_test PRIVATE experiments/live)
    target_link_libraries(progression_batch_test PRIVATE ps5_runtime)
    ps5_sign_cpu(progression_batch_test)
    add_test(NAME runtime.paired_imports COMMAND progression_batch_test paired)
    foreach(batch RANGE 0 12)
        add_test(NAME runtime.progression_batch_${batch} COMMAND progression_batch_test ${batch})
    endforeach()
    foreach(name IN ITEMS live_reuse live_terminal auxiliary_submit live_agc_state)
        add_executable(${name}_test tests/runtime/${name}.cpp)
        target_include_directories(${name}_test PRIVATE experiments/live)
        target_link_libraries(${name}_test PRIVATE ps5_runtime)
        ps5_sign_cpu(${name}_test)
        add_test(NAME runtime.${name} COMMAND ${name}_test)
        set_tests_properties(runtime.${name} PROPERTIES SKIP_RETURN_CODE 77)
    endforeach()
    add_executable(extra_agc_test tests/runtime/extra_agc.cpp)
    target_include_directories(extra_agc_test PRIVATE experiments/live)
    target_link_libraries(extra_agc_test PRIVATE ps5_runtime)
    ps5_sign_cpu(extra_agc_test)
    add_test(NAME runtime.extra_agc COMMAND extra_agc_test)
    set_tests_properties(runtime.extra_agc PROPERTIES SKIP_RETURN_CODE 77)
    add_executable(service_registry_test tests/runtime/service_registry.cpp)
    target_include_directories(service_registry_test PRIVATE experiments/live)
    target_link_libraries(service_registry_test PRIVATE ps5_runtime)
    add_test(NAME runtime.service_registry COMMAND service_registry_test)

    add_executable(agc_size_dispatch_test tests/runtime/agc_size_dispatch.cpp)
    target_include_directories(agc_size_dispatch_test PRIVATE experiments/live)
    target_link_libraries(agc_size_dispatch_test PRIVATE ps5_runtime)
    ps5_sign_cpu(agc_size_dispatch_test)
    add_test(NAME runtime.agc_size_dispatch COMMAND agc_size_dispatch_test)
    foreach(name IN ITEMS scoped_validation scoped_validation_class)
        add_executable(${name}_test tests/runtime/${name}.cpp)
        target_include_directories(${name}_test PRIVATE experiments/live src include)
        add_test(NAME runtime.${name} COMMAND ${name}_test)
    endforeach()
    add_test(NAME runtime.arm_startup COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tools/test_arm_startup.py")
    add_test(NAME runtime.arm_qualification COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tools/test_arm_qualification.py")
    add_test(NAME runtime.arm_cold_report COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tools/test_arm_cold_report.py")
    add_test(NAME runtime.arm_cold_gates COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tools/test_arm_cold_gates.py")
    add_test(NAME runtime.arm_preflight COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/runtime/arm_preflight.py" "$<TARGET_FILE:ps5_live>")
    add_test(NAME runtime.session_matrix COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tools/test_session_matrix.py")
    add_executable(scoped_providers_test tests/runtime/scoped_providers.cpp)
    target_include_directories(scoped_providers_test PRIVATE experiments/live)
    target_link_libraries(scoped_providers_test PRIVATE ps5_runtime)
    ps5_sign_cpu(scoped_providers_test)
    add_test(NAME runtime.scoped_providers COMMAND scoped_providers_test)
    set_tests_properties(runtime.scoped_providers PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(scoped_indexed_attachment_test tests/runtime/scoped_indexed_attachment.cpp)
    target_include_directories(scoped_indexed_attachment_test PRIVATE experiments/live)
    target_link_libraries(scoped_indexed_attachment_test PRIVATE ps5_runtime)
    add_test(NAME runtime.scoped_indexed_attachment COMMAND scoped_indexed_attachment_test)

    add_executable(scoped_indexed_raster_queue_test tests/runtime/scoped_indexed_raster_queue.cpp)
    target_include_directories(scoped_indexed_raster_queue_test PRIVATE experiments/live)
    target_link_libraries(scoped_indexed_raster_queue_test PRIVATE ps5_runtime)
    add_test(NAME runtime.scoped_indexed_raster_queue COMMAND scoped_indexed_raster_queue_test)

    add_executable(scoped_dcc_sample_test tests/runtime/scoped_dcc_sample.cpp)
    target_include_directories(scoped_dcc_sample_test PRIVATE experiments/live)
    target_link_libraries(scoped_dcc_sample_test PRIVATE ps5_runtime)
    ps5_sign_cpu(scoped_dcc_sample_test)
    add_test(NAME runtime.scoped_dcc_sample COMMAND scoped_dcc_sample_test)
    set_tests_properties(runtime.scoped_dcc_sample PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(live_backing_test tests/runtime/live_backing.cpp)
    target_include_directories(live_backing_test PRIVATE experiments/live)
    target_link_libraries(live_backing_test PRIVATE ps5_runtime)
    add_test(NAME runtime.live_backing COMMAND live_backing_test)

    foreach(name IN ITEMS scoped_workers scoped_tls scoped_equeue scoped_ampr ampr_markers ampr_sync ampr_gather scoped_uds_properties scoped_apr scoped_playgo scoped_app_content scoped_thread_attrs scoped_console scoped_audio scoped_ajm scoped_math scoped_atomic scoped_web scoped_web_ptr scoped_web_params scoped_web_members scoped_web_setters scoped_peripherals scoped_web_extras scoped_web_offline scoped_guest_dialogs scoped_plugin_dialogs scoped_save_dialogs scoped_libc_extra scoped_optional_extra scoped_av scoped_network scoped_network_platform scoped_plugin_network scoped_plugin_trophy scoped_entitlement scoped_http2 scoped_web_owned scoped_media scoped_json_values scoped_system scoped_input scoped_video_extra scoped_system_extra scoped_libc_runtime scoped_libc_core scoped_cxx_lifetime scoped_kernel_core scoped_scan scoped_event_flag scoped_condattr scoped_resolver scoped_user scoped_time scoped_integer scoped_numbers scoped_file_meta scoped_stat fallback_files fallback_kernel fallback_libc scoped_memory scoped_cxx scoped_cxx_sync scoped_posix scoped_printf scoped_wide scoped_direct scoped_map scoped_large_map scoped_sort scoped_batch scoped_vm scoped_process scoped_entry scoped_video scoped_shader scoped_wave scoped_submit scoped_constant_pixel scoped_offscreen_quad scoped_copy_layout scoped_indexed_draw scoped_indexed_compute scoped_register_sync scoped_indexed_plan scoped_resources scoped_append scoped_dma scoped_patch scoped_sync scoped_record scoped_acb scoped_index scoped_registers scoped_copy scoped_flow scoped_agc_atomic scoped_info scoped_prim scoped_jump scoped_interp scoped_targets scoped_callback)
        set(group services)
        if(name STREQUAL "scoped_shader" OR name STREQUAL "scoped_video" OR name STREQUAL "scoped_workers" OR name STREQUAL "scoped_tls" OR name STREQUAL "scoped_entry" OR name STREQUAL "scoped_submit" OR name MATCHES "^scoped_(wave|constant_pixel|offscreen_quad|copy_layout|indexed_draw|indexed_compute|register_sync|indexed_plan|append|dma|patch|resources|sync|record|acb|index|registers|copy|flow|agc_atomic|info|prim|jump|interp|targets)$" OR name STREQUAL "scoped_callback")
            set(group runtime)
        endif()
        add_executable(${name}_test tests/${group}/${name}.cpp)
        target_include_directories(${name}_test PRIVATE experiments/live)
        target_link_libraries(${name}_test PRIVATE ps5_runtime)
        ps5_sign_cpu(${name}_test)
        add_test(NAME ${group}.${name} COMMAND ${name}_test)
        set_tests_properties(${group}.${name} PROPERTIES SKIP_RETURN_CODE 77)
    endforeach()

    add_test(NAME runtime.scoped_gpu_failure COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/runtime/scoped_gpu_failure.py" "$<TARGET_FILE:scoped_sync_test>")
    set_tests_properties(runtime.scoped_gpu_failure PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME runtime.scoped_apr_trace COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/runtime/scoped_apr_trace.py" "$<TARGET_FILE:scoped_apr_test>")
    add_test(NAME services.scoped_map_trace COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/services/scoped_map_trace.py" "$<TARGET_FILE:scoped_map_test>"
        "$<BOOL:${PS5_TRACE_SCOPED_MAP}>" "--config=$<CONFIG>")
    set_tests_properties(services.scoped_map_trace PROPERTIES SKIP_RETURN_CODE 77)

    add_library(feedback_metal STATIC experiments/live/scoped_feedback.mm experiments/live/scoped_block_move.mm
        experiments/live/scoped_r16_upload.mm)
    set_target_properties(feedback_metal PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
    target_link_libraries(scoped_indexed_compute_test PRIVATE feedback_metal)
    target_link_libraries(scoped_copy_layout_test PRIVATE feedback_metal)
    target_compile_options(feedback_metal PRIVATE -fobjc-arc)
    target_link_libraries(feedback_metal PRIVATE ps5_gpu "-framework Foundation" "-framework Metal")
    target_link_libraries(scoped_constant_pixel_test PRIVATE feedback_metal)
    add_library(live_indexed_metal STATIC experiments/live/scoped_indexed_live.mm)
    set_target_properties(live_indexed_metal PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
    target_compile_options(live_indexed_metal PRIVATE -fobjc-arc)
    target_compile_definitions(live_indexed_metal PRIVATE LIVE_INDEXED_PYTHON="${Python3_EXECUTABLE}"
        LIVE_INDEXED_PACK="${PROJECT_SOURCE_DIR}/tools/anyps5/indexed_pack.py")
    target_link_libraries(live_indexed_metal PUBLIC live_indexed_compiler gpu_compiled_artifact PRIVATE ps5_runtime)
    target_compile_definitions(scoped_indexed_plan_test PRIVATE INDEXED_TEST_PYTHON="${Python3_EXECUTABLE}"
        INDEXED_TEST_EXPORTER="${PROJECT_SOURCE_DIR}/tests/live/indexed_compiler_fixture.py")
    target_sources(scoped_indexed_plan_test PRIVATE tests/runtime/scoped_indexed_functions.mm)
    set_source_files_properties(tests/runtime/scoped_indexed_functions.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    set_target_properties(scoped_indexed_plan_test PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)

    add_library(live_session STATIC experiments/live/start.cpp experiments/live/scoped_live.cpp experiments/live/scoped_plugins.cpp
        experiments/gpu/scoped_indexed.mm experiments/live/window_frame.mm)
    set_source_files_properties(experiments/gpu/scoped_indexed.mm experiments/live/window_frame.mm PROPERTIES
        COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(live_session PRIVATE live_indexed_metal feedback_metal "-framework Foundation" "-framework Metal")
    target_sources(live_session PRIVATE experiments/live/renderer_identity.cpp)
    target_link_libraries(live_session PUBLIC ps5_runtime PRIVATE ps5_content "-framework Security")
    target_include_directories(live_session PUBLIC experiments/live)
    add_executable(scoped_plugins_test tests/runtime/scoped_plugins.cpp)
    target_link_libraries(scoped_plugins_test PRIVATE live_session)
    ps5_sign_cpu(scoped_plugins_test)
    add_test(NAME runtime.scoped_plugins COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/runtime/scoped_plugins.py"
        "$<TARGET_FILE:scoped_validation_fixture>" "$<TARGET_FILE:scoped_plugins_test>")
    set_tests_properties(runtime.scoped_plugins PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
    target_compile_definitions(scoped_indexed_draw_test PRIVATE INDEXED_TEST_PYTHON="${Python3_EXECUTABLE}"
        INDEXED_TEST_EXPORTER="${PROJECT_SOURCE_DIR}/tests/live/indexed_compiler_fixture.py")
    target_sources(scoped_indexed_draw_test PRIVATE tests/runtime/scoped_mixed_retained.mm)
    set_source_files_properties(tests/runtime/scoped_mixed_retained.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    set_target_properties(scoped_indexed_draw_test PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
    target_link_libraries(scoped_indexed_draw_test PRIVATE live_session)
    target_link_libraries(scoped_indexed_plan_test PRIVATE live_session)
    add_test(NAME runtime.scoped_mixed_retained COMMAND scoped_indexed_draw_test --retained)
    add_executable(gpu_scoped_mip_test tests/gpu/scoped_mip.cpp)
    target_include_directories(gpu_scoped_mip_test PRIVATE experiments/gpu)
    add_test(NAME gpu.scoped_mip COMMAND gpu_scoped_mip_test)
    add_executable(gpu_scoped_indexed_test tests/gpu/scoped_indexed.cpp)
    target_include_directories(gpu_scoped_indexed_test PRIVATE experiments/gpu)
    target_link_libraries(gpu_scoped_indexed_test PRIVATE live_session)
    add_test(NAME gpu.scoped_indexed COMMAND gpu_scoped_indexed_test)
    set_tests_properties(gpu.scoped_indexed PROPERTIES SKIP_RETURN_CODE 77)
    add_executable(ordered_color_test tests/runtime/ordered_color.mm)
    target_compile_options(ordered_color_test PRIVATE -fobjc-arc)
    target_link_libraries(ordered_color_test PRIVATE live_session)
    ps5_sign_cpu(ordered_color_test)
    add_test(NAME runtime.ordered_color COMMAND ordered_color_test)
    set_tests_properties(runtime.ordered_color PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
    if(PS5_ARM_STATIC_LAUNCH)
        add_test(NAME runtime.native_checkpoint_graphics COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/runtime/native_checkpoint.py" "${CMAKE_BINARY_DIR}"
            "$<TARGET_FILE:scoped_validation_fixture>" "$<TARGET_FILE:gpu_replay>")
        add_test(NAME runtime.native_checkpoint_rolling COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/runtime/native_checkpoint_rolling.py" "${CMAKE_BINARY_DIR}")
        add_test(NAME runtime.native_checkpoint_menu COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/runtime/native_checkpoint_iteration.py"
            "${PROJECT_SOURCE_DIR}" "${CMAKE_BINARY_DIR}" menu)
        add_test(NAME runtime.native_checkpoint_renderer COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/runtime/native_checkpoint_renderer.py" "${CMAKE_BINARY_DIR}")
        set_tests_properties(runtime.native_checkpoint_graphics runtime.native_checkpoint_menu
            runtime.native_checkpoint_renderer runtime.native_checkpoint_rolling
            PROPERTIES RUN_SERIAL TRUE TIMEOUT 540)
    endif()
    if(TARGET native_owner_test)
        # Reuse the generated owner and its checked gap. Do not race the
        # existing custom command which produces the two fixture includes.
        add_executable(native_checkpoint_test tests/runtime/native_checkpoint.cpp src/cpu/arm_native.cpp)
        add_dependencies(native_checkpoint_test native_owner_test)
        target_compile_definitions(native_checkpoint_test PRIVATE
            PS5_ARM_NATIVE_HEADER="${CMAKE_CURRENT_BINARY_DIR}/native_owner.hpp")
        target_include_directories(native_checkpoint_test PRIVATE src experiments/live
            "${CMAKE_CURRENT_BINARY_DIR}" "${CPU_INCLUDE}")
        target_link_libraries(native_checkpoint_test PRIVATE ps5_cpu)
        ps5_sign_cpu(native_checkpoint_test)
        add_test(NAME runtime.native_checkpoint COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/runtime/native_checkpoint.py" "$<TARGET_FILE:native_checkpoint_test>")
        set_tests_properties(runtime.native_checkpoint PROPERTIES TIMEOUT 30)
    endif()
    add_executable(rolling_checkpoint_test tests/runtime/rolling_checkpoint.cpp)
    target_include_directories(rolling_checkpoint_test PRIVATE experiments/live src)
    target_compile_features(rolling_checkpoint_test PRIVATE cxx_std_20)
    add_test(NAME runtime.rolling_checkpoint COMMAND rolling_checkpoint_test)
    add_executable(live_limits_test tests/runtime/live_limits.cpp)
    target_link_libraries(live_limits_test PRIVATE live_session)
    add_test(NAME runtime.live_limits COMMAND live_limits_test)
    foreach(profile IN ITEMS gameplay sampling)
        configure_file(tests/fixtures/${profile}.profile "${FIXTURE_DIR}/${profile}.profile" COPYONLY)
    endforeach()
    add_test(NAME runtime.validation_profiles COMMAND live_limits_test
        "${FIXTURE_DIR}/gameplay.profile" "${FIXTURE_DIR}/sampling.profile")

    add_executable(post_sampler_terminal_test tests/runtime/post_sampler_terminal.cpp)
    target_include_directories(post_sampler_terminal_test PRIVATE experiments/live)
    target_link_libraries(post_sampler_terminal_test PRIVATE ps5_runtime)
    add_test(NAME runtime.post_sampler_terminal COMMAND post_sampler_terminal_test)

    add_executable(post_sampler_primitive_test tests/runtime/post_sampler_primitive.cpp)
    target_link_libraries(post_sampler_primitive_test PRIVATE ps5_runtime)
    add_test(NAME runtime.post_sampler_primitive COMMAND post_sampler_primitive_test)

    add_executable(post_sampler_writer_test tests/runtime/post_sampler_writer.cpp)
    target_link_libraries(post_sampler_writer_test PRIVATE ps5_runtime)
    add_test(NAME runtime.post_sampler_writer COMMAND post_sampler_writer_test)

    add_executable(post_sampler_tail_test tests/runtime/post_sampler_tail.cpp)
    target_link_libraries(post_sampler_tail_test PRIVATE ps5_runtime)
    add_test(NAME runtime.post_sampler_tail COMMAND post_sampler_tail_test)

    add_executable(agc_draw_inputs_test tests/runtime/agc_draw_inputs.cpp)
    target_link_libraries(agc_draw_inputs_test PRIVATE ps5_runtime ps5_gpu_metal)
    ps5_sign_cpu(agc_draw_inputs_test)
    add_test(NAME runtime.agc_draw_inputs COMMAND agc_draw_inputs_test)
    set_tests_properties(runtime.agc_draw_inputs PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(agc_stream_uc_test tests/runtime/agc_stream_uc.cpp)
    target_link_libraries(agc_stream_uc_test PRIVATE ps5_runtime)
    ps5_sign_cpu(agc_stream_uc_test)
    add_test(NAME runtime.agc_stream_uc COMMAND agc_stream_uc_test)

    add_executable(live_texture_test tests/runtime/live_texture.cpp)
    target_link_libraries(live_texture_test PRIVATE live_session)
    ps5_sign_cpu(live_texture_test)
    add_test(NAME runtime.live_texture COMMAND live_texture_test)
    set_tests_properties(runtime.live_texture PROPERTIES SKIP_RETURN_CODE 77)
    if(TEST services.vorbis.tone)
        add_dependencies(live_texture_test vorbis_test)
        add_test(NAME runtime.sample_stream COMMAND live_texture_test "${tone}")
        set_tests_properties(runtime.sample_stream PROPERTIES FIXTURES_REQUIRED vorbis_tone
                            TIMEOUT 10 SKIP_RETURN_CODE 77)
    endif()

    # Requires a foreground desktop and a visible drawable.
    add_executable(window_lifecycle_test EXCLUDE_FROM_ALL tests/runtime/window_lifecycle.mm experiments/live/window.mm)
    target_compile_options(window_lifecycle_test PRIVATE -fobjc-arc)
    ps5_sign_cpu(window_lifecycle_test)
    target_link_libraries(window_lifecycle_test PRIVATE live_session "-framework AppKit" "-framework QuartzCore")

    add_executable(window_checkpoint_test tests/live/window_checkpoint.cpp)
    target_include_directories(window_checkpoint_test PRIVATE experiments/live src include)
    target_compile_features(window_checkpoint_test PRIVATE cxx_std_20)
    add_test(NAME live.window.checkpoint COMMAND window_checkpoint_test)

    add_executable(ps5_live experiments/live/main.cpp experiments/live/progression.mm)
    target_link_libraries(ps5_live PRIVATE live_session window_shader_tools ZLIB::ZLIB "-framework Foundation")
    if(PS5_ARM_OUTER_CLOCK)
        target_compile_definitions(ps5_runtime PRIVATE PS5_ARM_OUTER_CLOCK)
        target_compile_definitions(live_session PRIVATE PS5_ARM_OUTER_CLOCK)
        target_compile_definitions(ps5_live PRIVATE PS5_ARM_OUTER_CLOCK)
        add_executable(arm_outer_clock_test tests/runtime/outer_clock.cpp)
        target_include_directories(arm_outer_clock_test PRIVATE src)
        ps5_sign_cpu(arm_outer_clock_test)
        add_test(NAME runtime.arm_outer_clock COMMAND arm_outer_clock_test)
        add_test(NAME runtime.arm_outer_clock_report COMMAND "${Python3_EXECUTABLE}" -IB
            "${PROJECT_SOURCE_DIR}/tests/runtime/test_outer_clock.py")
        add_test(NAME runtime.uma_transfers COMMAND "${Python3_EXECUTABLE}" -IB
            "${PROJECT_SOURCE_DIR}/tests/runtime/test_uma_transfers.py")
        set_tests_properties(runtime.arm_outer_clock runtime.arm_outer_clock_report runtime.uma_transfers
            PROPERTIES TIMEOUT 15 LABELS diagnostic)
    endif()
    if(PS5_ARM_PC_SAMPLE)
        target_compile_definitions(ps5_live PRIVATE PS5_ARM_PC_SAMPLE)
        add_executable(arm_pc_sample_test tests/cpu/arm_pc_sample.cpp)
        target_compile_definitions(arm_pc_sample_test PRIVATE PS5_ARM_PC_SAMPLE)
        target_include_directories(arm_pc_sample_test PRIVATE experiments/live)
        ps5_sign_cpu(arm_pc_sample_test)
        add_test(NAME cpu.arm_pc_sample COMMAND arm_pc_sample_test)
        add_test(NAME cpu.arm_pc_sample_report COMMAND "${Python3_EXECUTABLE}" -IB
            "${PROJECT_SOURCE_DIR}/tests/cpu/test_arm_pc_active.py")
        set_tests_properties(cpu.arm_pc_sample cpu.arm_pc_sample_report PROPERTIES TIMEOUT 15 LABELS diagnostic)
    endif()
    # A partial rebuild of the runner must also relink the worker and controls.
    set(controls ps5_serialized cpu_test startup_test indirect_test session_test
        ps5run bounded_test traps_test loader_plan_test native_startup_test
        native_boundary_test live_backing_test live_limits_test)
    set(stamp "${CMAKE_CURRENT_BINARY_DIR}/live_build.cpp")
    set(archives "$<TARGET_FILE:live_session>;$<TARGET_FILE:live_indexed_metal>;$<TARGET_FILE:live_indexed_compiler>;$<TARGET_FILE:gpu_compiled_artifact>;$<TARGET_FILE:ps5_gpu_metal>;$<TARGET_FILE:feedback_metal>;$<TARGET_FILE:ps5_runtime>;$<TARGET_FILE:ps5_gpu>;$<TARGET_FILE:ps5_cpu>;$<TARGET_FILE:ps5_loader>;$<TARGET_FILE:ps5_content>;${CPU_LIBRARY}")
    add_custom_command(OUTPUT "${stamp}"
        COMMAND "${CMAKE_COMMAND}" "-DOUTPUT=${stamp}" "-DCONFIG=$<CONFIG>"
            "-DARCHIVES=${archives}" -P "${CMAKE_CURRENT_LIST_DIR}/build_id.cmake"
        DEPENDS live_session live_indexed_metal live_indexed_compiler gpu_compiled_artifact ps5_gpu_metal feedback_metal ps5_runtime ps5_gpu ps5_cpu ps5_loader ps5_content "${CPU_LIBRARY}"
            "${CMAKE_CURRENT_LIST_DIR}/build_id.cmake" VERBATIM)
    add_library(live_build_id OBJECT "${stamp}")
    foreach(control IN LISTS controls ITEMS ps5_live)
        target_link_libraries(${control} PRIVATE live_build_id)
    endforeach()
    add_dependencies(ps5_live ps5_rosetta_helper ${controls})
    # This regression builds two complete configurations in a temporary tree.
    add_custom_target(live_rebuild_check
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tests/integration/live_rebuild.py"
            "${UNICORN_ROOT}" "${FIXTURE_LLVM}" ${controls} VERBATIM)
    target_include_directories(ps5_live PRIVATE "${CPU_INCLUDE}")
    target_compile_definitions(ps5_live PRIVATE
        LIVE_CONFIG="$<CONFIG>"
        LIVE_CONTROLS="$<JOIN:${controls},:>:ps5_live"
        LIVE_SCRIPT="${PROJECT_SOURCE_DIR}/tests/cpu/serialized.py"
        LIVE_BUILD="${CMAKE_BINARY_DIR}")
    option(PS5_SSH_BENCH "Resolve the Release qualification bundle beside ps5_live" OFF)
    if(PS5_SSH_BENCH)
        target_compile_definitions(ps5_live PRIVATE PS5_SSH_BENCH=1)
        file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/ssh-controls.txt"
             CONTENT "$<JOIN:${controls},:>:ps5_live")
    endif()
    ps5_sign_cpu(ps5_live)
    if(PS5_ARM_STATIC_LAUNCH)
        target_compile_definitions(ps5_live PRIVATE PS5_STATIC_FIXTURES="${CMAKE_BINARY_DIR}/fixtures")
        add_dependencies(ps5_live ps5_native_text)
        add_test(NAME runtime.native_seeds COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/runtime/native_seeds.py" "$<TARGET_FILE:ps5_native_text>")
        add_test(NAME runtime.static_worker COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/runtime/static_worker.py" "${CMAKE_BINARY_DIR}"
            "$<TARGET_FILE:scoped_validation_fixture>")
        set_tests_properties(runtime.static_worker PROPERTIES RUN_SERIAL TRUE TIMEOUT 540)
        add_test(NAME runtime.cold_preparation COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/runtime/cold_preparation.py" "${CMAKE_BINARY_DIR}"
            "$<TARGET_FILE:scoped_validation_fixture>")
        set_tests_properties(runtime.cold_preparation PROPERTIES RUN_SERIAL TRUE TIMEOUT 180 SKIP_RETURN_CODE 75)
        add_test(NAME runtime.lookup_evidence COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/runtime/lookup_evidence.py" "${CMAKE_BINARY_DIR}"
            "$<TARGET_FILE:scoped_validation_fixture>")
        set_tests_properties(runtime.lookup_evidence PROPERTIES RUN_SERIAL TRUE TIMEOUT 360)
        foreach(name IN ITEMS scoped_libc_live scoped_http_live scoped_imports_live scoped_scalar_live)
            add_test(NAME runtime.${name} COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/runtime/${name}.py" "${CMAKE_BINARY_DIR}"
                "$<TARGET_FILE:scoped_validation_fixture>")
            set_tests_properties(runtime.${name} PROPERTIES RUN_SERIAL TRUE TIMEOUT 360)
        endforeach()
    endif()
    # These guests have independent RX images. A prelinked worker must
    # refuse unrelated fixtures. Its matching controls run in static_worker.
    if(TARGET cold_capability_test AND NOT PS5_FEX_REPLAY)
        foreach(test IN ITEMS session_launch session_graphics scoped_validation_live callback_profile
                              scoped_recycle_live scoped_archive scoped_native)
            ps5_cold_execution_test(runtime.${test} ps5_live tests/runtime/${test}.py
                "$<TARGET_FILE:scoped_validation_fixture>")
            set_tests_properties(runtime.${test} PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE TIMEOUT 180)
        endforeach()
        set_tests_properties(runtime.session_graphics PROPERTIES TIMEOUT 90)
        set_tests_properties(runtime.scoped_archive PROPERTIES TIMEOUT 300)
        set_tests_properties(runtime.scoped_native PROPERTIES TIMEOUT 420)
    endif()

    add_test(NAME runtime.live_gate COMMAND "${Python3_EXECUTABLE}"
        "${PROJECT_SOURCE_DIR}/tests/integration/live.py" "$<TARGET_FILE:ps5_live>")
    add_test(NAME integration.fex_window COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/integration/test_fex_window.py")
    add_test(NAME integration.animal_well.runner COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/integration/animal_well/test_runner.py")
    if(PS5_PRIVATE_IMAGE)
        add_executable(live_plan_test tests/integration/live_plan.cpp)
        target_include_directories(live_plan_test PRIVATE experiments/live)
        target_link_libraries(live_plan_test PRIVATE ps5_runtime)
        add_test(NAME private_live_plan COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/integration/live_plan.py" "$<TARGET_FILE:ps5run>"
            "$<TARGET_FILE:live_plan_test>" "${PS5_PRIVATE_IMAGE}")
        set_tests_properties(private_live_plan PROPERTIES LABELS private TIMEOUT 45)
        add_test(NAME private_live_prepare COMMAND "${Python3_EXECUTABLE}"
            "${PROJECT_SOURCE_DIR}/tests/integration/live.py" "$<TARGET_FILE:ps5_live>" "${PS5_PRIVATE_IMAGE}")
        set_tests_properties(private_live_prepare PROPERTIES LABELS private TIMEOUT 30)
    endif()
endif()

add_executable(ps5_inventory_probe experiments/live/inventory.cpp)
target_include_directories(ps5_inventory_probe PRIVATE experiments/live)
target_link_libraries(ps5_inventory_probe PRIVATE ps5_runtime)
add_executable(ps5_import_probe tools/import_probe.cpp)
target_include_directories(ps5_import_probe PRIVATE experiments/live)
target_link_libraries(ps5_import_probe PRIVATE ps5_runtime)
add_dependencies(ps5_import_probe ps5_inventory_probe)
if(TARGET scoped_validation_fixture)
    add_test(NAME runtime.analyze_imports COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/runtime/test_analyze_imports.py"
        "$<TARGET_FILE_DIR:ps5_import_probe>" "$<TARGET_FILE:scoped_validation_fixture>")
    set_tests_properties(runtime.analyze_imports PROPERTIES TIMEOUT 60)
endif()
if(BUILD_TESTING)
    add_test(NAME runtime.import_lookups COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/runtime/test_import_lookups.py")
    add_test(NAME runtime.inventory COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/inventory.py")
    add_test(NAME runtime.allocation_trace COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/allocation_trace.py" "$<TARGET_FILE:ps5_inventory_probe>")
    if(TARGET scoped_map_test)
        add_test(NAME services.allocation_trace COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/allocation_trace.py" "$<TARGET_FILE:ps5_inventory_probe>"
            "$<TARGET_FILE:scoped_map_test>")
        set_tests_properties(services.allocation_trace PROPERTIES SKIP_RETURN_CODE 77)
    endif()
    if(TARGET ps5_native_text)
        set(inventory_extractor "$<TARGET_FILE:ps5_native_text>")
    endif()
    add_test(NAME runtime.inventory_compare COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/inventory_compare.py" "$<TARGET_FILE:ps5_inventory_probe>" "${FIXTURE_LLVM}"
        ${inventory_extractor})
endif()

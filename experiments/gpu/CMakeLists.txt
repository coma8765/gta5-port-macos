add_executable(gpu_decode c1.cpp)
target_link_libraries(gpu_decode PRIVATE ps5_gpu)

if(BUILD_TESTING)
    add_executable(gpu_host_timing_test ../../tests/gpu/host_timing.cpp)
    target_include_directories(gpu_host_timing_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME gpu.host_timing COMMAND gpu_host_timing_test)
    add_test(NAME gpu.arm_host_time COMMAND "${Python3_EXECUTABLE}" -IB
        "${PROJECT_SOURCE_DIR}/tests/gpu/test_arm_host_time.py")
    add_test(NAME gpu.golden.manifest COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/gpu/golden/test_manifest.py")
endif()

if(APPLE)
    add_executable(gpu_continuous continuous.mm)
    target_compile_options(gpu_continuous PRIVATE -fobjc-arc)
    target_include_directories(gpu_continuous PRIVATE "${PROJECT_SOURCE_DIR}/tests/gpu")
    target_link_libraries(gpu_continuous PRIVATE ps5_gpu_metal)
    if(BUILD_TESTING)
        foreach(slots IN ITEMS 1 2 3)
            add_test(NAME gpu.continuous.${slots} COMMAND gpu_continuous --slots ${slots} --verify)
            set_tests_properties(gpu.continuous.${slots} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
            add_test(NAME gpu.continuous.mixed.${slots}
                     COMMAND gpu_continuous --mixed --slots ${slots} --verify)
            set_tests_properties(gpu.continuous.mixed.${slots} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
        endforeach()
        add_test(NAME gpu.continuous.mixed_color.2 COMMAND gpu_continuous --mixed-color --slots 2 --verify)
        add_test(NAME gpu.continuous.mixed_color.native COMMAND gpu_continuous --mixed-color)
        set_tests_properties(gpu.continuous.mixed_color.2 gpu.continuous.mixed_color.native
                             PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
        add_test(NAME gpu.continuous.mixed_color.conflict COMMAND gpu_continuous --mixed --mixed-color)
        set_tests_properties(gpu.continuous.mixed_color.conflict PROPERTIES WILL_FAIL TRUE TIMEOUT 5)
        add_test(NAME gpu.continuous.mixed.native COMMAND gpu_continuous --mixed)
        set_tests_properties(gpu.continuous.mixed.native PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
        add_test(NAME gpu.continuous.native COMMAND gpu_continuous)
        set_tests_properties(gpu.continuous.native PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
    endif()

    add_library(gpu_pixel_renderer STATIC pixel_renderer.mm)
    target_compile_options(gpu_pixel_renderer PRIVATE -fobjc-arc)
    target_link_libraries(gpu_pixel_renderer PUBLIC ps5_gpu PRIVATE "-framework Metal" "-framework Foundation")
    target_include_directories(gpu_pixel_renderer PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

    add_library(gpu_readback STATIC readback.cpp synthetic.cpp offscreen.mm)
    set_target_properties(gpu_readback PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
    target_compile_options(gpu_readback PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
    target_link_libraries(gpu_readback PUBLIC ps5_gpu PRIVATE "-framework Metal" "-framework Foundation")
    target_include_directories(gpu_readback PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
    add_library(gpu_offline_clear STATIC offline_clear.mm offline_fill.mm offline_upload.mm)
    target_compile_options(gpu_offline_clear PRIVATE -fobjc-arc)
    target_link_libraries(gpu_offline_clear PUBLIC ps5_gpu PRIVATE "-framework Foundation" "-framework Metal")
    target_include_directories(gpu_offline_clear PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
    add_executable(gpu_replay replay.cpp offline_stream.cpp offline_analysis.cpp offline_render.cpp)
    option(PS5_ARCHIVE_SPIRV "Build offline AnyPS5 SPIR-V draw bridge" OFF)
    if(PS5_ARCHIVE_SPIRV)
        set(bridge_dir "${PROJECT_SOURCE_DIR}/tools/anyps5/metal")
        include("${bridge_dir}/cross.cmake")
        add_library(archive_draw STATIC "${bridge_dir}/execute_draw.mm" "${bridge_dir}/wave_dispatch.mm")
        set_target_properties(archive_draw PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
        target_compile_options(archive_draw PRIVATE -fobjc-arc)
        target_compile_definitions(archive_draw PRIVATE PS5_ARCHIVE_SPIRV)
        target_compile_definitions(gpu_replay PRIVATE PS5_ARCHIVE_SPIRV)
        target_link_libraries(archive_draw PRIVATE cross_msl "-framework Foundation" "-framework Metal")
        target_link_libraries(gpu_replay PRIVATE archive_draw)
    endif()
    option(PS5_ARCHIVE_METAL "Build pinned AnyPS5 offline graphics probes" OFF)
    if(PS5_ARCHIVE_METAL)
        set(ANYPS5_ROOT "" CACHE PATH "Pinned AnyPS5 source directory")
        if(NOT ANYPS5_ROOT)
            message(FATAL_ERROR "PS5_ARCHIVE_METAL requires ANYPS5_ROOT")
        endif()
        include("${PROJECT_SOURCE_DIR}/tools/anyps5/replay.cmake")
    endif()
endif()

if(BUILD_TESTING)
    foreach(test IN ITEMS pair pixel interpolation modulation masked fragment_resource scalar_views vertex attribute raster rdna queue capture replay submission)
        add_executable(gpu_${test}_test ../../tests/gpu/${test}.cpp)
        target_link_libraries(gpu_${test}_test PRIVATE ps5_gpu)
        add_test(NAME gpu.synthetic.${test} COMMAND gpu_${test}_test)
    endforeach()
    if(APPLE)
        add_executable(gpu_half_rtz ../../tests/gpu/half_rtz.mm)
        target_compile_options(gpu_half_rtz PRIVATE -fobjc-arc)
        target_link_libraries(gpu_half_rtz PRIVATE ps5_gpu "-framework Metal" "-framework Foundation")
        add_test(NAME gpu.pixel.half_rtz COMMAND gpu_half_rtz)
        set_tests_properties(gpu.pixel.half_rtz PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

        add_executable(gpu_pixel_clamp ../../tests/gpu/pixel_clamp.mm)
        target_compile_options(gpu_pixel_clamp PRIVATE -fobjc-arc)
        target_link_libraries(gpu_pixel_clamp PRIVATE ps5_gpu "-framework Metal" "-framework Foundation")
        add_test(NAME gpu.pixel.clamp COMMAND gpu_pixel_clamp)
        set_tests_properties(gpu.pixel.clamp PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

        add_executable(gpu_pixel_renderer_test ../../tests/gpu/pixel_renderer.cpp)
        target_link_libraries(gpu_pixel_renderer_test PRIVATE gpu_pixel_renderer)
        add_test(NAME gpu.pixel.renderer COMMAND gpu_pixel_renderer_test)
        set_tests_properties(gpu.pixel.renderer PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
        add_executable(gpu_pixel_publications ../../tests/gpu/pixel_publications.cpp)
        target_link_libraries(gpu_pixel_publications PRIVATE gpu_pixel_renderer)
        add_test(NAME gpu.pixel.publications COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/pixel_replay.py" --publications "$<TARGET_FILE:gpu_pixel_publications>")
        set_tests_properties(gpu.pixel.publications PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

        add_executable(gpu_pixel_metal ../../tests/gpu/pixel_metal.mm)
        target_compile_options(gpu_pixel_metal PRIVATE -fobjc-arc)
        target_link_libraries(gpu_pixel_metal PRIVATE ps5_gpu "-framework Metal" "-framework Foundation")
        add_test(NAME gpu.pixel.metal COMMAND gpu_pixel_metal)
        set_tests_properties(gpu.pixel.metal PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

        add_executable(gpu_modulation_metal ../../tests/gpu/modulation_metal.mm)
        target_compile_options(gpu_modulation_metal PRIVATE -fobjc-arc)
        target_link_libraries(gpu_modulation_metal PRIVATE ps5_gpu "-framework Metal" "-framework Foundation")
        add_test(NAME gpu.modulation.metal COMMAND gpu_modulation_metal)
        set_tests_properties(gpu.modulation.metal PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
        add_test(NAME gpu.modulation.submission COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/fragment_probe.py" "$<TARGET_FILE:gpu_modulation_metal>" --modulated)
        set_tests_properties(gpu.modulation.submission PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)

        add_executable(gpu_masked_metal ../../tests/gpu/masked_metal.mm)
        target_compile_options(gpu_masked_metal PRIVATE -fobjc-arc)
        target_link_libraries(gpu_masked_metal PRIVATE ps5_gpu "-framework Metal" "-framework Foundation")
        add_test(NAME gpu.masked.metal COMMAND gpu_masked_metal)
        set_tests_properties(gpu.masked.metal PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
        add_test(NAME gpu.masked.submission COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/fragment_probe.py" "$<TARGET_FILE:gpu_masked_metal>" --masked)
        set_tests_properties(gpu.masked.submission PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)

        add_executable(gpu_interpolation_metal ../../tests/gpu/interpolation_metal.mm)
        target_compile_options(gpu_interpolation_metal PRIVATE -fobjc-arc)
        target_link_libraries(gpu_interpolation_metal PRIVATE ps5_gpu "-framework Metal" "-framework Foundation")
        add_test(NAME gpu.interpolation.metal COMMAND gpu_interpolation_metal)
        set_tests_properties(gpu.interpolation.metal PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
        add_test(NAME gpu.interpolation.submission COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/fragment_probe.py" "$<TARGET_FILE:gpu_interpolation_metal>")
        set_tests_properties(gpu.interpolation.submission PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    endif()
    add_executable(gpu_primitive_test ../../tests/gpu/primitive.cpp)
    target_link_libraries(gpu_primitive_test PRIVATE ps5_gpu)
    add_test(NAME gpu.synthetic.primitive COMMAND gpu_primitive_test)

    add_executable(display_test ../../tests/gpu/display.cpp ../../src/macos/display.cpp)
    target_link_libraries(display_test PRIVATE ps5_display)
    add_test(NAME video.synthetic.buffers COMMAND display_test)

    add_executable(gpu_storage_guard_test ../../tests/gpu/storage_guard.cpp)
    target_link_libraries(gpu_storage_guard_test PRIVATE ps5_gpu)
    add_test(NAME gpu.storage_guard COMMAND gpu_storage_guard_test)

    add_executable(gpu_tiled_test ../../tests/gpu/tiled.cpp)
    target_link_libraries(gpu_tiled_test PRIVATE ps5_gpu)
    add_test(NAME gpu.synthetic.tiled COMMAND gpu_tiled_test)

    add_executable(gpu_test ../../tests/gpu/test.cpp)
    add_test(NAME gpu.miniatures COMMAND gpu_test)
    target_link_libraries(gpu_test PRIVATE ps5_gpu)

    add_executable(gpu_buffer_view_test ../../tests/gpu/buffer_view.cpp)
    target_link_libraries(gpu_buffer_view_test PRIVATE ps5_gpu)
    add_test(NAME gpu.buffer_view COMMAND gpu_buffer_view_test)
    add_executable(gpu_vertex_views_test ../../tests/gpu/vertex_views.cpp)
    target_link_libraries(gpu_vertex_views_test PRIVATE ps5_gpu)
    add_test(NAME gpu.vertex_views COMMAND gpu_vertex_views_test)
    add_executable(gpu_primitive_views_test ../../tests/gpu/primitive_views.cpp)
    target_link_libraries(gpu_primitive_views_test PRIVATE ps5_gpu)
    add_test(NAME gpu.primitive_views COMMAND gpu_primitive_views_test)
    add_executable(gpu_image_view_test ../../tests/gpu/image_view.cpp)
    target_link_libraries(gpu_image_view_test PRIVATE ps5_gpu)
    add_test(NAME gpu.image_view COMMAND gpu_image_view_test)
    add_executable(gpu_fill_test ../../tests/gpu/fill.cpp)
    target_link_libraries(gpu_fill_test PRIVATE ps5_gpu)
    add_test(NAME gpu.fill COMMAND gpu_fill_test)
    add_test(NAME gpu.c1 COMMAND "${Python3_EXECUTABLE}" -B
        "${PROJECT_SOURCE_DIR}/tests/gpu/c1.py" "$<TARGET_FILE:gpu_decode>")
    if(APPLE)
        add_test(NAME gpu.vertex_attributes COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/vertex_attributes.py" "$<TARGET_FILE:gpu_replay>")
        add_test(NAME gpu.synthetic.diagnose COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/roundtrip.py" "$<TARGET_FILE:gpu_replay>")
        add_executable(gpu_offscreen offscreen.cpp)
        target_link_libraries(gpu_offscreen PRIVATE gpu_readback)
        add_test(NAME gpu.offscreen COMMAND gpu_offscreen)
        add_executable(gpu_resources ../../tests/gpu/resources.cpp)
        target_link_libraries(gpu_resources PRIVATE gpu_readback)
        add_test(NAME gpu.synthetic.resources COMMAND gpu_resources)
        set_tests_properties(gpu.offscreen gpu.synthetic.resources PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

        if(TARGET ps5_cpu)
            set(draw_dir "${CMAKE_BINARY_DIR}/draw")
            foreach(variant IN ITEMS A B M)
                set(base "${draw_dir}/draw${variant}")
                add_custom_command(OUTPUT "${base}.bin" "${base}.inc"
                    COMMAND "${CMAKE_COMMAND}" -E make_directory "${draw_dir}"
                    COMMAND "${CMAKE_CXX_COMPILER}" -target x86_64-none-elf -c -DDRAW_${variant}
                        "${PROJECT_SOURCE_DIR}/tools/fixtures/draw.S" -o "${base}.o"
                    COMMAND "${CPU_OBJCOPY}" -O binary -j .text "${base}.o" "${base}.bin"
                    COMMAND "${CMAKE_COMMAND}" -E chdir "${draw_dir}"
                        /usr/bin/xxd -i "draw${variant}.bin" "draw${variant}.inc"
                    DEPENDS "${PROJECT_SOURCE_DIR}/tools/fixtures/draw.S" VERBATIM)
            endforeach()
            add_library(draw_guest STATIC guest.cpp "${draw_dir}/drawA.inc" "${draw_dir}/drawB.inc"
                "${draw_dir}/drawM.inc")
            target_include_directories(draw_guest PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}" PRIVATE "${draw_dir}")
            target_link_libraries(draw_guest PUBLIC ps5_runtime ps5_gpu)

            add_executable(gpu_record record.cpp)
            target_link_libraries(gpu_record PRIVATE draw_guest gpu_readback)
            ps5_sign_cpu(gpu_record)
            add_test(NAME gpu.synthetic.roundtrip COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/gpu/roundtrip.py" "$<TARGET_FILE:gpu_record>"
                "$<TARGET_FILE:gpu_replay>" "${draw_dir}")
            set_tests_properties(gpu.synthetic.roundtrip PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)

            add_executable(draw_test ../../tests/integration/draw.cpp)
            target_link_libraries(draw_test PRIVATE draw_guest)
            ps5_sign_cpu(draw_test)
            add_test(NAME runtime.draw COMMAND draw_test "${draw_dir}")

            add_library(generated_frames STATIC generated.cpp)
            target_link_libraries(generated_frames PUBLIC draw_guest gpu_readback)

            add_executable(gpu_frames frames.cpp)
            target_link_libraries(gpu_frames PRIVATE generated_frames)
            add_executable(gpu_multiframe multiframe.cpp)
            target_link_libraries(gpu_multiframe PRIVATE draw_guest gpu_readback)
            set(video "${draw_dir}/video")
            add_custom_command(OUTPUT "${video}.inc"
                BYPRODUCTS "${video}.o" "${video}.bin"
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${draw_dir}"
                COMMAND "${CMAKE_CXX_COMPILER}" -target x86_64-none-elf -c
                    "${PROJECT_SOURCE_DIR}/tools/fixtures/video.S" -o "${video}.o"
                COMMAND "${CPU_OBJCOPY}" -O binary -j .text "${video}.o" "${video}.bin"
                COMMAND "${CMAKE_COMMAND}" -E chdir "${draw_dir}"
                    /usr/bin/xxd -i video.bin video.inc
                DEPENDS "${PROJECT_SOURCE_DIR}/tools/fixtures/video.S" VERBATIM)
            add_executable(gpu_video video.cpp ../../src/macos/display.cpp "${video}.inc")
            target_include_directories(gpu_video PRIVATE "${draw_dir}")
            target_link_libraries(gpu_video PRIVATE ps5_runtime ps5_display)
            add_test(NAME video.synthetic.guest COMMAND gpu_video)
            set_tests_properties(video.synthetic.guest PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

            foreach(target IN ITEMS gpu_frames gpu_multiframe gpu_video)
                target_sources(${target} PRIVATE ../../src/macos/presenter.mm)
                set_target_properties(${target} PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
                target_compile_options(${target} PRIVATE "$<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>")
                target_link_libraries(${target} PRIVATE ps5_viewport)
                ps5_sign_cpu(${target})
            endforeach()
            add_test(NAME gpu.synthetic.multiframe COMMAND gpu_multiframe "${draw_dir}")
            add_test(NAME gpu.frames COMMAND gpu_frames "${draw_dir}")
            set_tests_properties(runtime.draw gpu.frames gpu.synthetic.multiframe
                PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
        endif()
    endif()
endif()

add_subdirectory(compare)

# Explicit opt-in. No network or third-party input during configure, build or CTest.
add_custom_target(gpu_capture
  COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/capture.py"
          "$<TARGET_FILE:gpu_decode>" "${CMAKE_CURRENT_BINARY_DIR}/cache"
  DEPENDS gpu_decode VERBATIM)

if(APPLE)
    add_library(gpu_compute STATIC compute.mm)
    target_include_directories(gpu_compute PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
    target_compile_options(gpu_compute PRIVATE -fobjc-arc)
    target_link_libraries(gpu_compute PUBLIC ps5_gpu PRIVATE "-framework Metal" "-framework Foundation")
    add_library(gpu_mixed STATIC mixed.mm)
    target_compile_options(gpu_mixed PRIVATE -fobjc-arc)
    target_link_libraries(gpu_mixed PUBLIC gpu_compute gpu_readback)
    target_link_libraries(gpu_replay PRIVATE gpu_mixed gpu_pixel_renderer)

    if(BUILD_TESTING)
        add_test(NAME gpu.synthetic.compute_draw COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/compute_draw.py" "$<TARGET_FILE:gpu_replay>")
        set_tests_properties(gpu.synthetic.compute_draw PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
        add_test(NAME gpu.rdna.replay COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/rdna_replay.py" "$<TARGET_FILE:gpu_replay>")
        set_tests_properties(gpu.rdna.replay PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
        add_test(NAME gpu.rdna.pixel COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/pixel_replay.py" "$<TARGET_FILE:gpu_replay>")
        set_tests_properties(gpu.rdna.pixel PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
        add_executable(gpu_mixed_test ../../tests/gpu/mixed.cpp)
        target_link_libraries(gpu_mixed_test PRIVATE gpu_mixed)
        add_test(NAME gpu.synthetic.mixed COMMAND gpu_mixed_test)
        set_tests_properties(gpu.synthetic.mixed PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
        add_executable(gpu_compute_test ../../tests/gpu/compute.cpp)
        target_link_libraries(gpu_compute_test PRIVATE gpu_compute)
        add_test(NAME gpu.synthetic.compute COMMAND gpu_compute_test)
        set_tests_properties(gpu.synthetic.compute PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
    endif()
endif()

if(BUILD_TESTING AND TARGET ps5_cpu)
    add_executable(gpu_sync_test ../../tests/gpu/sync.cpp)
    target_link_libraries(gpu_sync_test PRIVATE ps5_gpu ps5_cpu)
    ps5_sign_cpu(gpu_sync_test)
    add_test(NAME gpu.agc.sync COMMAND gpu_sync_test)
endif()

if(BUILD_TESTING)
    add_executable(gpu_generic_frame_policy_test ../../tests/gpu/generic_frame_policy.cpp)
    target_link_libraries(gpu_generic_frame_policy_test PRIVATE ps5_gpu)
    add_test(NAME gpu.generic.frame_policy COMMAND gpu_generic_frame_policy_test)

    add_executable(gpu_generic_vertex_range_test ../../tests/gpu/generic_vertex_range.cpp)
    target_link_libraries(gpu_generic_vertex_range_test PRIVATE ps5_gpu)
    add_test(NAME gpu.generic.vertex_range COMMAND gpu_generic_vertex_range_test)

    add_executable(gpu_indexed_attributes_test ../../tests/gpu/indexed_attributes.cpp)
    target_link_libraries(gpu_indexed_attributes_test PRIVATE ps5_gpu)
    add_test(NAME gpu.indexed_attributes COMMAND gpu_indexed_attributes_test)
endif()

if(BUILD_TESTING)
    add_executable(gpu_versions_test ../../tests/gpu/versions.cpp)
    target_link_libraries(gpu_versions_test PRIVATE ps5_gpu)
    add_test(NAME gpu.resource_versions COMMAND gpu_versions_test)
endif()

if(APPLE)
    # Compatibility targets keep existing standalone probes and the
    # native handoff consumer on the same implementation as the library.
    foreach(adapter IN ITEMS gpu_fill_renderer gpu_batch_renderer)
        add_library(${adapter} INTERFACE)
        target_include_directories(${adapter} INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}")
        target_link_libraries(${adapter} INTERFACE ps5_gpu_metal)
    endforeach()
    add_executable(gpu_draw_audit draw_audit.cpp)
    target_link_libraries(gpu_draw_audit PRIVATE gpu_fill_renderer)
    if(BUILD_TESTING)
        add_test(NAME gpu.draw.audit COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/draw_audit.py" "$<TARGET_FILE:gpu_draw_audit>")
        set_tests_properties(gpu.draw.audit PROPERTIES TIMEOUT 30)
        add_executable(gpu_draw_profiles_fixture ../../tests/gpu/draw_profiles.cpp)
        target_link_libraries(gpu_draw_profiles_fixture PRIVATE ps5_gpu)
        add_test(NAME gpu.draw.profiles COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/draw_profiles.py" "$<TARGET_FILE:gpu_draw_audit>"
            "$<TARGET_FILE:gpu_draw_profiles_fixture>")
        set_tests_properties(gpu.draw.profiles PROPERTIES TIMEOUT 30)
    endif()
    add_executable(gpu_fill_metal fill_probe.cpp)
    target_link_libraries(gpu_fill_metal PRIVATE gpu_fill_renderer)
    if(BUILD_TESTING)
        add_executable(gpu_batch_renderer_test ../../tests/gpu/batch_renderer.cpp)
        target_link_libraries(gpu_batch_renderer_test PRIVATE gpu_batch_renderer)
        add_test(NAME gpu.batch.renderer COMMAND gpu_batch_renderer_test)
        set_tests_properties(gpu.batch.renderer PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
        add_executable(gpu_resident_texture_test ../../tests/gpu/resident_texture.mm)
        target_compile_options(gpu_resident_texture_test PRIVATE -fobjc-arc)
        target_include_directories(gpu_resident_texture_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
        target_link_libraries(gpu_resident_texture_test PRIVATE ps5_gpu "-framework Metal" "-framework Foundation")
        add_test(NAME gpu.resident_texture COMMAND gpu_resident_texture_test)
        set_tests_properties(gpu.resident_texture PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

        add_executable(gpu_realtime_tiled_readback_test ../../tests/gpu/realtime_tiled_readback.mm)
        target_compile_options(gpu_realtime_tiled_readback_test PRIVATE -fobjc-arc)
        target_include_directories(gpu_realtime_tiled_readback_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
        target_link_libraries(gpu_realtime_tiled_readback_test PRIVATE ps5_gpu "-framework Metal" "-framework Foundation")
        add_test(NAME gpu.realtime.tiled_readback COMMAND gpu_realtime_tiled_readback_test)
        set_tests_properties(gpu.realtime.tiled_readback PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)

        add_executable(gpu_fill_metal_test ../../tests/gpu/fill_metal.mm)
        target_compile_options(gpu_fill_metal_test PRIVATE -fobjc-arc)
        target_link_libraries(gpu_fill_metal_test PRIVATE gpu_fill_renderer)
        add_test(NAME gpu.fill.metal COMMAND gpu_fill_metal_test)
        set_tests_properties(gpu.fill.metal PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
    endif()
endif()

if(APPLE)
    add_library(gpu_realtime_shader_key STATIC realtime_shader_key.cpp)
    target_link_libraries(gpu_realtime_shader_key PUBLIC ps5_gpu)
    target_include_directories(gpu_realtime_shader_key PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
    add_library(gpu_compiled_artifact STATIC compiled_artifact.mm)
    set_target_properties(gpu_compiled_artifact PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
    target_compile_options(gpu_compiled_artifact PRIVATE -fobjc-arc)
    target_include_directories(gpu_compiled_artifact PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(gpu_compiled_artifact PUBLIC gpu_batch_renderer gpu_realtime_shader_key
        PRIVATE "-framework Foundation" "-framework Metal")
    target_link_libraries(gpu_replay PRIVATE gpu_compiled_artifact gpu_offline_clear ZLIB::ZLIB)
    if(BUILD_TESTING)
        add_executable(gpu_indexed_batch_test ../../tests/gpu/indexed_batch.mm)
        set_target_properties(gpu_indexed_batch_test PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
        target_compile_options(gpu_indexed_batch_test PRIVATE -fobjc-arc)
        target_link_libraries(gpu_indexed_batch_test PRIVATE gpu_compiled_artifact)
        add_test(NAME gpu.indexed.batch COMMAND gpu_indexed_batch_test)
        set_tests_properties(gpu.indexed.batch PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
        add_executable(gpu_indexed_bindings_test ../../tests/gpu/indexed_bindings.mm)
        set_target_properties(gpu_indexed_bindings_test PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
        target_compile_options(gpu_indexed_bindings_test PRIVATE -fobjc-arc)
        target_link_libraries(gpu_indexed_bindings_test PRIVATE gpu_compiled_artifact)
        add_test(NAME gpu.indexed.resources COMMAND gpu_indexed_bindings_test --resources)
        add_test(NAME gpu.indexed.bindings COMMAND gpu_indexed_bindings_test)
        set_tests_properties(gpu.indexed.bindings PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
        add_executable(gpu_offline_sync_test ../../tests/gpu/offline_sync.cpp)
        target_include_directories(gpu_offline_sync_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
        add_test(NAME gpu.offline.sync COMMAND gpu_offline_sync_test)
        add_executable(gpu_offline_clear_test ../../tests/gpu/offline_clear.cpp)
        target_link_libraries(gpu_offline_clear_test PRIVATE gpu_offline_clear)
        add_test(NAME gpu.offline.clear_inspect COMMAND gpu_offline_clear_test --inspect)
        add_test(NAME gpu.offline.clear COMMAND gpu_offline_clear_test)
        set_tests_properties(gpu.offline.clear PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
        foreach(kind IN ITEMS fill upload depth)
            add_executable(gpu_offline_${kind}_test ../../tests/gpu/offline_${kind}.cpp)
            target_link_libraries(gpu_offline_${kind}_test PRIVATE gpu_offline_clear)
            add_test(NAME gpu.offline.${kind} COMMAND gpu_offline_${kind}_test)
        endforeach()
        foreach(kind IN ITEMS fill upload)
            add_test(NAME gpu.offline.${kind}_metal COMMAND gpu_offline_${kind}_test --metal)
            set_tests_properties(gpu.offline.${kind}_metal PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
        endforeach()
        add_executable(gpu_stream_fixture ../../tests/gpu/offline_stream.cpp)
        target_link_libraries(gpu_stream_fixture PRIVATE ps5_gpu ZLIB::ZLIB)
        target_include_directories(gpu_stream_fixture PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
        add_test(NAME gpu.offline.stream COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/offline_stream.py" "$<TARGET_FILE:gpu_replay>"
            "$<TARGET_FILE:gpu_stream_fixture>")
        set_tests_properties(gpu.offline.stream PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
        add_executable(gpu_offline_analysis_test ../../tests/gpu/offline_analysis.cpp offline_analysis.cpp)
        target_link_libraries(gpu_offline_analysis_test PRIVATE gpu_offline_clear)
        target_include_directories(gpu_offline_analysis_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
        add_test(NAME gpu.offline.analysis COMMAND gpu_offline_analysis_test)
    endif()
    add_executable(gpu_observed_metal observed_probe.cpp)
    target_link_libraries(gpu_observed_metal PRIVATE gpu_compiled_artifact)
    if(TARGET ps5_live OR BUILD_TESTING)
        add_executable(realtime_shader_keys ../../tools/anyps5/realtime_shader_keys.cpp)
        target_link_libraries(realtime_shader_keys PRIVATE gpu_realtime_shaders)

        add_library(gpu_realtime_shaders STATIC realtime_shader_cache.mm)
        target_compile_options(gpu_realtime_shaders PRIVATE -fobjc-arc)
        target_link_libraries(gpu_realtime_shaders PUBLIC gpu_compiled_artifact
            PRIVATE "-framework Foundation")
        if(TARGET ps5_live)
            target_sources(ps5_live PRIVATE ../live/realtime_launch.cpp ../live/window.mm)
            set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/../live/window.mm"
                TARGET_DIRECTORY ps5_live PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
            target_link_libraries(ps5_live PRIVATE ps5_audio "-framework AppKit" "-framework QuartzCore")
            target_link_libraries(ps5_live PRIVATE gpu_realtime_shaders)
        endif()
        if(BUILD_TESTING AND TARGET ps5_live)
            foreach(target IN ITEMS automatic_renderer automatic_sessions)
                add_executable(${target}_test ../../tests/live/${target}.cpp
                    ../live/realtime_launch.cpp ../live/progression.mm)
                target_compile_definitions(${target}_test PRIVATE LIVE_BUILD="${CMAKE_BINARY_DIR}")
                target_link_libraries(${target}_test PRIVATE live_session
                    gpu_realtime_shaders ZLIB::ZLIB "-framework Foundation")
                ps5_sign_cpu(${target}_test)
            endforeach()
            target_link_libraries(automatic_renderer_test PRIVATE window_shader_tools)
            foreach(suite IN ITEMS errors compiler)
                add_test(NAME live.window.automatic_${suite} COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/live/automatic_renderer.py"
                    "$<TARGET_FILE:automatic_renderer_test>" ${suite})
                set_tests_properties(live.window.automatic_${suite} PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
            endforeach()
            # Delay and redirect a real worker response only in the session test.
            target_compile_definitions(automatic_sessions_test PRIVATE LIVE_PYTHON="${Python3_EXECUTABLE}"
                LIVE_SHADER_ROOT="${PS5_WINDOW_SHADER_TOOLS}"
                LIVE_SHADER_WORKER="${PROJECT_SOURCE_DIR}/tests/live/session_worker.py")
            add_test(NAME live.window.automatic_sessions COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/live/automatic_sessions.py"
                "$<TARGET_FILE:automatic_sessions_test>" "${PS5_WINDOW_SHADER_TOOLS}")
            set_tests_properties(live.window.automatic_sessions PROPERTIES TIMEOUT 150 SKIP_RETURN_CODE 77)
        endif()
        if(BUILD_TESTING)
            add_executable(window_export_test ../../tests/live/window_export.cpp)
            target_link_libraries(window_export_test PRIVATE window_shader_tools ps5_gpu)
            add_test(NAME live.window.export COMMAND window_export_test)
            set_tests_properties(live.window.export PROPERTIES TIMEOUT 30)
            add_executable(aw_projection_probe ../../tests/gpu/aw_projection_probe.mm)
            target_compile_options(aw_projection_probe PRIVATE -fobjc-arc)
            target_link_libraries(aw_projection_probe PRIVATE gpu_realtime_shaders "-framework Metal" "-framework Foundation")
            add_test(NAME gpu.shader_perf.contract COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tools/anyps5/test_shader_perf.py")
            set(PS5_SHADER_PERF_CONFIG "" CACHE FILEPATH "Local private shader regression configuration")
            if(PS5_SHADER_PERF_CONFIG)
                add_test(NAME gpu.shader_perf.full COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tools/anyps5/shader_perf.py" "${PS5_SHADER_PERF_CONFIG}"
                    --project-build "${CMAKE_BINARY_DIR}" --report "${CMAKE_BINARY_DIR}/shader-perf.json")
                set_tests_properties(gpu.shader_perf.full PROPERTIES RUN_SERIAL TRUE TIMEOUT 3600 LABELS performance)
            endif()
            add_executable(window_shader_store_test ../../tests/live/window_shader_store.cpp)
            target_link_libraries(window_shader_store_test PRIVATE gpu_realtime_shaders)
            add_test(NAME live.window.shader_store COMMAND window_shader_store_test)
            add_executable(shader_projection_test ../../tests/gpu/shader_projection.cpp)
            target_link_libraries(shader_projection_test PRIVATE gpu_realtime_shader_key)
            add_test(NAME gpu.shader.projection COMMAND shader_projection_test)
        endif()
    endif()
    if(BUILD_TESTING)
        set(PS5_GAMEPLAY_CAPTURES "" CACHE PATH "Private Animal Well gameplay submission directories")
        if(PS5_GAMEPLAY_CAPTURES)
            add_test(NAME gpu.offline.gameplay COMMAND "${Python3_EXECUTABLE}" -B
                "${PROJECT_SOURCE_DIR}/tests/gpu/gameplay_replay.py"
                "$<TARGET_FILE:gpu_observed_metal>" "${PS5_GAMEPLAY_CAPTURES}")
            set_tests_properties(gpu.offline.gameplay PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 260)
        endif()
        if(PS5_ARCHIVE_SPIRV)
            set(PS5_ARCHIVE_CASES "" CACHE PATH "Private validated shader replay modules")
            if(PS5_ARCHIVE_CASES)
                add_test(NAME gpu.archive.readback COMMAND "${Python3_EXECUTABLE}" -B
                    "${PROJECT_SOURCE_DIR}/tests/gpu/archive_readback.py"
                    "$<TARGET_FILE:gpu_replay>" "${PS5_ARCHIVE_CASES}")
                set_tests_properties(gpu.archive.readback PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 200)
            endif()
            find_program(SPIRV_AS spirv-as)
            if(SPIRV_AS)
                set(ballot "${CMAKE_CURRENT_BINARY_DIR}/replay_ballot.spv")
                add_test(NAME gpu.archive.assemble COMMAND "${SPIRV_AS}" --target-env vulkan1.1
                    "${bridge_dir}/vertex_ballot.spvasm" -o "${ballot}")
                set_tests_properties(gpu.archive.assemble PROPERTIES FIXTURES_SETUP replay_ballot)
                add_test(NAME gpu.archive.ballot COMMAND gpu_replay --probe-vertex-wave --measure "${ballot}")
                set_tests_properties(gpu.archive.ballot PROPERTIES FIXTURES_REQUIRED replay_ballot
                    SKIP_RETURN_CODE 77 TIMEOUT 60)
            endif()
        endif()

        add_executable(gpu_realtime_shader_cache_test ../../tests/gpu/realtime_shader_cache.cpp)
        target_link_libraries(gpu_realtime_shader_cache_test PRIVATE gpu_realtime_shaders)
        add_executable(gpu_realtime_pipeline_archive_test ../../tests/gpu/realtime_pipeline_archive.mm)
        set_target_properties(gpu_realtime_pipeline_archive_test PROPERTIES OBJCXX_STANDARD 20 OBJCXX_STANDARD_REQUIRED YES)
        target_compile_options(gpu_realtime_pipeline_archive_test PRIVATE -fobjc-arc)
        target_link_libraries(gpu_realtime_pipeline_archive_test PRIVATE gpu_compiled_artifact "-framework Foundation" "-framework Metal")
        add_test(NAME gpu.realtime.pipeline_archive COMMAND gpu_realtime_pipeline_archive_test)
        set_tests_properties(gpu.realtime.pipeline_archive PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
        add_test(NAME gpu.realtime.shader_cache COMMAND gpu_realtime_shader_cache_test)

        add_executable(gpu_observed_test ../../tests/gpu/observed_batch.cpp)
        target_link_libraries(gpu_observed_test PRIVATE gpu_batch_renderer)
        add_test(NAME gpu.observed.batch COMMAND gpu_observed_test)

        add_executable(gpu_realtime_light_mask_test ../../tests/gpu/realtime_light_mask.mm)
        target_compile_options(gpu_realtime_light_mask_test PRIVATE -fobjc-arc)
        target_link_libraries(gpu_realtime_light_mask_test PRIVATE gpu_compiled_artifact)
        add_test(NAME gpu.realtime.light_mask COMMAND gpu_realtime_light_mask_test)
        set_tests_properties(gpu.realtime.light_mask PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

        add_executable(gpu_realtime_attachment_test ../../tests/gpu/realtime_attachment.cpp)
        target_link_libraries(gpu_realtime_attachment_test PRIVATE ps5_gpu)
        target_include_directories(gpu_realtime_attachment_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
        add_test(NAME gpu.realtime.attachment COMMAND gpu_realtime_attachment_test)

        add_executable(gpu_compiled_scissor_test ../../tests/gpu/compiled_scissor.mm)
        target_compile_options(gpu_compiled_scissor_test PRIVATE -fobjc-arc)
        target_link_libraries(gpu_compiled_scissor_test PRIVATE gpu_batch_renderer)
        add_test(NAME gpu.compiled.scissor COMMAND gpu_compiled_scissor_test)
        set_tests_properties(gpu.compiled.scissor PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

        add_executable(gpu_first_draw_batch_test ../../tests/gpu/first_draw_batch.mm)
        target_link_libraries(gpu_first_draw_batch_test PRIVATE gpu_batch_renderer)
        add_test(NAME gpu.first_draw.batch COMMAND gpu_first_draw_batch_test)
        set_tests_properties(gpu.first_draw.batch PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
        set(golden_check "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tests/gpu/golden/check.py"
            --tools "${PS5_WINDOW_SHADER_TOOLS}")
        add_test(NAME gpu.golden.translation COMMAND ${golden_check} --projected)
        add_test(NAME gpu.golden.metal COMMAND ${golden_check} --renderer "$<TARGET_FILE:gpu_observed_metal>")
        set_tests_properties(gpu.golden.translation gpu.golden.metal PROPERTIES
            SKIP_RETURN_CODE 77 TIMEOUT 180 RESOURCE_LOCK golden_shader_compiler)
        add_test(NAME gpu.observed.compiled_artifact COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/compiled_artifact.py" "$<TARGET_FILE:gpu_observed_metal>"
            "$<TARGET_FILE:gpu_draw_profiles_fixture>")
        add_test(NAME gpu.observed.ordered_frame COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/ordered_frame.py" "$<TARGET_FILE:gpu_observed_metal>"
            "$<TARGET_FILE:gpu_draw_profiles_fixture>")
        set_tests_properties(gpu.observed.ordered_frame PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
        add_test(NAME gpu.observed.replay COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/observed_replay.py" "$<TARGET_FILE:gpu_observed_metal>"
            "$<TARGET_FILE:gpu_draw_profiles_fixture>")
        add_test(NAME gpu.observed.export COMMAND "${Python3_EXECUTABLE}" -B
            "${PROJECT_SOURCE_DIR}/tests/gpu/frame_export.py" "${PROJECT_SOURCE_DIR}/tools/export_frame.py"
            "$<TARGET_FILE_DIR:gpu_observed_metal>" "$<TARGET_FILE:gpu_draw_profiles_fixture>")
        set_tests_properties(gpu.observed.batch gpu.observed.replay gpu.observed.export PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
    endif()
endif()

if(APPLE AND BUILD_TESTING)
    add_executable(gpu_native_batch_test ../../tests/gpu/native_batch.mm)
    target_compile_options(gpu_native_batch_test PRIVATE -fobjc-arc)
    target_link_libraries(gpu_native_batch_test PRIVATE gpu_batch_renderer)
    add_test(NAME gpu.native.batch COMMAND gpu_native_batch_test)
    set_tests_properties(gpu.native.batch PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 60)
endif()

if(BUILD_TESTING)
    add_executable(gpu_draw_requirements_test ../../tests/gpu/draw_requirements.cpp)
    target_link_libraries(gpu_draw_requirements_test PRIVATE ps5_gpu)
    add_test(NAME gpu.draw.requirements COMMAND gpu_draw_requirements_test)
endif()

if(BUILD_TESTING)
    add_executable(gpu_capture_draw_inputs_test ../../tests/gpu/capture_draw_inputs.cpp)
    target_link_libraries(gpu_capture_draw_inputs_test PRIVATE ps5_gpu)
    add_test(NAME gpu.draw.capture_inputs COMMAND gpu_capture_draw_inputs_test)
endif()

if(BUILD_TESTING)
    add_executable(gpu_first_draw_inputs_test ../../tests/gpu/first_draw_inputs.cpp)
    target_link_libraries(gpu_first_draw_inputs_test PRIVATE ps5_gpu)
    add_test(NAME gpu.draw.first_inputs COMMAND gpu_first_draw_inputs_test)
endif()

if(APPLE AND BUILD_TESTING)
    add_executable(gpu_attachments_test ../../tests/gpu/attachments.cpp)
    target_link_libraries(gpu_attachments_test PRIVATE gpu_batch_renderer)
    add_test(NAME gpu.metal.attachments COMMAND gpu_attachments_test)
    set_tests_properties(gpu.metal.attachments PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
endif()

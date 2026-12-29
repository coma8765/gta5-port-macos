# Trusted build inputs only. The running emulator never reads these files.
function(ps5_native_registry output)
    set(body "#define PS5_ARM_NATIVE_REGISTRY 1\n")
    set(records "")
    set(index 0)
    foreach(header IN LISTS ARGN)
        if(NOT IS_ABSOLUTE "${header}" OR "${header}" MATCHES "[\"\r\n]")
            message(FATAL_ERROR "Expected an absolute native program header path")
        endif()
        string(APPEND body "namespace program_${index} {\n#undef PS5_ARM_DISPATCH_PLAN\n#include \"${header}\"\n"
            "#if defined(PS5_ARM_DISPATCH_STATS) && !defined(PS5_ARM_DISPATCH_PLAN)\n"
            "#error \"Generate each ARM program with --dispatch-stats\"\n#endif\n"
            "#if defined(PS5_ARM_OWNER_GRAPHS) && PS5_ARM_OWNER_GRAPHS != 2\n"
            "#error \"Regenerate this private ARM program with tools/arm_native.py for single-graph execution\"\n#endif\n"
            "static constexpr Program program{spans, entries,\n"
            "#ifdef PS5_ARM_WARM_SITES\n warm_sites,\n#undef PS5_ARM_WARM_SITES\n#else\n {},\n#endif\n"
            "#ifdef PS5_ARM_PAGE_BRIDGES\n bridge_spans, bridge_entries,\n#undef PS5_ARM_PAGE_BRIDGES\n#else\n {}, {},\n#endif\n"
            "#ifdef PS5_ARM_OWNER_GRAPHS\n#if !defined(PS5_ARM_IMAGE_RANGE) || !defined(PS5_ARM_PROGRAM_ABI) || !defined(PS5_ARM_GENERATOR_VERSION) || !defined(PS5_ARM_IMAGE_SHA256)\n"
            "#error \"Regenerate the combined ARM program with tools/arm_native.py for image ownership\"\n#endif\n"
            " owner_descriptor(PS5_ARM_PROGRAM_ABI, PS5_ARM_GENERATOR_VERSION, PS5_ARM_IMAGE_RANGE, PS5_ARM_IMAGE_SHA256)\n"
            "#undef PS5_ARM_PROGRAM_ABI\n#undef PS5_ARM_GENERATOR_VERSION\n#undef PS5_ARM_IMAGE_SHA256\n#undef PS5_ARM_IMAGE_RANGE\n"
            "#elif defined(PS5_ARM_DATA_OFFSETS)\n {.ownership=Ownership::standalone}\n#endif\n"
            "#undef PS5_ARM_OWNER_GRAPHS\n#undef PS5_ARM_DATA_OFFSETS\n};\n}\n")
        string(APPEND records "    program_${index}::program,\n")
        math(EXPR index "${index}+1")
    endforeach()
    string(APPEND body "static constexpr Program programs[] = {\n${records}};\n")
    file(CONFIGURE OUTPUT "${output}" CONTENT "${body}" @ONLY)
endfunction()

function(ps5_warm_packages target header)
    get_filename_component(prefix "${header}" NAME_WE)
    set(outputs "${header}")
    set(index 0)
    foreach(input IN LISTS ARGN)
        list(APPEND outputs "${CMAKE_CURRENT_BINARY_DIR}/${prefix}-${index}.bin")
        math(EXPR index "${index}+1")
    endforeach()
    add_custom_command(OUTPUT ${outputs}
        COMMAND "${Python3_EXECUTABLE}" -B "${PROJECT_SOURCE_DIR}/tools/arm_modules.py" "${header}" ${ARGN}
        DEPENDS tools/arm_modules.py ${ARGN} VERBATIM)
    add_custom_target(${target} DEPENDS ${outputs})
endfunction()

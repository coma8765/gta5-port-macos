# Build the pinned decoder on the host without the full Vulkan backend.
execute_process(COMMAND git -C "${ANYPS5_ROOT}" rev-parse HEAD OUTPUT_VARIABLE revision
    OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
if(NOT revision STREQUAL "7251c7a862859da6026950850db2287ae027ba14")
    message(FATAL_ERROR "Wrong AnyPS5 revision")
endif()
set(rdna_root "${ANYPS5_ROOT}/core/shader/recompiler")
file(GLOB decoder_sources CONFIGURE_DEPENDS "${rdna_root}/RdnaDecoder/src/*.cpp")
add_library(archive_decoder STATIC ${decoder_sources})
target_compile_features(archive_decoder PUBLIC cxx_std_23)
target_compile_options(archive_decoder PRIVATE -include string)
target_include_directories(archive_decoder PUBLIC "${rdna_root}/RdnaDecoder/include"
    PRIVATE "${rdna_root}" "${rdna_root}/ControlFlow/include" "${rdna_root}/IntermediateRepresentation/include")

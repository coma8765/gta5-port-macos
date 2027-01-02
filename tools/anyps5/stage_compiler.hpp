#pragma once

#include "Recompiler.hpp"
#include "Optimization/ResourceProgram.hpp"
#include "Optimization/RequestMemoryView.hpp"
#include <stdexcept>
#include <memory>

namespace guest_shader {

// The caller owns the verified binary, registers, linked programs and memory
// for this call. Keep resource capture scoped to the submission. Only the
// emitted module may be interned independently of its reflection.
enum class Capture { standard, bounded };

inline auto compile_stage(const ShaderRecompiler::RecompileRequest& request,
                          Capture capture = Capture::standard) {
    using namespace ShaderRecompiler;
    if (!request.shader.codeAddress || request.shader.code.empty())
        throw std::runtime_error("missing_stage_program");
    std::shared_ptr<const RecompileResult> result;
    if (capture == Capture::bounded) {
        RequestMemoryView bounded(request.context.memory);
        const auto runtime = bounded.MakeRuntime(request.context.userData, request.shader.codeAddress);
        if (!runtime.readMemory || !runtime.accessible)
            throw std::runtime_error("bounded_runtime_callbacks_missing");
        const auto resources = CaptureResources(request, runtime);
        if (!resources) throw std::runtime_error("indexed_capture_failed");
        result = Recompile(request, *resources);
    } else {
        result = std::make_shared<RecompileResult>(Recompile(request));
    }
    if (!result || result->poisonedSrtReads || result->imageTableFaults)
        throw std::runtime_error("compiler_reported_unresolved_descriptor_reads");
    if (result->spirv.Words().empty()) throw std::runtime_error("empty_stage_module");
    return result;
}

}

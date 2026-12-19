#pragma once

#include "gpu/compiled_draw.hpp"

namespace ps5::gpu {
CompiledDraw read_compiled_draw(std::span<const uint8_t> capture, const char* const paths[4]);
int replay_compiled_draw(const CompiledDraw&, const SubmissionCapture&, const char* const metal_paths[2],
                         bool pixels);
int replay_ordered_frame(const SubmissionCapture&, std::span<const uint8_t> bytes, const char* manifest_path,
                         const char* registration_path, bool plan_only, size_t diagnostic_prefix = 0,
                         const char* metal_pack_path = nullptr, const char* storage_proof_path = nullptr,
                         bool validate_storage_only = false, const char* completion_dir = nullptr);
}

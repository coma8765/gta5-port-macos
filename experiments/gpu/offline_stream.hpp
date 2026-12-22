#pragma once

namespace ps5::gpu {
int probe_indexed_initial(const char* input, const char* pack);
int offline_stream(const char* input, const char* output, const char* probe_index = nullptr,
                   const char* probe_offset = nullptr);
}

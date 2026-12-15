#include "fill_renderer.hpp"
#include "gpu/shader/fragment_resource.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>

using namespace ps5::gpu;

namespace {
constexpr std::size_t max_steps = 64;
constexpr std::size_t max_storage = 64 * 1024 * 1024;

bool overlaps(const BufferExtent& dst, Address base, std::size_t bytes) {
    return dst.address <= base ? base - dst.address < dst.size : dst.address - base < bytes;
}

// Require one fresh direct LO/HI run per dispatch, as captured by
// capture_agc_shaders. Do not inherit an entry from a previous list.
void check_bindings(Submission input) {
    bool bound = false;
    std::size_t count = 0;
    for (const auto& packet : inspect(input)) {
        if (packet.opcode == 0x2d) break;
        if (packet.opcode == 0x76) {
            const auto first = packet.payload[0];
            const auto end = first + packet.payload.size() - 1;
            if (first > 0x20d || end <= 0x20c) continue;
            if (bound || first > 0x20c || end <= 0x20d)
                throw Error{"invalid_fill_binding", packet.offset};
            bound = true;
        } else if (packet.opcode == 0x63) {
            for (size_t i = 0; i < packet.pairs.size(); i += 2)
                if (packet.pairs[i] == 0x20c || packet.pairs[i] == 0x20d)
                    throw Error{"indirect_fill_binding", packet.offset};
        } else if (packet.opcode == 0x15) {
            if (!bound) throw Error{"missing_fill_binding", packet.offset};
            if (++count > max_steps) throw Error{"fill_batch_limit", packet.offset};
            bound = false;
        }
    }
    if (bound) throw Error{"unused_fill_binding", 0};
    if (!count) throw Error{"missing_fill_dispatch", 0};
}

void registered(const SubmissionCapture& capture, Address entry, std::size_t offset) {
    using namespace fragment_resource;
    const Binding binding{Word(entry >> 8), Word(entry >> 40), offset};
    std::optional<Allocation> allocation;
    for (const auto& r : capture.resources) {
        const auto candidate = match(r, binding, Stage::compute);
        if (!candidate) continue;
        if (allocation) throw Error{"ambiguous_fill_header", offset};
        allocation = candidate;
    }
    if (!allocation) throw Error{"missing_fill_header", offset};
    const auto [base, size] = *allocation;
    const auto code = std::ranges::find(capture.resources, base, &Resource::address);
    constexpr auto required = fill_words * sizeof(Word);
    if (code == capture.resources.end() || code->bytes.size() != size ||
        entry < base || size < required || entry - base > size - required)
        throw Error{"invalid_fill_code", offset};
}

int fail(const char* message, NSError* error = nil) {
    std::cerr << message << (error ? error.localizedDescription.UTF8String : "") << '\n';
    return 1;
}
}

FillBatch::FillBatch(const SubmissionCapture& capture) {
    validate_submission(capture);
    if (!capture.vertex.words.empty() || !capture.fragment.words.empty())
        throw Error{"unexpected_shader_fields", 0};
    std::vector<Snapshot> resources;
    for (const auto& r : capture.resources) resources.push_back({r.address, r.bytes});
    const Submission input{capture.commands.words, resources};
    check_bindings(input);
    // Validate the complete frame structure. Only the initial dispatches
    // are selected. Scratch labels and display requests remain observations.
    const auto frame = CommandReducer{}.reduce_frame(input, capture.commands.address);
    for (const auto& event : frame.events) {
        const auto* cmd = std::get_if<CommandEvent>(&event);
        if (!cmd) continue;
        if (cmd->kind == CommandKind::draw) break;
        const FillDispatch dispatch(*cmd);
        registered(capture, dispatch.entry(), cmd->offset);
        const auto code = dispatch.code(resources);
        const auto channels = decode_fill(code).channels();
        Value expected{};
        for (unsigned i = 0; i < 4; ++i) expected[i] = dispatch.payload()[channels[i]];

        // This profile needs no previous destination. Treat commands and
        // every captured snapshot (including other kernels) as immutable.
        const auto dst = dispatch.destination();
        if (overlaps(dst, capture.commands.address, input.words.size_bytes()))
            throw Error{"fill_resource_alias", cmd->offset};
        for (const auto& r : resources)
            if (overlaps(dst, r.address, r.data.size()))
                throw Error{"fill_resource_alias", cmd->offset};
        std::size_t slot = 0;
        for (; slot < outputs.size(); ++slot) {
            const auto other = outputs[slot].extent;
            if (dst.address == other.address && dst.size == other.size) break;
            if (overlaps(dst, other.address, other.size))
                throw Error{"partial_fill_alias", cmd->offset};
        }
        if (slot == outputs.size()) {
            if (dst.size > max_storage - total) throw Error{"fill_storage_limit", cmd->offset};
            total += dst.size;
            outputs.push_back({dst, expected});
        } else {
            outputs[slot].value = expected;
        }
        steps.push_back({code, dispatch.payload(), slot});
    }
}

struct FillRenderer::Resources {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    std::map<std::array<Word, fill_words>, id<MTLComputePipelineState>> pipelines;
    std::map<Address, id<MTLBuffer>> buffers;
    unsigned compilations{}, allocations{};
    uint64_t buffer_hits{}, compute_hits{};
    uint64_t completion_us{};
};

FillRenderer::FillRenderer() : resources(std::make_unique<Resources>()) {}
FillRenderer::~FillRenderer() = default;
unsigned FillRenderer::compilations() const { return resources->compilations; }
unsigned FillRenderer::allocations() const { return resources->allocations; }
uint64_t FillRenderer::completion_us() const { return resources->completion_us; }

metal::CacheStats FillRenderer::stats() const {
    metal::CacheStats result;
    result.buffers = resources->allocations;
    result.compute_pipelines = resources->compilations;
    result.compute_hits = resources->compute_hits;
    result.buffer_hits = resources->buffer_hits;
    for (const auto& [address, buffer] : resources->buffers)
        result.retained_bytes += buffer.allocatedSize;
    return result;
}

int FillEncoder::encode(FillRenderer& renderer, id<MTLCommandBuffer> commands,
                        const FillBatch& batch, std::vector<Destination>& outputs) {
    auto& r = *renderer.resources;
    if (!commands || (r.device && r.device != commands.device)) return fail("fill_device");
    if (batch.steps.empty()) return fail("empty_fill_batch");
    r.device = commands.device;
    // Retain only current outputs and programs. Prune before allocation so
    // a changing workload cannot grow the session past the per-batch caps.
    std::erase_if(r.buffers, [&](const auto& item) {
        return !std::ranges::any_of(batch.outputs, [&](const auto& output) {
            return output.extent.address == item.first && output.extent.size == item.second.length;
        });
    });
    std::erase_if(r.pipelines, [&](const auto& item) {
        return !std::ranges::any_of(batch.steps, [&](const auto& step) { return step.code == item.first; });
    });
    for (const auto& step : batch.steps) {
        if (r.pipelines.contains(step.code)) {
            ++r.compute_hits;
            continue;
        }
        const auto source = emit_fill(decode_fill(step.code));
        NSError* error = nil;
        auto library = [r.device newLibraryWithSource:[NSString stringWithUTF8String:source.c_str()]
                                              options:nil error:&error];
        if (!library) return fail("fill_compile ", error);
        auto function = [library newFunctionWithName:@"fill_main"];
        if (!function) return fail("fill_function");
        auto pipeline = [r.device newComputePipelineStateWithFunction:function error:&error];
        if (!pipeline || pipeline.maxTotalThreadsPerThreadgroup < fill_group_size)
            return fail("fill_pipeline ", error);
        r.pipelines.emplace(step.code, pipeline);
        ++r.compilations;
    }
    std::vector<Destination> destinations;
    for (const auto& output : batch.outputs) {
        const auto& extent = output.extent;
        auto& buffer = r.buffers[extent.address];
        if (!buffer) {
            buffer = [r.device newBufferWithLength:extent.size options:MTLResourceStorageModeShared];
            if (!buffer) return fail("fill_buffer");
            ++r.allocations;
        }
        else ++r.buffer_hits;
        destinations.push_back({extent.address, buffer});
    }
    // Serial dispatches preserve exact overwrite order. Each lane stores a
    // full uint4, so never upload prior contents or launch padded threads.
    auto encoder = [commands computeCommandEncoderWithDispatchType:MTLDispatchTypeSerial];
    if (!encoder) return fail("fill_encoder");
    for (const auto& step : batch.steps) {
        const auto& dst = destinations[step.slot];
        [encoder setComputePipelineState:r.pipelines.at(step.code)];
        [encoder setBytes:step.payload.data() length:sizeof(step.payload) atIndex:0];
        [encoder setBuffer:dst.buffer offset:0 atIndex:1];
        [encoder dispatchThreadgroups:MTLSizeMake(batch.outputs[step.slot].extent.records / fill_group_size, 1, 1)
                threadsPerThreadgroup:MTLSizeMake(fill_group_size, 1, 1)];
    }
    [encoder endEncoding];
    outputs.swap(destinations);
    return 0;
}

int FillRenderer::run(const FillBatch& batch) {
    using namespace std::chrono;
    @autoreleasepool {
        auto& r = *resources;
        const auto start = steady_clock::now();
        if (!r.device) r.device = MTLCreateSystemDefaultDevice();
        if (!r.device) return 77;
        if (!r.queue) r.queue = [r.device newCommandQueue];
        auto commands = [r.queue commandBuffer];
        std::vector<FillEncoder::Destination> destinations;
        if (int rc = FillEncoder::encode(*this, commands, batch, destinations)) return rc;
        [commands commit];
        [commands waitUntilCompleted];
        const auto completed = steady_clock::now();
        if (commands.status != MTLCommandBufferStatusCompleted)
            return fail("fill_execution ", commands.error);
        for (std::size_t i = 0; i < destinations.size(); ++i) {
            const auto* bytes = static_cast<const uint8_t*>(destinations[i].buffer.contents);
            const auto& output = batch.outputs[i];
            for (std::size_t pos = 0; pos < output.extent.size; pos += sizeof(output.value))
                if (std::memcmp(bytes + pos, output.value.data(), sizeof(output.value)))
                    return fail("fill_readback");
        }
        r.completion_us = duration_cast<microseconds>(completed - start).count();
        return 0;
    }
}

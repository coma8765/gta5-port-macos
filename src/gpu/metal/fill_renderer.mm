#include "fill_renderer.hpp"
#include "gpu/shader/fragment_resource.hpp"

#include <algorithm>
#include <bitset>
#include <chrono>
#include <cstring>
#include <iostream>
#include <map>

using namespace ps5::gpu;

namespace {
constexpr std::size_t max_storage = 64 * 1024 * 1024;

// Require one fresh direct LO/HI run per dispatch, as captured by
// capture_agc_shaders. Do not inherit an entry from a previous list.
void check_bindings(Submission input, FillScope scope, bool require_dispatch) {
    bool bound = false;
    std::size_t count = 0;
    for (const auto& packet : inspect(input)) {
        if (packet.opcode == 0x2d) {
            if (scope == FillScope::initial) break;
            if (bound) throw Error{"unused_fill_binding", packet.offset};
        }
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
            if (++count > max_fill_steps) throw Error{"fill_batch_limit", packet.offset};
            bound = false;
        }
    }
    if (bound) throw Error{"unused_fill_binding", 0};
    if (require_dispatch && !count) throw Error{"missing_fill_dispatch", 0};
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

FillBatch::FillBatch(const SubmissionCapture& capture, FillScope scope, FramePolicy policy)
    : FillBatch(capture, scope, policy, nullptr) {}

FillBatch::FillBatch(const SubmissionCapture& capture, FillScope scope, FramePolicy policy,
                     FrameCommands* ordered_frame, const FrameCommands* admitted,
                     std::vector<OrderedEvent>* offscreen) {
    validate_submission(capture);
    if (!capture.vertex.words.empty() || !capture.fragment.words.empty())
        throw Error{"unexpected_shader_fields", 0};
    std::vector<Snapshot> resources;
    for (const auto& r : capture.resources) resources.push_back({r.address, r.bytes});
    const Submission input{capture.commands.words, resources};
    check_bindings(input, scope, !offscreen);
    // Keep packet offsets and draw ordinals in the original stream. Only
    // the frame adapter accepts a flip or a previously admitted frame.
    std::size_t draws = 0;
    std::optional<FrameCommands> owned;
    std::span<const OrderedEvent> events;
    if (offscreen) {
        *offscreen = CommandReducer{}.reduce_ordered(input, capture.commands.address, policy);
        events = *offscreen;
    } else if (admitted) {
        events = admitted->events;
    } else {
        owned = CommandReducer{}.reduce_frame(input, capture.commands.address, policy);
        events = owned->events;
    }
    for (const auto& event : events) try {
        const auto* cmd = std::get_if<CommandEvent>(&event);
        if (!cmd) continue;
        if (cmd->kind == CommandKind::draw) {
            if (scope == FillScope::initial) break;
            ++draws;
            continue;
        }
        const FillDispatch dispatch(*cmd, scope == FillScope::ordered_frame
            ? FillBudget::ordered_frame : FillBudget::snapshot);
        registered(capture, dispatch.entry(), cmd->offset);
        const auto code = dispatch.code(resources);
        const auto channels = decode_fill(code).channels();
        Value expected{};
        for (unsigned i = 0; i < 4; ++i) expected[i] = dispatch.payload()[channels[i]];

        // This profile needs no previous destination. Treat commands and
        // every captured snapshot (including other kernels) as immutable.
        const auto dst = dispatch.destination();
        check_fill_input(dst, capture.commands.address, input.words.size_bytes(), cmd->offset);
        for (const auto& r : resources)
            check_fill_input(dst, r.address, r.data.size(), cmd->offset);
        std::size_t slot = 0;
        for (; slot < outputs.size(); ++slot) {
            const auto other = outputs[slot].extent;
            if (dst.address == other.address && dst.size == other.size) break;
            if (fill_overlaps(dst, other.address, other.size))
                throw Error{"partial_fill_alias", cmd->offset};
        }
        if (slot == outputs.size()) {
            if (dst.size > max_storage - total) throw Error{"fill_storage_limit", cmd->offset};
            total += dst.size;
            outputs.push_back({dst, expected});
        } else {
            outputs[slot].value = expected;
        }
        steps.push_back({code, dispatch.payload(), expected, slot, cmd->offset, draws});
    } catch (Error& e) {
        // Resource helpers have no packet context. Attach the dispatch
        // here, while preserving any compute shader PC from the decoder.
        const auto& cmd = std::get<CommandEvent>(event);
        e.prior_draws = draws;
        if (!e.stage || std::string_view(e.stage) != "compute") {
            e.offset = cmd.offset;
            if (!e.stage) e.at_word("packet", input.words);
            e.word_address = capture.commands.address + cmd.offset * sizeof(Word);
        }
        throw;
    }
    if (ordered_frame && owned) *ordered_frame = std::move(*owned);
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
    if (!batch.steps.empty() && batch.steps.back().prior_draws) return fail("interleaved_fill_batch");
    FillEncoder encoder;
    if (int rc = encoder.prepare(renderer, commands, batch)) return rc;
    if (int rc = encoder.group(0, batch.dispatches())) return rc;
    outputs.swap(encoder.buffers);
    return 0;
}

int FillEncoder::prepare(FillRenderer& renderer, id<MTLCommandBuffer> target, const FillBatch& batch) {
    return prepare(renderer, target, batch, false);
}

int FillEncoder::prepare(FillRenderer& renderer, id<MTLCommandBuffer> target, const FillBatch& batch,
                         bool recycle_outputs) {
    if (commands || !target || target.status >= MTLCommandBufferStatusCommitted)
        return fail("invalid_fill_commands");
    auto& r = *renderer.resources;
    if (r.device && r.device != target.device) return fail("fill_device");
    if (batch.steps.empty()) return fail("empty_fill_batch");
    r.device = target.device;
    // Retain only current outputs and programs. Prune before allocation so
    // a changing workload cannot grow the session past the per-batch caps.
    std::multimap<size_t, id<MTLBuffer>> reusable;
    for (auto it = r.buffers.begin(); it != r.buffers.end();) {
        const auto length = it->second.length;
        if (std::ranges::any_of(batch.outputs, [&](const auto& output) {
                return output.extent.address == it->first && output.extent.size == length;
            })) {
            ++it;
            continue;
        }
        if (recycle_outputs && it->second) reusable.emplace(length, it->second);
        it = r.buffers.erase(it);
    }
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
            const auto existing = reusable.find(extent.size);
            if (existing != reusable.end()) {
                buffer = existing->second;
                reusable.erase(existing);
                ++r.buffer_hits;
            } else {
                buffer = [r.device newBufferWithLength:extent.size options:MTLResourceStorageModeShared];
                if (!buffer) return fail("fill_buffer");
                ++r.allocations;
            }
        }
        else ++r.buffer_hits;
        destinations.push_back({extent.address, buffer});
    }
    // Retain everything the encoders need without borrowing the batch or
    // looking up cache entries again when crossing a graphics boundary.
    std::vector<Dispatch> prepared;
    prepared.reserve(batch.dispatches());
    for (const auto& step : batch.steps) {
        const auto groups = batch.extent(step.slot).records / fill_group_size;
        prepared.push_back({r.pipelines.at(step.code), step.payload, step.slot, step.prior_draws, groups});
    }
    buffers.swap(destinations);
    work.swap(prepared);
    commands = target;
    return 0;
}

int FillEncoder::group(std::size_t first, std::size_t count) {
    return group(first, count, false);
}

int FillEncoder::group(std::size_t first, std::size_t count, bool concurrent_if_disjoint) {
    if (!commands || commands.status >= MTLCommandBufferStatusCommitted ||
        first != next || !count || count > work.size() - next ||
        work[first].prior_draws != work[first + count - 1].prior_draws)
        return fail("invalid_fill_group");
    const auto dispatches = std::span(work).subspan(first, count);
    auto type = MTLDispatchTypeSerial;
    if (concurrent_if_disjoint && count > 1) {
        // The batch rejects overlapping allocations. Unique slots have
        // disjoint stores and none of these dispatches reads a destination.
        std::bitset<max_fill_steps> slots;
        for (const auto& step : dispatches) slots.set(step.slot);
        if (slots.count() == count) type = MTLDispatchTypeConcurrent;
    }
    auto encoder = [commands computeCommandEncoderWithDispatchType:type];
    if (!encoder) return fail("fill_encoder");
    for (const auto& step : dispatches) {
        const auto& dst = buffers[step.slot];
        [encoder setComputePipelineState:step.pipeline];
        [encoder setBytes:step.payload.data() length:sizeof(step.payload) atIndex:0];
        [encoder setBuffer:dst.buffer offset:0 atIndex:1];
        [encoder dispatchThreadgroups:MTLSizeMake(step.groups, 1, 1)
                threadsPerThreadgroup:MTLSizeMake(fill_group_size, 1, 1)];
    }
    [encoder endEncoding];
    next += count;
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
